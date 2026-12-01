/* GTK stays on its main thread. Each operation gets a fresh core connection in
 * an exec'd helper; no SQLite connection or GTK state crosses fork boundaries. */
#include "gui_jobs.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKER_FLAG "--yt-inbox-gui-worker"
#define WORKER_LOCK 3
#define WORKER_CONTROL 4

struct GuiJobs {
    unsigned references;
    char executable[PATH_MAX];
    char config[PATH_MAX], data[PATH_MAX], state[PATH_MAX];
    int lock;
    GSList *active;
    gboolean closing;
    void (*stopped)(gpointer);
    gpointer stopped_data;
};

static void jobs_unref(GuiJobs *jobs)
{
    if (--jobs->references)
        return;
    close(jobs->lock);
    g_free(jobs);
}

struct GuiJob {
    unsigned references;
    GuiJobs *owner;
    GSubprocess *process;
    GCancellable *reads;
    char *diagnostic;
    GuiDownloadProgress progress;
    GuiJobDone callback;
    gpointer callback_data;
    int control;
    int exit_status;
    unsigned streams;
    guint force_timeout, drain_timeout;
    gboolean cancelled, waited, finished;
};

typedef struct {
    GuiJob *job;
    GInputStream *stream;
    GString *line;
    gboolean stderr_stream, truncated;
} JobRead;

static GuiJob *job_ref(GuiJob *job)
{
    job->references++;
    return job;
}

void gui_job_unref(GuiJob *job)
{
    if (!job || --job->references)
        return;
    if (job->control >= 0)
        close(job->control);
    g_clear_object(&job->process);
    g_clear_object(&job->reads);
    free(job->diagnostic);
    g_free(job);
}

/* Pin a process identity before signalling. The Linux kernels supported by
 * current Arch provide pidfds; never signal a reused PID on that path. */
static void signal_child(pid_t pid, int signo)
{
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0) {
        syscall(SYS_pidfd_send_signal, fd, signo, NULL, 0);
        close(fd);
        return;
    }
    if (errno != ENOSYS)
        return;
#endif
    kill(pid, signo);
}

/* Only descendants of this particular helper are visited. No process-name
 * matching, shell command, shared temporary file or global kill operation. */
static void signal_descendants(pid_t parent, int signo, unsigned depth, unsigned *budget)
{
    if (depth > 32 || !*budget)
        return;
    char path[96];
    snprintf(path, sizeof path, "/proc/%ld/task/%ld/children", (long)parent, (long)parent);
    gchar *children = NULL;
    if (!g_file_get_contents(path, &children, NULL, NULL))
        return;
    const char *p = children;
    while (*p && *budget) {
        char *end;
        long value = strtol(p, &end, 10);
        if (end == p)
            break;
        p = end;
        while (*p == ' ')
            p++;
        if (value <= 1 || value > INT_MAX)
            continue;
        (*budget)--;
        signal_descendants((pid_t)value, signo, depth + 1, budget);
        signal_child((pid_t)value, signo);
    }
    g_free(children);
}

static void terminate_descendants(pid_t parent, int signo)
{
    unsigned budget = 1024;
    signal_descendants(parent, signo, 0, &budget);
}

/* The worker emits its final error on stderr. Keep only the last nonempty line;
 * downloads send their percentage on stdout. Neither stream needs a GUI log. */
static void set_diagnostic(GuiJob *job, const char *line)
{
    char *plain = clean_text(line);
    if (*g_strstrip(plain)) {
        free(job->diagnostic);
        job->diagnostic = plain;
    } else
        free(plain);
}

static void output_line(JobRead *read)
{
    GuiJob *job = read->job;
    const char *line = read->line->str;
    if (read->stderr_stream) {
        const char prefix[] = "YouTube Inbox: ";
        set_diagnostic(job, g_str_has_prefix(line, prefix) ? line + sizeof prefix - 1 : line);
    } else if (job->progress && !job->cancelled) {
        const char prefix[] = "YT_INBOX_PROGRESS:";
        if (!g_str_has_prefix(line, prefix))
            return;
        char *end;
        const char *number = line + sizeof prefix - 1;
        double percent = g_ascii_strtod(number, &end);
        if (end != number && *end == '%' && percent >= 0 && percent <= 100)
            job->progress(percent, job->callback_data);
    }
}

