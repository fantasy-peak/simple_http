#pragma once

// Client configuration, response model and per-request options.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "simple_http/client/byte_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/resolve.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

inline constexpr std::size_t io_buffer_size = 8192;
// A server-provided Retry-After cannot pin a coroutine for hours.
inline constexpr std::chrono::seconds max_retry_after{60};
// A chunk-size or trailer line is framing, not a body: bound it so a peer that
// never sends CRLF cannot grow the read buffer without limit.
inline constexpr std::size_t max_chunk_line_bytes = 8 * 1024;
// The client advertises no larger SETTINGS_MAX_FRAME_SIZE, so peers may send
// at most the RFC 9113 default of 16384 bytes per frame.
inline constexpr std::uint32_t max_h2_recv_frame_size = 16384;
// RFC 9113 §6.5.2: SETTINGS_MAX_FRAME_SIZE is 2^14 .. 2^24-1.
inline constexpr std::uint32_t h2_max_frame_size_setting = (1u << 24) - 1;

enum class ProxyKind { None, Http, Socks5 };

struct ProxyConfig {
    ProxyKind kind = ProxyKind::None;
    std::string host;
    std::uint16_t port = 0;
    std::string username;
    std::string password;
};

// Go net/http Transport.DialContext equivalent: returns a raw byte stream for
// `network`/`address` ("tcp", "host:port"; IPv6 hosts are bracketed). The
// client still owns TLS/ALPN, proxy CONNECT/SOCKS5, pooling and cancellation.
using DialContext =
    std::function<capy::task<Result<ClientByteStream>>(std::string_view network, std::string_view address)>;

struct ClientConfig {
    bool verify_peer = true;
    std::string ca_file;
    std::string certificate_chain_file;
    std::string private_key_file;
    int max_redirects = 10;
    bool enable_http2 = false;
    HttpVersionPolicy default_version = HttpVersionPolicy::Auto;
    // Inject Accept-Encoding and decode the matching response (Go's default is
    // gzip only; callers may widen accept_encodings).
    bool auto_decompress = true;
    std::vector<std::string> accept_encodings;
    bool cookies = true;
    // Status codes that are retried when listed (e.g. 429/503). Empty by
    // default, matching the old client.
    std::vector<int> retry_statuses;
    int max_retries = 3;
    // Replay non-idempotent requests on retry_statuses. Off by default, like
    // Go's transport (which only retries idempotent requests).
    bool retry_non_idempotent = false;
    std::chrono::milliseconds retry_initial_backoff{0};
    // Whole-request deadline (0 = disabled). Go's http.Client.Timeout.
    std::chrono::milliseconds request_timeout{0};
    // Go Transport.ResponseHeaderTimeout: after the request body is written,
    // how long to wait for the response head. Applies to HTTP/1 and
    // transparent HTTP/2, and does not cover the ExpectContinueTimeout wait.
    // 0 disables.
    std::chrono::milliseconds response_header_timeout{0};
    // Go Transport.ExpectContinueTimeout: wait this long for 100 Continue,
    // then send the body anyway. 0 sends immediately.
    std::chrono::milliseconds expect_continue_timeout{1000};
    // Connect budget: resolution, TCP connect and a proxy handshake. Go's
    // default Dialer.Timeout is 30s; 0 disables it.
    std::chrono::milliseconds connect_timeout{30000};
    // TLS handshake budget. Go's default TLSHandshakeTimeout is 10s; 0
    // disables it.
    std::chrono::milliseconds tls_handshake_timeout{10000};
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    // TCP_NODELAY; matches the server default.
    bool tcp_no_delay = true;
    // Reuse idle connections (HTTP/1.1 pool and persistent HTTP/2 session).
    bool keep_alive = true;
    // Idle connections kept per origin (Go DefaultMaxIdleConnsPerHost = 2).
    std::size_t max_idle_connections_per_host = 2;
    // Live connections per origin, dialing/active/idle included; 0 = unlimited
    // (Go MaxConnsPerHost). Over the limit, requests wait FIFO for a slot.
    std::size_t max_connections_per_host = 0;
    // Idle timeout (Go IdleConnTimeout = 90s); 0 = never expires.
    std::chrono::milliseconds idle_connection_timeout{90000};
    // Go h2 Transport.ReadIdleTimeout: after this much silence on a persistent
    // HTTP/2 connection, send a PING health check. 0 disables.
    std::chrono::milliseconds read_idle_timeout{0};
    // Go h2 Transport.PingTimeout: close the session when a health-check PING
    // is not acknowledged within this budget. 0 uses the 15s default.
    std::chrono::milliseconds ping_timeout{h2_default_ping_timeout};
    // Go h2 Transport.WriteByteTimeout: a connection write that makes no
    // progress for this long fails. Every positive write re-arms it.
    std::chrono::milliseconds write_byte_timeout{0};
    // Global idle cap with LRU eviction (Go MaxIdleConns = 100; 0 = unlimited).
    std::size_t max_idle_connections = 100;
    // SO_KEEPALIVE on client connections.
    bool tcp_keep_alive = true;
    // What HTTP/3 advertises as its UDP payload size (and sizes receive
    // buffers from); 1200 is QUIC's minimum and the Go client's default.
    std::uint32_t quic_max_udp_payload_size = 1200;
    // Outbound proxy and its bypass list. Entries match the origin host
    // ("127.0.0.1"), host:port ("127.0.0.1:7811"), "*.domain"/".domain"
    // suffixes, or CIDR blocks, like Go's httpproxy.
    ProxyConfig proxy;
    std::vector<std::string> no_proxy;
    // Optional name-resolution hook (cache / DoH / private upstream). Empty
    // means corosio::resolver. Ignored when dial_context is set.
    ResolveFn resolve;
    // Go Transport.DialContext: called for each new connection with
    // network="tcp" and address="host:port" (the proxy address when the
    // request goes through a configured proxy). Returning nullptr is treated
    // as connection_reset. Ignored by HTTP/3, which uses QUIC dialing.
    DialContext dial_context;
    // Offer HTTP/3 0-RTT for requests that opt in (get_zero_rtt / head_zero_rtt or
    // allow_zero_rtt) when a ticket from this Client's cache can be resumed.
    bool h3_enable_zero_rtt = true;
    // Optional instrumentation seam; null is the fast path.
    std::shared_ptr<ClientObserver> observer;
};

