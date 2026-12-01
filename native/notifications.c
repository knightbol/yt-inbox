/* Desktop delivery is separate from upload checks. The acknowledgement is
 * durable before waiting for an optional action, and every child is bounded. */
#include "inbox.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef YTI_NOTIFY_ACK_SECONDS
#define YTI_NOTIFY_ACK_SECONDS 15
#endif
#ifndef YTI_NOTIFY_ACTION_SECONDS
#define YTI_NOTIFY_ACTION_SECONDS (23 * 60 * 60)
#endif

static bool isolated_profile(void)
{
    const char *root = getenv("YT_INBOX_HOME");
    return root && *root;
}
static double monotonic_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void today(char day[32])
{
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(day, 32, "%Y-%m-%d", &local);
}
static bool native_unit(App *a, const char *name, const char *description)
{
    char *parent = strdup(a->config);
    *strrchr(parent, '/') = 0;
    char *path = strf("%s/systemd/user/%s", parent, name);
    free(parent);
    char saved[sizeof a->error];
    memcpy(saved, a->error, sizeof saved);
    char *unit = read_file(a, path, 65536);
    bool matches = unit && strstr(unit, description);
    memcpy(a->error, saved, sizeof saved);
    free(path);
    free(unit);
    return matches;
}
static bool action_available(App *a)
{
    if (isolated_profile() || json_object_get_boolean(jget(a->settings, "terminal_only")) ||
        (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) || !available("systemctl"))
        return false;
    char *gui = strf("%s/native/yt-inbox-gui", a->data);
    struct stat st;
    bool present = !stat(gui, &st) && S_ISREG(st.st_mode) && !access(gui, X_OK);
    free(gui);
    return present &&
           native_unit(a, "yt-inbox-notify.service",
                       "Description=YouTube Inbox notification (C)\n") &&
           native_unit(a, "yt-inbox-gui.service", "Description=YouTube Inbox window (C)\n");
}
static int digest_wanted(App *a)
{
    char day[32];
    today(day);
    char *last = meta_get(a, "last_digest_day");
    if (!last)
        return -1;
    bool already = !strcmp(day, last);
    free(last);
    if (already)
        return 0;
    Json *rows = list_rows(a, "pending", NULL);
    if (!rows)
        return -1;
    bool wanted = false;
    for (size_t i = 0; i < json_object_array_length(rows); i++)
        if (!json_object_get_boolean(jget(json_object_array_get_idx(rows, i), "notified"))) {
            wanted = true;
            break;
        }
    json_object_put(rows);
    return wanted ? 1 : 0;
}
static int send_digest(App *a, bool test, bool allow_action);

