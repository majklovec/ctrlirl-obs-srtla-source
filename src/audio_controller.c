#include "audio_controller.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* PI controller parameters per spec §10.8 */
#define MAX_RATE_CHANGE_PCT    5.0    /* catch-up speed limit */
#define MAX_BUILD_RATE_PCT     2.0    /* slow-down limit */
#define INTEGRAL_GAIN          0.1    /* slow steady-state removal */
#define PROPORTIONAL_GAIN      0.8
#define ANTI_WINDUP_THRESHOLD  0.5
#define SLEW_RATE_MS           500.0  /* smooth rate changes over 500 ms */
#define PTS_GAP_SMOOTH_MS      70.0   /* interpolate gaps < 70 ms */
#define PTS_GAP_SILENCE_MS     2000.0 /* insert silence for 70-2000 ms gaps */
#define AUDIO_ERROR_THRESHOLD  10     /* flush after 10 consecutive errors */

struct audio_controller {
    /* Settings */
    double target_buffer_ms;
    double catchup_speed_pct;
    
    /* Controller state */
    double current_playback_rate;
    double target_playback_rate;
    double last_rate_change_time_ms;
    
    /* PI controller */
    double last_buffer_error;
    double integral_term;
    
    /* Keyframe gating */
    int primed;
    
    /* Error tracking */
    int consecutive_audio_errors;
    
    /* PTS tracking */
    int64_t last_pts_ns;
    int64_t audio_offset_ns;
    
    /* Statistics */
    pthread_mutex_t lock;
};

audio_controller_t *audio_controller_create(double target_buffer_ms, double catchup_speed_pct)
{
    audio_controller_t *ac = calloc(1, sizeof(*ac));
    if (!ac) return NULL;
    
    ac->target_buffer_ms = target_buffer_ms;
    ac->catchup_speed_pct = catchup_speed_pct > MAX_RATE_CHANGE_PCT ? MAX_RATE_CHANGE_PCT : catchup_speed_pct;
    ac->current_playback_rate = 1.0;
    ac->target_playback_rate = 1.0;
    ac->last_rate_change_time_ms = 0;
    ac->last_buffer_error = 0;
    ac->integral_term = 0;
    ac->primed = 0;
    ac->consecutive_audio_errors = 0;
    ac->last_pts_ns = 0;
    ac->audio_offset_ns = 0;
    pthread_mutex_init(&ac->lock, NULL);
    
    return ac;
}

/* Slew-rate limit the playback rate across SLEW_RATE_MS for inaudible changes */
static double apply_slew_rate(audio_controller_t *ac, double target_rate, double now_ms)
{
    if (ac->last_rate_change_time_ms == 0) {
        ac->last_rate_change_time_ms = now_ms;
        return target_rate;
    }
    
    double elapsed = now_ms - ac->last_rate_change_time_ms;
    if (elapsed >= SLEW_RATE_MS) {
        ac->current_playback_rate = target_rate;
        ac->last_rate_change_time_ms = now_ms;
        return ac->current_playback_rate;
    }
    
    /* Linear interpolation toward target */
    double progress = elapsed / SLEW_RATE_MS;
    double step = (target_rate - ac->current_playback_rate) * progress;
    ac->current_playback_rate += step;
    ac->last_rate_change_time_ms = now_ms;
    
    return ac->current_playback_rate;
}