static void finish_job(GuiJob *job);

static void read_job_output(GObject *source, GAsyncResult *result, gpointer data)
{
    JobRead *read = data;
    GuiJob *job = read->job;
    GError *error = NULL;
    GBytes *bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
    gsize length = 0;
    const char *text = bytes ? g_bytes_get_data(bytes, &length) : NULL;
    if (length) {
        for (gsize i = 0; i < length; i++) {
            if (text[i] == '\n' || text[i] == '\r') {
                output_line(read);
                g_string_truncate(read->line, 0);
                read->truncated = FALSE;
            } else if (!read->truncated) {
                if (read->line->len < 8192)
                    g_string_append_c(read->line, text[i] ? text[i] : '?');
                else {
                    g_string_append(read->line, " [line truncated]");
                    read->truncated = TRUE;
                }
            }
        }
        g_bytes_unref(bytes);
        g_input_stream_read_bytes_async(read->stream, 4096, G_PRIORITY_DEFAULT, job->reads,
                                        read_job_output, read);
        return;
    }
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        set_diagnostic(job, error->message);
        if (!job->exit_status)
            job->exit_status = 1;
    }
    g_clear_error(&error);
    if (bytes)
        g_bytes_unref(bytes);
    if (read->line->len)
        output_line(read);
    g_input_stream_close(read->stream, NULL, NULL);
    g_string_free(read->line, TRUE);
    g_free(read);
    job->streams--;
    finish_job(job);
    gui_job_unref(job);
}

static gboolean stop_drain(gpointer data)
{
    GuiJob *job = data;
    job->drain_timeout = 0;
    /* A desktop opener may deliberately hand off to an existing application.
     * That application must not keep this completed helper's log pipe alive. */
    g_cancellable_cancel(job->reads);
    return G_SOURCE_REMOVE;
}

static void child_reaped(GObject *source, GAsyncResult *result, gpointer data)
{
    GuiJob *job = data;
    GError *error = NULL;
    if (!g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error)) {
        job->exit_status = 1;
        set_diagnostic(job, error->message);
        g_clear_error(&error);
    } else if (g_subprocess_get_if_signaled(job->process))
        job->exit_status = 128 + g_subprocess_get_term_sig(job->process);
    else if (g_subprocess_get_exit_status(job->process))
        job->exit_status = g_subprocess_get_exit_status(job->process);
    job->waited = TRUE;
    if (job->control >= 0) {
        close(job->control);
        job->control = -1;
    }
    if (job->streams)
        job->drain_timeout = g_timeout_add_full(G_PRIORITY_DEFAULT, 1500, stop_drain, job_ref(job),
                                                (GDestroyNotify)gui_job_unref);
    finish_job(job);
    gui_job_unref(job);
}

static gboolean force_if_running(gpointer data)
{
    GuiJob *job = data;
    job->force_timeout = 0;
    if (!job->waited)
        g_subprocess_force_exit(job->process);
    return G_SOURCE_REMOVE;
}

void gui_job_cancel(GuiJob *job)
{
    if (!job || job->finished || job->waited || job->cancelled)
        return;
    job->cancelled = TRUE;
    job->force_timeout = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 30, force_if_running,
                                                    job_ref(job), (GDestroyNotify)gui_job_unref);
    /* The helper's handler lets downloads commit their cancelled/failed state
     * and lets process() terminate yt-dlp's separate process group. */
    g_subprocess_send_signal(job->process, SIGTERM);
}

static void finish_job(GuiJob *job)
{
    if (job->finished || !job->waited || job->streams)
        return;
    job->finished = TRUE;
    if (!job->exit_status)
        job->cancelled = FALSE; /* A committed operation won the cancellation race. */
    if (job->force_timeout) {
        g_source_remove(job->force_timeout);
        job->force_timeout = 0;
    }
    if (job->drain_timeout) {
        g_source_remove(job->drain_timeout);
        job->drain_timeout = 0;
    }
    GuiJobs *owner = job->owner;
    owner->active = g_slist_remove(owner->active, job);
    job->owner = NULL;
    /* The callback may release its reference and may start the next queued job.
     * The manager's reference remains alive until after that callback returns. */
    if (job->callback)
        job->callback(job, job->exit_status, job->cancelled, job->diagnostic, job->callback_data);
    void (*stopped)(gpointer) = NULL;
    gpointer stopped_data = NULL;
    if (owner->closing && !owner->active) {
        stopped = owner->stopped;
        stopped_data = owner->stopped_data;
        owner->stopped = NULL;
    }
    gui_job_unref(job);
    if (stopped)
        stopped(stopped_data);
    jobs_unref(owner);
}

