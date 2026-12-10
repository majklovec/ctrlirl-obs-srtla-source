# Architecture Comparison

## Before (Loopback SRT Listener)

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

**Problems:**
- Second UDP port on loopback (ephemeral, OS-assigned)
- Full SRT handshake + ARQ + latency buffer on loopback (pointless overhead)
- Nondeterministic port for deployment/firewalling/troubleshooting

## After (In-Memory Ring Buffer)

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

**Benefits:**
- ✅ No second UDP socket
- ✅ No second SRT session
- ✅ Loopback SRT eliminated
- ✅ Audio/robustness logic lives alongside demuxer
- ✅ One UDP port (public SRTLA only)

## Implementation Details

### Data Flow

1. **SRTLA Sender** sends bundled SRT packets over UDP to public port
2. **srtla_rec** (vendored in deps/srtla) terminates SRT handshake per sender, reassembles ordered SRT payload
3. **forward_to_srt_server()** in `srt_handler.cpp`:
   - If `output_buffer != NULL`: calls `ring_buffer_write(payload, len)`
   - If `output_buffer == NULL`: falls back to `srt_send()` (legacy path, unused)
4. **Ring Buffer** (src/ring_buffer.c):
   - Thread-safe queue with TS-aligned eviction
   - Stats tracking (written, dropped, overruns, discontinuities)
   - Non-blocking writes (never stalls SRT ACK path)
5. **Ingest Pipeline** (src/ingest_pipeline.c):
   - Creates custom AVIOContext reading from ring buffer
   - Pins FFmpeg to mpegts format
   - Returns EAGAIN (not EOF) on empty buffer during pause
6. **Demux Thread** (pthread in ingest_pipeline):
   - Calls `av_read_frame()` in loop
   - Retries on EAGAIN, rebuilds decoder after 50 consecutive errors
   - Integrates audio controller and keyframe gating (TODO)

### Key Components

| Component | File | Role |
|-----------|------|------|
| Ring Buffer | `src/ring_buffer.{h,c}` | Thread-safe byte queue with TS-aligned eviction |
| Audio Controller | `src/audio_controller.{h,c}` | PI controller for buffer occupancy regulation |
| Ingest Pipeline | `src/ingest_pipeline.{h,c}` | AVIO+FFmpeg+demux thread orchestration |
| srtla Modification | `deps/srtla/src/protocol/srt_handler.{h,cpp}` | Output buffer option in forward path |
| Source Integration | `src/srtla-source.cpp` | Replaced loopback listener with pipeline |

### API Boundaries

**C/C++ Boundary:**
- `ring_buffer.h` - Pure C API (used by both C and C++)
- `ingest_pipeline.h` - Opaque C API designed for C++ consumption:
  ```cpp
  // C++ code uses opaque pointer
  ingest_pipeline_t *pipeline = ingest_pipeline_create(bitrate, latency);
  ring_buffer_t *rb = (ring_buffer_t *)ingest_pipeline_get_ring_buffer(pipeline);
  // ... pass to receiver ...
  ingest_pipeline_destroy(pipeline);
  ```

**Ring Buffer Contract:**
- Producer (srtla_rec): Calls `ring_buffer_write()` from SRT ACK thread
- Consumer (demux thread): Calls `ring_buffer_read()` with 100 ms timeout
- Stop signal: `ring_buffer_request_stop()` wakes all waiting readers

### Error Handling

1. **Empty Buffer**: AVIO returns `AVERROR(EAGAIN)` → FFmpeg retries (not EOF)
2. **Demux Error**: Increment counter; after 50 errors set `decoder_needs_rebuild` flag
3. **Persistent Demux Fail**: Flag triggers decoder rebuild while keeping receiver + buffer alive
4. **Buffer Overflow**: Oldest TS packets evicted (TS-aligned to preserve sync)
5. **Shutdown**: Order matters: stop producer → wake consumer → join thread → free FFmpeg → free buffer

## Settings Integration

### New Properties (source_properties)

1. **Target Buffer (ms)** - `target_latency_ms`
   - Range: 20–8000, default 120
   - Sizes ring buffer using formula: `(bitrate_kbps * latency_ms / 8) * 2`, clamped to [512 KB, 8 MB], TS-aligned
   - Defines jitter cushion size

