#include "ring_buffer.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

struct ring_buffer {
    uint8_t  *buf;
    size_t    cap;
    size_t    head, tail, used;

    pthread_mutex_t lock;
    pthread_cond_t  not_empty;

    atomic_int       stop;
    ring_buffer_stats_t stats;
};

ring_buffer_t *ring_buffer_create(size_t capacity, int ts_aligned)
{
    (void)ts_aligned;
    ring_buffer_t *rb = calloc(1, sizeof(*rb));
    if (!rb) return NULL;
    rb->buf = malloc(capacity);
    if (!rb->buf) { free(rb); return NULL; }
    rb->cap = capacity;
    pthread_mutex_init(&rb->lock, NULL);
    pthread_cond_init(&rb->not_empty, NULL);
    atomic_init(&rb->stop, 0);
    return rb;
}

/* CRITICAL: eviction must be TS-aligned so the demuxer never loses sync. */
static void evict_oldest_locked(ring_buffer_t *rb, size_t need)
{
    size_t drop = need > rb->used ? rb->used : need;
    drop = ((drop + TS_PACKET_SIZE - 1) / TS_PACKET_SIZE) * TS_PACKET_SIZE;
    if (drop > rb->used) drop = rb->used;
    rb->tail  = (rb->tail + drop) % rb->cap;
    rb->used -= drop;
    rb->stats.bytes_dropped   += drop;
    rb->stats.drop_events     += 1;
    rb->stats.discontinuities += 1;
}

/* CRITICAL: must never block. Back-pressure would stall the SRT ACK path. */
size_t ring_buffer_write(ring_buffer_t *rb, const void *data, size_t n)
{
    if (n == 0) return 0;

    if (n > rb->cap) {
        const uint8_t *src = (const uint8_t *)data + (n - rb->cap);
        pthread_mutex_lock(&rb->lock);
        rb->stats.overruns        += 1;
        rb->stats.discontinuities += 1;
        rb->stats.bytes_dropped   += n - rb->cap;
        rb->head = 0; rb->tail = 0; rb->used = 0;
        memcpy(rb->buf, src, rb->cap);
        rb->head = rb->cap % rb->cap;
        rb->used = rb->cap;
        rb->stats.bytes_written  += rb->cap;
        pthread_cond_signal(&rb->not_empty);
        pthread_mutex_unlock(&rb->lock);
        return rb->cap;
    }

    pthread_mutex_lock(&rb->lock);
    if (rb->used + n > rb->cap)
        evict_oldest_locked(rb, rb->used + n - rb->cap);

    size_t first = rb->cap - rb->head;
    size_t chunk = (n < first) ? n : first;
    memcpy(rb->buf + rb->head, data, chunk);
    if (chunk < n)
        memcpy(rb->buf, (const uint8_t *)data + chunk, n - chunk);
    rb->head = (rb->head + n) % rb->cap;
    rb->used += n;
    rb->stats.bytes_written += n;

    pthread_cond_signal(&rb->not_empty);
    pthread_mutex_unlock(&rb->lock);
    return n;
}

size_t ring_buffer_read(ring_buffer_t *rb, void *out, size_t n, int timeout_ms)
{
    uint8_t *p = out;
    size_t got = 0;

    pthread_mutex_lock(&rb->lock);
    while (got == 0) {
        if (atomic_load(&rb->stop)) break;

        if (rb->used == 0) {
            if (timeout_ms > 0) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec  += timeout_ms / 1000;
                ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&rb->not_empty, &rb->lock, &ts);
            } else {
                pthread_cond_wait(&rb->not_empty, &rb->lock);
            }
            continue;
        }

        size_t avail = rb->cap - rb->tail;
        size_t chunk = (rb->used < n) ? rb->used : n;
        if (chunk > avail) chunk = avail;
        memcpy(p, rb->buf + rb->tail, chunk);
        rb->tail = (rb->tail + chunk) % rb->cap;
        rb->used -= chunk;
        got += chunk;
    }
    pthread_mutex_unlock(&rb->lock);
    return got;
}

int ring_buffer_stop_requested(ring_buffer_t *rb)
{
    return atomic_load(&rb->stop);
}

void ring_buffer_request_stop(ring_buffer_t *rb)
{
    pthread_mutex_lock(&rb->lock);
    atomic_store(&rb->stop, 1);
    pthread_cond_broadcast(&rb->not_empty);
    pthread_mutex_unlock(&rb->lock);
}

void ring_buffer_clear_stop(ring_buffer_t *rb)
{
    pthread_mutex_lock(&rb->lock);
    atomic_store(&rb->stop, 0);
    pthread_mutex_unlock(&rb->lock);
}

void ring_buffer_get_stats(ring_buffer_t *rb, ring_buffer_stats_t *out)
{
    pthread_mutex_lock(&rb->lock);
    *out = rb->stats;
    pthread_mutex_unlock(&rb->lock);
}

void ring_buffer_destroy(ring_buffer_t *rb)
{
    if (!rb) return;
    pthread_mutex_destroy(&rb->lock);
    pthread_cond_destroy(&rb->not_empty);
    free(rb->buf);
    free(rb);
}