GuiJobs *gui_jobs_new(App *app, int interface_fd)
{
    GuiJobs *jobs = g_new0(GuiJobs, 1);
    jobs->references = 1;
    jobs->lock = fcntl(interface_fd, F_DUPFD_CLOEXEC, 5);
    ssize_t n = readlink("/proc/self/exe", jobs->executable, sizeof jobs->executable - 1);
    if (jobs->lock < 0 || n < 0 || n >= (ssize_t)sizeof jobs->executable - 1) {
        if (jobs->lock >= 0)
            close(jobs->lock);
        g_free(jobs);
        return NULL;
    }
    jobs->executable[n] = 0;
    g_strlcpy(jobs->config, app->config, sizeof jobs->config);
    g_strlcpy(jobs->data, app->data, sizeof jobs->data);
    g_strlcpy(jobs->state, app->state, sizeof jobs->state);
    return jobs;
}

static void set_profile(GSubprocessLauncher *launcher, GuiJobs *jobs)
{
    const char *home = getenv("YT_INBOX_HOME");
    if (home && *home) {
        gchar *root = g_path_get_dirname(jobs->config);
        g_subprocess_launcher_setenv(launcher, "YT_INBOX_HOME", root, TRUE);
        g_free(root);
        return;
    }
    g_subprocess_launcher_unsetenv(launcher, "YT_INBOX_HOME");
    const char *keys[] = {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"};
    const char *paths[] = {jobs->config, jobs->data, jobs->state};
    for (int i = 0; i < 3; i++) {
        gchar *base = g_path_get_dirname(paths[i]);
        g_subprocess_launcher_setenv(launcher, keys[i], base, TRUE);
        g_free(base);
    }
}

GuiJob *gui_jobs_start(GuiJobs *jobs, const char *const argv[], GuiDownloadProgress progress,
                       GuiJobDone callback, gpointer user_data, GError **error)
{
    if (!jobs || jobs->closing || !argv || !argv[0]) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "No operation can be started");
        return NULL;
    }
    size_t argc = 0;
    while (argv[argc]) {
        if (++argc > 4096) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "Too many arguments");
            return NULL;
        }
    }
    int control[2];
    if (pipe2(control, O_CLOEXEC)) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "Cannot create worker pipe: %s", g_strerror(errno));
        return NULL;
    }
    int lock = fcntl(jobs->lock, F_DUPFD_CLOEXEC, 5);
    if (lock < 0) {
        close(control[0]);
        close(control[1]);
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "Cannot inherit interface lock: %s", g_strerror(errno));
        return NULL;
    }
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDERR_PIPE |
        (progress ? G_SUBPROCESS_FLAGS_STDOUT_PIPE : G_SUBPROCESS_FLAGS_STDOUT_SILENCE));
    g_subprocess_launcher_take_fd(launcher, lock, WORKER_LOCK);
    g_subprocess_launcher_take_fd(launcher, control[0], WORKER_CONTROL);
    set_profile(launcher, jobs);
    char parent_pid[32];
    snprintf(parent_pid, sizeof parent_pid, "%ld", (long)getpid());
    const char **arguments = g_new0(const char *, argc + 4);
    arguments[0] = jobs->executable;
    arguments[1] = WORKER_FLAG;
    arguments[2] = parent_pid;
    for (size_t i = 0; i < argc; i++)
        arguments[i + 3] = argv[i];
    GSubprocess *process = g_subprocess_launcher_spawnv(launcher, arguments, error);
    g_free(arguments);
    g_object_unref(launcher);
    if (!process) {
        close(control[1]);
        return NULL;
    }
    GuiJob *job = g_new0(GuiJob, 1);
    job->references = 2; /* caller and manager */
    job->owner = jobs;
    jobs->references++;
    job->process = process;
    job->reads = g_cancellable_new();
    job->control = control[1];
    job->progress = progress;
    job->callback = callback;
    job->callback_data = user_data;
    jobs->active = g_slist_prepend(jobs->active, job);
    GInputStream *streams[] = {g_subprocess_get_stderr_pipe(process),
                               progress ? g_subprocess_get_stdout_pipe(process) : NULL};
    for (int i = 0; i < 2 && streams[i]; i++) {
        JobRead *read = g_new0(JobRead, 1);
        read->job = job_ref(job);
        read->stream = streams[i];
        read->stderr_stream = i == 0;
        read->line = g_string_new(NULL);
        job->streams++;
        g_input_stream_read_bytes_async(read->stream, 4096, G_PRIORITY_DEFAULT, job->reads,
                                        read_job_output, read);
    }
    g_subprocess_wait_async(process, NULL, child_reaped, job_ref(job));
    return job;
}

