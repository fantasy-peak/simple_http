#pragma once

// EngineLimits: all runtime-tunable protocol-engine parameters in one place.
//
// These used to be hard-coded constants inside the h1/h2 engines. Collecting
// them here lets ServerConfig expose them as a single knob that flows unchanged
// down to every engine (via net/connection's serve_* helpers), and lets new
// tunables be added without touching engine or serve_* signatures.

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
    std::size_t ws_max_message_bytes = 16 * 1024 * 1024;
    // Negotiate permessage-deflate on WebSocket upgrades.
    bool ws_compression{false};
    // Rendered Alt-Svc value (RFC 7838); empty disables advertisement.
    std::string alt_svc;
};

inline constexpr std::int64_t h2_default_window = 65535;
inline constexpr std::uint32_t h2_default_max_frame_size = 16384;

// Per-connection outbound buffering bounds. The HTTP/2 read loop pauses when the
// unsent bytes exceed the high-water mark and resumes once they fall to the low
// mark; control frames have no flow control, so this is what keeps a peer that
// stops reading from growing the queue without bound.
inline constexpr std::size_t h2_outbound_high_water = 2 * 1024 * 1024;
inline constexpr std::size_t h2_outbound_low_water = 512 * 1024;

// HTTP/2 connection limits.
struct H2Limits {
    // Idle timeout in both directions; <= 0 disables.
    std::chrono::milliseconds idle_timeout{120000};
    std::int64_t initial_window = h2_default_window;
    std::uint32_t max_frame_size = h2_default_max_frame_size;
    std::uint32_t max_concurrent_streams = 200;
    std::size_t max_header_list_size = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    std::size_t body_queue_frames = 16;
    std::size_t max_queued_streams = 0;
    bool enable_connect_protocol = true;
    // Negotiate permessage-deflate on RFC 8441 WebSocket streams.
    bool ws_compression{false};
    // Largest reassembled WebSocket message; 0 uses the 16 MiB default.
    std::size_t ws_max_message_bytes = 16 * 1024 * 1024;
    // Rendered Alt-Svc value; see H1Limits::alt_svc.
    std::string alt_svc;

    // Rapid Reset defense (CVE-2023-44487); 0 follows max_concurrent_streams.
    [[nodiscard]] std::size_t effective_max_queued_streams() const noexcept {
        return max_queued_streams != 0 ? max_queued_streams : max_concurrent_streams;
    }
};

struct EngineLimits {
    // --- shared ---
    // Idle timeout: a connection with no bytes for this long is closed (Slowloris
    // defense). Applies to both HTTP/1.x and HTTP/2. <= 0 disables it (the same
    // convention net/connection.h uses for protocol detection and the TLS
    // handshake), so no engine starts a zero-length watchdog.
    std::chrono::seconds idle_timeout{120};

    // --- HTTP/1.x ---
    // Maximum size of a request head (request line + all header fields).
    // Exceeding it is answered with 431 Request Header Fields Too Large.
    std::size_t max_header_bytes{64 * 1024};
    // Maximum request body size (Content-Length or accumulated chunked).
    // Exceeding it (or a Content-Length that overflows) is answered with 413
    // Payload Too Large. 0 means "no limit"; h1, h2 and h3 all use that
    // convention.
    std::size_t max_body_bytes{64ull * 1024 * 1024};

    // --- WebSocket ---
    // Negotiate permessage-deflate (RFC 7692) for WebSocket, compressing frames
    // in both directions. Off by default: it adds per-connection CPU cost, so a
    // server opts in. A WebSocket handle can further tune a single connection
    // at runtime (WebSocket::enable_write_compression / set_compression_level).
    bool ws_compression{false};

