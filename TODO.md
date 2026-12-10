# Handoff Document: In-Memory Buffer Pipeline for `obs-srtla-input-plugin`

**To:** Implementing AI Agent
**From:** Design review session
**Status:** Design complete. Ready for implementation.
**Target repository:** `https://github.com/majklovec/obs-srtla-input-plugin`
**Reference repository (context only — do NOT modify):** `https://github.com/irlserver/obs-irl-source` (and `https://github.com/irlserver/srtla`)

---

## 1. TL;DR

Refactor `obs-srtla-input-plugin` to remove the internal loopback SRT listener entirely. The reassembled SRT payload from `srtla_rec` is written **directly into a thread-safe in-memory ring buffer**. The plugin's existing FFmpeg demuxer reads from that buffer via a custom `AVIOContext`, pinned to `mpegts`. The public SRTLA UDP listener is **unchanged**. No second UDP port. No second SRT session. No OBS `ffmpeg_source` — the plugin's own libavformat instance remains the consumer.

The audio pipeline, PTS repair, decoder recovery, keyframe gating, and lip-sync logic **must** match the robustness behavior established by `obs-irl-source` for SRT ingest. These are hard requirements (§10).

**Net effect:** one UDP port (the public SRTLA one) instead of two; no internal SRT socket; the stream survives decoder stalls, network glitches, PTS jumps, and bitrate starvation without tearing down the receiver.

---

## 2. Context the implementer needs

### 2.1 Current pipeline (the problem)

Per the plugin's README, the current pipeline is:

```
srtla sender(s)  --SRTLA/UDP-->  [public SRTLA listener in plugin]
                                        |
                                   srtla_rec reassembles SRT payload
                                        |
                                   libsrt listener on 127.0.0.1:<ephemeral port>
                                        |
                                   FFmpeg opens srt://127.0.0.1:<port>, demuxes MPEG-TS
                                        |
                                   decode thread → OBS frames
```

Problems:

- A **second UDP port** is created on loopback (ephemeral, chosen by the OS) for the internal SRT session.
- A full SRT handshake, ARQ, and latency buffer happen **on loopback** inside the same process — pointless overhead, extra jitter, extra failure surface.
- The ephemeral port is nondeterministic in deployment, firewalling, and troubleshooting.

### 2.2 Reference: `obs-irl-source`

`irlserver/obs-irl-source` is a reference implementation of robust SRT ingest into OBS. It is **not** to be copied wholesale and it is **not** to be linked. Its **behavior** — specifically its audio pipeline, PTS repair, decoder recovery, keyframe gating, and A/V sync logic — is the standard this plugin must meet. §10 of this document distills those principles into requirements.

**Do not** implement the provider protocol, OAuth, `providers.json`, ingest discovery, or URL resolution from that repo. That work is explicitly out of scope and has been rejected by the user.

### 2.3 `srtla_rec`

The plugin embeds `srtla_rec` (from `irlserver/srtla`, vendored or as a submodule — verify path per §14). Its job: terminate the SRT handshake for each SRTLA sender, reassemble ordered SRT payload, and forward that payload to a downstream SRT listener configured by `--srt_hostname` / `--srt_port` (or the in-process equivalent).

**Locate the exact forwarding call site** (a `srt_sendmsg` or `srt_send` in the reassembly output path). That is the **only** hot-path edit required in `srtla_rec`.

---

## 3. Feature definition

> Replace the "forward reassembled SRT payload to a local SRT listener" step with "write reassembled SRT payload into a shared in-memory ring buffer." Feed the plugin's FFmpeg demuxer from that ring buffer via a custom `AVIOContext`, pinned to `mpegts`. Remove the local `srt_create_socket` / `srt_bind` / `srt_listen` / `srt_accept` code path entirely. Leave the public SRTLA UDP listener, SRT termination inside `srtla_rec`, and the OBS source lifecycle otherwise intact. Match `obs-irl-source`'s audio/robustness behavior.

