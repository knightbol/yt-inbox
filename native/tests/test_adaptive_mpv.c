/* Offline integration against the real mpv process. No display, YouTube access,
 * Lua fixture, Python interpreter or libmpv linkage is involved.
 * Usage: test-adaptive-mpv /absolute/path/to/playback.so
 */
#define _POSIX_C_SOURCE 200809L
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include <json-c/json.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char directory[PATH_MAX], fixture[PATH_MAX], log_path[PATH_MAX];
static pid_t child;
static FILE *reader;
static int connection = -1, sequence;

static void cleanup(void)
{
    if (reader)
        fclose(reader);
    reader = NULL;
    if (connection >= 0)
        close(connection);
    connection = -1;
    if (child > 0) {
        kill(child, SIGTERM);
        for (int i = 0; i < 40; i++) {
            if (waitpid(child, NULL, WNOHANG) == child) {
                child = 0;
                break;
            }
            struct timespec pause = {.tv_nsec = 50000000};
            nanosleep(&pause, NULL);
        }
        if (child > 0) {
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
            child = 0;
        }
    }
}

static void finish(void)
{
    cleanup();
    if (*fixture)
        unlink(fixture);
    if (*log_path)
        unlink(log_path);
    if (*directory)
        rmdir(directory);
}

static void require(bool condition, const char *message)
{
    if (condition)
        return;
    fprintf(stderr, "Adaptive mpv integration failed: %s\n", message);
    FILE *log = fopen(log_path, "r");
    if (log) {
        char line[1024];
        while (fgets(line, sizeof line, log))
            fputs(line, stderr);
        fclose(log);
    }
    exit(1);
}

static void pause_briefly(void)
{
    struct timespec pause = {.tv_nsec = 50000000};
    nanosleep(&pause, NULL);
}

static double monotonic(void)
{
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (double)value.tv_sec + (double)value.tv_nsec / 1e9;
}

