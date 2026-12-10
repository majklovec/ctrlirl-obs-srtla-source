#pragma once

#include <srtla_platform.h>

#include "../connection/connection_registry.h"
#include "../metrics/prometheus.h"
#include "../utils/auth_rate_limiter.h"
#include "../utils/network_utils.h"

extern "C" {
#include <ring_buffer.h>
}

namespace srtla::protocol {

class SRTHandler {
public:
    SRTHandler(int srtla_socket,
               const struct sockaddr_storage &srt_addr,
               int epoll_fd,
               connection::ConnectionRegistry &registry,
               utils::AuthRateLimiter &rate_limiter,
               ring_buffer_t *output_buffer = nullptr);

    void handle_srt_data(connection::ConnectionGroupPtr group);
    bool forward_to_srt_server(connection::ConnectionGroupPtr group, const char *buffer, int length);

private:
    bool ensure_group_socket(connection::ConnectionGroupPtr group);
    // reason labels the srtla_groups_removed_total counter for this teardown.
    void remove_group(connection::ConnectionGroupPtr group,
                      metrics::Counter reason = metrics::GROUPS_REMOVED_SRT_ERROR);

    int srtla_socket_;
    struct sockaddr_storage srt_addr_ {};
    int epoll_fd_;
    connection::ConnectionRegistry &registry_;
    utils::AuthRateLimiter &rate_limiter_;
    ring_buffer_t *output_buffer_;  // NEW: if set, write here instead of srt_send
};

} // namespace srtla::protocol
