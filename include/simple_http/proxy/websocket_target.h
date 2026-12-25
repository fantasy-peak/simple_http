#pragma once

// Backend selector for the byte-transparent WebSocket reverse proxy.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include "simple_http/client/byte_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/resolve.h"
#include "simple_http/http/request.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

struct WebSocketReverseProxyTarget {
    std::string host;
    std::uint16_t port{0};
    std::string rewrite_path;
    bool tls{false};
    bool preserve_host{true};
    std::string host_header;
    bool preserve_inbound_forwarding{false};
    bool verify_peer{true};
    std::string ca_file;
    std::string certificate_chain_file;
    std::string private_key_file;
    Headers headers;
    // Runs before the tunnel is opened; false answers 403. Applied in addition
    // to the default same-origin Origin check.
    std::function<bool(const Request &)> guard;
    ResolveFn resolve;
    using DialContext =
        std::function<capy::task<Result<ClientByteStream>>(std::string_view network, std::string_view address)>;
    DialContext dial_context;
    // Per-request upstream request-target (path + query). Empty rewrite_path
    // means "use the frontend path as-is".
    std::function<std::string(const Request &)> rewrite_target;
    std::chrono::milliseconds connect_timeout{10000};
    std::chrono::milliseconds tls_handshake_timeout{10000};
    // Maximum response-header bytes accepted from the backend (0 disables).
    std::size_t max_response_header_bytes{64 * 1024};
    // Absolute budget for the TLS handshake, upgrade request write, response
    // head and the refusal body read after TCP connect (<= 0 disables it).
    std::chrono::milliseconds handshake_timeout{10000};
    // Tunnel-wide inactivity budget (any traffic in either direction resets
    // it; <= 0 disables it).
    std::chrono::milliseconds idle_timeout{120000};
    // Optional notification once the downstream upgrade response is committed.
    std::function<void(std::string_view protocol)> on_upgraded;
};

} // namespace simple_http
