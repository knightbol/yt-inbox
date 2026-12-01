/* Native regression suite: no interpreter, credentials or live network.
 *
 * Link this file against the application's objects except main.o (no main-test.o
 * is needed), with the normal libraries, -lutil and -Wl,--wrap=http. Build the
 * existing tests/driver.c target too. Run from any directory:
 *   build/test-c [--binary /absolute/yt-inbox-c] [--driver /absolute/test-driver]
 *
 * Every case uses a fresh private temporary profile. Fake media tools are
 * symlinks back to this executable, not scripts. HTTP fixtures use test-driver;
 * this executable's HTTP wrapper refuses every request. The fixed v1 JSON
 * records and floating-point winners below preserve the historical Python
 * format without requiring Python to build or execute the tests.
 */
#include "inbox.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <pty.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CID "UCaaaaaaaaaaaaaaaaaaaaaa"
#define OTHER "UCbbbbbbbbbbbbbbbbbbbbbb"
#define VID "v0000000001"
#define V2 "v0000000002"
#define V3 "v0000000003"
#define URL "https://www.youtube.com/channel/" CID
#define OTHER_URL "https://www.youtube.com/channel/" OTHER
#define DEVICE "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define REMOTE "ffffffffffffffffffffffffffffffff"
#define SHA "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

typedef struct {
    pid_t pid;
    int fd;
    Buffer output;
} Child;
typedef struct {
    App app;
    char root[PATH_MAX], tools[PATH_MAX];
    Buffer output;
    int exit_code;
    pid_t pending_child, descendant;
} Test;

static char self[PATH_MAX], binary[PATH_MAX], driver[PATH_MAX];
static const char *original_path;

/* A direct function test must never accidentally reach the network. */
int __wrap_http(App *a, const char *url, const char *token, const char *body, size_t limit,
                Buffer *out, long *status)
{
    (void)url;
    (void)token;
    (void)body;
    (void)limit;
    (void)out;
    (void)status;
    return fail(a, "Live HTTP is forbidden in native tests; use test-driver fixtures");
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void pause_ms(int ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {
    }
}
static int write_bytes(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
    return fclose(f) || !ok ? -1 : 0;
}
static int write_at(Test *t, const char *relative, const char *text)
{
    char *path = strf("%s/%s", t->root, relative);
    int rc = write_bytes(path, text);
    free(path);
    return rc;
}
static char *read_at(Test *t, const char *relative)
{
    char *path = strf("%s/%s", t->root, relative);
    char *text = read_file(&t->app, path, MAX_DATA);
    free(path);
    return text;
}
static Json *json_at(Test *t, const char *relative)
{
    char *path = strf("%s/%s", t->root, relative);
    Json *j = json_file(&t->app, path);
    free(path);
    return j;
}
static bool exists_at(Test *t, const char *relative)
{
    char *path = strf("%s/%s", t->root, relative);
    bool exists = access(path, F_OK) == 0;
    free(path);
    return exists;
}
static int failure(Test *t, const char *function, int line, const char *condition)
{
    fprintf(stderr, "\nFAIL %s:%d: %s\n", function, line, condition);
    if (*t->app.error)
        fprintf(stderr, "  application: %s\n", t->app.error);
    if (t->output.len)
        fprintf(stderr, "  last command (exit %d):\n%.*s\n", t->exit_code,
                (int)(t->output.len > 12000 ? 12000 : t->output.len), t->output.data);
    return 1;
}
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            return failure(t, __func__, __LINE__, #expr);                                          \
    } while (0)
#define OK(expr) CHECK((expr) == 0)

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *walk)
{
    (void)st;
    (void)type;
    (void)walk;
    return remove(path);
}
static bool running(pid_t pid)
{
    if (pid <= 0)
        return false;
    char path[80], text[1024];
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    bool read = fgets(text, sizeof text, f) != NULL;
    fclose(f);
    char *end = read ? strrchr(text, ')') : NULL;
    return end && end[1] == ' ' && end[2] != 'Z';
}
static int setup(Test *t)
{
    memset(t, 0, sizeof *t);
    snprintf(t->root, sizeof t->root, "/tmp/yt-inbox-c-test-XXXXXX");
    if (!mkdtemp(t->root))
        return -1;
    char *tools = strf("%s/tools", t->root);
    snprintf(t->tools, sizeof t->tools, "%s", tools);
    free(tools);
    if (mkdir(t->tools, 0700))
        return -1;
    setenv("YT_INBOX_HOME", t->root, 1);
    char *path = strf("%s:%s", t->tools, original_path);
    setenv("PATH", path, 1);
    free(path);
    const char *clear[] = {"TMUX",
                           "TMUX_PANE",
                           "DISPLAY",
                           "WAYLAND_DISPLAY",
                           "YTI_TEST_HTTP",
                           "YTI_TOOL_MODE",
                           "YTI_TOOL_EXIT",
                           "YTI_FAKE_TOOLS_HOME",
                           NULL};
    for (int i = 0; clear[i]; i++)
        unsetenv(clear[i]);
    interrupted = 0;
    return app_open(&t->app);
}
static void cleanup(Test *t)
{
    if (t->pending_child > 0) {
        kill(t->pending_child, SIGKILL);
        while (waitpid(t->pending_child, NULL, 0) < 0 && errno == EINTR) {
        }
    }
    if (running(t->descendant))
        kill(t->descendant, SIGKILL);
    app_close(&t->app);
    buffer_free(&t->output);
    nftw(t->root, remove_entry, 32, FTW_DEPTH | FTW_PHYS);
}
static int fake_tool(Test *t, const char *name)
{
    char *path = strf("%s/%s", t->tools, name);
    int rc = symlink(self, path);
    free(path);
    return rc;
}
static int seed(Test *t, const char *id, const char *state, int type)
{
    int rc = db_exec(&t->app,
                     "INSERT OR IGNORE INTO channels(id,name,added_at) VALUES(%Q,'Canal',100);"
                     "INSERT INTO videos VALUES(%Q,%Q,'Açores — história',200,200,%Q,0,200)",
                     CID, id, CID, state);
    return rc ? rc : record_type(&t->app, id, type);
}
static bool value_is(Test *t, const char *sql, const char *value)
{
    Json *rows = db_rows(&t->app, "%s", sql);
    bool same = rows && !strcmp(jstr(jfirst(rows), "value"), value);
    json_object_put(rows);
    return same;
}
static int64_t number(Test *t, const char *sql)
{
    Json *rows = db_rows(&t->app, "%s", sql);
    int64_t value = rows ? json_object_get_int64(jget(jfirst(rows), "value")) : INT64_MIN;
    json_object_put(rows);
    return value;
}
static bool status_is(Test *t, const char *value)
{
    return value_is(t, "SELECT status AS value FROM videos WHERE id='" VID "'", value);
}
static Child start_command(const char *program, const char *const arguments[], int terminal)
{
    Child c = {.pid = -1, .fd = -1};
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC))
        return c;
    c.pid = fork();
    if (c.pid == 0) {
        setsid();
        int input = terminal >= 0 ? terminal : open("/dev/null", O_RDONLY);
        dup2(input, STDIN_FILENO);
        dup2(pipes[1], STDOUT_FILENO);
        dup2(pipes[1], STDERR_FILENO);
        if (input > STDERR_FILENO)
            close(input);
        close(pipes[0]);
        close(pipes[1]);
        char *argv[40] = {(char *)program};
        size_t n = 0;
        for (; arguments[n] && n < 38; n++)
            argv[n + 1] = (char *)arguments[n];
        argv[n + 1] = NULL;
        execv(program, argv);
        dprintf(STDERR_FILENO, "exec %s: %s\n", program, strerror(errno));
        _exit(127);
    }
    close(pipes[1]);
    if (c.pid < 0) {
        close(pipes[0]);
        return c;
    }
    c.fd = pipes[0];
    fcntl(c.fd, F_SETFL, O_NONBLOCK);
    return c;
}
static int finish_command(Test *t, Child *c, double seconds)
{
    if (c->pid < 0)
        return -1;
    double deadline = now() + seconds;
    int status = 0;
    bool done = false, eof = false;
    while (!done || !eof) {
        char bytes[8192];
        ssize_t n;
        while ((n = read(c->fd, bytes, sizeof bytes)) > 0)
            if (c->output.len < 200000)
                buffer_add(&c->output, bytes, (size_t)n);
        if (n == 0)
            eof = true;
        if (!done && waitpid(c->pid, &status, WNOHANG) == c->pid)
            done = true;
        if (now() > deadline) {
            kill(-c->pid, SIGKILL);
            kill(c->pid, SIGKILL);
            if (!done)
                waitpid(c->pid, &status, 0);
            buffer_add(&c->output, "\nTEST COMMAND TIMED OUT\n", 24);
            status = 124 << 8;
            break;
        }
        if (!done || !eof) {
            struct pollfd p = {.fd = c->fd, .events = POLLIN};
            poll(&p, 1, 20);
        }
    }
    close(c->fd);
    c->fd = -1;
    t->pending_child = 0;
    buffer_free(&t->output);
    t->output = c->output;
    memset(&c->output, 0, sizeof c->output);
    if (!t->output.data)
        buffer_add(&t->output, "", 0);
    t->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    if (strstr(t->output.data, "AddressSanitizer") || strstr(t->output.data, "runtime error:"))
        t->exit_code = 125;
    return t->exit_code;
}
static int command(Test *t, bool fixture, const char *const args[])
{
    Child c = start_command(fixture ? driver : binary, args, -1);
    t->pending_child = c.pid;
    return finish_command(t, &c, 12);
}
#define CLI(...) command(t, false, (const char *const[]){__VA_ARGS__, NULL})
#define DRIVER(...) command(t, true, (const char *const[]){__VA_ARGS__, NULL})
static bool wait_file(Test *t, const char *relative)
{
    double deadline = now() + 5;
    while (now() < deadline) {
        if (exists_at(t, relative))
            return true;
        pause_ms(10);
    }
    return false;
}
static pid_t read_pid(Test *t, const char *relative)
{
    char *text = read_at(t, relative);
    pid_t pid = text ? (pid_t)strtol(text, NULL, 10) : -1;
    free(text);
    return pid;
}