    // --- HTTP/2 ---
    // SETTINGS_MAX_CONCURRENT_STREAMS advertised to the peer.
    std::uint32_t h2_max_concurrent_streams{200};
    // Largest DATA payload we emit per frame, and our advertised
    // SETTINGS_MAX_FRAME_SIZE (RFC 7540 §6.5.2 floor is 16384).
    std::uint32_t h2_max_frame_size{16384};
    // Our advertised initial receive window (SETTINGS_INITIAL_WINDOW_SIZE), per
    // stream and connection. Larger trades memory for throughput on fast links.
    std::int32_t h2_initial_window{65535};
    // Advertise SETTINGS_ENABLE_CONNECT_PROTOCOL (RFC 8441), which lets a client
    // open a WebSocket over HTTP/2 with an extended CONNECT (`:protocol:
    // websocket`). On by default; a route still has to match, and a stream that
    // asks for a path with no ws route is answered 404. Set false to keep the
    // connection on plain HTTP/2 requests only.
    bool h2_enable_connect_protocol{true};

    // Decoded header-list size we accept and advertise as
    // SETTINGS_MAX_HEADER_LIST_SIZE (name + value + 32 per field, RFC 9113
    // §6.5.2). Independent of max_header_bytes, which bounds the *compressed*
    // block: compression means a tiny block can decode to a much larger list, so
    // the two are different questions. 0 (the default) means "follow
    // max_header_bytes", so tuning the header-size limit scales both instead of
    // leaving a second hard-coded number behind; set an explicit value to
    // decouple them. Exceeding it is a stream error (ENHANCE_YOUR_CALM).
    std::size_t h2_max_header_list_size{0};

    // Rapid Reset (CVE-2023-44487) defense: how many streams may sit queued
    // waiting for a handler slot, on top of the h2_max_concurrent_streams
    // handlers allowed to run at once.
    //
    // h2_max_concurrent_streams bounds *open* streams, but a stream that opens
    // and is immediately RST_STREAMed frees its table slot while the handler it
    // started keeps running — so a reset flood can spawn handlers without
    // bound. Executing handlers are therefore capped at h2_max_concurrent_streams
    // (as in Go's HTTP/2 server), and the excess queues here. A queue that
    // outgrows this bound is a connection error (ENHANCE_YOUR_CALM). 0 means
    // "follow h2_max_concurrent_streams". Note the queue is bounded *anyway* by
    // h2_max_concurrent_streams, because a queued stream still occupies a table
    // slot — this is the explicit, tunable bound on top of that.
    std::size_t h2_max_queued_streams{0};

    // The decoded header-list bound actually applied (see above).
    [[nodiscard]] std::size_t effective_max_header_list_size() const {
        return h2_max_header_list_size != 0 ? h2_max_header_list_size : max_header_bytes;
    }

    // The Rapid Reset dispatch-queue bound actually applied (see above).
    [[nodiscard]] std::size_t effective_max_queued_streams() const {
        return h2_max_queued_streams != 0 ? h2_max_queued_streams : h2_max_concurrent_streams;
    }

    // Whether the HTTP/2 parameters that are serialized verbatim into SETTINGS
    // are inside the ranges RFC 9113 §6.5.2 allows. Outside them a conforming
    // peer must close the connection, and the frame-size value is also our own
    // receive bound, so a too-small value would reject valid peer frames.
    // (SETTINGS_INITIAL_WINDOW_SIZE is an unsigned 31-bit field; the int32 value
    // here can only violate it by being negative.)
    [[nodiscard]] bool h2_settings_valid() const {
        return h2_max_frame_size >= 16384 && h2_max_frame_size <= 0xFFFFFFu && h2_initial_window >= 0;
    }

    // HTTP/3 counterpart of the Rapid Reset bound above: how many handlers may
    // run at once (and, via effective_max_queued_streams(), how many streams may
    // wait for a slot). 0 follows h2_max_concurrent_streams, so the two
    // protocols share one policy unless a deployment wants them apart.
    std::size_t h3_max_concurrent_streams{0};

    [[nodiscard]] std::size_t effective_h3_max_concurrent_streams() const {
        return h3_max_concurrent_streams != 0 ? h3_max_concurrent_streams : h2_max_concurrent_streams;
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
