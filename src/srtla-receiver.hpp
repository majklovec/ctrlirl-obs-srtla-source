#pragma once

#include <cstdint>
#include <memory>

extern "C" {
#include "ring_buffer.h"
}

namespace srtla_embed {

// In-process SRTLA receiver built from the vendored irlserver/srtla sources.
// It accepts bonded SRTLA links on a UDP port and forwards the reassembled SRT
// payload either to an output ring buffer (preferred: no internal SRT socket)
// or, for backward compatibility, to an SRT listener on the given port.
class EmbeddedSrtlaReceiver {
   public:
    EmbeddedSrtlaReceiver();
    ~EmbeddedSrtlaReceiver();

    EmbeddedSrtlaReceiver(const EmbeddedSrtlaReceiver&) = delete;
    EmbeddedSrtlaReceiver& operator=(const EmbeddedSrtlaReceiver&) = delete;

    // Start with output routed into `output_buffer`. `srt_port` is ignored
    // when `output_buffer` is non-NULL.
    bool start(uint16_t srtla_port, uint16_t srt_port, ring_buffer_t *output_buffer = nullptr);
    void stop();
    bool running() const;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace srtla_embed
