#include "ingest_pipeline.h"
#include "ring_buffer.h"
#include "audio_controller.h"
#include <libavformat/avformat.h>
#include <libavcodec/codec_id.h>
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

    /* decoders, owned and only touched by the demux thread */
    AVCodecContext  *video_dec;
    AVCodecContext  *audio_dec;
    int              video_index;
    int              audio_index;

    /* decoded-frame output */
    void            *cb_opaque;
    pipeline_video_cb video_cb;
    pipeline_audio_cb audio_cb;

    /* §10.6 keyframe gating: drop everything until the first video keyframe */
    int              primed;

    /* timestamp mapping: first frame's media PTS becomes the wall clock
     * capture time, so both streams share one origin. */
    int              origin_set;
    int64_t          media_origin_ns;
    int64_t          clock_origin_ns;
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

/* Find the best stream for a media type and open its decoder. Returns the
 * stream index, or a negative AVERROR on failure. */
static int open_decoder(AVFormatContext *fmt, enum AVMediaType type, AVCodecContext **out_dec)
{
    const AVCodec *codec = NULL;
    int index = av_find_best_stream(fmt, type, -1, -1, &codec, 0);
    if (index < 0)
        return index;

    const AVCodecParameters *params = fmt->streams[index]->codecpar;
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    if (!dec)
        return AVERROR(ENOMEM);
    if (avcodec_parameters_to_context(dec, params) < 0) {
        avcodec_free_context(&dec);
        return AVERROR(EINVAL);
    }
    int ret = avcodec_open2(dec, codec, NULL);
    if (ret < 0) {
        avcodec_free_context(&dec);
        return ret;
    }
    *out_dec = dec;
    return index;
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
    AVFrame *frame = av_frame_alloc();
    int consecutive_demux_errors = 0;
    int consecutive_audio_errors = 0;

    while (!atomic_load(&p->demux_stop)) {
        int r = av_read_frame(p->fmt, pkt);

        if (r == AVERROR(EAGAIN)) { av_packet_unref(pkt); continue; }
        if (r == AVERROR_EXIT)    { av_packet_unref(pkt); break; }

        if (r < 0) {
            av_packet_unref(pkt);
            if (++consecutive_demux_errors > 50) {
                blog(LOG_WARNING, "[srtla] demux persistent error: %s — rebuilding decoder",
                     av_err2str(r));
                atomic_store(&p->decoder_needs_rebuild, 1);
                break;   /* receiver + buffer stay alive */
            }
            av_usleep(100 * 1000);
            continue;
        }
        consecutive_demux_errors = 0;

        /* §10.6 keyframe gating: drop all packets until first video keyframe */
        if (!p->primed) {
            if (p->video_index >= 0 && pkt->stream_index == p->video_index &&
                (pkt->flags & AV_PKT_FLAG_KEY)) {
                p->primed = 1;
            } else {
                av_packet_unref(pkt);
                continue;
            }
        }

        /* Decode and output */
        if (pkt->stream_index == p->video_index && p->video_dec) {
            int ret = avcodec_send_packet(p->video_dec, pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                /* Video decode error; do NOT flush video decoder per §10.5 */
            } else {
                while (ret >= 0) {
                    ret = avcodec_receive_frame(p->video_dec, frame);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                        break;
                    if (ret < 0)
                        break;
                    if (p->video_cb) {
                        uint64_t pts_ns = 0;
                        if (!p->origin_set && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            p->origin_set = 1;
                            p->media_origin_ns = av_rescale_q(frame->best_effort_timestamp,
                                                              p->fmt->streams[p->video_index]->time_base,
                                                              (AVRational){1, 1000000000});
                            p->clock_origin_ns = (int64_t)av_gettime();
                        }
                        if (p->origin_set && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            int64_t media_ns = av_rescale_q(frame->best_effort_timestamp,
                                                            p->fmt->streams[p->video_index]->time_base,
                                                            (AVRational){1, 1000000000});
                            pts_ns = (uint64_t)(p->clock_origin_ns + (media_ns - p->media_origin_ns));
                        }
                        p->video_cb(p->cb_opaque, frame, pts_ns, frame->flags & AV_FRAME_FLAG_KEY);
                    }
                    av_frame_unref(frame);
                }
            }
        } else if (pkt->stream_index == p->audio_index && p->audio_dec) {
            int ret = avcodec_send_packet(p->audio_dec, pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                consecutive_audio_errors++;
                /* §10.5: flush audio decoder after 10 consecutive errors */
                if (consecutive_audio_errors >= 10) {
                    blog(LOG_WARNING, "[srtla] audio decoder: flushing after %d consecutive errors",
                         consecutive_audio_errors);
                    avcodec_flush_buffers(p->audio_dec);
                    consecutive_audio_errors = 0;
                }
            } else {
                consecutive_audio_errors = 0;
                while (ret >= 0) {
                    ret = avcodec_receive_frame(p->audio_dec, frame);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                        break;
                    if (ret < 0)
                        break;
                    if (p->audio_cb) {
                        uint64_t pts_ns = 0;
                        if (!p->origin_set && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            p->origin_set = 1;
                            int aidx = p->audio_index >= 0 ? p->audio_index : 0;
                            p->media_origin_ns = av_rescale_q(frame->best_effort_timestamp,
                                                              p->fmt->streams[aidx]->time_base,
                                                              (AVRational){1, 1000000000});
                            p->clock_origin_ns = (int64_t)av_gettime();
                        }
                        if (p->origin_set && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            int aidx = p->audio_index >= 0 ? p->audio_index : 0;
                            int64_t media_ns = av_rescale_q(frame->best_effort_timestamp,
                                                            p->fmt->streams[aidx]->time_base,
                                                            (AVRational){1, 1000000000});
                            pts_ns = (uint64_t)(p->clock_origin_ns + (media_ns - p->media_origin_ns));
                        }
                        p->audio_cb(p->cb_opaque, frame, pts_ns);
                    }
                    av_frame_unref(frame);
                }
            }
        }

        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    av_frame_free(&frame);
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
    if (p->video_dec) { avcodec_free_context(&p->video_dec); }
    if (p->audio_dec) { avcodec_free_context(&p->audio_dec); }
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

    /* Open decoders for video and audio streams (optional; at least one must
     * be present). Failures are logged but do not abort the pipeline. */
    int vret = open_decoder(p->fmt, AVMEDIA_TYPE_VIDEO, &p->video_dec);
    if (vret >= 0) {
        p->video_index = vret;
        const AVCodecParameters *par = p->fmt->streams[vret]->codecpar;
        blog(LOG_INFO, "[srtla] video stream: %dx%d", par->width, par->height);
    } else {
        p->video_index = -1;
        blog(LOG_WARNING, "[srtla] no decodable video stream");
    }

    int aret = open_decoder(p->fmt, AVMEDIA_TYPE_AUDIO, &p->audio_dec);
    if (aret >= 0) {
        p->audio_index = aret;
        const AVCodecParameters *par = p->fmt->streams[aret]->codecpar;
        blog(LOG_INFO, "[srtla] audio stream: %d Hz, %d channels",
             par->sample_rate, par->ch_layout.nb_channels);
    } else {
        p->audio_index = -1;
        blog(LOG_WARNING, "[srtla] no decodable audio stream");
    }

    if (p->video_index < 0 && p->audio_index < 0) {
        blog(LOG_ERROR, "[srtla] stream has no supported audio or video");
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

void ingest_pipeline_set_callbacks(ingest_pipeline_t *p, void *opaque,
                                   pipeline_video_cb video_cb,
                                   pipeline_audio_cb audio_cb)
{
    if (!p) return;
    p->cb_opaque = opaque;
    p->video_cb = video_cb;
    p->audio_cb = audio_cb;
}

void *ingest_pipeline_get_ring_buffer(ingest_pipeline_t *p)
{
    return p ? (void *)p->rb : NULL;
}