static json_object *request(const char *command)
{
    char line[1024];
    int id = ++sequence;
    int length = snprintf(line, sizeof line, "{\"command\":%s,\"request_id\":%d}\n", command, id);
    require(length > 0 && (size_t)length < sizeof line, "IPC request fits");
    size_t written = 0;
    while (written < (size_t)length) {
        ssize_t n = send(connection, line + written, (size_t)length - written, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        require(n > 0, "write IPC request");
        written += (size_t)n;
    }
    char *reply = NULL;
    size_t capacity = 0;
    for (;;) {
        require(getline(&reply, &capacity, reader) > 0, "read IPC reply");
        json_object *message = json_tokener_parse(reply), *reply_id = NULL;
        require(message != NULL, "parse IPC reply");
        json_object_object_get_ex(message, "request_id", &reply_id);
        if (reply_id && json_object_get_int(reply_id) == id) {
            free(reply);
            return message;
        }
        json_object_put(message);
    }
}

static json_object *data(json_object *message)
{
    json_object *value = NULL;
    json_object_object_get_ex(message, "data", &value);
    return value;
}

static bool success(json_object *message)
{
    json_object *error = NULL;
    return json_object_object_get_ex(message, "error", &error) &&
           !strcmp(json_object_get_string(error), "success");
}

static void command(const char *text)
{
    json_object *reply = request(text);
    require(success(reply), "mpv command succeeded");
    json_object_put(reply);
}

static bool format_is(const char *expected)
{
    json_object *reply = request("[\"get_property\",\"ytdl-format\"]");
    json_object *value = data(reply);
    bool equal = success(reply) && value && !strcmp(json_object_get_string(value), expected);
    json_object_put(reply);
    return equal;
}

static double position(void)
{
    json_object *reply = request("[\"get_property\",\"time-pos\"]");
    double value = success(reply) && data(reply) ? json_object_get_double(data(reply)) : NAN;
    json_object_put(reply);
    return value;
}

static void launch(const char *plugin, const char *mode, const char *online)
{
    cleanup();
    char script[PATH_MAX + 16], ipc[160], mode_arg[100], online_arg[100];
    int pair[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "create inherited IPC connection");
    snprintf(script, sizeof script, "--script=%s", plugin);
    snprintf(ipc, sizeof ipc, "--input-ipc-client=fd://%d", pair[1]);
    snprintf(mode_arg, sizeof mode_arg, "--script-opts-append=yt_inbox-mode=%s", mode);
    snprintf(online_arg, sizeof online_arg, "--script-opts-append=yt_inbox-online=%s", online);
    child = fork();
    require(child >= 0, "fork mpv");
    if (!child) {
        close(pair[0]);
        int log = open(log_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (log < 0 || dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0)
            _exit(126);
        close(log);
        const char *args[] = {"mpv",
                              "--no-config",
                              "--vo=null",
                              "--ao=null",
                              "--hwdec=no",
                              "--ytdl=no",
                              "--ytdl-format=user-format",
                              "--pause=yes",
                              "--idle=yes",
                              "--volume=37",
                              "--start=3",
                              "--terminal=no",
                              script,
                              ipc,
                              mode_arg,
                              online_arg,
                              "--script-opts-append=yt_inbox-telemetry=yes",
                              "--script-opts-append=yt_inbox-format0=stage0-bounded",
                              "--script-opts-append=yt_inbox-format1=stage1-bounded",
                              "--script-opts-append=yt_inbox-format2=stage2-bounded",
                              "--script-opts-append=yt_inbox-format3=stage3-bounded",
                              "--",
                              fixture,
                              NULL};
        execvp(args[0], (char *const *)args);
        _exit(127);
    }
    close(pair[1]);
    connection = pair[0];
    struct timeval timeout = {.tv_sec = 3};
    setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    reader = fdopen(dup(connection), "r");
    require(reader != NULL, "open IPC reader");
    bool loaded = false;
    double deadline = monotonic() + 3;
    while (monotonic() < deadline) {
        if (isfinite(position())) {
            loaded = true;
            break;
        }
        pause_briefly();
    }
    require(loaded, "local fixture loaded");
}

static void real_software_fallback(const char *plugin)
{
    launch(plugin, "auto", "yes");
    require(format_is("stage0-bounded"), "early on_load hook selected the bounded format");
    json_object *reply = request("[\"get_property\",\"hwdec-current\"]");
    require(success(reply) && data(reply) && !strcmp(json_object_get_string(data(reply)), "no"),
            "fixture uses a real software decoder");
    json_object_put(reply);
    command("[\"set_property\",\"pause\",false]");
    double deadline = monotonic() + 9, previous_position = 3;
    bool lowered = false;
    while (monotonic() < deadline) {
        if (format_is("stage1-bounded")) {
            lowered = true;
            break;
        }
        double current = position();
        if (isfinite(current))
            previous_position = current;
        pause_briefly();
    }
    require(lowered, "software decoding triggered a bounded reload");
    double resumed = NAN;
    deadline = monotonic() + 2;
    while (monotonic() < deadline) {
        resumed = position();
        if (isfinite(resumed))
            break;
        pause_briefly();
    }
    require(previous_position >= 6 && resumed >= previous_position - 0.5,
            "fallback preserved playback position");
    reply = request("[\"get_property\",\"pause\"]");
    require(success(reply) && !json_object_get_boolean(data(reply)),
            "fallback preserved unpaused state");
    json_object_put(reply);
    reply = request("[\"get_property\",\"volume\"]");
    require(success(reply) && fabs(json_object_get_double(data(reply)) - 37) < 0.01,
            "fallback preserved mpv volume configuration");
    json_object_put(reply);
    command("[\"set_property\",\"pause\",true]");
    command("[\"seek\",5,\"absolute+exact\"]");
    deadline = monotonic() + 2;
    while (monotonic() < deadline && fabs(position() - 5) > 0.1)
        pause_briefly();
    require(fabs(position() - 5) <= 0.1, "seek remains usable after adaptive reload");
    require(format_is("stage1-bounded"), "seek does not advance adaptation");
}

static void untouched_mode(const char *plugin, const char *mode, const char *online)
{
    launch(plugin, mode, online);
    require(format_is("user-format"), "custom/offline load retains the user's format");
    command("[\"set_property\",\"pause\",false]");
    double deadline = monotonic() + 6.3;
    while (monotonic() < deadline)
        pause_briefly();
    require(format_is("user-format"), "custom/offline playback does not adapt");
    require(position() > 8, "custom/offline playback progressed without restart");
}

int main(int argc, char **argv)
{
    require(argc == 2, "pass the compiled playback.so path");
    char plugin[PATH_MAX];
    require(realpath(argv[1], plugin) != NULL, "resolve playback.so");
    strcpy(directory, "/tmp/yti-adaptive-XXXXXX");
    require(mkdtemp(directory) != NULL, "create isolated fixture directory");
    atexit(finish);
    require(snprintf(fixture, sizeof fixture, "%s/video.mp4", directory) < (int)sizeof fixture,
            "fixture path fits");
    require(snprintf(log_path, sizeof log_path, "%s/mpv.log", directory) < (int)sizeof log_path,
            "log path fits");
    child = fork();
    require(child >= 0, "fork fixture encoder");
    if (!child) {
        execlp("ffmpeg", "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
               "color=size=64x64:rate=24:duration=24", "-c:v", "mpeg4", "-q:v", "5", "-y", fixture,
               (char *)NULL);
        _exit(127);
    }
    int status = 0;
    require(waitpid(child, &status, 0) == child, "wait for fixture encoder");
    child = 0;
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "encode deterministic video fixture");
    real_software_fallback(plugin);
    untouched_mode(plugin, "custom", "yes");
    untouched_mode(plugin, "auto", "no");
    puts("Adaptive mpv integration: software fallback, position, config, custom and offline "
         "passed.");
    return 0;
}