---

## 4. Hard constraints (non-negotiable)

1. **No internal SRT socket.** No `srt_create_socket`, `srt_bind`, `srt_listen`, `srt_accept`, or `srt_connect` for the plugin's own loopback SRT session. The socket that used to exist between `srtla_rec` and the local FFmpeg must not exist.
2. **No ephemeral UDP port.** No `bind(..., port=0)`, no `getsockname` to discover an OS-assigned port, no port passed from `srtla_rec` to FFmpeg.
3. **Public SRTLA UDP listener unchanged.** Same port, same protocol, same behavior for senders.
4. **No caller mode.** Do not replace the internal listener with an outgoing `srt_connect`.
5. **No OBS `ffmpeg_source` / OBS media source.** The plugin continues to use its own libavformat instance.
6. **No provider / OAuth / ingest-resolver code.** Do not add `providers.json`, PKCE, loopback OAuth, token storage, or URL resolution.
7. **No wire-protocol changes.** SRTLA senders and SRT semantics are unchanged. This is an internal data-path refactor plus an audio/robustness alignment.
8. **Audio behavior must match `obs-irl-source`.** See §10. This is not optional.

---

## 5. Non-goals

- Do not add a "buffer mode" setting. The buffer pipeline is the only mode after this change.
- Do not refactor the OBS source create/update/destroy signatures.
- Do not change the plugin's public name, ID, or existing settings keys.
- Do not add new build dependencies beyond what the plugin already links (libavformat, libavcodec, libavutil, libswresample if not already present, libsrt for `srtla_rec`).
- Do not add unit tests for FFmpeg internals or libsrt. Test the ring buffer, the lifecycle, and the audio controller.

---

## 6. Architecture

### Before

```
srtla sender(s)
      │ SRTLA/UDP (public port)
      ▼
┌──────────────────────────────────────────────────────┐
│  plugin process                                      │
│                                                      │
│  srtla_rec  ──── srt_sendmsg ───►  libsrt listener   │
│  (SRT term.)                       127.0.0.1:eph     │
│                                          │           │
│                                          ▼           │
│                                    FFmpeg (client)   │
│                                    srt://127.0.0.1:eph
└──────────────────────────────────────────────────────┘
```

### After

```
srtla sender(s)
      │ SRTLA/UDP (public port, unchanged)
      ▼
┌──────────────────────────────────────────────────────┐
│  plugin process                                      │
│                                                      │
│  srtla_rec  ── ring_buffer_write ──►  ring buffer    │
│  (SRT term.)                              │          │
│                                           ▼          │
│                                    FFmpeg AVIO       │
│                                    (mpegts from      │
│                                     ring buffer)     │
│                                           │          │
│                                           ▼          │
│                                    Demux + decode    │
│                                    + audio controller│
│                                    (§10)             │
└──────────────────────────────────────────────────────┘
```

No second UDP socket. No second SRT session. Loopback SRT gone. Audio/robustness logic now lives alongside the demuxer.

---

## 7. File-level change plan

