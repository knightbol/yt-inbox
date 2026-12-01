#include "adaptive.h"
#include <math.h>
#include <string.h>

int adaptive_screen_limit(int height)
{
    if (height <= 0)
        return 1080;
    if (height >= 2160)
        return 2160;
    if (height >= 1440)
        return 1440;
    if (height >= 1080)
        return 1080;
    return 720;
}

int adaptive_screen_fps(int refresh_mhz)
{
    return refresh_mhz > 0 && refresh_mhz < 50000 ? 30 : 60;
}

static void reset_samples(AdaptiveState *state)
{
    state->previous_valid = false;
    state->bad_seconds = 0;
}

void adaptive_init(AdaptiveState *state, bool automatic, bool online, unsigned stage,
                   const bool formats[4])
{
    memset(state, 0, sizeof *state);
    state->automatic = automatic;
    state->online = online;
    state->stage = stage < 4 ? stage : 3;
    memcpy(state->formats, formats, sizeof state->formats);
}

void adaptive_loaded(AdaptiveState *state, double now)
{
    state->loaded = true;
    state->loaded_at = now;
    state->changing = false;
    reset_samples(state);
}

void adaptive_ended(AdaptiveState *state)
{
    state->loaded = false;
    reset_samples(state);
}

void adaptive_seek(AdaptiveState *state, double now)
{
    state->last_seek = now;
    reset_samples(state);
}

static int lower(const AdaptiveState *state, unsigned stage)
{
    return stage < 4 && stage > state->stage && state->formats[stage] ? (int)stage : -1;
}

int adaptive_sample(AdaptiveState *state, const AdaptiveSample *sample)
{
    if (!state->automatic || !state->online || !state->loaded || state->changing ||
        state->stage >= 3 || !sample->same_target)
        return -1;
    if (!sample->position_known || !sample->duration_known || !sample->seekable ||
        !isfinite(sample->position) || sample->position < 0 || !isfinite(sample->duration) ||
        sample->duration <= 0 || sample->height <= 0 || sample->paused || sample->buffering ||
        sample->seeking || sample->eof || !isfinite(sample->speed) ||
        fabs(sample->speed - 1) > 0.01 || !isfinite(sample->now) ||
        sample->now - state->loaded_at < 4 || sample->now - state->last_seek < 4) {
        reset_samples(state);
        return -1;
    }
    /* An unavailable hwdec-current is not evidence of software decoding. */
    if (sample->software_decoder) {
        if (state->stage == 0 && !sample->h264)
            return lower(state, 1);
        if (state->stage < 2 && sample->height > 720)
            return lower(state, 2);
    }
    if (!isfinite(sample->drops) || sample->drops < 0 || !isfinite(sample->fps) ||
        sample->fps <= 0) {
        reset_samples(state);
        return -1;
    }
    if (state->previous_valid) {
        double elapsed = sample->now - state->previous_time;
        double delta = sample->drops - state->previous_drops;
        double progress = sample->position - state->previous_position;
        if (elapsed > 0 && elapsed <= 5 && progress > 0 && progress <= elapsed + 1 && delta >= 0 &&
            delta >= fmax(3, sample->fps * elapsed * 0.05))
            state->bad_seconds += elapsed;
        else
            state->bad_seconds = 0;
        if (state->bad_seconds >= 8)
            return lower(state, state->stage + 1);
    }
    state->previous_valid = true;
    state->previous_time = sample->now;
    state->previous_drops = sample->drops;
    state->previous_position = sample->position;
    return -1;
}

bool adaptive_begin_reload(AdaptiveState *state, unsigned stage, double position, bool paused)
{
    if (!state->automatic || !state->online || state->changing || lower(state, stage) < 0 ||
        !isfinite(position) || position < 0)
        return false;
    state->stage = stage;
    state->changing = true;
    state->resume_pending = true;
    state->resume_position = position;
    state->resume_paused = paused;
    reset_samples(state);
    return true;
}

void adaptive_cancel_reload(AdaptiveState *state, unsigned previous_stage)
{
    state->stage = previous_stage < 4 ? previous_stage : 3;
    state->changing = false;
    state->resume_pending = false;
    reset_samples(state);
}

AdaptiveLoad adaptive_on_load(AdaptiveState *state, bool same_target)
{
    AdaptiveLoad load = {0};
    if (!same_target) {
        /* A user's replacement must not receive an old file's saved position. */
        state->resume_pending = false;
        state->changing = false;
        reset_samples(state);
        return load;
    }
    load.format = state->automatic && state->online && state->formats[state->stage];
    load.stage = state->stage;
    load.resume = state->resume_pending;
    load.position = state->resume_position;
    load.paused = state->resume_paused;
    return load;
}

void adaptive_resume_applied(AdaptiveState *state)
{
    state->resume_pending = false;
}
