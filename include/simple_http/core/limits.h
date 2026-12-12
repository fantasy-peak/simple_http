#pragma once

// Per-protocol engine limits: H1Limits, H2Limits and H3Limits.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

#include "simple_http/core/compression.h"

namespace simple_http {

// HTTP/1.x connection limits.
struct H1Limits {
    // Idle read timeout (Slowloris defense); <= 0 disables.
    std::chrono::milliseconds idle_timeout{120000};
    // Absolute deadline for reading one request head (Go ReadHeaderTimeout).
    // <= 0 disables; it caps a byte-per-minute drip that resets idle_timeout.
    std::chrono::milliseconds read_header_timeout{10000};
    // Absolute deadline for one request including its body (Go ReadTimeout).
    // 0 disables; otherwise it also bounds an Expect:100-continue body read.
    std::chrono::milliseconds read_timeout{30000};
    // Per-write budget for the response (Go-style WriteByteTimeout). A client
    // that stops reading cannot pin the connection forever; <= 0 disables.
    std::chrono::milliseconds write_timeout{30000};
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    std::size_t drain_limit_bytes = 256 * 1024;
    // Go's rstAvoidanceDelay: when a response is finalized while request bytes
    // may still be in flight (early 413/400/431, unread body), half-close the
    // send side and wait this long before the final close, so an RST cannot
    // discard the response before the peer reads it. Cooperative timer; it
    // does not block a worker.
    std::chrono::milliseconds rst_avoidance_delay{500};
    std::size_t websocket_max_message_bytes = 16 * 1024 * 1024;
    // Negotiate permessage-deflate on WebSocket upgrades.
    bool websocket_compression{false};
    // Rendered Alt-Svc value (RFC 7838); empty disables advertisement.
    std::string alt_svc;
};

// Upper bound on waiting for the peer's TLS close_notify during teardown. A
// peer that keeps the transport open without answering must not pin the
// connection (or the per-connection accounting) after the session has ended.
inline constexpr std::chrono::milliseconds tls_shutdown_timeout{500};

inline constexpr std::int64_t h2_default_window = 65535;
inline constexpr std::int64_t h2_kib = 1024;
// Go's net/http server defaults its HTTP/2 receive windows to 1 MiB.
inline constexpr std::int64_t h2_default_receive_window = h2_kib * h2_kib;
inline constexpr std::uint32_t h2_default_max_frame_size = 16384;

// Per-connection outbound buffering bounds. The HTTP/2 read loop pauses when the
// unsent bytes exceed the high-water mark and resumes once they fall to the low
// mark; control frames have no flow control, so this is what keeps a peer that
// stops reading from growing the queue without bound.
inline constexpr std::size_t h2_outbound_high_water = 2 * 1024 * 1024;
inline constexpr std::size_t h2_outbound_low_water = 512 * 1024;

// HTTP/2 connection limits.
struct H2Limits {
    // Idle timeout when no streams are open; <= 0 disables.
    std::chrono::milliseconds idle_timeout{120000};
    // Read deadline for an upgraded (WebSocket) stream; <= 0 disables.
    std::chrono::milliseconds read_timeout{30000};
    // Per-write deadline for the outbound writer; <= 0 disables.
    std::chrono::milliseconds write_timeout{30000};
    // Receive windows (RFC 9113 §6.9). These are credits, not buffers: memory
    // is only held for bytes the peer actually sent and the handler has not
    // read. `initial_window` bounds one stream's unconsumed body; it is
    // advertised in SETTINGS_INITIAL_WINDOW_SIZE and must be in [1, 2^31-1].
    // Defaults follow Go's net/http server (1 MiB).
    std::int64_t initial_window = h2_default_receive_window;
    // Connection-level receive window, raised above the RFC default with a
    // WINDOW_UPDATE before the first read. It bounds the sum of unconsumed bytes
    // across every stream on the connection, so this is also the per-connection
    // memory ceiling for a handler that stops reading. Values below the RFC
    // default are clamped to it (SETTINGS cannot shrink the connection window).
    std::int64_t initial_connection_window = h2_default_receive_window;
    std::uint32_t max_frame_size = h2_default_max_frame_size;
    std::uint32_t max_concurrent_streams = 200;
    std::size_t max_header_list_size = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    std::size_t body_queue_frames = 16;
    std::size_t max_queued_streams = 0;
    bool enable_connect_protocol = true;
    // Negotiate permessage-deflate on RFC 8441 WebSocket streams.
    bool websocket_compression{false};
    // Largest reassembled WebSocket message; 0 uses the 16 MiB default.
    std::size_t websocket_max_message_bytes = 16 * 1024 * 1024;
    // Rendered Alt-Svc value; see H1Limits::alt_svc.
    std::string alt_svc;

