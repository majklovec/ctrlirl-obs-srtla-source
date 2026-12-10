#include "ingest_pipeline.h"
#include "ring_buffer.h"
#include "audio_controller.h"
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/time.h>
#include <obs-module.h>
#include <stdatomic.h>
#include <pthread.h>
#include <string.h>

#define AVIO_BUF_SIZE (64 * 1024)
#define READ_TIMEOUT  (100)         /* ms */

typedef enum {
    ST_IDLE = 0,
    ST_STARTING,
    ST_RUNNING,
    ST_STOPPING
} pipeline_state_t;

struct ingest_pipeline {
    ring_buffer_t   *rb;

    AVFormatContext *fmt;
    pthread_t        demux_thread;
    int              demux_thread_valid;
    atomic_int       demux_stop;
    atomic_int       demux_abort;
    atomic_int       decoder_needs_rebuild;

    void            *rec;              /* opaque srtla_rec handle */
    atomic_int       state;
    uint64_t         last_stats_log_ns;

    /* audio controller state lives here; see audio_controller.h */
    void            *audio;
};

static int avio_read_packet(void *opaque, uint8_t *buf, int buf_size)
{
    ingest_pipeline_t *p = opaque;
    size_t n = ring_buffer_read(p->rb, buf, (size_t)buf_size, READ_TIMEOUT);
    if (n > 0) return (int)n;

    if (ring_buffer_stop_requested(p->rb) || atomic_load(&p->demux_abort))
        return AVERROR_EXIT;

    /* CRITICAL: EAGAIN, not 0. Returning 0 signals EOF and tears down the
     * demuxer. EAGAIN makes FFmpeg retry. */
    return AVERROR(EAGAIN);
}

static int64_t pipeline_avio_seek(void *o, int64_t off, int whence)
{
    (void)o; (void)off; (void)whence;
    return AVERROR(ENOSYS);
}

static int avio_interrupt(void *opaque)
{
    ingest_pipeline_t *p = opaque;
    return ring_buffer_stop_requested(p->rb) || atomic_load(&p->demux_abort);
}

static AVFormatContext *open_buffer_input(ingest_pipeline_t *p)
{
    uint8_t *iobuf = av_malloc(AVIO_BUF_SIZE);
    if (!iobuf) return NULL;

    AVIOContext *avio = avio_alloc_context(iobuf, AVIO_BUF_SIZE, 0,
                                           p, avio_read_packet, NULL, pipeline_avio_seek);
    if (!avio) { av_free(iobuf); return NULL; }

    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) { avio_context_free(&avio); return NULL; }

    fmt->pb      = avio;
    fmt->flags  |= AVFMT_FLAG_CUSTOM_IO;
    fmt->interrupt_callback.callback = avio_interrupt;
    fmt->interrupt_callback.opaque   = p;
    fmt->probesize                   = 256 * 1024;
    fmt->max_analyze_duration        = AV_TIME_BASE;  /* 1 s */

    const AVInputFormat *in_fmt = av_find_input_format("mpegts");
    if (!in_fmt) { avformat_free_context(fmt); return NULL; }

    if (avformat_open_input(&fmt, NULL, in_fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return NULL;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return NULL;
    }
    return fmt;
}

/* Size buffer from target latency per §10.2 */
static size_t compute_buffer_bytes(int bitrate_kbps, int target_latency_ms)
{
    if (bitrate_kbps <= 0) bitrate_kbps = 8000;
    if (target_latency_ms <= 0) target_latency_ms = 120;
    
    size_t buffer_bytes = (bitrate_kbps * target_latency_ms / 8) * 2; /* 2x headroom */
    if (buffer_bytes < 512 * 1024)      buffer_bytes = 512 * 1024;
    if (buffer_bytes > 8 * 1024 * 1024) buffer_bytes = 8 * 1024 * 1024;
    buffer_bytes = (buffer_bytes / TS_PACKET_SIZE) * TS_PACKET_SIZE;
    return buffer_bytes;
}

