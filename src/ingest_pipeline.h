#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque pipeline handle for C++ consumers */
typedef struct ingest_pipeline ingest_pipeline_t;

/* Decoded-frame callbacks. `frame` is an AVFrame* valid only during the call
 * (the pipeline unrefs it afterwards). `pts_ns` is mapped onto the wall
 * clock; video and audio share one origin so the consumer keeps A/V sync. */
typedef void (*pipeline_video_cb)(void *opaque, const void *frame, uint64_t pts_ns,
                                  int is_keyframe);
typedef void (*pipeline_audio_cb)(void *opaque, const void *frame, uint64_t pts_ns);

/* Create and start a pipeline with the given bitrate and target latency.
 * Returns NULL on failure. */
ingest_pipeline_t *ingest_pipeline_create(int bitrate_kbps, int target_latency_ms);

/* Register decoded-frame output callbacks. Call before the sender starts;
 * the demux thread skips output when a callback is NULL. */
void ingest_pipeline_set_callbacks(ingest_pipeline_t *p, void *opaque,
                                   pipeline_video_cb video_cb,
                                   pipeline_audio_cb audio_cb);

/* Stop and free all pipeline resources. Idempotent. */
void ingest_pipeline_destroy(ingest_pipeline_t *p);

/* Get the ring buffer used by the pipeline (for feeding from SRTLA receiver).
 * Returns NULL if pipeline not created. */
void *ingest_pipeline_get_ring_buffer(ingest_pipeline_t *p);

#ifdef __cplusplus
}
#endif