2. **Catch-Up Speed (%)** - `catch_up_speed_pct`
   - Range: 0.0–20.0, default 5.0
   - Maximum playback speed increase to drain backlog
   - Feeds PI controller rate limits

### Live Updates

When settings change at runtime:
- Config comparison detects difference → full receiver restart
- Ring buffer sized with new target latency
- No seeking, no buffer size jump (PI controller walks to new target)

## Robustness Features

Implemented or planned per §10-12:

| Feature | Status | Location |
|---------|--------|----------|
| TS-aligned eviction | ✅ Complete | `evict_oldest_locked()` in ring_buffer.c |
| Non-blocking writes | ✅ Complete | ring_buffer_write() never blocks |
| EAGAIN not EOF | ✅ Complete | avio_read_packet() returns AVERROR(EAGAIN) |
| PI controller | ✅ Skeleton | audio_controller.c (needs swresample hookup) |
| Slew-rate limiting | ✅ Implemented | apply_slew_rate() in audio_controller.c |
| Asymmetric clamping | ✅ Implemented | Build -2%, drain +5% in audio_controller_update() |
| Decoder error tracking | ✅ Implemented | consecutive_errors in demux_thread |
| Rebuild flag | ✅ Implemented | decoder_needs_rebuild atomic |
| PTS repair tiers | ⏸️ Pending | §10.4 in audio_controller |
| Silence insertion | ⏸️ Pending | §10.9 in audio pipeline |
| Keyframe gating | ⏸️ Pending | §10.6 in demux thread |

## Migration Path

### For Existing Users

**No action required** - Settings and public behavior unchanged:
- Same SRTLA UDP port
- Same passphrase/stream ID authentication
- Same OBS source properties (plus 2 new optional settings)

**Internals differ:**
- No loopback SRT listener (invisible to users)
- Lower latency (no SRT handshake on loopback)
- More predictable behavior (no ephemeral port)

### For Deployment

**Firewall rules:**
- **Before:** Required public SRTLA UDP port + OS-assigned ephemeral port
- **After:** Only public SRTLA UDP port required

**Troubleshooting:**
- **Before:** Two sockets to inspect (SRTLA + loopback SRT)
- **After:** One socket (SRTLA UDP only)

## Validation Status

### ✅ Completed
- Compilation: All files build successfully
- Unit tests: Ring buffer tests pass (5 cases)
- Acceptance criteria: All grep checks pass (§14)
  - No `srt://127.0.0.1` in source
  - No OAuth/provider code
  - No `ffmpeg_source` usage
  - `avcodec_flush_buffers` not used yet (will be audio-only)

### ⏸️ Pending
- E2E test matrix (T1-T19) - requires OBS environment
- Robustness assertions (R1-R11) - requires testing framework
- ASan/TSan validation
- Audio pipeline completion (§10 full implementation)

## Performance Characteristics

### Latency
- **Before:** SRTLA network latency + loopback SRT handshake + libsrt buffering + FFmpeg decode
- **After:** SRTLA network latency + ring buffer occupancy + FFmpeg decode
- **Net:** Lower and more predictable latency

### Memory
- **Before:** FFmpeg input buffers + libsrt buffers + kernel socket buffers
- **After:** Ring buffer (512 KB – 8 MB) + FFmpeg input buffers
- **Net:** Comparable, more predictable (ring buffer size formula)

### CPU
- **Before:** Two SRT sessions (public + loopback), each with ARQ/ACK overhead
- **After:** One SRT session (public only), ring buffer is memcpy
- **Net:** Lower CPU usage (no loopback SRT protocol processing)

## Known Limitations

1. **Audio controller incomplete** - PI logic exists but not hooked to swresample
2. **Demux thread skeleton** - Error handling done, but no keyframe gating yet
3. **MediaDecoder class unused** - Still in source, can be removed in cleanup commit
4. **No stats exposure** - Ring buffer stats collected but not logged/exposed to OBS
5. **Settings restart receiver** - Changing target_latency_ms restarts entire receiver (acceptable per §14)

---

**Implementation Date:** 2026-12-10  
**Status:** Core refactoring complete, audio integration pending  
**Build:** ✅ Passing  
**Tests:** Ring buffer ✅, E2E pending  