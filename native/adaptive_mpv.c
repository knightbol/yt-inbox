/* mpv C plugin: build as playback.so with -fPIC -shared and mpv's headers.
 * Deliberately do not link libmpv: the running mpv exports the client API.
 * https://mpv.io/manual/stable/#c-plugins
 * https://mpv.io/manual/stable/#hooks
 */
#define _POSIX_C_SOURCE 200809L
#include "adaptive.h"
#include <mpv/client.h>
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    mpv_handle *mpv;
    AdaptiveState state;
    char *formats[4], *target;
    bool telemetry;
} Player;

static double monotonic(void)
{
    struct timespec stamp;
    clock_gettime(CLOCK_MONOTONIC, &stamp);
    return (double)stamp.tv_sec + (double)stamp.tv_nsec / 1e9;
}

static const char *option(const mpv_node *options, const char *name)
{
    if (options->format != MPV_FORMAT_NODE_MAP)
        return NULL;
    for (int i = options->u.list->num - 1; i >= 0; i--)
        if (!strcmp(options->u.list->keys[i], name) &&
            options->u.list->values[i].format == MPV_FORMAT_STRING)
            return options->u.list->values[i].u.string;
    return NULL;
}

static int configuration(Player *player)
{
    mpv_node options = {0};
    int rc = mpv_get_property(player->mpv, "options/script-opts", MPV_FORMAT_NODE, &options);
    if (rc < 0)
        return rc;
    const char *mode = option(&options, "yt_inbox-mode");
    const char *online = option(&options, "yt_inbox-online");
    const char *telemetry = option(&options, "yt_inbox-telemetry");
    const char *initial = option(&options, "yt_inbox-stage");
    unsigned stage = 0;
    if (initial) {
        char *end;
        errno = 0;
        long value = strtol(initial, &end, 10);
        if (!errno && end != initial && !*end)
            stage = value < 0 ? 0 : value > 3 ? 3 : (unsigned)value;
    }
    bool formats[4] = {0};
    for (int i = 0; i < 4; i++) {
        char key[32];
        snprintf(key, sizeof key, "yt_inbox-format%d", i);
        const char *format = option(&options, key);
        player->formats[i] = strdup(format ? format : "");
        if (!player->formats[i]) {
            mpv_free_node_contents(&options);
            return MPV_ERROR_NOMEM;
        }
        formats[i] = *player->formats[i] != 0;
    }
    adaptive_init(&player->state, mode && !strcmp(mode, "auto"), online && !strcmp(online, "yes"),
                  stage, formats);
    player->telemetry = !telemetry || !strcmp(telemetry, "yes");
    mpv_free_node_contents(&options);
    return 0;
}

static bool flag(Player *player, const char *name)
{
    int value = 0;
    return mpv_get_property(player->mpv, name, MPV_FORMAT_FLAG, &value) >= 0 && value;
}

static bool number(Player *player, const char *name, double *value)
{
    return mpv_get_property(player->mpv, name, MPV_FORMAT_DOUBLE, value) >= 0 && isfinite(*value);
}

static void json_string(const char *value)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '"' || *p == '\\')
            printf("\\%c", *p);
        else if (*p < 32)
            printf("\\u%04x", (unsigned)*p);
        else
            putchar(*p);
    }
    putchar('"');
}

static void emit(Player *player, const char *event, int height, const char *codec,
                 const char *decoder)
{
    if (!player->telemetry)
        return;
    flockfile(stdout);
    printf("YT_INBOX_PLAYBACK:{\"event\":\"%s\",\"stage\":%u,\"online\":%s", event,
           player->state.stage, player->state.online ? "true" : "false");
    if (codec) {
        printf(",\"height\":%d,\"codec\":", height);
        json_string(codec);
        fputs(",\"hwdec\":", stdout);
        json_string(decoder);
    }
    fputs("}\n", stdout);
    fflush(stdout);
    funlockfile(stdout);
}

static void report(const char *operation, int rc)
{
    fprintf(stderr, "yt-inbox playback: %s: %s\n", operation, mpv_error_string(rc));
}

static void load_hook(Player *player)
{
    char *path = mpv_get_property_string(player->mpv, "path");
    if (path && !player->target) {
        player->target = strdup(path);
        if (!player->target) {
            report("remembering the playback target", MPV_ERROR_NOMEM);
            player->state.automatic = false;
        }
    }
    AdaptiveLoad load =
        adaptive_on_load(&player->state, path && player->target && !strcmp(path, player->target));
    mpv_free(path);
    int rc = 0;
    if (load.format)
        rc = mpv_set_property_string(player->mpv, "file-local-options/ytdl-format",
                                     player->formats[load.stage]);
    if (rc >= 0 && load.resume) {
        char start[64];
        snprintf(start, sizeof start, "%.6f", load.position);
        rc = mpv_set_property_string(player->mpv, "file-local-options/start", start);
        if (rc >= 0) {
            int paused = load.paused;
            rc =
                mpv_set_property(player->mpv, "file-local-options/pause", MPV_FORMAT_FLAG, &paused);
        }
    }
    if (rc < 0) {
        report("setting file-local playback options", rc);
        player->state.automatic = false;
    }
    adaptive_resume_applied(&player->state);
}