gboolean gui_jobs_running(GuiJobs *jobs)
{
    return jobs && jobs->active != NULL;
}

void gui_jobs_shutdown(GuiJobs *jobs, void (*stopped)(gpointer), gpointer user_data)
{
    if (!jobs) {
        if (stopped)
            stopped(user_data);
        return;
    }
    jobs->closing = TRUE;
    jobs->stopped = stopped;
    jobs->stopped_data = user_data;
    for (GSList *p = jobs->active; p; p = p->next)
        gui_job_cancel(p->data);
    if (!jobs->active) {
        jobs->stopped = NULL;
        if (stopped)
            stopped(user_data);
    }
}

void gui_jobs_free(GuiJobs *jobs)
{
    if (!jobs)
        return;
    g_return_if_fail(jobs->active == NULL);
    jobs_unref(jobs);
}

/* The rest runs only in the exec'd helper, before GTK has been initialised. */
typedef struct {
    gint done;
    int fd;
} ParentWatch;

static void worker_signal(int signo)
{
    interrupted = signo;
}

static gpointer watch_parent(gpointer data)
{
    ParentWatch *watch = data;
    gboolean parent_gone = FALSE;
    gint64 stopping = 0, last_signal = 0;
    while (!g_atomic_int_get(&watch->done)) {
        struct pollfd p = {.fd = parent_gone ? -1 : watch->fd, .events = POLLIN | POLLHUP};
        int rc = poll(&p, 1, 100);
        if (rc > 0 && p.revents) {
            parent_gone = TRUE;
            kill(getpid(), SIGTERM);
        }
        if (rc < 0 && errno != EINTR) {
            parent_gone = TRUE;
            kill(getpid(), SIGTERM);
        }
        if (interrupted) {
            gint64 now = g_get_monotonic_time();
            if (!stopping)
                stopping = now;
            if (now - stopping > 3 * G_USEC_PER_SEC && now - last_signal > G_USEC_PER_SEC) {
                /* Covers grandchildren which deliberately create new sessions,
                 * and cancellation while the main worker is waiting on SQLite.
                 * Rooting this walk at ourselves cannot target a reused helper. */
                terminate_descendants(getpid(),
                                      now - stopping > 5 * G_USEC_PER_SEC ? SIGKILL : SIGTERM);
                last_signal = now;
            }
        }
    }
    return NULL;
}

static int validate_worker(App *a)
{
    struct stat inherited, expected, pipe;
    char *path = strf("%s/interface.lock", a->state);
    int probe = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    free(path);
    bool valid = probe >= 0 && !fstat(WORKER_LOCK, &inherited) && !fstat(probe, &expected) &&
                 S_ISREG(inherited.st_mode) && inherited.st_uid == geteuid() &&
                 inherited.st_dev == expected.st_dev && inherited.st_ino == expected.st_ino &&
                 !fstat(WORKER_CONTROL, &pipe) && S_ISFIFO(pipe.st_mode);
    if (valid) {
        /* The inherited open description must own the lock. A second independent
         * description must observe it as busy, rather than acquiring a new lock. */
        valid = flock(WORKER_LOCK, LOCK_EX | LOCK_NB) == 0;
        if (valid) {
            int rc = flock(probe, LOCK_EX | LOCK_NB);
            valid = rc < 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
        }
    }
    if (probe >= 0)
        close(probe);
    if (!valid)
        return fail(a, "The GUI worker requires its parent's inherited interface lock");
    if (fcntl(WORKER_LOCK, F_SETFD, FD_CLOEXEC) || fcntl(WORKER_CONTROL, F_SETFD, FD_CLOEXEC))
        return fail(a, "Cannot protect worker descriptors");
    return 0;
}