/* Fake programs are compiled C, sharing no behaviour with the code under test. */
static int tool_main(const char *name, int argc, char **argv)
{
    const char *root = getenv("YT_INBOX_HOME"), *mode = getenv("YTI_TOOL_MODE");
    if (!root)
        root = getenv("YTI_FAKE_TOOLS_HOME");
    if (!root)
        return 99;
    if (!mode)
        mode = "";
    App a = {0};
    Json *args = json_object_new_array();
    for (int i = 1; i < argc; i++)
        json_object_array_add(args, json_object_new_string(argv[i]));
    char *path = strf("%s/tool-%s.json", root, name);
    int rc = write_bytes(path, jtext(args));
    free(path);
    json_object_put(args);
    if (rc)
        return 98;
    const char *failure_code = getenv("YTI_TOOL_EXIT");
    if (failure_code && atoi(failure_code))
        return atoi(failure_code);
    if (!strcmp(name, "yt-dlp")) {
        if (!strcmp(mode, "download-hang")) {
            pid_t child = fork();
            if (child < 0)
                return 97;
            if (!child) {
                signal(SIGTERM, SIG_IGN);
                close(STDOUT_FILENO);
                close(STDERR_FILENO);
                path = strf("%s/descendant.pid", root);
                char pid[40];
                snprintf(pid, sizeof pid, "%ld", (long)getpid());
                write_bytes(path, pid);
                free(path);
                for (;;)
                    pause();
            }
            for (;;)
                pause();
        }
        if (!strcmp(mode, "download") || !strcmp(mode, "outside")) {
            path = !strcmp(mode, "download") ? strf("%s/data/downloads/" VID "/media.mkv", root)
                                             : strf("%s/outside.mkv", root);
            if (!strcmp(mode, "download") && write_bytes(path, "fixture media")) {
                free(path);
                return 96;
            }
            Json *j = json_object_new_string(path);
            printf("YT_INBOX_FILE:%s\n", jtext(j));
            json_object_put(j);
            free(path);
            return 0;
        }
        path = strf("%s/metadata.json", root);
        char *metadata = read_file(&a, path, MAX_DATA);
        free(path);
        if (!metadata)
            return 95;
        puts(metadata);
        free(metadata);
    } else if (!strcmp(name, "notify-send")) {
        if (!strcmp(mode, "bad-ack")) {
            puts("0");
        } else {
            /* notify-send's acknowledgement and action need not arrive together. */
            fputs("4", stdout);
            fflush(stdout);
            pause_ms(15);
            puts("2");
            fflush(stdout);
            if (!strcmp(mode, "click")) {
                fputs("def", stdout);
                fflush(stdout);
                pause_ms(15);
                puts("ault");
            }
        }
    } else if (!strcmp(name, "mpv")) {
        if (!strcmp(mode, "raw-failure")) {
            struct termios modes;
            if (tcgetattr(STDIN_FILENO, &modes))
                return 94;
            cfmakeraw(&modes);
            if (tcsetattr(STDIN_FILENO, TCSANOW, &modes))
                return 93;
            return 2;
        }
        if (!strcmp(mode, "player-wait")) {
            path = strf("%s/player.pid", root);
            char pid[40];
            snprintf(pid, sizeof pid, "%ld", (long)getpid());
            write_bytes(path, pid);
            free(path);
            for (;;)
                pause();
        }
    }
    return 0;
}

