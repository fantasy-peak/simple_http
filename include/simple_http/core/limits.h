#pragma once

// Per-protocol engine limits: H1Limits, H2Limits and H3Limits.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace simple_http {

// HTTP/1.x connection limits.
struct H1Limits {
    // Go IdleTimeout: keep-alive wait for the next request. On a reused
    // connection the wait for the first four bytes is bounded by this value;
    // only after those bytes arrive does read_header_timeout start.
    // 0 falls back to read_timeout; negative disables.
    std::chrono::milliseconds idle_timeout{120000};
    // Go ReadHeaderTimeout: absolute deadline for reading one request head.
    // On keep-alive it starts when the first four bytes of the next request
    // have arrived. 0 falls back to read_timeout; negative disables.
    std::chrono::milliseconds read_header_timeout{10000};
    // Go ReadTimeout: absolute deadline for one whole request (head + body),
    // starting when the request starts. On a reused connection the clock
    // starts when the first bytes of the request arrive. 0/negative disables.
    std::chrono::milliseconds read_timeout{30000};
    // Go WriteTimeout: absolute deadline for the response, starting when the
    // request head has been read. 0/negative disables. The old per-write
    // budget moved to write_byte_timeout.
    std::chrono::milliseconds write_timeout{0};
    // Library extension (Go has no HTTP/1 equivalent): progress budget for
    // handler-generated response writes; every byte written re-arms it.
    // Protocol-generated 100-continue and error responses use write_timeout
    // only, and the WebSocket 101 uses websocket_handshake_timeout, matching
    // net/http/gorilla. 0/negative disables.
    std::chrono::milliseconds write_byte_timeout{30000};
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
    // WebSocket frame deadlines after a successful upgrade. HTTP deadlines do
    // not carry across the protocol switch (Go clears them on hijack).
    // <= 0 disables the corresponding deadline.
    std::chrono::milliseconds websocket_read_timeout{30000};
    std::chrono::milliseconds websocket_write_timeout{30000};
    // Budget for writing the 101 upgrade response. net/http Hijack clears the
    // HTTP deadlines; gorilla then applies a fresh absolute write deadline
    // only when HandshakeTimeout > 0. 0/negative therefore means no deadline.
    std::chrono::milliseconds websocket_handshake_timeout{0};
    // Rendered Alt-Svc value (RFC 7838); empty disables advertisement.
    std::string alt_svc;