static gboolean allowed_command(int argc, char **argv)
{
    if (!argc)
        return FALSE;
    const char *names[] = {
        "check",   "types",     "browse",       "play",      "download",     "remove-download",
        "watched", "skip",      "restore",      "undo",      "sync",         "status",
        "config",  "_open-url", "_open-folder", "_schedule", "_play-window", NULL};
    for (int i = 0; names[i]; i++)
        if (!strcmp(argv[0], names[i])) {
            /* Token setup belongs to an interactive terminal, never a GUI log. */
            return strcmp(argv[0], "sync") || argc == 1 || !strcmp(argv[1], "now") ||
                   !strcmp(argv[1], "status") || !strcmp(argv[1], "disable") ||
                   !strcmp(argv[1], "--quiet");
        }
    return FALSE;
}

static int open_uri(App *a, const char *uri)
{
    GError *error = NULL;
    gboolean ok = g_app_info_launch_default_for_uri(uri, NULL, &error);
    if (!ok)
        fail(a, "Could not open the desktop application: %s",
             error ? error->message : "unknown error");
    g_clear_error(&error);
    return ok ? 0 : -1;
}

static int open_youtube(App *a, const char *url)
{
    CURLU *parsed = curl_url();
    char *scheme = NULL, *host = NULL, *user = NULL;
    bool valid = parsed && curl_url_set(parsed, CURLUPART_URL, url, 0) == CURLUE_OK &&
                 curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
                 curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK &&
                 !strcmp(scheme, "https") &&
                 (!strcmp(host, "www.youtube.com") || !strcmp(host, "youtube.com") ||
                  !strcmp(host, "m.youtube.com")) &&
                 curl_url_get(parsed, CURLUPART_USER, &user, 0) != CURLUE_OK;
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_url_cleanup(parsed);
    return valid ? open_uri(a, url) : fail(a, "Only HTTPS YouTube links can be opened here");
}

static int open_folder(App *a, const char *path)
{
    char root[PATH_MAX], resolved[PATH_MAX];
    if (!realpath(a->data, root) || !realpath(path ? path : a->data, resolved))
        return fail(a, "The local directory does not exist");
    size_t n = strlen(root);
    struct stat st;
    if (strncmp(root, resolved, n) || (resolved[n] && resolved[n] != '/') || stat(resolved, &st) ||
        !S_ISDIR(st.st_mode))
        return fail(a, "Choose a directory inside this inbox's data directory");
    gchar *uri = g_filename_to_uri(resolved, NULL, NULL);
    int rc = uri ? open_uri(a, uri) : fail(a, "Cannot open this directory");
    g_free(uri);
    return rc;
}

static gboolean integer_between(const char *text, long minimum, long maximum, int *value)
{
    if (!*text)
        return FALSE;
    for (const char *p = text; *p; p++)
        if (!g_ascii_isdigit(*p))
            return FALSE;
    errno = 0;
    char *end;
    long parsed = strtol(text, &end, 10);
    if (errno || *end || parsed < minimum || parsed > maximum)
        return FALSE;
    *value = (int)parsed;
    return TRUE;
}

