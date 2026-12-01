#ifndef YTI_ADAPTIVE_H
#define YTI_ADAPTIVE_H

#include <stdbool.h>

/* The policy has no mpv or inbox dependency. Only the adapter reads player
 * properties and reloads media; this state never changes watch history. */
typedef struct {
    double now, position, duration, speed, fps, drops;
    int height;
    bool same_target, position_known, duration_known, seekable;
    bool paused, buffering, seeking, eof, software_decoder, h264;
} AdaptiveSample;

typedef struct {
    bool automatic, online, formats[4];
    unsigned stage;
    bool loaded, changing, previous_valid, resume_pending;
    double loaded_at, last_seek, previous_time, previous_drops, previous_position;
    double bad_seconds, resume_position;
    bool resume_paused;
} AdaptiveState;

typedef struct {
    bool format, resume;
    unsigned stage;
    double position;
    bool paused;
} AdaptiveLoad;

int adaptive_screen_limit(int height);
int adaptive_screen_fps(int refresh_mhz);
void adaptive_init(AdaptiveState *state, bool automatic, bool online, unsigned stage,
                   const bool formats[4]);
void adaptive_loaded(AdaptiveState *state, double now);
void adaptive_ended(AdaptiveState *state);
void adaptive_seek(AdaptiveState *state, double now);
/* Returns the proposed lower stage, or -1. Reload starts only after the caller
 * accepts the proposal, so failed mpv commands cannot silently advance it. */
int adaptive_sample(AdaptiveState *state, const AdaptiveSample *sample);
bool adaptive_begin_reload(AdaptiveState *state, unsigned stage, double position, bool paused);
void adaptive_cancel_reload(AdaptiveState *state, unsigned previous_stage);
AdaptiveLoad adaptive_on_load(AdaptiveState *state, bool same_target);
void adaptive_resume_applied(AdaptiveState *state);

#endif