// Head budget for the streaming entry points (open_stream/open_sse): the same
// ResponseHeaderTimeout as read_h1_response, never longer than the whole-request
// timeout. 0 when both are disabled. `request_timeout_is_cap` records whether
// ClientConfig::request_timeout (Go Client.Timeout) supplied the budget, so
// expiry can be reported as timed_out rather than response_head_timeout on
// every protocol.
struct StreamHeadBudget {
    std::chrono::milliseconds budget{0};
    bool request_timeout_is_cap{false};
};

inline StreamHeadBudget stream_head_budget(const ClientConfig &config) noexcept {
    const auto rht = config.response_header_timeout;
    const auto req = config.request_timeout;
    if (rht.count() > 0 && (req.count() <= 0 || rht <= req)) {
        return StreamHeadBudget{rht, false};
    }
    if (req.count() > 0) {
        return StreamHeadBudget{req, true};
    }
    return StreamHeadBudget{std::chrono::milliseconds{0}, false};
}

inline std::chrono::milliseconds effective_stream_head_timeout(const ClientConfig &config) noexcept {
    return stream_head_budget(config).budget;
}

inline bool stream_head_is_request_cap(const ClientConfig &config) noexcept {
    return stream_head_budget(config).request_timeout_is_cap;
}

struct ClientResponse {
    int status = 0;
    Version version = Version::Http11;
    Headers headers;
    std::string body;
    bool uncompressed = false;
    // HTTP/3 only: the request was sent as 0-RTT and the server accepted it.
    bool used_zero_rtt = false;

    [[nodiscard]] bool ok() const noexcept { return status >= 200 && status < 300; }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const { return headers.get(name); }
};

// Per-call overrides layered over ClientConfig by RequestBuilder. A default
// instance means "use the client's configuration".
struct RequestOptions {
    std::optional<HttpVersionPolicy> version;
    std::size_t max_body_bytes = 0; // 0 = ClientConfig::max_body_bytes
    std::chrono::milliseconds head_timeout{0};
    bool head_timeout_set{false}; // distinguishes explicit timeout(0) from unset
    std::chrono::milliseconds idle_timeout{0};
    // Per-request override for ClientConfig::max_redirects; 0 disables
    // following redirects.
    std::optional<int> max_redirects;
    // HTTP/3 only: offer cached resumption state as 0-RTT early data.
    bool allow_zero_rtt = false;
    // Raw wire method token, for extension methods whose Method enum is
    // Unknown. Empty uses to_string(method).
    std::string method_token;
    // Explicit request-scoped context for observers (never thread-local).
    std::shared_ptr<void> user_context;
    // Explicit cancellation token and absolute deadline for this request.
    // Combined with the awaiting coroutine's stop token.
    CancelToken cancel_token;
    Deadline deadline;
};

} // namespace simple_http
