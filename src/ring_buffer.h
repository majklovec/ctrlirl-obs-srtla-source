#pragma once
#include <stddef.h>
#include <stdint.h>

#define TS_PACKET_SIZE 188

typedef struct ring_buffer ring_buffer_t;

typedef struct {
    uint64_t bytes_written;
    uint64_t bytes_dropped;
    uint64_t drop_events;
    uint64_t overruns;
    uint64_t discontinuities;
} ring_buffer_stats_t;

ring_buffer_t *ring_buffer_create(size_t capacity, int ts_aligned);

/* Non-blocking. Returns bytes accepted (== n unless n > cap, in which case
 * only the tail is retained). Evicts oldest, TS-aligned, on overflow. */
size_t ring_buffer_write(ring_buffer_t *rb, const void *data, size_t n);

/* Blocks until >=1 byte available, stop is requested, or timeout_ms elapses.
 * Returns bytes read (0 on timeout or stopping). */
size_t ring_buffer_read(ring_buffer_t *rb, void *out, size_t n, int timeout_ms);

int  ring_buffer_stop_requested(ring_buffer_t *rb);
void ring_buffer_request_stop(ring_buffer_t *rb);
void ring_buffer_clear_stop(ring_buffer_t *rb);
void ring_buffer_get_stats(ring_buffer_t *rb, ring_buffer_stats_t *out);
void ring_buffer_destroy(ring_buffer_t *rb);