static Json *v1(App *a, const char *state, int64_t clock, const char *device)
{
    char *text = strf("{\"format\":\"yt-inbox-sync\",\"version\":1,\"channels\":{\"" URL
                      "\":{\"rev\":[0,\"" DEVICE "\"],\"active\":true,\"channel_id\":\"" CID
                      "\",\"name\":\"Canal\"}},\"videos\":{\"" VID
                      "\":{\"rev\":[%lld,\"%s\"],\"status\":\"%s\",\"channel_id\":\"" CID
                      "\",\"title\":\"Açores — história\",\"name\":\"Canal\","
                      "\"published\":200.0,\"short\":false}}}",
                      (long long)clock, device, state);
    Json *j = json_parse(a, text);
    free(text);
    return j;
}
static Json *video(Json *document)
{
    return jget(jget(document, "videos"), VID);
}
static void set_revision(Json *record, int64_t clock, const char *device)
{
    Json *rev = json_object_new_array();
    json_object_array_add(rev, json_object_new_int64(clock));
    json_object_array_add(rev, json_object_new_string(device));
    json_object_object_add(record, "rev", rev);
}
static int64_t revision_clock(Json *record)
{
    return json_object_get_int64(json_object_array_get_idx(jget(record, "rev"), 0));
}
static Json *response(const char *path, Json *body, int status)
{
    Json *r = json_object_new_object();
    jsetstr(r, "path", path);
    json_object_object_add(r, "body", body);
    json_object_object_add(r, "status", json_object_new_int(status));
    return r;
}
static Json *repo(bool private)
{
    Json *j = json_object_new_object();
    json_object_object_add(j, "id", json_object_new_int(123));
    json_object_object_add(j, "private", json_object_new_boolean(private));
    jsetstr(j, "visibility", private ? "private" : "public");
    json_object_object_add(j, "archived", json_object_new_boolean(false));
    json_object_object_add(j, "disabled", json_object_new_boolean(false));
    return j;
}
static char *b64(const char *text)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Buffer b = {0};
    size_t len = strlen(text);
    for (size_t i = 0; i < len; i += 3) {
        unsigned bits = (unsigned char)text[i] << 16;
        if (i + 1 < len)
            bits |= (unsigned char)text[i + 1] << 8;
        if (i + 2 < len)
            bits |= (unsigned char)text[i + 2];
        char group[4] = {alphabet[(bits >> 18) & 63], alphabet[(bits >> 12) & 63],
                         i + 1 < len ? alphabet[(bits >> 6) & 63] : '=',
                         i + 2 < len ? alphabet[bits & 63] : '='};
        buffer_add(&b, group, 4);
    }
    if (!b.data)
        buffer_add(&b, "", 0);
    return b.data;
}
static Json *remote_file(Json *doc)
{
    Json *j = json_object_new_object();
    jsetstr(j, "type", "file");
    jsetstr(j, "sha", SHA);
    jsetstr(j, "encoding", "base64");
    const char *raw = jtext(doc);
    json_object_object_add(j, "size", json_object_new_int64((int64_t)strlen(raw)));
    char *encoded = b64(raw);
    jsetstr(j, "content", encoded);
    free(encoded);
    return j;
}
static int http_fixture(Test *t, Json *responses)
{
    Json *j = json_object_new_object();
    json_object_object_add(j, "responses", responses);
    json_object_object_add(j, "calls", json_object_new_array());
    int rc = write_at(t, "http.json", jtext(j));
    json_object_put(j);
    char *path = strf("%s/http.json", t->root);
    setenv("YTI_TEST_HTTP", path, 1);
    free(path);
    return rc;
}
static int configure_sync(Test *t)
{
    return write_at(t, "config/sync.json",
                    "{\"repository\":\"owner/private\",\"repository_id\":123,"
                    "\"token\":\"fake_test_token\"}");
}
static char *feed(const char *owner, const char *date)
{
    return strf("<feed xmlns=\"http://www.w3.org/2005/Atom\" "
                "xmlns:yt=\"http://www.youtube.com/xml/schemas/2015\">"
                "<title>Canal</title><yt:channelId>%s</yt:channelId>"
                "<entry><yt:videoId>" VID "</yt:videoId><yt:channelId>%s</yt:channelId>"
                "<title>A &amp; B</title><published>%s</published></entry></feed>",
                owner, owner, date);
}