    // Rapid Reset defense (CVE-2023-44487); 0 follows max_concurrent_streams.
    [[nodiscard]] std::size_t effective_max_queued_streams() const noexcept {
        return max_queued_streams != 0 ? max_queued_streams : max_concurrent_streams;
    }
};

struct H3Limits {
    std::size_t max_header_bytes{64 * 1024};
    std::size_t max_body_bytes{64ull * 1024 * 1024};

    // Rapid Reset (CVE-2023-44487) defense: concurrent handlers and the
    // dispatch queue waiting for a slot.
    std::uint32_t max_concurrent_streams{200};
    std::size_t max_queued_streams{0};

    // 0 follows max_concurrent_streams.
    [[nodiscard]] std::size_t effective_max_queued_streams() const noexcept {
        return max_queued_streams != 0 ? max_queued_streams : max_concurrent_streams;
    }

    // --- HTTP/3 advertisement ---
    // Whether to advertise this origin's HTTP/3 endpoint in its HTTP/1.x,
    // HTTP/2 and HTTP/3 responses (RFC 7838). Alt-Svc is the only way a
    // browser learns the QUIC endpoint exists — it never guesses, so the first
    // visit to an origin always arrives over TCP — and leaving this off keeps
    // browsers on TCP while clients that ask for HTTP/3 explicitly (curl, a
    // conformance suite) still reach it.
    //
    // The port is deliberately not a setting: it is always the QUIC listener's
    // own (ServerConfig::quic), which is what the Server renders below.
    // Advertising a port nobody listens on is a configuration mistake, not a
    // feature, and requiring the number to be repeated here only invited the
    // two to drift — including the silent failure of a QUIC listener that no
    // response ever mentions.
#ifdef SIMPLE_HTTP_ENABLE_HTTP3
    bool h3_alt_svc{true};
    std::uint32_t h3_alt_svc_max_age{86400};

    // Render the Alt-Svc value for a QUIC listener on `quic_port`, or empty when
    // there is nothing to advertise. Called by the Server while it assembles its
    // configuration. The macro is read here and nowhere else, so a build that
    // cannot serve HTTP/3 has nothing to render.
    [[nodiscard]] std::string render_alt_svc(std::uint16_t quic_port) const {
        if (!h3_alt_svc || quic_port == 0)
            return {};
        return "h3=\":" + std::to_string(quic_port) + "\"; ma=" + std::to_string(h3_alt_svc_max_age);
    }

    // The rendered field, written verbatim into every HTTP/1.x and HTTP/2
    // response head. Filled in by the Server, and only when there is a QUIC
    // listener — a build without HTTP/3 never sets it.
    std::string alt_svc;
#endif

    // The Alt-Svc field value, or empty when there is nothing to advertise.
    //
    // The engines that send the header call this unconditionally and never
    // branch on how the value was produced. HTTP/3 sends it too — on a port
    // that differs from the one the connection arrived on it is real
    // information, and on the listener's own port it is harmless — so all three
    // engines ask.
    [[nodiscard]] const std::string &alt_svc_value() const {
#ifdef SIMPLE_HTTP_ENABLE_HTTP3
        return alt_svc;
#else
        static const std::string none{};
        return none;
#endif
    }
};

} // namespace simple_http