double audio_controller_update(audio_controller_t *ac, int64_t buffer_occupancy_ms, int64_t pts_delta_ms)
{
    pthread_mutex_lock(&ac->lock);
    
    double now_ms = (double)(buffer_occupancy_ms + pts_delta_ms); /* simplified timestamp */
    
    /* PI controller: error = target - actual */
    double error = ac->target_buffer_ms - (double)buffer_occupancy_ms;
    
    /* Proportional term */
    double p_term = PROPORTIONAL_GAIN * error;
    
    /* Integral term with anti-windup */
    ac->integral_term += INTEGRAL_GAIN * error;
    if (fabs(ac->integral_term) > ANTI_WINDUP_THRESHOLD * ac->catchup_speed_pct) {
        /* Clamp integral when saturated */
        ac->integral_term = (error > 0) ? ANTI_WINDUP_THRESHOLD * ac->catchup_speed_pct
                                        : -ANTI_WINDUP_THRESHOLD * ac->catchup_speed_pct;
    }
    
    /* Target rate: 1.0 +/- adjustments */
    double rate_adj = p_term + ac->integral_term;
    double target_rate = 1.0 + (rate_adj / 100.0);
    
    /* Asymmetric clamping: can build (slow) down to -2%, drain up to +5% */
    if (target_rate < 1.0 && target_rate < 1.0 - MAX_BUILD_RATE_PCT / 100.0)
        target_rate = 1.0 - MAX_BUILD_RATE_PCT / 100.0;
    if (target_rate > 1.0 && target_rate > 1.0 + ac->catchup_speed_pct / 100.0)
        target_rate = 1.0 + ac->catchup_speed_pct / 100.0;
    
    /* Apply slew rate for smoothness */
    double final_rate = apply_slew_rate(ac, target_rate, now_ms);
    
    ac->last_buffer_error = error;
    
    pthread_mutex_unlock(&ac->lock);
    return final_rate;
}

void audio_controller_mark_keyframe(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    ac->primed = 1;
    pthread_mutex_unlock(&ac->lock);
}

int audio_controller_mark_audio_error(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    ac->consecutive_audio_errors++;
    int should_flush = (ac->consecutive_audio_errors >= AUDIO_ERROR_THRESHOLD);
    if (should_flush)
        ac->consecutive_audio_errors = 0;
    pthread_mutex_unlock(&ac->lock);
    return should_flush;
}

void audio_controller_reset_pts(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    ac->last_pts_ns = 0;
    pthread_mutex_unlock(&ac->lock);
}

void audio_controller_get_stats(audio_controller_t *ac, audio_controller_stats_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&ac->lock);
    out->target_buffer_ms = ac->target_buffer_ms;
    out->catchup_speed_pct = ac->catchup_speed_pct;
    out->current_playback_rate = ac->current_playback_rate;
    out->last_buffer_error = ac->last_buffer_error;
    out->integral_term = ac->integral_term;
    out->primed = ac->primed;
    out->consecutive_errors = ac->consecutive_audio_errors;
    out->last_pts_ns = ac->last_pts_ns;
    out->audio_offset_ns = ac->audio_offset_ns;
    pthread_mutex_unlock(&ac->lock);
}

int audio_controller_is_primed(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    int primed = ac->primed;
    pthread_mutex_unlock(&ac->lock);
    return primed;
}

double audio_controller_get_rate(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    double rate = ac->current_playback_rate;
    pthread_mutex_unlock(&ac->lock);
    return rate;
}

void audio_controller_set_target(audio_controller_t *ac, double target_buffer_ms, double catchup_speed_pct)
{
    pthread_mutex_lock(&ac->lock);
    ac->target_buffer_ms = target_buffer_ms;
    ac->catchup_speed_pct = catchup_speed_pct > MAX_RATE_CHANGE_PCT ? MAX_RATE_CHANGE_PCT : catchup_speed_pct;
    /* PI controller will walk to new target; do not reset integral */
    pthread_mutex_unlock(&ac->lock);
}

int64_t audio_controller_get_offset(audio_controller_t *ac)
{
    pthread_mutex_lock(&ac->lock);
    int64_t offset = ac->audio_offset_ns;
    pthread_mutex_unlock(&ac->lock);
    return offset;
}

void audio_controller_destroy(audio_controller_t *ac)
{
    if (!ac) return;
    pthread_mutex_destroy(&ac->lock);
    free(ac);
}