static int test_defaults_and_visibility(Test *t)
{
    OK(seed(t, VID, "pending", -1));
    Json *rows = list_rows(&t->app, "pending", NULL);
    CHECK(rows && json_object_array_length(rows) == 0);
    json_object_put(rows);
    OK(CLI("config", "hide_shorts", "false"));
    OK(CLI("list", "--json"));
    rows = json_parse(&t->app, t->output.data);
    CHECK(rows && json_object_array_length(rows) == 1);
    CHECK(!strcmp(jstr(jfirst(rows), "title"), "Açores — história"));
    json_object_put(rows);
    char *path = strf("%s/config/settings.json", t->root);
    struct stat st;
    int rc = stat(path, &st);
    free(path);
    CHECK(!rc && (st.st_mode & 0777) == 0600);
    CHECK(CLI("config", "download_height", "999") != 0);
    CHECK(strstr(t->output.data, "Invalid"));
    return 0;
}
static int test_status_atomic_and_undo(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    char *bad[] = {VID, "missing0000"};
    CHECK(set_status(&t->app, 2, bad, "watched") != 0);
    CHECK(status_is(t, "pending"));
    CHECK(number(t, "SELECT count(*) AS value FROM actions") == 0);
    char *ids[] = {VID};
    OK(set_status(&t->app, 1, ids, "watched"));
    CHECK(status_is(t, "watched"));
    OK(undo_status(&t->app));
    CHECK(status_is(t, "pending"));
    /* Historical v1 action rows have no implementation-specific payload. */
    OK(db_exec(&t->app,
               "UPDATE videos SET status='skipped'; INSERT INTO actions"
               "(video_id,old_status,new_status,happened) VALUES(%Q,'pending','skipped',201)",
               VID));
    OK(CLI("undo"));
    CHECK(status_is(t, "pending"));
    return 0;
}
static int test_archive_undo(Test *t)
{
    OK(db_exec(&t->app,
               "INSERT INTO channels(id,name,added_at) VALUES(%Q,'Canal',100);"
               "INSERT INTO catalogue VALUES(%Q,%Q,'Arquivo',1,1)",
               CID, VID, CID));
    OK(CLI("watched", VID));
    CHECK(status_is(t, "watched"));
    OK(CLI("undo"));
    CHECK(status_is(t, "baseline"));
    CHECK(number(t, "SELECT count(*) AS value FROM catalogue") == 1);
    return 0;
}
static int test_channel_validation(Test *t)
{
    const char *valid[][2] = {
        {CID, URL},
        {"@Canal", "https://www.youtube.com/@Canal"},
        {URL "/videos", URL},
        {"youtube.com/@Canal/streams", "https://www.youtube.com/@Canal"},
        {"https://m.youtube.com/user/test/", "https://www.youtube.com/user/test"}};
    for (size_t i = 0; i < sizeof valid / sizeof *valid; i++) {
        char *url = canonical_channel(&t->app, valid[i][0]);
        CHECK(url && !strcmp(url, valid[i][1]));
        free(url);
    }
    const char *bad[] = {"https://evil.example/@Canal", "https://youtube.com/watch?v=" VID,
                         "https://user@youtube.com/@Canal", URL "/bad", "file:///etc/passwd"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char *url = canonical_channel(&t->app, bad[i]);
        CHECK(url == NULL);
    }
    Json *urls = parse_channels(&t->app, "# comment\n" URL "\n" URL "/videos\n\n");
    CHECK(urls && json_object_array_length(urls) == 1);
    json_object_put(urls);
    return 0;
}
static int test_atom_validation(Test *t)
{
    char *xml = feed(CID, "2026-11-01T12:00:00+01:00");
    Json *j = parse_feed(&t->app, xml, CID);
    free(xml);
    CHECK(j && !strcmp(jstr(j, "title"), "Canal"));
    Json *entry = jfirst(jget(j, "entries"));
    CHECK(!strcmp(jstr(entry, "title"), "A & B"));
    struct tm date = {.tm_year = 126, .tm_mon = 10, .tm_mday = 1, .tm_hour = 11};
    CHECK(json_object_get_double(jget(entry, "published")) == (double)timegm(&date));
    json_object_put(j);
    const char *owners[] = {OTHER, CID, CID};
    const char *dates[] = {"2026-11-01T12:00:00Z", "2026-02-31T12:00:00Z", "bad"};
    for (int i = 0; i < 3; i++) {
        xml = feed(owners[i], dates[i]);
        j = parse_feed(&t->app, xml, CID);
        free(xml);
        CHECK(!j);
    }
    xml = feed(CID, "2026-11-01T12:00:00Z");
    char *doctype = strf("<!DOCTYPE feed [<!ENTITY x SYSTEM 'file:///etc/passwd'>]>%s", xml);
    j = parse_feed(&t->app, doctype, CID);
    free(doctype);
    free(xml);
    CHECK(!j);
    CHECK(!parse_feed(&t->app, "<html/>", CID));
    return 0;
}
static int test_ingest_preserves_manual_history(Test *t)
{
    OK(db_exec(&t->app, "INSERT INTO channels(id,name,added_at) VALUES(%Q,'Canal',300)", CID));
    Json *entries =
        json_parse(&t->app, "[{\"id\":\"" VID "\",\"title\":\"First\","
                            "\"published\":200,\"media_type\":\"video\"},{\"id\":\"" V2 "\","
                            "\"title\":\"Older\",\"published\":100,\"media_type\":\"video\"}]");
    CHECK(entries);
    CHECK(ingest(&t->app, CID, "Canal", entries, "fixture", true) == 1);
    CHECK(status_is(t, "pending"));
    CHECK(value_is(t, "SELECT status AS value FROM videos WHERE id='" V2 "'", "baseline"));
    char *ids[] = {VID};
    OK(set_status(&t->app, 1, ids, "watched"));
    jsetstr(jfirst(entries), "title", "Updated title");
    CHECK(ingest(&t->app, CID, "Canal", entries, "fixture", true) == 0);
    CHECK(status_is(t, "watched"));
    CHECK(value_is(t, "SELECT title AS value FROM videos WHERE id='" VID "'", "Updated title"));
    jsetstr(json_object_array_get_idx(entries, 1), "id", "invalid");
    jsetstr(jfirst(entries), "title", "Must roll back");
    CHECK(ingest(&t->app, CID, "Canal", entries, "fixture", true) < 0);
    CHECK(value_is(t, "SELECT title AS value FROM videos WHERE id='" VID "'", "Updated title"));
    json_object_put(entries);
    return 0;
}
static int test_invalid_channels_preserve_active(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(write_at(t, "config/channels.txt", "https://evil.invalid/channel/x\n"));
    CHECK(DRIVER("check", "--no-notify") != 0);
    CHECK(number(t, "SELECT active AS value FROM channels") == 1);
    CHECK(strstr(t->output.data, "channel"));
    return 0;
}
static int test_rss_check_and_classification_lock(Test *t)
{
    OK(seed(t, VID, "watched", 0));
    OK(write_at(t, "config/channels.txt", URL "\n"));
    OK(db_exec(&t->app, "INSERT INTO sources(url,channel_id,added_at) VALUES(%Q,%Q,100)", URL,
               CID));
    char *xml = feed(CID, "2026-11-01T12:00:00Z");
    Json *responses = json_object_new_array();
    Json *r = response("channel_id=" CID, NULL, 200);
    jsetstr(r, "raw", xml);
    free(xml);
    json_object_array_add(responses, r);
    OK(http_fixture(t, responses));
    int lock = lock_file(&t->app, "video-types.lock");
    CHECK(lock >= 0);
    int rc = DRIVER("check", "--no-notify");
    close(lock);
    CHECK(rc == 0 && status_is(t, "watched"));
    CHECK(value_is(t, "SELECT title AS value FROM videos WHERE id='" VID "'", "A & B"));
    Json *fixture = json_at(t, "http.json");
    CHECK(fixture && json_object_array_length(jget(fixture, "responses")) == 0);
    json_object_put(fixture);
    return 0;
}
static int test_catalogue_page_and_rollback(Test *t)
{
    OK(seed(t, VID, "watched", 0));
    OK(fake_tool(t, "yt-dlp"));
    OK(write_at(t, "metadata.json",
                "{\"id\":\"UUaaaaaaaaaaaaaaaaaaaaaa\",\"channel_id\":\"" CID
                "\",\"channel\":\"Canal\",\"entries\":[null,{\"id\":\"" V2
                "\",\"title\":\"Older\",\"media_type\":\"video\"}]}"));
    OK(load_catalogue(&t->app, CID, false));
    CHECK(number(t, "SELECT position AS value FROM catalogue") == 2);
    CHECK(number(t, "SELECT next_start AS value FROM catalogue_state") == 101);
    Json *args = json_at(t, "tool-yt-dlp.json");
    CHECK(args && jhas(args, "1:100"));
    json_object_put(args);
    OK(write_at(t, "metadata.json",
                "{\"id\":\"UUaaaaaaaaaaaaaaaaaaaaaa\",\"entries\":["
                "{\"id\":\"" V3 "\",\"title\":\"Wrong owner\",\"channel_id\":42}]}"));
    CHECK(load_catalogue(&t->app, CID, false) != 0);
    CHECK(number(t, "SELECT next_start AS value FROM catalogue_state") == 101);
    CHECK(number(t, "SELECT count(*) AS value FROM catalogue") == 1);
    OK(write_at(t, "metadata.json", "{\"id\":\"UUaaaaaaaaaaaaaaaaaaaaaa\",\"entries\":[]}"));
    OK(load_catalogue(&t->app, CID, false));
    CHECK(number(t, "SELECT exhausted AS value FROM catalogue_state") == 1);
    CHECK(status_is(t, "watched"));
    return 0;
}
static int test_positive_short_classification(Test *t)
{
    OK(seed(t, VID, "pending", -1));
    OK(fake_tool(t, "yt-dlp"));
    OK(write_at(t, "metadata.json",
                "{\"id\":\"" VID "\",\"channel_id\":\"" CID
                "\",\"duration\":200,\"webpage_url\":\"https://youtube.com/watch?v=" VID "\"}"));
    CHECK(classify_saved(&t->app) != 0);
    Json *rows = list_rows(&t->app, "pending", NULL);
    CHECK(rows && json_object_array_length(rows) == 0);
    json_object_put(rows);
    OK(db_exec(&t->app, "UPDATE video_types SET retry_after=0"));
    OK(write_at(t, "metadata.json",
                "{\"id\":\"" VID "\",\"channel_id\":\"" CID "\",\"media_type\":\"video\"}"));
    OK(classify_saved(&t->app));
    rows = list_rows(&t->app, "pending", NULL);
    CHECK(rows && json_object_array_length(rows) == 1);
    json_object_put(rows);
    return 0;
}