static void *demux_thread(void *arg)
{
    ingest_pipeline_t *p = arg;
    AVPacket *pkt = av_packet_alloc();
    int consecutive_errors = 0;

    while (!atomic_load(&p->demux_stop)) {
        int r = av_read_frame(p->fmt, pkt);

        if (r == AVERROR(EAGAIN)) { av_packet_unref(pkt); continue; }
        if (r == AVERROR_EXIT)    { av_packet_unref(pkt); break; }

        if (r < 0) {
            av_packet_unref(pkt);
            if (++consecutive_errors > 50) {
                blog(LOG_WARNING, "[srtla] demux persistent error: %s — rebuilding decoder",
                     av_err2str(r));
                atomic_store(&p->decoder_needs_rebuild, 1);
                break;   /* receiver + buffer stay alive */
            }
            av_usleep(100 * 1000);
            continue;
        }
        consecutive_errors = 0;

        /* Keyframe gating, audio controller, decode, submit to OBS — see §10. */
        /* TODO: Call handle_packet when implemented */

        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return NULL;
}

static void pipeline_stop(ingest_pipeline_t *p)
{
    if (!p) return;
    
    int prev = atomic_exchange(&p->state, ST_STOPPING);
    if (prev == ST_STOPPING || prev == ST_IDLE) return;

    /* 1. Stop producer first — no more writes. */
    /* TODO: if (p->rec) { srtla_rec_stop(p->rec); p->rec = NULL; } */

    /* 2. Wake consumer. */
    if (p->rb) ring_buffer_request_stop(p->rb);

    /* 3. Join consumer. */
    if (p->demux_thread_valid) {
        atomic_store(&p->demux_stop, 1);
        pthread_join(p->demux_thread, NULL);
        p->demux_thread_valid = 0;
    }

    /* 4. FFmpeg freed only after its reader thread is gone. */
    if (p->fmt) { avformat_close_input(&p->fmt); p->fmt = NULL; }

    /* 5. Buffer freed only after both producer and consumer are gone. */
    if (p->rb) { ring_buffer_destroy(p->rb); p->rb = NULL; }

    if (p->audio) {
        audio_controller_destroy((audio_controller_t *)p->audio);
        p->audio = NULL;
    }

    atomic_store(&p->state, ST_IDLE);
}

ingest_pipeline_t *ingest_pipeline_create(int bitrate_kbps, int target_latency_ms)
{
    ingest_pipeline_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    
    atomic_store(&p->state, ST_IDLE);

    size_t bytes = compute_buffer_bytes(bitrate_kbps, target_latency_ms);
    p->rb = ring_buffer_create(bytes, 1);
    if (!p->rb) { free(p); return NULL; }

    atomic_store(&p->state, ST_STARTING);

    p->fmt = open_buffer_input(p);
    if (!p->fmt) {
        pipeline_stop(p);
        free(p);
        return NULL;
    }

    atomic_store(&p->demux_stop, 0);
    atomic_store(&p->demux_abort, 0);
    if (pthread_create(&p->demux_thread, NULL, demux_thread, p) != 0) {
        pipeline_stop(p);
        free(p);
        return NULL;
    }
    p->demux_thread_valid = 1;

    /* TODO: Wire receiver with ring buffer via srtla_rec_start_with_buffer(p->rb) */
    p->rec = NULL;

    /* Initialize audio controller */
    p->audio = audio_controller_create((double)target_latency_ms, 5.0);
    if (!p->audio) {
        pipeline_stop(p);
        free(p);
        return NULL;
    }

    atomic_store(&p->state, ST_RUNNING);
    return p;
}

void ingest_pipeline_destroy(ingest_pipeline_t *p)
{
    if (!p) return;
    pipeline_stop(p);
    free(p);
}

void *ingest_pipeline_get_ring_buffer(ingest_pipeline_t *p)
{
    return p ? (void *)p->rb : NULL;
}