static int worker_command(App *a, int argc, char **argv)
{
    if (!allowed_command(argc, argv))
        return fail(a, "Unsupported GUI worker operation");
    if (!strcmp(argv[0], "download"))
        return argc == 2 ? download_video(a, argv[1]) : fail(a, "Specify one video to download");
    if (!strcmp(argv[0], "remove-download")) {
        if (argc < 2)
            return fail(a, "Specify videos to remove");
        for (int i = 1; i < argc; i++)
            if (!valid_video(argv[i]))
                return fail(a, "Invalid video ID");
        for (int i = 1; i < argc; i++) {
            if (interrupted)
                return fail(a, "Cancelled");
            if (remove_download(a, argv[i]))
                return -1;
        }
        return 0;
    }
    if (!strcmp(argv[0], "play"))
        return argc >= 2 ? play_video(a, argv[1], "window") : fail(a, "Specify a video to play");
    if (!strcmp(argv[0], "_play-window")) {
        int height, refresh;
        if (argc != 4 || !valid_video(argv[1]) || !integer_between(argv[2], 240, 16384, &height) ||
            !integer_between(argv[3], 0, 1000000, &refresh) || (refresh > 0 && refresh < 1000))
            return fail(a, "Invalid desktop playback parameters");
        return play_desktop(a, argv[1], height, refresh);
    }
    if (!strcmp(argv[0], "_open-url"))
        return argc == 2 ? open_youtube(a, argv[1]) : fail(a, "Specify a YouTube URL");
    if (!strcmp(argv[0], "_open-folder"))
        return argc <= 2 ? open_folder(a, argc == 2 ? argv[1] : NULL)
                         : fail(a, "Specify one directory");
    if (!strcmp(argv[0], "_schedule")) {
        if (argc != 2 || !valid_daily_time(argv[1]))
            return fail(a, "Use a daily time in HH:MM format");
        /* Settings dialog already saved. Use the latest value if another
         * editor changed it before the worker ran. Do not write it twice. */
        if (settings_load(a))
            return -1;
        return update_schedule(a);
    }
    return run_command(a, argc, argv);
}

static void reap_worker_children(void)
{
    terminate_descendants(getpid(), SIGTERM);
    gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    for (;;) {
        int status;
        pid_t child = waitpid(-1, &status, WNOHANG);
        if (child > 0)
            continue;
        if (child < 0 && errno == ECHILD)
            return;
        if (g_get_monotonic_time() >= deadline)
            break;
        struct timespec pause = {0, 20000000};
        nanosleep(&pause, NULL);
    }
    terminate_descendants(getpid(), SIGKILL);
    /* All remaining direct/adopted children were signalled above. Wait here in
     * the worker, not in GTK, so its parent's completion really follows reap. */
    int status;
    while (waitpid(-1, &status, 0) > 0 || errno == EINTR) {
    }
}

gboolean gui_jobs_dispatch_worker(int argc, char **argv, int *exit_status)
{
    if (argc < 2 || strcmp(argv[1], WORKER_FLAG))
        return FALSE;
    *exit_status = 1;
    if (argc < 4) {
        fputs("Invalid GUI worker invocation\n", stderr);
        return TRUE;
    }
    char *end;
    errno = 0;
    long parent = strtol(argv[2], &end, 10);
    if (errno || *end || parent <= 1 || parent != (long)getppid()) {
        fputs("The GUI worker has no matching parent\n", stderr);
        return TRUE;
    }
    struct sigaction action = {0};
    action.sa_handler = worker_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != (pid_t)parent || setsid() < 0 ||
        prctl(PR_SET_CHILD_SUBREAPER, 1)) {
        fputs("Cannot establish the GUI worker lifetime\n", stderr);
        return TRUE;
    }
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fputs("Cannot initialise HTTPS\n", stderr);
        return TRUE;
    }
    App app = {0};
    int rc = app_open(&app);
    if (!rc)
        rc = validate_worker(&app);
    ParentWatch watch = {.fd = WORKER_CONTROL};
    GThread *monitor = NULL;
    gboolean desktop_open = !strcmp(argv[3], "_open-url") || !strcmp(argv[3], "_open-folder");
    if (!rc && !interrupted) {
        monitor = g_thread_new("gui-parent", watch_parent, &watch);
        if (desktop_open)
            prctl(PR_SET_CHILD_SUBREAPER, 0);
        rc = worker_command(&app, argc - 3, argv + 3);
    }
    if (rc || interrupted) {
        char *plain = clean_text(*app.error    ? app.error
                                 : interrupted ? "Cancelled"
                                               : "Operation failed");
        fprintf(stderr, "YouTube Inbox: %s\n", plain);
        free(plain);
    }
    if (!desktop_open)
        reap_worker_children();
    g_atomic_int_set(&watch.done, TRUE);
    if (monitor)
        g_thread_join(monitor);
    close(WORKER_CONTROL);
    close(WORKER_LOCK);
    app_close(&app);
    curl_global_cleanup();
    *exit_status = interrupted ? 128 + interrupted : rc ? 1 : 0;
    return TRUE;
}