static int test_v1_fixture_snapshot_and_revisions(Test *t)
{
    OK(seed(t, VID, "watched", 0));
    OK(write_at(t, "config/channels.txt", URL "\n"));
    OK(db_exec(&t->app, "INSERT INTO sources(url,channel_id,added_at) VALUES(%Q,%Q,100)", URL,
               CID));
    OK(meta_set(&t->app, "sync_device", DEVICE));
    Json *expected = v1(&t->app, "watched", 0, DEVICE);
    Json *before = sync_snapshot(&t->app);
    CHECK(expected && before && json_object_equal(before, expected));
    char *ids[] = {VID};
    OK(set_status(&t->app, 1, ids, "pending"));
    Json *after = sync_snapshot(&t->app);
    CHECK(after && revision_clock(video(after)) > revision_clock(video(before)));
    OK(undo_status(&t->app));
    Json *undo = sync_snapshot(&t->app);
    CHECK(undo && !strcmp(jstr(video(undo), "status"), "watched"));
    CHECK(revision_clock(video(undo)) > revision_clock(video(after)));
    json_object_put(expected);
    json_object_put(before);
    json_object_put(after);
    json_object_put(undo);
    return 0;
}
static int test_v1_merge_order_and_ties(Test *t)
{
    Json *left = v1(&t->app, "watched", 0, DEVICE);
    Json *right = v1(&t->app, "pending", 0, REMOTE);
    CHECK(left && right && !sync_validate(&t->app, left) && !sync_validate(&t->app, right));
    Json *merged = sync_merge(left, right);
    CHECK(merged && !strcmp(jstr(video(merged), "status"), "watched"));
    json_object_put(merged);
    set_revision(video(right), 1, REMOTE);
    merged = sync_merge(left, right);
    CHECK(merged && !strcmp(jstr(video(merged), "status"), "pending"));
    json_object_put(merged);
    set_revision(video(left), 1, DEVICE);
    merged = sync_merge(left, right);
    CHECK(merged && !strcmp(jstr(video(merged), "status"), "pending"));
    json_object_put(merged);
    set_revision(video(right), 1, DEVICE);
    /* Expected state winners from Python v1's sorted-JSON tie-break. */
    const struct {
        double left, right;
        const char *state;
    } cases[] = {{1e-7, 2e-7, "pending"},
                 {0.0, -0.0, "watched"},
                 {1e10, 1e-4, "watched"},
                 {1e-5, 1e-4, "watched"},
                 {9.999999999999999e-5, 0.0001, "watched"}};
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        json_object_object_add(video(left), "published", json_object_new_double(cases[i].left));
        json_object_object_add(video(right), "published", json_object_new_double(cases[i].right));
        merged = sync_merge(left, right);
        Json *reverse = sync_merge(right, left);
        CHECK(merged && reverse && json_object_equal(merged, reverse));
        CHECK(!strcmp(jstr(video(merged), "status"), cases[i].state));
        json_object_put(merged);
        json_object_put(reverse);
    }
    json_object_put(left);
    json_object_put(right);
    return 0;
}
static int test_sync_validation_rejects_bad_state(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    CHECK(!json_parse(&t->app, "{\"x\":\"watched\\u0000ignored\"}"));
    CHECK(!json_parse(&t->app, "{\"x\\u0000key\":1}"));
    const char *keys[] = {"status", "published", "short", "channel_id", "rev"};
    const char *values[] = {"\"not-a-state\"", "true", "\"false\"", "\"bad-owner\"",
                            "[9007199254740992,\"" DEVICE "\"]"};
    for (int i = 0; i < 5; i++) {
        Json *invalid = v1(&t->app, "watched", 10, REMOTE);
        Json *value = json_parse(&t->app, values[i]);
        CHECK(invalid && value);
        json_object_object_add(video(invalid), keys[i], value);
        CHECK(sync_validate(&t->app, invalid) != 0);
        CHECK(!sync_apply(&t->app, invalid));
        CHECK(status_is(t, "pending"));
        json_object_put(invalid);
    }
    Json *invalid = v1(&t->app, "watched", 1, REMOTE);
    json_object_object_add(video(invalid), "published", json_object_new_double(INFINITY));
    CHECK(sync_validate(&t->app, invalid) != 0);
    json_object_put(invalid);
    return 0;
}
static int test_sync_remote_invalidates_undo_only(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(write_at(t, "config/channels.txt", "# preserved comment\n" URL "\n"));
    char *ids[] = {VID};
    OK(set_status(&t->app, 1, ids, "watched"));
    OK(db_exec(&t->app, "INSERT INTO downloads VALUES(%Q,'complete','/local/file','',0)", VID));
    Json *incoming = v1(&t->app, "skipped", 10, REMOTE);
    Json *merged = sync_apply(&t->app, incoming);
    CHECK(merged && status_is(t, "skipped"));
    OK(undo_status(&t->app));
    CHECK(status_is(t, "skipped"));
    CHECK(value_is(t, "SELECT path AS value FROM downloads", "/local/file"));
    char *text = read_at(t, "config/channels.txt");
    CHECK(text && strstr(text, "# preserved comment"));
    free(text);
    json_object_put(incoming);
    json_object_put(merged);
    return 0;
}
static int test_sync_removal_and_projection_recovery(Test *t)
{
    OK(seed(t, VID, "watched", 0));
    OK(write_at(t, "config/channels.txt", "# preserved\n" URL "\n"));
    Json *initial = sync_snapshot(&t->app);
    CHECK(initial);
    Json *record = json_parse(&t->app, "{\"rev\":[5,\"" REMOTE "\"],\"active\":true,"
                                       "\"channel_id\":\"" OTHER "\",\"name\":\"Other\"}");
    CHECK(record);
    /* Crash boundary: registers committed, channels.txt not yet projected. */
    OK(db_exec(&t->app, "INSERT INTO sync_records VALUES('channels',%Q,%Q)", OTHER_URL,
               jtext(record)));
    Json *merged = sync_apply(&t->app, initial);
    CHECK(merged);
    char *text = read_at(t, "config/channels.txt");
    CHECK(text && strstr(text, OTHER_URL) && strstr(text, "# preserved"));
    free(text);
    OK(write_at(t, "config/channels.txt", "# preserved\n" OTHER_URL "\n"));
    Json *removed = sync_snapshot(&t->app);
    CHECK(removed &&
          !json_object_get_boolean(jget(jget(jget(removed, "channels"), URL), "active")));
    Json *again = sync_apply(&t->app, removed);
    CHECK(again && status_is(t, "watched"));
    CHECK(number(t, "SELECT active AS value FROM channels WHERE id='" CID "'") == 0);
    json_object_put(record);
    json_object_put(initial);
    json_object_put(merged);
    json_object_put(removed);
    json_object_put(again);
    return 0;
}
static int test_sync_conflicting_owner_rolls_back(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    Json *incoming = v1(&t->app, "watched", 100, REMOTE);
    jsetstr(video(incoming), "channel_id", OTHER);
    CHECK(!sync_apply(&t->app, incoming));
    CHECK(status_is(t, "pending"));
    CHECK(number(t, "SELECT count(*) AS value FROM sync_records") == 0);
    CHECK(strstr(t->app.error, "owner"));
    json_object_put(incoming);
    return 0;
}
static int test_sync_privacy_before_upload(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(configure_sync(t));
    Json *responses = json_object_new_array();
    json_object_array_add(responses, response("/owner/private", repo(true), 200));
    json_object_array_add(responses, response("/contents/yt-inbox-state.json", NULL, 404));
    json_object_array_add(responses, response("/owner/private", repo(false), 200));
    OK(http_fixture(t, responses));
    CHECK(DRIVER("sync") != 0);
    CHECK(strcasestr(t->output.data, "private"));
    Json *fixture = json_at(t, "http.json"), *calls = jget(fixture, "calls");
    CHECK(fixture && json_object_array_length(calls) == 3);
    for (size_t i = 0; i < json_object_array_length(calls); i++)
        CHECK(!jget(json_object_array_get_idx(calls, i), "body"));
    CHECK(status_is(t, "pending"));
    json_object_put(fixture);
    return 0;
}
static int test_sync_cas_conflict_and_blob(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    Json *remote = sync_snapshot(&t->app);
    CHECK(remote);
    jsetstr(video(remote), "status", "watched");
    set_revision(video(remote), 7, REMOTE);
    OK(configure_sync(t));
    Json *responses = json_object_new_array();
    json_object_array_add(responses, response("/owner/private", repo(true), 200));
    json_object_array_add(responses, response("/contents/yt-inbox-state.json", NULL, 404));
    json_object_array_add(responses, response("/owner/private", repo(true), 200));
    json_object_array_add(responses, response("/contents/yt-inbox-state.json", NULL, 409));
    json_object_array_add(responses,
                          response("/contents/yt-inbox-state.json", remote_file(remote), 200));
    OK(http_fixture(t, responses));
    OK(DRIVER("sync"));
    CHECK(status_is(t, "watched"));
    Json *fixture = json_at(t, "http.json"), *calls = jget(fixture, "calls");
    CHECK(fixture && json_object_array_length(calls) == 5);
    CHECK(jget(json_object_array_get_idx(calls, 3), "body"));
    CHECK(json_object_array_length(jget(fixture, "responses")) == 0);
    json_object_put(fixture);
    responses = json_object_new_array();
    Json *file = remote_file(remote);
    jsetstr(file, "encoding", "none");
    jsetstr(file, "content", "");
    json_object_array_add(responses, response("/owner/private", repo(true), 200));
    json_object_array_add(responses, response("/contents/yt-inbox-state.json", file, 200));
    json_object_array_add(responses, response("/git/blobs/" SHA, remote_file(remote), 200));
    OK(http_fixture(t, responses));
    OK(DRIVER("sync"));
    fixture = json_at(t, "http.json");
    calls = jget(fixture, "calls");
    CHECK(fixture && json_object_array_length(calls) == 3);
    for (size_t i = 0; i < json_object_array_length(calls); i++)
        CHECK(!jget(json_object_array_get_idx(calls, i), "body"));
    json_object_put(fixture);
    json_object_put(remote);
    return 0;
}

