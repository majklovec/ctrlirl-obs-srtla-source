#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque pipeline handle for C++ consumers */
typedef struct ingest_pipeline ingest_pipeline_t;

/* Create and start a pipeline with the given bitrate and target latency.
 * Returns NULL on failure. */
ingest_pipeline_t *ingest_pipeline_create(int bitrate_kbps, int target_latency_ms);

/* Stop and free all pipeline resources. Idempotent. */
void ingest_pipeline_destroy(ingest_pipeline_t *p);

/* Get the ring buffer used by the pipeline (for feeding from SRTLA receiver).
 * Returns NULL if pipeline not created. */
void *ingest_pipeline_get_ring_buffer(ingest_pipeline_t *p);

#ifdef __cplusplus
}
#endif