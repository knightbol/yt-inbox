#include "adaptive.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void screen_limits(void)
{
    const int heights[] = {-1, 0, 600, 768, 1079, 1080, 1439, 1440, 2159, 2160, 4320};
    const int limits[] = {1080, 1080, 720, 720, 720, 1080, 1080, 1440, 1440, 2160, 2160};
    for (size_t i = 0; i < sizeof heights / sizeof heights[0]; i++)
        assert(adaptive_screen_limit(heights[i]) == limits[i]);
    assert(adaptive_screen_fps(-1) == 60);
    assert(adaptive_screen_fps(0) == 60);
    assert(adaptive_screen_fps(24000) == 30);
    assert(adaptive_screen_fps(49999) == 30);
    assert(adaptive_screen_fps(50000) == 60);
    assert(adaptive_screen_fps(59940) == 60);
    assert(adaptive_screen_fps(144000) == 60);
}

static AdaptiveState ready(unsigned stage)
{
    AdaptiveState state;
    const bool formats[4] = {true, true, true, true};
    adaptive_init(&state, true, true, stage, formats);
    adaptive_loaded(&state, 100);
    return state;
}

static AdaptiveSample ordinary(double now)
{
    return (AdaptiveSample){.now = now,
                            .position = now - 100,
                            .duration = 300,
                            .speed = 1,
                            .fps = 30,
                            .height = 720,
                            .same_target = true,
                            .position_known = true,
                            .duration_known = true,
                            .seekable = true,
                            .h264 = true};
}

static int heavy_drops(AdaptiveState *state, double start)
{
    int stage = -1;
    for (int i = 0; i <= 4; i++) {
        AdaptiveSample sample = ordinary(start + i * 2);
        sample.drops = i * 6;
        stage = adaptive_sample(state, &sample);
        if (i < 4)
            assert(stage == -1);
    }
    return stage;
}

static void confirmed_decoder_and_limits(void)
{
    AdaptiveState state = ready(0);
    AdaptiveSample sample = ordinary(104);
    sample.h264 = false;
    /* Unknown and hardware decoders must not cause a codec fallback. */
    assert(adaptive_sample(&state, &sample) == -1);
    sample.software_decoder = true;
    assert(adaptive_sample(&state, &sample) == 1);
    sample.now = 103.99;
    assert(adaptive_sample(&state, &sample) == -1);
    sample.now = 104;
    sample.h264 = true;
    assert(adaptive_sample(&state, &sample) == -1);
    sample.height = 1080;
    assert(adaptive_sample(&state, &sample) == 2);
    state = ready(1);
    assert(adaptive_sample(&state, &sample) == 2);
    state = ready(2);
    assert(adaptive_sample(&state, &sample) == -1);
    state = ready(0);
    state.formats[1] = false;
    sample.h264 = false;
    assert(adaptive_sample(&state, &sample) == -1);
}

static void sustained_frame_loss(void)
{
    AdaptiveState state = ready(0);
    assert(heavy_drops(&state, 104) == 1);
    state = ready(1);
    assert(heavy_drops(&state, 104) == 2);
    state = ready(2);
    assert(heavy_drops(&state, 104) == 3);
    state = ready(3);
    assert(heavy_drops(&state, 104) == -1);

    state = ready(0);
    for (int i = 0; i < 12; i++) {
        AdaptiveSample sample = ordinary(104 + i * 2);
        sample.drops = i * 2; /* Below both the absolute and percentage floor. */
        assert(adaptive_sample(&state, &sample) == -1);
    }
    state = ready(0);
    for (int i = 0; i < 12; i++) {
        AdaptiveSample sample = ordinary(104 + i * 2);
        sample.fps = 120;
        sample.drops = i * 6; /* More than three frames, but less than five percent. */
        assert(adaptive_sample(&state, &sample) == -1);
    }
}