static int test_download_owned_files_and_history(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(fake_tool(t, "yt-dlp"));
    OK(fake_tool(t, "ffmpeg"));
    setenv("YTI_TOOL_MODE", "download", 1);
    OK(CLI("download", VID));
    CHECK(status_is(t, "pending"));
    CHECK(value_is(t, "SELECT state AS value FROM downloads", "complete"));
    CHECK(exists_at(t, "data/downloads/" VID "/media.mkv"));
    CHECK(CLI("remove-download", VID) != 0);
    CHECK(exists_at(t, "data/downloads/" VID "/media.mkv"));
    OK(CLI("remove-download", VID, "--yes"));
    CHECK(status_is(t, "pending"));
    CHECK(number(t, "SELECT count(*) AS value FROM downloads") == 0);
    OK(write_at(t, "outside.mkv", "external media"));
    setenv("YTI_TOOL_MODE", "outside", 1);
    CHECK(CLI("download", VID) != 0);
    CHECK(value_is(t, "SELECT state AS value FROM downloads", "failed"));
    OK(CLI("remove-download", VID, "--yes"));
    CHECK(exists_at(t, "outside.mkv"));
    return 0;
}
static int test_download_lock_and_symlink_deletion(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    char *folder = strf("%s/data/downloads/" VID, t->root);
    OK(mkdirs(&t->app, folder));
    char *lockpath = strf("%s/download.lock", folder);
    int fd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    free(lockpath);
    CHECK(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0);
    OK(write_at(t, "data/downloads/" VID "/media.part", "partial"));
    CHECK(remove_download(&t->app, VID) != 0);
    CHECK(exists_at(t, "data/downloads/" VID "/media.part"));
    close(fd);
    OK(remove_download(&t->app, VID));
    char *outside = strf("%s/outside", t->root);
    OK(mkdir(outside, 0700));
    OK(write_at(t, "outside/keep.mkv", "external"));
    OK(symlink(outside, folder));
    OK(remove_download(&t->app, VID));
    CHECK(exists_at(t, "outside/keep.mkv"));
    CHECK(!exists_at(t, "data/downloads/" VID));
    free(outside);
    free(folder);
    return 0;
}
static int test_download_cancel_descendants(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(fake_tool(t, "yt-dlp"));
    OK(fake_tool(t, "ffmpeg"));
    setenv("YTI_TOOL_MODE", "download-hang", 1);
    Child c = start_command(binary, (const char *const[]){"download", VID, NULL}, -1);
    t->pending_child = c.pid;
    CHECK(c.pid > 0 && wait_file(t, "descendant.pid"));
    t->descendant = read_pid(t, "descendant.pid");
    CHECK(t->descendant > 1);
    OK(kill(c.pid, SIGINT));
    CHECK(finish_command(t, &c, 6) == 130);
    double deadline = now() + 2;
    while (running(t->descendant) && now() < deadline)
        pause_ms(10);
    CHECK(!running(t->descendant));
    CHECK(value_is(t, "SELECT state AS value FROM downloads", "cancelled"));
    CHECK(status_is(t, "pending"));
    return 0;
}
static int test_player_respects_custom_and_manual_state(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(fake_tool(t, "mpv"));
    OK(fake_tool(t, "yt-dlp"));
    setenv("DISPLAY", ":99", 1);
    OK(CLI("play", VID, "--video-output", "window"));
    Json *args = json_at(t, "tool-mpv.json");
    CHECK(args && jhas(args, "--hwdec=auto") && !jhas(args, "--no-config"));
    CHECK(jhas(args, "https://www.youtube.com/watch?v=" VID));
    json_object_put(args);
    OK(CLI("config", "playback_mode", "custom"));
    OK(CLI("play", VID, "--video-output", "window"));
    args = json_at(t, "tool-mpv.json");
    CHECK(args && !jhas(args, "--hwdec=auto"));
    for (size_t i = 0; i < json_object_array_length(args); i++) {
        const char *s = json_object_get_string(json_object_array_get_idx(args, i));
        CHECK(strncmp(s, "--config=no", 11) && strncmp(s, "--ytdl-format=", 14));
    }
    json_object_put(args);
    CHECK(status_is(t, "pending"));
    return 0;
}
static int test_player_failure_restores_terminal(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(fake_tool(t, "mpv"));
    OK(fake_tool(t, "yt-dlp"));
    setenv("DISPLAY", ":99", 1);
    setenv("YTI_TOOL_MODE", "raw-failure", 1);
    int master, slave;
    struct termios before, after;
    OK(openpty(&master, &slave, NULL, NULL, NULL));
    OK(tcgetattr(slave, &before));
    Child c = start_command(
        binary, (const char *const[]){"play", VID, "--video-output", "window", NULL}, slave);
    t->pending_child = c.pid;
    int code = finish_command(t, &c, 5);
    int rc = tcgetattr(slave, &after);
    close(master);
    close(slave);
    CHECK(code == 1 && rc == 0);
    CHECK(before.c_iflag == after.c_iflag && before.c_oflag == after.c_oflag &&
          before.c_cflag == after.c_cflag && before.c_lflag == after.c_lflag &&
          !memcmp(before.c_cc, after.c_cc, NCCS));
    CHECK(status_is(t, "pending"));
    return 0;
}
static int test_player_signal_forwarding(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(fake_tool(t, "mpv"));
    OK(fake_tool(t, "yt-dlp"));
    setenv("DISPLAY", ":99", 1);
    setenv("YTI_TOOL_MODE", "player-wait", 1);
    Child c = start_command(
        binary, (const char *const[]){"play", VID, "--video-output", "window", NULL}, -1);
    t->pending_child = c.pid;
    CHECK(c.pid > 0 && wait_file(t, "player.pid"));
    t->descendant = read_pid(t, "player.pid");
    CHECK(t->descendant > 1);
    OK(kill(c.pid, SIGTERM));
    CHECK(finish_command(t, &c, 6) == 143);
    CHECK(!running(t->descendant));
    CHECK(status_is(t, "pending"));
    return 0;
}
static int test_tmux_helper_bad_inherited_settings(Test *t)
{
    OK(fake_tool(t, "tmux"));
    char *bad = strf("%s/bad/config", t->root), *job = strf("%s/job", t->root);
    OK(mkdirs(&t->app, bad));
    OK(mkdir(job, 0700));
    OK(write_at(t, "bad/config/settings.json", "broken"));
    Json *request =
        json_parse(&t->app, "{\"client\":{\"tty\":\"/dev/tty3\",\"session\":\"$1\","
                            "\"socket\":\"/tmp/test-socket\"},\"command\":[\"mpv\"],\"env\":{}}");
    CHECK(request);
    jsetstr(jget(request, "env"), "YT_INBOX_HOME", t->root);
    OK(write_at(t, "job/request.json", jtext(request)));
    json_object_put(request);
    free(bad);
    bad = strf("%s/bad", t->root);
    char *path = strf("%s/request.json", job);
    setenv("YT_INBOX_HOME", bad, 1);
    int code = CLI("_tmux-job", path);
    setenv("YT_INBOX_HOME", t->root, 1);
    free(bad);
    free(job);
    free(path);
    CHECK(code == 0 && exists_at(t, "job/result.json"));
    /* A non-VT test still must return to the exact original tmux session. */
    Json *args = json_at(t, "bad/tool-tmux.json");
    if (!args) {
        t->app.error[0] = 0;
        args = json_at(t, "tool-tmux.json");
    }
    CHECK(args && jhas(args, "attach-session") && jhas(args, "$1") &&
          jhas(args, "/tmp/test-socket"));
    json_object_put(args);
    return 0;
}
static int test_backup_and_install_preserve_profile(Test *t)
{
    OK(seed(t, VID, "watched", 0));
    OK(write_at(t, "config/channels.txt", "# preserve\n" URL "\n"));
    OK(configure_sync(t));
    char *path = strf("%s/backup.sqlite3", t->root);
    OK(db_backup(&t->app, path));
    sqlite3 *backup = NULL;
    sqlite3_stmt *statement = NULL;
    CHECK(sqlite3_open_v2(path, &backup, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(sqlite3_prepare_v2(backup, "SELECT status FROM videos", -1, &statement, NULL) ==
          SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW &&
          !strcmp((const char *)sqlite3_column_text(statement, 0), "watched"));
    sqlite3_finalize(statement);
    sqlite3_close(backup);
    free(path);
    OK(CLI("install", "--primary", "--no-enable"));
    CHECK(status_is(t, "watched"));
    char *text = read_at(t, "config/channels.txt");
    CHECK(text && !strcmp(text, "# preserve\n" URL "\n"));
    free(text);
    Json *sync = json_at(t, "config/sync.json");
    CHECK(sync && !strcmp(jstr(sync, "token"), "fake_test_token"));
    json_object_put(sync);
    text = read_at(t, "systemd/user/yt-inbox-check.service");
    CHECK(text && strstr(text, "YT_INBOX_HOME=") && !strstr(text, "python"));
    free(text);
    path = strf("%s/bin/yt-inbox", t->root);
    Child c = start_command(path, (const char *const[]){"--version", NULL}, -1);
    t->pending_child = c.pid;
    free(path);
    CHECK(finish_command(t, &c, 5) == 0 && strstr(t->output.data, "-c."));
    return 0;
}
static int test_invalid_backup_and_install_fail_loudly(Test *t)
{
    OK(write_at(t, "bad.sqlite3", ""));
    char *path = strf("%s/bad.sqlite3", t->root);
    CHECK(db_backup(&t->app, path) != 0);
    free(path);
    path = strf("%s/systemd/user/yt-inbox-sync.timer", t->root);
    OK(mkdirs(&t->app, path));
    free(path);
    CHECK(CLI("install", "--primary", "--no-enable") != 0);
    CHECK(t->output.len > 0);
    return 0;
}
static int test_cli_errors_and_token_prompt(Test *t)
{
    CHECK(CLI("not-a-command") != 0 && strstr(t->output.data, "Unknown command"));
    CHECK(CLI("sync", "setup", "owner/private") != 0);
    CHECK(!exists_at(t, "config/sync.json"));
    CHECK(CLI("play", "bad-id") != 0 && strstr(t->output.data, "video ID"));
    return 0;
}
static int test_desktop_digest(Test *t)
{
    OK(seed(t, VID, "pending", 0));
    OK(db_exec(&t->app, "UPDATE videos SET title='A < B & C'"));
    OK(fake_tool(t, "notify-send"));
    OK(fake_tool(t, "systemctl"));
    OK(launch_notification(&t->app));
    CHECK(!exists_at(t, "tool-notify-send.json")); /* isolated: never use the desktop bus */

    /* Exercise the desktop protocol against this open temporary database.
     * The PATH contains only the two compiled doubles, even if a fixture fails. */
    setenv("YTI_FAKE_TOOLS_HOME", t->root, 1);
    setenv("PATH", t->tools, 1);
    unsetenv("YT_INBOX_HOME");
    setenv("YTI_TOOL_MODE", "bad-ack", 1);
    CHECK(notify_digest(&t->app, false) != 0);
    CHECK(number(t, "SELECT notified AS value FROM videos WHERE id='" VID "'") == 0);
    t->app.error[0] = 0;
    char *units = strf("%s/systemd/user", t->root), *assets = strf("%s/native", t->app.data);
    int rc = mkdirs(&t->app, units) || mkdirs(&t->app, assets);
    free(units);
    free(assets);
    OK(rc);
    OK(write_at(t, "systemd/user/yt-inbox-notify.service",
                "[Unit]\nDescription=YouTube Inbox notification (C)\n"));
    OK(write_at(t, "systemd/user/yt-inbox-gui.service",
                "[Unit]\nDescription=YouTube Inbox window (C)\n"));
    char *gui = strf("%s/native/yt-inbox-gui", t->app.data);
    rc = symlink(self, gui);
    free(gui);
    OK(rc);
    setenv("DISPLAY", ":test", 1);
    setenv("YTI_TOOL_MODE", "click", 1);
    OK(launch_notification(&t->app)); /* Queued; the checker itself does not wait for a click. */
    Json *cmd = json_at(t, "tool-systemctl.json");
    CHECK(cmd && jhas(cmd, "--no-block") && jhas(cmd, "yt-inbox-notify.service"));
    json_object_put(cmd);
    CHECK(number(t, "SELECT notified AS value FROM videos WHERE id='" VID "'") == 0);
    OK(notify_digest(&t->app, false));
    CHECK(number(t, "SELECT notified AS value FROM videos WHERE id='" VID "'") == 1 &&
          status_is(t, "pending"));
    cmd = json_at(t, "tool-systemctl.json");
    CHECK(cmd && jhas(cmd, "yt-inbox-gui.service"));
    json_object_put(cmd);
    cmd = json_at(t, "tool-notify-send.json");
    CHECK(cmd && jhas(cmd, "--action=default=Open inbox") &&
          strstr(jtext(cmd), "A &lt; B &amp; C"));
    json_object_put(cmd);
    /* No second launch (even if the notifier is temporarily down). */
    setenv("YTI_TOOL_EXIT", "1", 1);
    OK(launch_notification(&t->app));
    return 0;
}

int main(int argc, char **argv)
{
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    const char *tools[] = {"yt-dlp", "mpv", "ffmpeg", "tmux", "systemctl", "notify-send", NULL};
    for (int i = 0; tools[i]; i++)
        if (!strcmp(name, tools[i]))
            return tool_main(name, argc, argv);
    setlocale(LC_ALL, "C.UTF-8");
    setlocale(LC_NUMERIC, "C");
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n < 0)
        return 2;
    self[n] = 0;
    char *directory = strdup(self);
    *strrchr(directory, '/') = 0;
    char *path = strf("%s/yt-inbox-c", directory);
    snprintf(binary, sizeof binary, "%s", path);
    free(path);
    path = strf("%s/test-driver", directory);
    snprintf(driver, sizeof driver, "%s", path);
    free(path);
    free(directory);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--binary") && i + 1 < argc)
            snprintf(binary, sizeof binary, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--driver") && i + 1 < argc)
            snprintf(driver, sizeof driver, "%s", argv[++i]);
        else {
            fprintf(stderr, "Usage: %s [--binary PATH] [--driver PATH]\n", argv[0]);
            return 2;
        }
    }
    if (access(binary, X_OK) || access(driver, X_OK)) {
        fprintf(stderr,
                "Build the native binary and test-driver before running this suite.\n"
                "Binary: %s\nDriver: %s\n",
                binary, driver);
        return 2;
    }
    original_path = strdup(getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return 2;
    const struct {
        const char *name;
        int (*run)(Test *);
    } cases[] = {
        {"defaults, UTF-8 and Shorts visibility", test_defaults_and_visibility},
        {"atomic history and v1 undo rows", test_status_atomic_and_undo},
        {"archive promotion and baseline undo", test_archive_undo},
        {"canonical channel validation", test_channel_validation},
        {"Atom dates, ownership and DTD rejection", test_atom_validation},
        {"feed ingest preserves manual choices and rolls back",
         test_ingest_preserves_manual_history},
        {"invalid subscriptions preserve existing channels", test_invalid_channels_preserve_active},
        {"RSS check preserves history without needless type lock",
         test_rss_check_and_classification_lock},
        {"catalogue slots, pagination and owner rollback", test_catalogue_page_and_rollback},
        {"positive Shorts classification", test_positive_short_classification},
        {"v1 snapshot fixture and monotonic explicit revisions",
         test_v1_fixture_snapshot_and_revisions},
        {"v1 merge ordering, numeric ties and commutativity", test_v1_merge_order_and_ties},
        {"malformed sync and embedded NUL rejection", test_sync_validation_rejects_bad_state},
        {"remote history invalidates stale undo, preserves files",
         test_sync_remote_invalidates_undo_only},
        {"subscription removal and interrupted projection recovery",
         test_sync_removal_and_projection_recovery},
        {"sync owner conflict rolls back", test_sync_conflicting_owner_rolls_back},
        {"privacy checked again before remote upload", test_sync_privacy_before_upload},
        {"CAS retry, blob fallback and unchanged upload omission", test_sync_cas_conflict_and_blob},
        {"downloads validate final files and preserve watch state",
         test_download_owned_files_and_history},
        {"download ownership lock and symlink-safe deletion",
         test_download_lock_and_symlink_deletion},
        {"cancellation kills descendants with closed output", test_download_cancel_descendants},
        {"player respects custom configuration and manual history",
         test_player_respects_custom_and_manual_state},
        {"player failure restores terminal modes", test_player_failure_restores_terminal},
        {"parent termination reaches foreground player", test_player_signal_forwarding},
        {"tmux reattaches despite invalid inherited settings",
         test_tmux_helper_bad_inherited_settings},
        {"consistent backup and install preserve profile",
         test_backup_and_install_preserve_profile},
        {"backup and installer failures are reported", test_invalid_backup_and_install_fail_loudly},
        {"CLI failures and noninteractive token refusal", test_cli_errors_and_token_prompt},
        {"notification acknowledgement, action and daily deduplication", test_desktop_digest}};
    int failed = 0;
    size_t count = sizeof cases / sizeof *cases;
    for (size_t i = 0; i < count; i++) {
        Test t;
        int rc = setup(&t);
        if (rc)
            fprintf(stderr, "Cannot create isolated test profile: %s\n", t.app.error);
        else
            rc = cases[i].run(&t);
        printf("[%s] %zu/%zu %s\n", rc ? "FAIL" : "PASS", i + 1, count, cases[i].name);
        fflush(stdout);
        failed += rc != 0;
        cleanup(&t);
    }
    curl_global_cleanup();
    free((char *)original_path);
    printf("%zu native tests; %d failed. No Python or live network used.\n", count, failed);
    return failed ? 1 : 0;
}