int launch_notification(App *a)
{
    if (isolated_profile() || json_object_get_boolean(jget(a->settings, "terminal_only")))
        return 0;
    int wanted = digest_wanted(a);
    if (wanted <= 0)
        return wanted;
    if (!action_available(a))
        return send_digest(a, false, false); /* A check must never wait for a click. */
    /* start is idempotent while the previous listener owns notification.lock. */
    char *args[] = {"systemctl", "--user", "start", "--no-block", "yt-inbox-notify.service", NULL};
    Buffer output = {0};
    int rc = process(a, args, 5, &output, false);
    buffer_free(&output);
    return rc;
}
static int mark_delivered(App *a, Json *rows, const char *day)
{
    if (db_begin(a))
        return -1;
    int rc = 0;
    for (size_t i = 0; !rc && i < json_object_array_length(rows); i++)
        rc = db_exec(a, "UPDATE videos SET notified=1 WHERE id=%Q",
                     jstr(json_object_array_get_idx(rows, i), "id"));
    if (!rc)
        rc = meta_set(a, "last_digest_day", day);
    if (!rc)
        rc = db_commit(a);
    if (rc)
        db_rollback(a);
    return rc;
}
static int notification_line(App *a, Buffer *line, bool *accepted, bool *clicked, bool actions,
                             bool test, Json *rows, const char *day, double *deadline)
{
    char *text = line->data ? line->data : "";
    while (isspace((unsigned char)*text))
        text++;
    size_t n = strlen(text);
    while (n && isspace((unsigned char)text[n - 1]))
        text[--n] = 0;
    if (!*accepted) {
        bool digits = n > 0;
        for (size_t i = 0; i < n; i++)
            if (text[i] < '0' || text[i] > '9')
                digits = false;
        errno = 0;
        unsigned long id = digits ? strtoul(text, NULL, 10) : 0;
        if (!digits || errno || !id || id > UINT32_MAX)
            return fail(a, "Notification server did not acknowledge the notification");
        if (!test && mark_delivered(a, rows, day))
            return -1;
        *accepted = true;
        *deadline =
            monotonic_now() + (actions ? YTI_NOTIFY_ACTION_SECONDS : YTI_NOTIFY_ACK_SECONDS);
    } else if (actions && !strcmp(text, "default"))
        *clicked = true;
    buffer_free(line);
    return 0;
}
static void stop_notification(pid_t pid)
{
    /* Keep the child's PID reserved until the last group signal. This also
     * handles descendants that retain the pipe after the leader exits. */
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM); /* Also covers cancellation before setsid(). */
    double until = monotonic_now() + 2;
    while (monotonic_now() < until) {
        siginfo_t info = {0};
        if (!waitid(P_PID, (id_t)pid, &info, WNOHANG | WEXITED | WNOWAIT) && info.si_pid)
            break;
        if (info.si_pid == 0)
            poll(NULL, 0, 20);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
}
static int deliver(App *a, char *const argv[], bool actions, bool test, Json *rows, const char *day,
                   bool *clicked)
{
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC))
        return fail(a, "Cannot create notification pipe: %s", strerror(errno));
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return fail(a, "Cannot start notification: %s", strerror(errno));
    }
    if (!pid) {
        if (setsid() < 0)
            _exit(127);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        int null = open("/dev/null", O_RDWR);
        if (null < 0 || dup2(null, STDIN_FILENO) < 0 || dup2(null, STDERR_FILENO) < 0 ||
            dup2(pipefd[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(null);
        close(pipefd[0]);
        close(pipefd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL);
    if (flags < 0 || fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK)) {
        close(pipefd[0]);
        stop_notification(pid);
        return fail(a, "Cannot read the notification response");
    }
    bool accepted = false, exited = false, eof = false, child_failed = false;
    int rc = 0;
    double deadline = monotonic_now() + YTI_NOTIFY_ACK_SECONDS;
    size_t total = 0;
    Buffer line = {0};
    for (;;) {
        if (interrupted) {
            rc = fail(a, "Cancelled");
            break;
        }
        if (monotonic_now() >= deadline) {
            if (!accepted)
                rc = fail(a, "The desktop notification service did not respond");
            break;
        }
        struct pollfd p = {.fd = pipefd[0], .events = POLLIN};
        if (poll(&p, 1, 100) < 0 && errno != EINTR) {
            rc = fail(a, "Cannot wait for a notification response");
            break;
        }
        char chunk[256];
        ssize_t n;
        while ((n = read(pipefd[0], chunk, sizeof chunk)) > 0) {
            total += (size_t)n;
            if (total > 4096) {
                rc = fail(a, "Unexpected notification response");
                break;
            }
            for (ssize_t i = 0; i < n; i++) {
                if (chunk[i] == '\n') {
                    rc = notification_line(a, &line, &accepted, clicked, actions, test, rows, day,
                                           &deadline);
                    if (rc)
                        break;
                } else if (!chunk[i] || line.len >= 128) {
                    rc = fail(a, "Invalid notification response");
                    break;
                } else
                    buffer_add(&line, chunk + i, 1);
            }
            if (rc || *clicked)
                break;
        }
        if (rc || *clicked)
            break;
        if (n == 0)
            eof = true;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            rc = fail(a, "Cannot read notification response");
            break;
        }
        if (!exited) {
            siginfo_t info = {0};
            int got = waitid(P_PID, (id_t)pid, &info, WNOHANG | WEXITED | WNOWAIT);
            if (!got && info.si_pid) {
                exited = true;
                child_failed = info.si_code != CLD_EXITED || info.si_status != 0;
                /* It may have written between our last read and waitid. */
                if (!eof)
                    continue;
            } else if (got < 0 && errno != EINTR) {
                rc = fail(a, "Cannot collect notification process");
                break;
            }
        }
        if (eof || exited) {
            if (line.len)
                rc = notification_line(a, &line, &accepted, clicked, actions, test, rows, day,
                                       &deadline);
            if (!rc && !accepted)
                rc = fail(a, "Notification server did not acknowledge the notification");
            if (!rc && child_failed)
                rc = fail(a, "Notification command failed after acknowledgement");
            break;
        }
    }
    close(pipefd[0]);
    buffer_free(&line);
    stop_notification(pid);
    return rc;
}
static int send_digest(App *a, bool test, bool allow_action)
{
    if (isolated_profile())
        return fail(a, "Desktop notifications are disabled in an isolated profile");
    if (!test) {
        int wanted = digest_wanted(a);
        if (wanted <= 0)
            return wanted;
    }
    int lock = lock_file(a, "notification.lock");
    if (lock < 0)
        return -1;
    char day[32];
    today(day);
    char *last = meta_get(a, "last_digest_day");
    Json *rows = list_rows(a, "pending", NULL);
    Buffer body = {0}, escaped = {0};
    char *summary = NULL;
    bool clicked = false;
    int rc = -1;
    if (!last || !rows)
        goto done;
    if (!test && !strcmp(day, last)) {
        rc = 0;
        goto done;
    }
    size_t count = 0;
    for (size_t i = 0; i < json_object_array_length(rows); i++) {
        Json *r = json_object_array_get_idx(rows, i);
        if (json_object_get_boolean(jget(r, "notified")))
            continue;
        if (count++ < 3) {
            char *channel = clean_text(jstr(r, "channel")), *title = clean_text(jstr(r, "title"));
            char *line = strf("%s: %s\n", channel, title);
            buffer_add(&body, line, strlen(line));
            free(line);
            free(channel);
            free(title);
        }
    }
    if (!count && !test) {
        rc = 0;
        goto done;
    }
    if (!available("notify-send")) {
        fail(a, "Install libnotify for desktop notifications, or use --no-notify");
        goto done;
    }
    const char *plain = test        ? "Open your inbox to manage channels and videos."
                        : body.data ? body.data
                                    : "";
    for (const char *p = plain; *p; p++) {
        const char *s = *p == '&' ? "&amp;" : *p == '<' ? "&lt;" : *p == '>' ? "&gt;" : NULL;
        buffer_add(&escaped, s ? s : p, s ? strlen(s) : 1);
    }
    if (!escaped.data)
        buffer_add(&escaped, "", 0);
    summary = test ? strdup("YouTube Inbox is ready")
                   : strf("%zu new video%s | %zu unwatched", count, count == 1 ? "" : "s",
                          json_object_array_length(rows));
    bool actions = allow_action && action_available(a);
    char *args[16] = {"notify-send", "--app-name=YouTube Inbox", "--icon=video-x-generic",
                      "--hint=string:desktop-entry:yt-inbox", "--print-id"};
    size_t n = 5;
    if (actions) {
        args[n++] = "--expire-time=0";
        args[n++] = "--wait";
        args[n++] = "--action=default=Open inbox";
    }
    args[n++] = "--";
    args[n++] = summary;
    args[n++] = escaped.data;
    args[n] = NULL;
    rc = deliver(a, args, actions, test, rows, day, &clicked);
done:
    free(last);
    free(summary);
    json_object_put(rows);
    buffer_free(&body);
    buffer_free(&escaped);
    close(lock);
    if (!rc && clicked) {
        if (!action_available(a))
            return fail(a, "The native desktop installation is no longer available");
        char *open_gui[] = {"systemctl", "--user", "start", "--no-block", "yt-inbox-gui.service",
                            NULL};
        Buffer output = {0};
        rc = process(a, open_gui, 5, &output, false);
        buffer_free(&output);
    }
    return rc;
}

int notify_digest(App *a, bool test)
{
    return send_digest(a, test, true);
}