static void exclusion_guards(void)
{
    /* Every guard must suppress an otherwise immediate software fallback. */
    for (int guard = 0; guard < 16; guard++) {
        AdaptiveState state = ready(0);
        AdaptiveSample sample = ordinary(104);
        sample.h264 = false;
        sample.software_decoder = true;
        switch (guard) {
        case 0:
            sample.position_known = false;
            break;
        case 1:
            sample.duration_known = false;
            break;
        case 2:
            sample.seekable = false;
            break;
        case 3:
            sample.paused = true;
            break;
        case 4:
            sample.buffering = true;
            break;
        case 5:
            sample.seeking = true;
            break;
        case 6:
            sample.eof = true;
            break;
        case 7:
            sample.speed = 1.5;
            break;
        case 8:
            sample.same_target = false;
            break;
        case 9:
            sample.height = 0;
            break;
        case 10:
            sample.position = NAN;
            break;
        case 11:
            sample.duration = INFINITY;
            break;
        case 12:
            sample.duration = 0;
            break;
        case 13:
            sample.speed = NAN;
            break;
        case 14:
            sample.now = NAN;
            break;
        case 15:
            sample.position = -1;
            break;
        }
        assert(adaptive_sample(&state, &sample) == -1);
    }
    for (int mode = 0; mode < 3; mode++) {
        AdaptiveState state = ready(0);
        if (mode == 0)
            state.automatic = false; /* Custom and every explicit quality mode. */
        if (mode == 1)
            state.online = false;
        if (mode == 2)
            adaptive_ended(&state);
        assert(heavy_drops(&state, 104) == -1);
        assert(!adaptive_begin_reload(&state, 1, NAN, false));
    }
}

static void discontinuities_reset_evidence(void)
{
    for (int discontinuity = 0; discontinuity < 7; discontinuity++) {
        AdaptiveState state = ready(0);
        for (int i = 0; i < 4; i++) {
            AdaptiveSample sample = ordinary(104 + i * 2);
            sample.drops = i * 10;
            assert(adaptive_sample(&state, &sample) == -1);
        }
        assert(state.bad_seconds == 6);
        AdaptiveSample sample = ordinary(112);
        sample.drops = 40;
        switch (discontinuity) {
        case 0:
            sample.paused = true;
            break;
        case 1:
            sample.position = 50;
            break;
        case 2:
            sample.position = 10;
            break;
        case 3:
            sample.drops = 0;
            break;
        case 4:
            sample.now = 118;
            break;
        case 5:
            sample.fps = 0;
            break;
        case 6:
            sample.buffering = true;
            break;
        }
        assert(adaptive_sample(&state, &sample) == -1);
        assert(state.bad_seconds == 0);
    }
    AdaptiveState state = ready(0);
    adaptive_seek(&state, 108);
    AdaptiveSample sample = ordinary(111.99);
    sample.software_decoder = true;
    sample.h264 = false;
    assert(adaptive_sample(&state, &sample) == -1);
    sample.now = 112;
    assert(adaptive_sample(&state, &sample) == 1);
}

static void reload_preserves_position_and_pause(void)
{
    AdaptiveState state = ready(0);
    AdaptiveLoad load = adaptive_on_load(&state, true);
    assert(load.format && load.stage == 0 && !load.resume);
    assert(adaptive_begin_reload(&state, 1, 73.125, true));
    assert(!adaptive_begin_reload(&state, 2, 0, false));
    AdaptiveSample sample = ordinary(110);
    assert(adaptive_sample(&state, &sample) == -1);
    adaptive_ended(&state);
    load = adaptive_on_load(&state, true);
    assert(load.format && load.stage == 1 && load.resume);
    assert(load.position == 73.125 && load.paused);
    adaptive_resume_applied(&state);
    assert(!adaptive_on_load(&state, true).resume);
    adaptive_loaded(&state, 120);
    assert(!state.changing && !state.previous_valid && state.stage == 1);
    assert(!adaptive_begin_reload(&state, 1, 0, false));
    assert(adaptive_begin_reload(&state, 2, 80, false));
    adaptive_cancel_reload(&state, 1);
    assert(state.stage == 1 && !state.resume_pending && !state.changing);
    assert(adaptive_begin_reload(&state, 2, 80, false));
    load = adaptive_on_load(&state, false);
    assert(!load.format && !load.resume && !state.resume_pending);
    assert(!adaptive_on_load(&state, true).resume);
    state.automatic = false;
    assert(!adaptive_on_load(&state, true).format);
    state.automatic = true;
    state.online = false;
    assert(!adaptive_on_load(&state, true).format);
}

int main(void)
{
    screen_limits();
    confirmed_decoder_and_limits();
    sustained_frame_loss();
    exclusion_guards();
    discontinuities_reset_evidence();
    reload_preserves_position_and_pause();
    puts("Adaptive playback: screen limits and 5 state-machine scenarios passed.");
    return 0;
}