    // Go server.go readTimeout: a zero or negative ReadTimeout disables it.
    [[nodiscard]] std::chrono::milliseconds effective_read_timeout() const noexcept {
        return read_timeout.count() > 0 ? read_timeout : std::chrono::milliseconds{0};
    }
    // Go server.go readHeaderTimeout: zero falls back to ReadTimeout.
    [[nodiscard]] std::chrono::milliseconds effective_read_header_timeout() const noexcept {
        if (read_header_timeout.count() < 0) {
            return std::chrono::milliseconds{0};
        }
        return read_header_timeout.count() > 0 ? read_header_timeout : effective_read_timeout();
    }
    // Go server.go idleTimeout: zero falls back to ReadTimeout.
    [[nodiscard]] std::chrono::milliseconds effective_idle_timeout() const noexcept {
        if (idle_timeout.count() < 0) {
            return std::chrono::milliseconds{0};
        }
        return idle_timeout.count() > 0 ? idle_timeout : effective_read_timeout();
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_timeout() const noexcept {
        return write_timeout.count() > 0 ? write_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_byte_timeout() const noexcept {
        return write_byte_timeout.count() > 0 ? write_byte_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_websocket_read_timeout() const noexcept {
        return websocket_read_timeout.count() > 0 ? websocket_read_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_websocket_write_timeout() const noexcept {
        return websocket_write_timeout.count() > 0 ? websocket_write_timeout : std::chrono::milliseconds{0};
    }
    // Go server.go tlsHandshakeTimeout: the minimum positive raw value of
    // ReadHeaderTimeout, ReadTimeout and WriteTimeout; zero means unlimited.
    [[nodiscard]] std::chrono::milliseconds effective_tls_handshake_timeout() const noexcept {
        std::chrono::milliseconds result{0};
        for (const auto value : {read_header_timeout, read_timeout, write_timeout}) {
            if (value.count() <= 0) {
                continue;
            }
            if (result.count() == 0 || value < result) {
                result = value;
            }
        }
        return result;
    }

    // Exact net/http defaults: every timeout disabled.
    [[nodiscard]] static H1Limits go_defaults() {
        H1Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.read_header_timeout = std::chrono::milliseconds{0};
        limits.read_timeout = std::chrono::milliseconds{0};
        limits.write_timeout = std::chrono::milliseconds{0};
        limits.write_byte_timeout = std::chrono::milliseconds{0};
        limits.websocket_read_timeout = std::chrono::milliseconds{0};
        limits.websocket_write_timeout = std::chrono::milliseconds{0};
        return limits;
    }
};

// Upper bound on waiting for the peer's TLS close_notify during teardown. A
// peer that keeps the transport open without answering must not pin the
// connection (or the per-connection accounting) after the session has ended.
inline constexpr std::chrono::milliseconds tls_shutdown_timeout{500};

inline constexpr std::int64_t h2_default_window = 65535;
inline constexpr std::int64_t h2_kib = 1024;
// Go's PingTimeout default when a read-idle health check is enabled.
inline constexpr std::chrono::milliseconds h2_default_ping_timeout{15000};
// Go's net/http server defaults its HTTP/2 receive windows to 1 MiB.
inline constexpr std::int64_t h2_default_receive_window = h2_kib * h2_kib;
inline constexpr std::uint32_t h2_default_max_frame_size = 16384;

// Per-connection outbound buffering bounds. The HTTP/2 read loop pauses when the
// unsent bytes exceed the high-water mark and resumes once they fall to the low
// mark; control frames have no flow control, so this is what keeps a peer that
// stops reading from growing the queue without bound. The writer's two outbound
// strings keep at most max_retained_write_buffer of capacity warm between
// batches; larger buffers are released once drained.
inline constexpr std::size_t h2_outbound_high_water = 256 * 1024;
inline constexpr std::size_t h2_outbound_low_water = 64 * 1024;
inline constexpr std::size_t h2_max_retained_write_buffer = 64 * 1024;

// HTTP/2 connection limits.
struct H2Limits {
    // Go http.Server.ReadTimeout, applied per stream: absolute deadline for
    // reading the request body, starting when the stream is created. On expiry
    // body reads fail with timed_out; the handler keeps running. 0/negative
    // disables.
    std::chrono::milliseconds read_timeout{30000};
    // Go http.Server.WriteTimeout, applied per stream: absolute deadline for
    // the response, starting when the stream is created. On expiry the stream
    // is reset with INTERNAL_ERROR. 0/negative disables.
    std::chrono::milliseconds write_timeout{0};
    // Go http2.Server.WriteByteTimeout: connection writer progress timeout.
    // Every byte written re-arms it. 0/negative disables.
    std::chrono::milliseconds write_byte_timeout{30000};
    // Go http2.Server.IdleTimeout: connection idle when no streams are open.
    // PING frames are not activity. 0 falls back to the listener's H1
    // idle/read timeout (Go ConfigureServer); negative disables.
    std::chrono::milliseconds idle_timeout{120000};
    // Go http2firstSettingsTimeout: wait for the client's first SETTINGS.
    // 0 uses the 2s default.
    std::chrono::milliseconds first_settings_timeout{2000};
    // WebSocket frame deadlines after a successful RFC 8441 upgrade. HTTP
    // per-stream deadlines do not carry across the protocol switch.
    std::chrono::milliseconds websocket_read_timeout{30000};
    std::chrono::milliseconds websocket_write_timeout{30000};
    // Budget for writing the extended-CONNECT 200 response. HTTP stream
    // deadlines are cleared across the switch, so 0/negative means no deadline
    // and a positive value applies a fresh absolute write deadline.
    std::chrono::milliseconds websocket_handshake_timeout{0};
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
    // Go http2.Server.MaxDecoderHeaderTableSize: the SETTINGS_HEADER_TABLE_SIZE
    // we advertise, i.e. the largest dynamic table a peer may use when encoding
    // toward us. 0 uses the RFC default of 4096.
    std::uint32_t max_decoder_header_table_size = 4096;
    std::size_t max_header_list_size = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    std::size_t body_queue_frames = 16;
    // Per-connection outbound buffering bounds. outbound_high_water == 0 keeps
    // the library default; outbound_low_water is clamped to at most half of the
    // effective high-water mark so the read loop always makes progress.
    // max_retained_write_buffer caps the capacity kept warm after a drain.
    std::size_t outbound_high_water = h2_outbound_high_water;
    std::size_t outbound_low_water = h2_outbound_low_water;
    std::size_t max_retained_write_buffer = h2_max_retained_write_buffer;
    std::size_t max_queued_streams = 0;
    bool enable_connect_protocol = true;
    // Negotiate permessage-deflate on RFC 8441 WebSocket streams.
    bool websocket_compression{false};
    // Largest reassembled WebSocket message; 0 uses the 16 MiB default.
    std::size_t websocket_max_message_bytes = 16 * 1024 * 1024;
    // Rendered Alt-Svc value; see H1Limits::alt_svc.
    std::string alt_svc;

    [[nodiscard]] std::chrono::milliseconds effective_read_timeout() const noexcept {
        return read_timeout.count() > 0 ? read_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_timeout() const noexcept {
        return write_timeout.count() > 0 ? write_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_byte_timeout() const noexcept {
        return write_byte_timeout.count() > 0 ? write_byte_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_idle_timeout() const noexcept {
        return idle_timeout.count() > 0 ? idle_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_websocket_read_timeout() const noexcept {
        return websocket_read_timeout.count() > 0 ? websocket_read_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_websocket_write_timeout() const noexcept {
        return websocket_write_timeout.count() > 0 ? websocket_write_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::uint32_t effective_max_decoder_header_table_size() const noexcept {
        return max_decoder_header_table_size == 0 ? 4096U : max_decoder_header_table_size;
    }
    [[nodiscard]] std::chrono::milliseconds effective_first_settings_timeout() const noexcept {
        if (first_settings_timeout.count() < 0) {
            return std::chrono::milliseconds{0};
        }
        return first_settings_timeout.count() > 0 ? first_settings_timeout : std::chrono::milliseconds{2000};
    }
    [[nodiscard]] std::size_t effective_outbound_high_water() const noexcept {
        return outbound_high_water > 0 ? outbound_high_water : h2_outbound_high_water;
    }
    [[nodiscard]] std::size_t effective_outbound_low_water() const noexcept {
        const std::size_t ceiling = effective_outbound_high_water() / 2;
        return outbound_low_water < ceiling ? outbound_low_water : ceiling;
    }
    [[nodiscard]] std::size_t effective_max_retained_write_buffer() const noexcept {
        return max_retained_write_buffer;
    }

    // Rapid Reset defense (CVE-2023-44487); 0 follows max_concurrent_streams.
    [[nodiscard]] std::size_t effective_max_queued_streams() const noexcept {
        return max_queued_streams != 0 ? max_queued_streams : max_concurrent_streams;
    }

    // net/http zero values. Note two fixed behaviors that are not "disabled":
    // h2 IdleTimeout 0 inherits http.Server.IdleTimeout (or ReadTimeout, see
    // http2.ConfigureServer), and net/http always arms its fixed 2s
    // first-SETTINGS guard. To disable h2 idle regardless of the h1 listener,
    // use a negative value.
    [[nodiscard]] static H2Limits go_defaults() {
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.read_timeout = std::chrono::milliseconds{0};
        limits.write_timeout = std::chrono::milliseconds{0};
        limits.write_byte_timeout = std::chrono::milliseconds{0};
        limits.first_settings_timeout = std::chrono::milliseconds{0}; // fixed 2s, as net/http
        limits.websocket_read_timeout = std::chrono::milliseconds{0};
        limits.websocket_write_timeout = std::chrono::milliseconds{0};
        return limits;
    }
};

struct H3Limits {
    std::size_t max_header_bytes{64 * 1024};
    std::size_t max_body_bytes{64ull * 1024 * 1024};

    // Per-stream HTTP deadlines. net/http has no HTTP/3 server, so these map
    // its per-stream semantics onto QUIC streams: read_timeout is absolute for
    // the request body, write_timeout is absolute for the response, and
    // write_byte_timeout bounds a stalled outbound queue. 0/negative disables.
    std::chrono::milliseconds read_timeout{30000};
    std::chrono::milliseconds write_timeout{0};
    std::chrono::milliseconds write_byte_timeout{30000};

    // Rapid Reset (CVE-2023-44487) defense: concurrent handlers and the
    // dispatch queue waiting for a slot.
    std::uint32_t max_concurrent_streams{200};
    std::size_t max_queued_streams{0};

    [[nodiscard]] std::chrono::milliseconds effective_read_timeout() const noexcept {
        return read_timeout.count() > 0 ? read_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_timeout() const noexcept {
        return write_timeout.count() > 0 ? write_timeout : std::chrono::milliseconds{0};
    }
    [[nodiscard]] std::chrono::milliseconds effective_write_byte_timeout() const noexcept {
        return write_byte_timeout.count() > 0 ? write_byte_timeout : std::chrono::milliseconds{0};
    }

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