| File                                               | Action     | Purpose                                                                    |
| -------------------------------------------------- | ---------- | -------------------------------------------------------------------------- |
| `src/ring_buffer.h`, `src/ring_buffer.c`           | **create** | Thread-safe, non-blocking, drop-oldest, TS-aligned byte buffer             |
| `src/ingest_pipeline.h`, `src/ingest_pipeline.c`   | **create** | Owns ring buffer, `AVFormatContext`, decode/demux thread, audio controller |
| `src/audio_controller.h`, `src/audio_controller.c` | **create** | PI controller, PTS repair, catch-up, silence fill (§10)                    |
| `src/srtla_source.c` (or equivalent)               | **modify** | Use `ingest_pipeline` instead of listener+FFmpeg(srt://) pair              |
| `deps/srtla/srtla_rec.{h,c}` (verify path)         | **modify** | Add `output_buffer` option; branch the forward hot-path                    |
| `CMakeLists.txt`                                   | **modify** | Add new `.c` files                                                         |
| `data/locale/en-US.ini`                            | **modify** | Add `TargetLatency`, `CatchUpSpeed`, `BufferDrops` strings                 |

If `srtla_rec` is a git submodule, **vendor it** into the plugin tree for this task. Do not modify the upstream submodule reference.

---

## 8. Implementation — Ring buffer

### 8.1 `src/ring_buffer.h`

```c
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
```

### 8.2 `src/ring_buffer.c`

Implement exactly as specified below. The three properties marked **CRITICAL** are the failure modes this design exists to prevent — do not "improve" them.

```c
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
```

---

## 9. Implementation — Receiver change (`srtla_rec`)

### 9.1 Options struct

```c
struct srtla_rec_opts {
    const char    *srt_hostname;      /* ignored when output_buffer != NULL */
    int            srt_port;          /* ignored when output_buffer != NULL */
    ring_buffer_t *output_buffer;     /* NEW — if set, skip libsrt entirely */
};
```

### 9.2 Init path

When `output_buffer != NULL`:

- Skip `srt_create_socket`, `srt_bind`, `srt_listen`, `srt_accept`.
- Keep SRTLA UDP listener, SRT handshake, ACK/NAK, reassembly unchanged.

When `output_buffer == NULL`: existing behavior, unchanged.

### 9.3 Forward hot-path

```c
if (s->opts.output_buffer) {
    ring_buffer_write(s->opts.output_buffer, payload, payload_len);
} else {
    int rc = srt_sendmsg(s->srt_sock, payload, payload_len, -1, 1);
    /* existing error handling unchanged */
}
```

That is the entire receiver change.

---

## 10. Implementation — Audio & robustness (from `obs-irl-source`)

This section is **mandatory**. The pipeline is not done until every requirement is satisfied and tested.

### 10.1 Philosophy

Optimize for what viewers **hear and see**, not for packet preservation.

- **Audio must never sound jittery, metallic, glitchy, or artifacty.** Short silence beats audible corruption.
- **Audio content is never skipped** once playback begins. A backlog is drained by speeding up playback, not by dropping packets.
- **Video cadence stays smooth.** Damaged frames beat freezes; avoid gray/blank frames and decoder reset storms.

### 10.2 Target buffer & catch-up

- **Target Buffer setting**, default **120 ms**, range **20 ms – 8000 ms**. This sizes the ring buffer and defines the jitter cushion.
- **Catch-Up Speed setting**, default **5%**, range **0% – 20%**. Maximum playback speed increase used to drain backlog.
- Buffer size formula (replace any magic numbers):
    ```c
    size_t buffer_bytes = (bitrate_kbps * target_latency_ms / 8) * 2; /* 2x headroom */
    if (buffer_bytes < 512 * 1024)      buffer_bytes = 512 * 1024;
    if (buffer_bytes > 8 * 1024 * 1024) buffer_bytes = 8 * 1024 * 1024;
    buffer_bytes = (buffer_bytes / TS_PACKET_SIZE) * TS_PACKET_SIZE;
    ```
- Default `bitrate_kbps` if unknown: 8000.

### 10.3 Timestamp discipline

- **`samples_per_sec` submitted to OBS never changes during playback.** Changing it forces OBS to destroy and recreate its resampler with no crossfade, causing a click. Apply speed changes internally with `swresample`, keeping the submitted rate constant.
- **Source timestamps must be contiguous.** The pump must always emit real audio or shaped concealment silence, keeping a fixed lead ahead of the wall clock. If the source runs dry, OBS inserts a tick of silence plus a time-shifted splice (audible crackle). Emit silence to prevent that.

### 10.4 PTS repair tiers

Apply these tiers in the audio path, in order:

1. **Gap < 70 ms (non-frame-sized):** smooth by interpolating the timestamp.
2. **Gap between 70 ms and 2000 ms:** insert shaped silence so the timeline stays continuous.
3. **Gap > 2000 ms:** full timing reset — flush the audio decoder, reset the audio timestamp anchor, re-prime from the next available audio frame.

The 70 ms and 2000 ms thresholds are fixed (they match libobs). Do not make them configurable.

### 10.5 Decoder recovery

- **Repeated audio decode errors** (threshold: 10 consecutive) → `avcodec_flush_buffers` on the **audio codec context only**, reset audio PTS state, log at `LOG_WARNING`, continue.
- **The video decoder is never flushed.** Flushing empties the reference picture buffer; neither H.264 nor HEVC produces a real picture until the next keyframe, turning a few damaged frames into a full GOP of gray.

### 10.6 Keyframe gating

- At the packet level, before feeding the decoder: track a `primed` flag per stream.
- If not primed, drop all non-key video packets **and** all audio packets.
- Set `primed = true` on the first video keyframe. From that point, feed normally.
- On reconnect (new SRT stream, `discontinuities` change > 0), reset `primed = false`.

This prevents the "blocky mess" at join and avoids warming up the audio decoder on garbage.

### 10.7 Video PTS mapping for lip sync

- After decoding, when submitting video frames to OBS, adjust the video PTS by the current **audio playout offset** (the lead/lag between the audio pump position and the wall clock). If audio is being held back by a cushion, video is delayed by the same amount.
- Recompute this offset on every audio-pump tick, not on every video frame — it changes slowly.

### 10.8 Buffer regulation — asymmetric PI controller

Implement in `audio_controller.c`:

- **Error signal:** `e = target_buffer_ms - actual_buffer_ms` (positive = buffer too full, need to drain).
- **Proportional gain:** responds to fast deviations. Clamped to **±5%** playback rate change.
- **Integral gain:** slowly removes steady-state error from a sender whose media clock drifts from wall clock. Clamped to **±1%** additional rate change.
- **Asymmetric behavior:** the controller uses a different ramp for **building** versus **draining**:
    - Building (buffer too empty): ramp down to **-2%** playback rate.
    - Draining (buffer too full): ramp up to **+5%** playback rate.
- **Anti-windup:** clamp the integral term when the rate is saturated.
- **Slew-rate limit:** rate changes are smoothed across ~500 ms so they are inaudible.

The controller output feeds `swresample`'s `swr_set_compensation` or equivalent. It **never** changes `samples_per_sec`.

### 10.9 Silence insertion

- When the buffer is empty and the stream is primed, emit **shaped concealment silence** — not digital zero — so the transition to real audio is seamless. Match the format of the last real audio frame (channels, sample format, sample rate).
- Silence is emitted at the normal `samples_per_sec` rate.
- Silence emission does **not** advance the source `PTS` anchor; it advances the playout clock only.

### 10.10 Live settings changes

When `Target Buffer` or `Catch-Up Speed` changes at runtime:

- Do not jump the buffer size. Do not seek. Do not flush.
- Let the PI controller walk the buffer occupancy to the new target at the existing rate limits.
- If the new target is smaller than current occupancy, drain at up to `Catch-Up Speed`.
- If the new target is larger, the buffer fills naturally as playback slows.

This means a live change is always audible-free.

---

## 11. Implementation — Pipeline glue

### 11.1 `src/ingest_pipeline.h`

```c
#pragma once
#include "ring_buffer.h"
#include <libavformat/avformat.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdint.h>

typedef enum {
    ST_IDLE = 0,
    ST_STARTING,
    ST_RUNNING,
    ST_STOPPING
} pipeline_state_t;

typedef struct {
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
} ingest_pipeline_t;

int  pipeline_start(ingest_pipeline_t *p, int bitrate_kbps, int target_latency_ms);
void pipeline_stop (ingest_pipeline_t *p);   /* idempotent */
```

### 11.2 `AVIOContext` setup

```c
#include <libavutil/error.h>
#include <libavutil/time.h>

#define AVIO_BUF_SIZE (64 * 1024)
#define READ_TIMEOUT  (100)         /* ms */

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

static int64_t avio_seek(void *o, int64_t off, int whence)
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
                                           p, avio_read_packet, NULL, avio_seek);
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
```

FFmpeg 5.0+ returns `const AVInputFormat *` from `av_find_input_format`. For older versions, drop the `const`.

### 11.3 Lifecycle — order is the whole game

```c
static int pipeline_start(ingest_pipeline_t *p, int bitrate_kbps, int target_latency_ms)
{
    if (atomic_load(&p->state) != ST_IDLE) return -1;
    atomic_store(&p->state, ST_STARTING);

    size_t bytes = compute_buffer_bytes(bitrate_kbps, target_latency_ms);
    p->rb = ring_buffer_create(bytes, 1);
    if (!p->rb) goto fail;

    p->fmt = open_buffer_input(p);
    if (!p->fmt) goto fail;

    atomic_store(&p->demux_stop, 0);
    atomic_store(&p->demux_abort, 0);
    if (pthread_create(&p->demux_thread, NULL, demux_thread, p) != 0) goto fail;
    p->demux_thread_valid = 1;

    p->rec = srtla_rec_start_with_buffer(p->rb);   /* wire the receiver here */
    if (!p->rec) goto fail;

    atomic_store(&p->state, ST_RUNNING);
    return 0;

fail:
    pipeline_stop(p);
    return -1;
}

/* Idempotent. */
static void pipeline_stop(ingest_pipeline_t *p)
{
    int prev = atomic_exchange(&p->state, ST_STOPPING);
    if (prev == ST_STOPPING || prev == ST_IDLE) return;

    /* 1. Stop producer first — no more writes. */
    if (p->rec) { srtla_rec_stop(p->rec); p->rec = NULL; }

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

    atomic_store(&p->state, ST_IDLE);
}
```

Do not reorder steps 1–5. Each step depends on the previous.

### 11.4 Demux thread

```c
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
        handle_packet(p, pkt);

        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return NULL;
}
```

### 11.5 Observability

- Log ring-buffer stats at most once every 10 s. Never per-packet.
- Expose `BufferDrops` as a read-only text property.
- When `drop_events > 0`, log at `LOG_WARNING`. Otherwise no per-tick log.

---

## 12. Robustness requirements (test assertions, not wishes)

| #   | Requirement                             | Test                                                                                                  |
| --- | --------------------------------------- | ----------------------------------------------------------------------------------------------------- |
| R1  | `ring_buffer_write` never blocks        | Block demux thread 5 s; write at full rate; no call takes >1 ms                                       |
| R2  | Drop is TS-aligned                      | `evict_oldest_locked` uses `TS_PACKET_SIZE`; forced-drop stream continues with valid 188-byte packets |
| R3  | Shutdown < 200 ms                       | 100 iterations of stop-from-full-buffer                                                               |
| R4  | Open bounded ≤ 1 s                      | `pipeline_start` with no data → `avformat_open_input` returns within 1 s                              |
| R5  | Buffer sized from latency               | 100 ms vs 5000 ms setting produce different buffer capacities                                         |
| R6  | Transient demux errors do not tear down | Inject 200 ms starvation → source stays `ST_RUNNING`                                                  |
| R7  | Persistent errors rebuild decoder only  | Inject garbage → `decoder_needs_rebuild == 1`, `rec` still running, buffer still allocated            |
| R8  | Stop is idempotent                      | Second `pipeline_stop` is a no-op                                                                     |
| R9  | No leaks                                | 100 start/stop cycles, valgrind/ASan clean, `lsof` shows only public SRTLA UDP                        |
| R10 | Audio buffer regulation is inaudible    | See T14–T19                                                                                           |
| R11 | Video decoder never flushed             | Grep `avcodec_flush_buffers` — only on audio context                                                  |

---

## 13. Testing matrix

Every row must pass before acceptance.

| #   | Scenario                              | Expected                                                                |
| --- | ------------------------------------- | ----------------------------------------------------------------------- |
| T1  | Sender before source                  | Open succeeds once data arrives; no crash                               |
| T2  | Source before sender                  | `EAGAIN` loop; source shows "starting"; no teardown                     |
| T3  | Decoder paused 5 s                    | Buffer fills, TS-aligned drops, resumes on unpause                      |
| T4  | Network drops mid-stream              | Receiver stops writing; decoder waits; resumes                          |
| T5  | Sender disconnects cleanly            | Decoder loops on `EAGAIN`; source stays running                         |
| T6  | OBS shutdown active stream            | Stop < 200 ms                                                           |
| T7  | `update()` identical settings         | No-op or clean restart                                                  |
| T8  | `update()` 10× in 1 s                 | No leak, no crash                                                       |
| T9  | Two sources in one scene              | Independent, no cross-talk                                              |
| T10 | 30-min soak @ 8 Mbps, jitter          | `drop_events == 0`; latency stable ±20%                                 |
| T11 | `kill -9`, restart                    | Clean start, no orphan resources                                        |
| T12 | Tiny buffer + high bitrate            | `overruns > 0`; recovers on next keyframe                               |
| T13 | ASan + TSan full matrix               | Clean                                                                   |
| T14 | Simulated 5 s stall then recovery     | Audio resumes without skip; drains at ≤5% speed-up; no permanent glitch |
| T15 | Injected PTS jump                     | < 70 ms smoothed; 70 ms – 2 s silence-filled; > 2 s reset               |
| T16 | Repeated audio decode errors          | Audio decoder flushed after 10; video untouched; stream continues       |
| T17 | Join mid-stream                       | No audio or video until first video keyframe                            |
| T18 | Target Buffer 120→500 ms live         | Walks at ≤5%; no audible seam; no samples lost                          |
| T19 | 30-min soak with 200 ms jitter spikes | `underruns ≈ 0`; no crackle; A/V sync maintained                        |

---

## 14. Acceptance criteria

All must be true:

- [ ] `lsof -p <obs_pid> | grep UDP` shows only the public SRTLA port while running.
- [ ] `grep -rn 'srt_bind\|srt_listen\|srt_accept\|srt_connect' src/` — no hits except the disabled legacy branch of `srtla_rec`.
- [ ] `grep -rn 'srt://127.0.0.1' src/` — no hits.
- [ ] `grep -rn 'providers.json\|openid\|code_challenge\|authorization_endpoint' src/` — no hits.
- [ ] `grep -rn 'obs_source_media\|ffmpeg_source' src/` — no hits.
- [ ] `grep -rn 'avcodec_flush_buffers' src/` — only on the audio context.
- [ ] All T1–T19 pass.
- [ ] ASan + TSan builds clean.
- [ ] `Target Latency`, `Catch-Up Speed`, `Buffer Drops` appear in source properties.
- [ ] Throttled logging confirmed (≤1 stats line per 10 s under heavy drops).
- [ ] `samples_per_sec` submitted to OBS is constant across a 30-min soak (instrument and verify).

---

## 15. Known limits (document in PR, do not fix)

1. **SRT on the wire is unchanged.** SRTLA is a bonding layer over SRT; the change eliminates SRT **between plugin components**, not SRT as a transport.
2. **Public SRTLA UDP socket still has an OS-assigned source port.** That is the listener, unchanged by this task.
3. **Drops are permanent** until the next keyframe. Mitigated by `Target Latency` sizing.
4. **`av_read_frame` on `mpegts` is not perfectly cancel-safe** in every FFmpeg version. The interrupt callback plus 100 ms read timeout bounds it.
5. **No seeking.** Live ingest cannot seek.
6. **Audio silence insertion is audible on very large gaps** (> 2 s triggers reset per §10.4). This is correct — a permanent fast-forward is worse than a reset.

---

## 16. Assumptions the implementer must verify before coding

**Do not skip.** Each assumption, if wrong, invalidates part of the plan.

1. **`srtla_rec` location.** Find path (`deps/srtla/`, `src/srtla/`, submodule, or elsewhere). Vendor it into the tree for this task if it is a submodule — do not modify the upstream ref.
2. **Forward hot-path.** Find the exact `srt_sendmsg` / `srt_send` in the reassembly output path. Should be exactly one. If multiple, list them and stop for review.
3. **FFmpeg version.** Check `libavformat` major. Adjust `av_find_input_format` const-cast.
4. **Payload format.** Confirm reassembled payload is MPEG-TS (`0x47` every 188 bytes). If not, replace `"mpegts"` with the correct demuxer.
5. **Build system.** Confirm `CMakeLists.txt` vs `Makefile`, and where source files are listed.
6. **Settings key names.** Default to `target_latency_ms`, `catch_up_speed_pct`, `buffer_drops_display` unless the plugin already has a naming convention.
7. **Multiple senders per group.** Confirm `srtla_rec` allows multiple SRTLA senders to feed one SRT stream (this is SRTLA's purpose). If it groups by sender, buffer per sender — but verify before deviating.

If 1, 2, 4, or 7 cannot be confirmed, **stop and ask**.

---

## 17. Suggested commit sequence

1. **`feat(ring_buffer): non-blocking TS-aligned byte buffer`** — new files + unit tests for create/write/read/drop/stop/oversize.
2. **`refactor(srtla_rec): output_buffer option; skip libsrt when set`** — receiver change only; NULL path unchanged.
3. **`feat(pipeline): AVIOContext-backed FFmpeg input from ring buffer`** — new files; `EAGAIN`/`AVERROR_EXIT` discipline.
4. **`feat(audio): PI controller, PTS repair, catch-up, silence fill`** — new files; §10 fully implemented.
5. **`refactor(source): route SRTLA payload through ring buffer to FFmpeg`** — the commit that removes the internal SRT socket.
6. **`feat(settings): target_latency_ms, catch_up_speed, buffer_drops`** — user-facing properties + locale.
7. **`chore(observability): throttled stats + BufferDrops`**.

Each commit builds and passes the subset of tests relevant to it. Do not squash — the reviewer needs the receiver change isolated from the plugin and audio changes.

---

## 18. PR title

> Replace the plugin's internal loopback SRT listener with an in-memory ring buffer feeding the existing FFmpeg demuxer via `AVIOContext`, aligned with `obs-irl-source`'s audio and robustness behavior — eliminating one UDP port and one SRT session without touching the public SRTLA path.

---

## 19. One-page mental model for the implementer

- **Producer** (`srtla_rec`) writes to the ring buffer. **Never blocks.**
- **Consumer** (demux thread) reads from the ring buffer. **Blocks up to 100 ms; returns `EAGAIN` on empty, `AVERROR_EXIT` on stop.**
- **Demux thread** gates keyframes, feeds the audio controller (§10), decodes, submits to OBS.
- **Audio controller** owns `swresample`, silence fill, PTS repair, PI regulation. **Never** changes `samples_per_sec`.
- **Video decoder** is never flushed. **Audio decoder** flushed after 10 consecutive errors.
- **Shutdown order:** stop producer → wake consumer → join → free FFmpeg → free buffer. **Always.** Idempotent.
- **Buffer size** = bitrate × target latency × 2, clamped, TS-aligned.
- **No second UDP port. No second SRT session. Public SRTLA path untouched. No OBS media source. No provider/OAuth.**

That is the entire feature.
