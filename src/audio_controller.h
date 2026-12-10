#pragma once
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>

typedef struct audio_controller audio_controller_t;

typedef struct {
    int64_t  pts_ns;           /* presentation timestamp in nanoseconds */
    int      is_keyframe;      /* 1 if video keyframe */
    uint8_t *data;             /* audio samples (if audio) */
    size_t   size;             /* audio samples count */
} audio_frame_hint_t;

typedef struct {
    double target_buffer_ms;
    double catchup_speed_pct;
    double current_playback_rate;
    double last_buffer_error;
    double integral_term;
    int    primed;             /* 1 after first video keyframe */
    int    consecutive_errors; /* audio decode errors */
    int64_t last_pts_ns;
    int64_t audio_offset_ns;   /* lead/lag between audio pump and wall clock */
} audio_controller_stats_t;

/* Create an audio controller with target buffer and catchup speed settings */
audio_controller_t *audio_controller_create(double target_buffer_ms, double catchup_speed_pct);

/* Update controller state; returns suggested playback rate multiplier (1.0 = normal) */
double audio_controller_update(audio_controller_t *ac, int64_t buffer_occupancy_ms, int64_t pts_delta_ms);

/* Signal that a video keyframe was seen (enables primed flag) */
void audio_controller_mark_keyframe(audio_controller_t *ac);

/* Signal decoder error; returns 1 if controller requests audio flush */
int audio_controller_mark_audio_error(audio_controller_t *ac);

/* Reset after flush */
void audio_controller_reset_pts(audio_controller_t *ac);

/* Get current statistics */
void audio_controller_get_stats(audio_controller_t *ac, audio_controller_stats_t *out);

/* Check if primed (waiting for first keyframe) */
int audio_controller_is_primed(audio_controller_t *ac);

/* Get current playback rate */
double audio_controller_get_rate(audio_controller_t *ac);

/* Update target settings without resetting internal state */
void audio_controller_set_target(audio_controller_t *ac, double target_buffer_ms, double catchup_speed_pct);

/* Get audio playout offset for video PTS adjustment */
int64_t audio_controller_get_offset(audio_controller_t *ac);

void audio_controller_destroy(audio_controller_t *ac);