static void sample(Player *player, double now)
{
    if (!player->state.loaded || player->state.changing)
        return;
    AdaptiveSample sample = {.now = now, .speed = 1};
    double height = 0, render_drops = 0, decoder_drops = 0;
    number(player, "height", &height);
    if (height > 0 && height <= 100000)
        sample.height = (int)height;
    char *codec = mpv_get_property_string(player->mpv, "video-format");
    char *decoder = mpv_get_property_string(player->mpv, "hwdec-current");
    char *path = mpv_get_property_string(player->mpv, "path");
    sample.same_target = path && player->target && !strcmp(path, player->target);
    sample.software_decoder = decoder && !strcmp(decoder, "no");
    sample.h264 = codec && !strcmp(codec, "h264");
    sample.position_known = number(player, "time-pos", &sample.position);
    sample.duration_known = number(player, "duration", &sample.duration);
    sample.seekable = flag(player, "seekable");
    sample.paused = flag(player, "pause");
    sample.buffering = flag(player, "paused-for-cache");
    sample.seeking = flag(player, "seeking");
    sample.eof = flag(player, "eof-reached");
    number(player, "speed", &sample.speed);
    number(player, "estimated-vf-fps", &sample.fps);
    number(player, "frame-drop-count", &render_drops);
    number(player, "decoder-frame-drop-count", &decoder_drops);
    sample.drops = render_drops + decoder_drops;
    emit(player, "status", sample.height, codec ? codec : "unknown", decoder ? decoder : "unknown");
    int stage = adaptive_sample(&player->state, &sample);
    if (stage >= 0) {
        unsigned previous_stage = player->state.stage;
        /* Capture pause once more at the reload boundary, after the observation. */
        if (adaptive_begin_reload(&player->state, (unsigned)stage, sample.position,
                                  flag(player, "pause"))) {
            const char *command[] = {"loadfile", player->target, "replace", NULL};
            int rc = mpv_command(player->mpv, command);
            if (rc < 0) {
                adaptive_cancel_reload(&player->state, previous_stage);
                player->state.automatic = false;
                report("reloading the bounded fallback", rc);
            } else
                emit(player, "adjusting", 0, NULL, NULL);
        }
    }
    mpv_free(codec);
    mpv_free(decoder);
    mpv_free(path);
}

MPV_EXPORT int mpv_open_cplugin(mpv_handle *handle)
{
    Player player = {.mpv = handle};
    /* snprintf(start) must always use mpv's decimal-point syntax. Restrict the
     * locale change to this plugin thread; never change the host's locale. */
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    locale_t previous = numeric ? uselocale(numeric) : (locale_t)0;
    int result = -1;
    int rc = configuration(&player);
    if (rc < 0) {
        report("reading plugin options", rc);
        goto done;
    }
    /* Priority 5 precedes mpv's built-in ytdl hook, just as the Lua extension did. */
    rc = mpv_hook_add(handle, 1, "on_load", 5);
    if (rc < 0) {
        report("registering the playback hook", rc);
        goto done;
    }
    double next_sample = monotonic() + 2;
    bool running = true;
    while (running) {
        double now = monotonic();
        mpv_event *event = mpv_wait_event(handle, fmax(0, next_sample - now));
        switch (event->event_id) {
        case MPV_EVENT_SHUTDOWN:
            running = false;
            break;
        case MPV_EVENT_HOOK: {
            mpv_event_hook *hook = event->data;
            load_hook(&player);
            /* Always release the synchronous hook, including every error path. */
            rc = mpv_hook_continue(handle, hook->id);
            if (rc < 0)
                report("continuing the playback hook", rc);
            break;
        }
        case MPV_EVENT_FILE_LOADED:
            adaptive_loaded(&player.state, monotonic());
            break;
        case MPV_EVENT_END_FILE:
            adaptive_ended(&player.state);
            break;
        case MPV_EVENT_SEEK:
            adaptive_seek(&player.state, monotonic());
            break;
        default:
            break;
        }
        now = monotonic();
        if (running && now >= next_sample) {
            sample(&player, now);
            next_sample = now + 2;
        }
    }
    result = 0;
done:
    for (int i = 0; i < 4; i++)
        free(player.formats[i]);
    free(player.target);
    if (numeric) {
        uselocale(previous);
        freelocale(numeric);
    }
    /* mpv owns the supplied handle and destroys it after this thread returns. */
    return result;
}
