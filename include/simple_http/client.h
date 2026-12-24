#pragma once

// Coroutine-native client: HTTP/1.1, h2c/ALPN h2 and HTTP/3 (Linux builds with
// SIMPLE_HTTP_ENABLE_HTTP3), buffered requests and responses with redirects.
// Idle HTTP/1.1 connections are kept per (scheme, authority, proxy) and reused,
// mirroring Go's net/http Transport and hyper-util's legacy pool: a request
// takes one connection exclusively, concurrent requests open more, and at most
// `max_idle_connections_per_host` are retained once they go idle.

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/async_mutex.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/timeout.hpp>
#include <variant>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "simple_http/client_errors.h"
#include "simple_http/client_stream.h"
#include "simple_http/cookie_jar.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/ip.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/client_observation.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/h1_head_read.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/h1_parser.h"
#include "simple_http/engine/h2/h2_frame.h"
#include "simple_http/engine/h2/hpack_decode.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/proto/headers.h"
#include "simple_http/sse.h"
#include "simple_http/websocket.h"
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
#include "simple_http/detail/h3_client.h"
#endif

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
// timeout. 0 when both are disabled.
inline std::chrono::milliseconds effective_stream_head_timeout(const ClientConfig &config) noexcept {
    return detail::min_positive(config.response_header_timeout, config.request_timeout);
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
};

namespace detail {

template <ByteStream Stream> capy::task<bool> write_all(Stream &stream, std::string_view bytes) {
    co_return !static_cast<bool>(co_await stream_write_all(stream, bytes));
}

// Errors that mean the connection failed under us, as opposed to a request the
// peer rejected. Only these are retried on a fresh connection.
inline bool is_retryable_transport_error(const std::error_code &ec) noexcept {
    return ec == std::errc::broken_pipe || ec == std::errc::connection_reset || ec == std::errc::connection_aborted ||
           ec == std::errc::not_connected || ec == std::errc::connection_refused || ec == capy::cond::eof;
}

// write_all plus the byte count actually written, including on failure.
// `written` is accumulated across calls; the caller supplies the initial value.
template <ByteStream Stream>
capy::task<bool> write_all_counted(Stream &stream, std::string_view bytes, std::size_t &written) {
    while (!bytes.empty()) {
        auto [ec, n] = co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || n == 0) {
            co_return false;
        }
        written += n;
        bytes.remove_prefix(n);
    }
    co_return true;
}

// RequestOptions::max_body_bytes overrides ClientConfig for one call.
[[nodiscard]] inline std::size_t effective_max_body_bytes(const ClientConfig &config,
                                                          const RequestOptions &options) noexcept {
    return options.max_body_bytes != 0 ? options.max_body_bytes : config.max_body_bytes;
}

// Go's Transport notices a closed idle connection from its per-connection
// readLoop. Without that loop, a stale pool entry is discovered by the failed
// exchange and retried (see send_once); a checkout-time file-descriptor peek
// would bypass corosio's socket abstraction and is deliberately avoided.

// One socket read appended to `out`. With a positive `idle_timeout`, silence
// beyond it completes with `idle_ec` instead of blocking forever; n == 0 still
// means EOF.
template <ByteStream Stream>
capy::task<Result<std::size_t>> read_some(Stream &stream, std::string &out, std::chrono::milliseconds idle_timeout = {},
                                          std::error_code idle_ec = {}) {
    std::array<char, io_buffer_size> buffer{};
    if (idle_timeout.count() > 0) {
        auto [ec, n] = co_await corosio::timeout(stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())),
                                                 idle_timeout);
        if (ec == capy::cond::timeout) {
            co_return Result<std::size_t>{idle_ec ? idle_ec : make_error_code(std::errc::timed_out), 0};
        }
        if (ec) {
            co_return Result<std::size_t>{ec, 0};
        }
        out.append(buffer.data(), n);
        co_return Result<std::size_t>{Error{}, n};
    }
    auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
    if (ec) {
        co_return Result<std::size_t>{ec, 0};
    }
    out.append(buffer.data(), n);
    co_return Result<std::size_t>{Error{}, n};
}

template <ByteStream Stream>
capy::task<Result<std::string>>
read_body(Stream &stream, std::string initial, std::size_t content_length, bool chunked_body, std::size_t max_bytes,
          std::chrono::milliseconds idle_timeout = {}, std::size_t max_trailer_bytes = 0) {
    const auto idle_ec = make_client_error(ClientErrc::body_idle_timeout);
    std::string out = std::move(initial);
    if (!chunked_body && max_bytes != 0 && out.size() > max_bytes) {
        co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
    }
    if (!chunked_body) {
        while (out.size() < content_length) {
            const std::size_t before = out.size();
            auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec);
            if (read_ec) {
                co_return Result<std::string>{read_ec, {}};
            }
            if (n == 0 || out.size() == before) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            if (max_bytes != 0 && out.size() > max_bytes) {
                co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
            }
        }
        out.resize(content_length);
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    std::string decoded;
    std::size_t pos = 0;
    for (;;) {
        std::size_t line_end = out.find("\r\n", pos);
        while (line_end == std::string::npos) {
            auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec);
            if (read_ec) {
                co_return Result<std::string>{read_ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            if (out.size() - pos > max_chunk_line_bytes) {
                co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
            }
            line_end = out.find("\r\n", pos);
        }
        if (line_end - pos > max_chunk_line_bytes) {
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        const std::string_view line = std::string_view{out}.substr(pos, line_end - pos);
        const std::size_t semi = line.find(';');
        const std::string_view size_text = trim_ows(line.substr(0, semi));
        std::size_t size = 0;
        const auto parsed = parse_hex_size(size_text);
        if (!parsed.has_value()) {
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        size = *parsed;
        pos = line_end + 2;
        // Bound the decoded body before touching the wire again. This also makes
        // the `pos + size + 2` below overflow-free: a declared size near
        // SIZE_MAX must not wrap the completeness check and reach
        // `out[pos + size]` with an out-of-range index.
        if ((max_bytes != 0 && (decoded.size() > max_bytes || size > max_bytes - decoded.size())) ||
            size > std::numeric_limits<std::size_t>::max() - 2 - pos) {
            co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
        }
        const std::size_t frame_end = pos + size + 2;
        if (size == 0) {
            // Trailers: consume through the blank line, bounded as a section.
            std::size_t trailer_bytes = 0;
            for (;;) {
                std::size_t trailer_end = out.find("\r\n", pos);
                while (trailer_end == std::string::npos) {
                    auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec);
                    if (read_ec) {
                        co_return Result<std::string>{read_ec, {}};
                    }
                    if (n == 0) {
                        co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
                    }
                    trailer_end = out.find("\r\n", pos);
                    if (trailer_end == std::string::npos && out.size() - pos > max_chunk_line_bytes) {
                        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (trailer_end - pos > max_chunk_line_bytes) {
                    co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                }
                const bool empty = trailer_end == pos;
                trailer_bytes += trailer_end - pos + 2;
                if (max_trailer_bytes != 0 && trailer_bytes > max_trailer_bytes) {
                    co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
                }
                pos = trailer_end + 2;
                out.erase(0, pos);
                pos = 0;
                if (empty) {
                    co_return Result<std::string>{Error{}, std::move(decoded)};
                }
            }
        }
        while (out.size() < frame_end) {
            auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec);
            if (read_ec) {
                co_return Result<std::string>{read_ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
        }
        decoded.append(out, pos, size);
        if (out[pos + size] != '\r' || out[pos + size + 1] != '\n') {
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        pos = frame_end;
        if (pos > 65536) {
            out.erase(0, pos);
            pos = 0;
        }
    }
}

// Reads the body of an already-parsed response head into `ClientResponse`.
// Shared by the plain HTTP/1.1 exchange and the h2c-upgrade fallback (a peer
// that ignores Upgrade answers as HTTP/1.1, and that head is already read).
template <ByteStream Stream>
capy::task<Result<ClientResponse>> finish_h1_response(Stream &stream, const h1::ParsedResponseHead &head,
                                                      std::string initial, Method method, std::size_t max_body_bytes,
                                                      std::size_t max_header_bytes,
                                                      std::chrono::milliseconds idle_timeout = {}) {
    ClientResponse response;
    response.status = head.status;
    response.version = head.version;
    response.headers = head.headers;

    const bool no_body = method == Method::Head || response.status == 204 || response.status == 304 ||
                         (response.status >= 100 && response.status < 200);
    if (no_body) {
        co_return Result<ClientResponse>{Error{}, std::move(response)};
    }

    // Go ignores Transfer-Encoding on HTTP/1.0 responses too.
    const bool has_te = response.version == Version::Http11 && response.headers.contains(field::transfer_encoding);
    // TE and CL together, a repeated framing field, or a coding other than
    // chunked let two readers disagree about where the body ends.
    if (has_te && response.headers.contains(field::content_length)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }
    if (has_te && response.headers.count(field::transfer_encoding) != 1) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }
    const bool is_chunked = has_te && transfer_encoding_is_chunked(*response.headers.get(field::transfer_encoding));
    if (has_te && !is_chunked) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }
    std::size_t length = 0;
    if (!is_chunked) {
        if (const auto value = response.headers.get(field::content_length); value.has_value()) {
            if (response.headers.count(field::content_length) != 1) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            // Full-consumption decimal parse: "5junk" and "-1" are not lengths.
            std::uint64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(value->data(), value->data() + value->size(), parsed);
            if (ec != std::errc{} || ptr != value->data() + value->size() ||
                parsed > std::numeric_limits<std::size_t>::max()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            length = static_cast<std::size_t>(parsed);
        }
    }
    if (!is_chunked && !response.headers.contains(field::content_length)) {
        // EOF-delimited.
        std::string all = std::move(initial);
        if (max_body_bytes != 0 && all.size() > max_body_bytes) {
            co_return Result<ClientResponse>{make_error_code(std::errc::message_size), std::move(response)};
        }
        for (;;) {
            auto [read_ec, n] =
                co_await detail::read_some(stream, all, idle_timeout, make_client_error(ClientErrc::body_idle_timeout));
            if (read_ec && read_ec != capy::cond::eof) {
                // Same shape as Go: the head was already parsed, so the caller
                // keeps the response (status/headers) alongside the body error.
                co_return Result<ClientResponse>{read_ec, std::move(response)};
            }
            if (read_ec == capy::cond::eof || n == 0) {
                break;
            }
            if (max_body_bytes != 0 && all.size() > max_body_bytes) {
                co_return Result<ClientResponse>{make_error_code(std::errc::message_size), std::move(response)};
            }
        }
        response.body = std::move(all);
        co_return Result<ClientResponse>{Error{}, std::move(response)};
    }

    auto [body_ec, decoded] = co_await detail::read_body(stream, std::move(initial), length, is_chunked, max_body_bytes,
                                                         idle_timeout, max_header_bytes);
    if (body_ec) {
        co_return Result<ClientResponse>{body_ec, std::move(response)};
    }
    response.body = std::move(decoded);
    co_return Result<ClientResponse>{Error{}, std::move(response)};
}

// RFC 3986 authority for a request Host override: no userinfo, path, query,
// fragment, control or whitespace.
inline bool valid_request_authority(std::string_view value) {
    return !value.empty() && !contains_invalid_url_byte(value) && !has_leading_or_trailing_ws(value) &&
           value.find_first_of("/@?#") == std::string_view::npos;
}

// Builds the HTTP/1.1 request head. Shared by the one-shot exchange and the
// persistent connection's writer; the body is written separately.
inline Error build_h1_request(std::string &request, Method method, std::string_view path_query,
                              std::string_view authority, const Headers &headers, std::size_t body_size,
                              bool keep_alive, std::string_view absolute_target = {},
                              std::string_view proxy_authorization = {}, std::string_view method_token = {}) {
    const auto method_text = method_token.empty() ? to_string(method) : method_token;
    if (!is_http_token(method_text)) {
        return make_error_code(std::errc::invalid_argument);
    }
    request.clear();
    request.reserve(256);
    request += method_text;
    request += ' ';
    request += absolute_target.empty() ? path_query : absolute_target;
    request += " HTTP/1.1\r\n";
    std::string_view host_value = authority;
    if (headers.contains(field::host)) {
        if (headers.count(field::host) != 1) {
            return make_error_code(std::errc::invalid_argument);
        }
        const auto host = *headers.get(field::host);
        if (!host.empty()) {
            if (!valid_request_authority(host)) {
                return make_error_code(std::errc::invalid_argument);
            }
            host_value = host;
        }
    }
    request += "host: ";
    request += host_value;
    request += "\r\n";
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::content_length ||
               name == field::transfer_encoding;
    };
    if (!append_serialized_headers(request, headers, skip)) {
        return make_error_code(std::errc::invalid_argument);
    }
    if (!proxy_authorization.empty()) {
        request += "proxy-authorization: ";
        request += proxy_authorization;
        request += "\r\n";
    }
    if (!keep_alive) {
        request += "connection: close\r\n";
    }
    if (body_size != 0 || method == Method::Post || method == Method::Put || method == Method::Patch) {
        request += "content-length: ";
        request += std::to_string(body_size);
        request += "\r\n";
    }
    request += "\r\n";
    return Error{};
}

// HTTP/2 :authority follows Go's Request.Host override: an explicit host header
// replaces the URL authority; an absent/empty host falls back to the URL.
inline std::optional<std::string> h2_request_authority(const Headers &headers, std::string_view fallback) {
    const auto host = headers.get(field::host);
    if (!host.has_value() || host->empty()) {
        return std::string{fallback};
    }
    if (!valid_request_authority(*host)) {
        return std::nullopt;
    }
    return std::string{*host};
}

// Whether `initial` already contains a complete final response head (possibly
// after skipped 1xx heads). The persistent connection's read loop uses this to
// answer an early final response while the request body is still being written,
// without starting the response-header timeout early for an incomplete 1xx head.
inline bool h1_initial_has_complete_head(std::string_view initial, std::size_t max_header_bytes) {
    h1::H1ResponseParser parser{true};
    parser.feed(initial);
    std::size_t total_header_bytes = 0;
    for (;;) {
        const auto state = parser.parse_head();
        if (state == h1::H1ResponseParser::State::Error) {
            return true;
        }
        if (state == h1::H1ResponseParser::State::NeedMore) {
            return false;
        }
        if (max_header_bytes != 0 &&
            (total_header_bytes >= max_header_bytes || parser.consumed() > max_header_bytes - total_header_bytes)) {
            return true;
        }
        if (parser.head().status >= 200 || parser.head().status == 101) {
            return true;
        }
        total_header_bytes += parser.consumed();
        parser.reset_after_head();
    }
}

// Reads and parses one HTTP/1.1 response. `initial` carries bytes already read
// by a persistent connection's idle read loop.
template <ByteStream Stream>
capy::task<Result<ClientResponse>> read_h1_response(Stream &stream, Method method, const ClientConfig &config,
                                                    const RequestOptions &options, std::string initial = {},
                                                    bool *reusable = nullptr, Deadline absolute_head_deadline = {}) {
    if (reusable != nullptr) {
        *reusable = false;
    }
    h1::H1ResponseParser parser{true};
    if (!initial.empty()) {
        parser.feed(initial);
    }
    const auto effective_head_timeout = (options.head_timeout_set || options.head_timeout.count() > 0)
                                            ? options.head_timeout
                                            : config.response_header_timeout;
    const H1HeadReadOptions head_options{.max_header_bytes = config.max_header_bytes,
                                         .head_timeout = effective_head_timeout,
                                         .absolute_deadline = absolute_head_deadline,
                                         .skip_informational = true};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        co_return Result<ClientResponse>{head_ec, {}};
    }

    const std::size_t max_body_bytes = effective_max_body_bytes(config, options);

    const auto &head = parser.head();
    bool can_reuse = config.keep_alive && head.version == Version::Http11 && head.status != 101;
    if (header_has_token(head.headers, field::connection, "close")) {
        can_reuse = false;
    }
    const bool no_body = method == Method::Head || head.status == 204 || head.status == 304 || head.status == 101;
    if (!no_body) {
        const auto transfer_encoding = head.headers.get(field::transfer_encoding);
        const bool body_chunked = transfer_encoding.has_value() && transfer_encoding_is_chunked(*transfer_encoding);
        if (!body_chunked && !head.headers.contains(field::content_length)) {
            can_reuse = false;
        }
    }

    auto [response_ec, response] =
        co_await detail::finish_h1_response(stream, head, std::string(parser.remainder()), method, max_body_bytes,
                                            config.max_header_bytes, options.idle_timeout);
    if (!response_ec && can_reuse && reusable != nullptr) {
        *reusable = true;
    }
    co_return Result<ClientResponse>{response_ec, std::move(response)};
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> exchange(Stream &stream, Method method, const detail::ParsedUrl &url,
                                            Headers headers, const std::string &body, const ClientConfig &config,
                                            const RequestOptions &options = {}, bool *reusable = nullptr,
                                            std::size_t *bytes_written = nullptr, std::string_view absolute_target = {},
                                            std::string_view proxy_authorization = {}) {
    if (reusable != nullptr) {
        *reusable = false;
    }
    if (bytes_written != nullptr) {
        *bytes_written = 0;
    }
    std::string request;
    if (const auto build_ec =
            detail::build_h1_request(request, method, url.path_query, url.authority, headers, body.size(),
                                     config.keep_alive, absolute_target, proxy_authorization, options.method_token)) {
        co_return Result<ClientResponse>{build_ec, {}};
    }
    std::size_t written = 0;
    if (!co_await detail::write_all_counted(stream, request, written)) {
        if (bytes_written != nullptr) {
            *bytes_written = written;
        }
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!body.empty() && !co_await detail::write_all_counted(stream, body, written)) {
        if (bytes_written != nullptr) {
            *bytes_written = written;
        }
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (bytes_written != nullptr) {
        *bytes_written = written;
    }
    co_return co_await detail::read_h1_response(stream, method, config, options, {}, reusable);
}

// Persistent HTTP/1.1 connection driven by three long-lived coroutines (reader,
// writer, idle timer), following Go's persistConn readLoop/writeLoop. The
// reader is always parked on the socket, so a peer FIN on an idle connection is
// noticed immediately; the writer owns request construction. A request is
// handed over as a job and both sides rendezvous on its completion event. Reads
// are only cancelled when the connection is being closed, never to hand the
// stream to someone else.
class H1ClientConnection : public std::enable_shared_from_this<H1ClientConnection> {
  public:
    H1ClientConnection(corosio::io_context &context, std::unique_ptr<ClientByteStream> stream, ClientConfig config,
                       std::string authority, std::string absolute_prefix = {}, std::string proxy_authorization = {})
        : m_context(context), m_stream(std::move(stream)), m_config(std::move(config)),
          m_authority(std::move(authority)), m_absolute_prefix(std::move(absolute_prefix)),
          m_proxy_authorization(std::move(proxy_authorization)) {}
    H1ClientConnection(corosio::io_context &context, std::unique_ptr<capy::any_stream> stream, ClientConfig config,
                       std::string authority, std::string absolute_prefix = {}, std::string proxy_authorization = {})
        : H1ClientConnection(context, std::make_unique<ClientByteStream>(std::move(stream)), std::move(config),
                             std::move(authority), std::move(absolute_prefix), std::move(proxy_authorization)) {}

    void start() {
        m_started = true;
        m_running = 3;
        const auto token = m_stop.get_token();
        capy::run_async(m_context.get_executor(), token)(read_loop(shared_from_this()));
        capy::run_async(m_context.get_executor(), token)(write_loop(shared_from_this()));
        capy::run_async(m_context.get_executor(), token)(timer_loop(shared_from_this()));
    }

    [[nodiscard]] bool usable() const noexcept { return m_started && !m_closed && !m_dead; }

    [[nodiscard]] bool idle_expired(std::chrono::milliseconds timeout) const noexcept {
        return !m_job && timeout.count() > 0 && std::chrono::steady_clock::now() - m_last_used >= timeout;
    }

    void close() noexcept {
        if (!m_closed) {
            m_closed = true;
            m_stop.request_stop();
            // Wake a request parked on this connection so its frame unwinds.
            fail_job(make_error_code(std::errc::connection_reset));
        }
    }

    // Submits one request. The connection is exclusive: the pool only hands out
    // idle connections, so there is at most one job in flight.
    capy::task<Result<ClientResponse>> send(Method method, std::string path_query, Headers headers, std::string body,
                                            RequestOptions options, std::size_t *bytes_written = nullptr,
                                            std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        [[maybe_unused]] auto keep = shared_from_this();
        if (bytes_written != nullptr) {
            *bytes_written = 0;
        }
        if (!usable() || m_job) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        auto job = std::make_shared<Job>();
        job->method = method;
        job->path_query = std::move(path_query);
        job->headers = std::move(headers);
        job->body = std::move(body);
        job->options = options;
        job->observation = std::move(observation);
        m_job = job;
        m_awaiting_response = false;
        m_job_ready.set();

        auto [ec] = co_await job->done.wait();
        if (bytes_written != nullptr) {
            *bytes_written = job->written;
        }
        if (ec) {
            cancel_job(job);
            co_return Result<ClientResponse>{ec, {}};
        }
        if (job->error) {
            co_return Result<ClientResponse>{job->error, std::move(job->response)};
        }
        co_return Result<ClientResponse>{Error{}, std::move(job->response)};
    }

  private:
    static constexpr std::chrono::milliseconds kIdlePoll{1000};
    // When the request write fails, a response may already be in the reader
    // (an early 413 is the common case). Give it this long to land before
    // reporting broken_pipe, mirroring Go persistConn's response/write race.
    static constexpr std::chrono::milliseconds kWriteFailureGrace{100};

    struct Job {
        Method method = Method::Get;
        std::string path_query;
        Headers headers;
        std::string body;
        RequestOptions options;
        std::shared_ptr<detail::ClientObservation> observation;
        capy::async_event done;
        // Set by the reader as soon as the first response bytes arrive. The
        // head budget covers only the wait for this event; the body has its own
        // per-read idle budget.
        capy::async_event response_started;
        // Wakes the reader when the writer has finished this job's write
        // attempt (success or failure) so an early 1xx head does not start the
        // response-header timeout before the request body is fully written.
        capy::async_event write_done;
        bool write_finished = false;
        // Absolute ResponseHeaderTimeout for the whole head phase. The writer
        // arms it while waiting for the first byte; the reader hands it to the
        // head parser so the budget is not restarted midway.
        Deadline head_deadline;
        ClientResponse response;
        Error error;
        std::size_t written = 0;
        // True once the whole request is written; early responses must not reuse.
        bool fully_written = false;
    };

    void complete_job(Error ec) {
        auto job = std::move(m_job);
        m_job.reset();
        if (!job) {
            return;
        }
        job->error = ec;
        // Wake a writer parked on the head budget even when the connection
        // failed before any response byte arrived.
        job->response_started.set();
        job->done.set();
    }

    void fail_job(Error ec) {
        if (m_job) {
            complete_job(ec);
        }
    }

    // A failed write does not necessarily mean the exchange failed: the peer
    // may have answered the head before the body write hit the closed socket.
    // Wait briefly for the resident reader; only complete with broken_pipe if
    // no response arrived.
    capy::task<void> fail_write(const std::shared_ptr<Job> &job) {
        (void)co_await corosio::timeout(job->done.wait(), kWriteFailureGrace);
        if (m_job == job) {
            complete_job(make_error_code(std::errc::broken_pipe));
            finish_loops();
        }
        co_return;
    }

    void cancel_job(const std::shared_ptr<Job> &job) {
        if (m_job == job) {
            close();
            complete_job(make_error_code(std::errc::operation_canceled));
        }
    }

    // Parks on the socket for the connection's whole life. It is never
    // cancelled to hand the stream to another request; only close() stops it,
    // so a TLS stream is never resumed after an abandoned read.
    capy::task<void> read_loop([[maybe_unused]] std::shared_ptr<H1ClientConnection> self) {
        while (!m_closed) {
            std::array<char, io_buffer_size> buffer{};
            auto [ec, n] = co_await m_stream->read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec) {
                fail_job(ec);
                break;
            }
            if (n == 0) {
                fail_job(make_error_code(std::errc::connection_reset));
                break;
            }
            if (!m_awaiting_response || !m_job) {
                fail_job(make_error_code(std::errc::connection_reset));
                break;
            }
            auto job = m_job;
            if (job->observation) {
                job->observation->note_got_first_response_byte();
            }
            std::string initial(buffer.data(), n);
            if (!job->fully_written && !job->write_finished &&
                !detail::h1_initial_has_complete_head(initial, m_config.max_header_bytes)) {
                // The first bytes arrived while the request body was still
                // being written (typically 103 Early Hints). Wait for the
                // writer to finish before applying the response-header budget,
                // matching Go's ResponseHeaderTimeout starting after write.
                while (!job->write_finished && m_job == job && !m_closed) {
                    job->write_done.clear();
                    if (job->write_finished || m_job != job || m_closed) {
                        break;
                    }
                    auto [wait_ec] = co_await job->write_done.wait();
                    if (wait_ec) {
                        break;
                    }
                }
                if (m_job != job || m_closed) {
                    break;
                }
            }
            job->response_started.set();
            bool reusable = false;
            auto [response_ec, response] = co_await read_h1_response(*m_stream, job->method, m_config, job->options,
                                                                     std::move(initial), &reusable, job->head_deadline);
            job->response = std::move(response);
            m_awaiting_response = false;
            m_last_used = std::chrono::steady_clock::now();
            // A half-written request must not be pooled (Go does the same).
            if (!job->fully_written) {
                reusable = false;
            }
            complete_job(response_ec);
            if (response_ec || !reusable) {
                break;
            }
        }
        finish_loops();
        loop_exited();
    }

    capy::task<void> write_loop([[maybe_unused]] std::shared_ptr<H1ClientConnection> self) {
        while (!m_closed) {
            m_job_ready.clear();
            if (!m_job) {
                auto [ec] = co_await m_job_ready.wait();
                if (ec) {
                    break;
                }
                continue;
            }
            auto job = m_job;
            // Publish progress so a read-first failure never replays a non-idempotent request.
            job->written = 0;
            {
                std::string target;
                if (!m_absolute_prefix.empty()) {
                    target = m_absolute_prefix + job->path_query;
                }
                std::string request;
                if (const auto build_ec = build_h1_request(request, job->method, job->path_query, m_authority,
                                                           job->headers, job->body.size(), true, target,
                                                           m_proxy_authorization, job->options.method_token)) {
                    job->write_finished = true;
                    job->write_done.set();
                    if (job->observation) {
                        job->observation->note_wrote_request(build_ec);
                    }
                    complete_job(build_ec);
                    continue;
                }
                // Set before writing: the reader may receive the response as
                // soon as the request hits the wire.
                m_awaiting_response = true;
                if (!co_await write_all_counted(*m_stream, request, job->written)) {
                    job->write_finished = true;
                    job->write_done.set();
                    if (job->observation) {
                        job->observation->note_wrote_request(make_error_code(std::errc::broken_pipe));
                    }
                    co_await fail_write(job);
                    break;
                }
                if (job->observation) {
                    job->observation->note_wrote_headers();
                }
                if (!job->body.empty() && !co_await write_all_counted(*m_stream, job->body, job->written)) {
                    job->write_finished = true;
                    job->write_done.set();
                    if (job->observation) {
                        job->observation->note_wrote_request(make_error_code(std::errc::broken_pipe));
                    }
                    co_await fail_write(job);
                    break;
                }
                if (job->observation) {
                    job->observation->note_wrote_request(Error{});
                }
            }
            job->fully_written = true;
            job->write_finished = true;
            job->write_done.set();
            // The head budget only covers the wait for the first response
            // bytes; `read_h1_response` applies it to the rest of the head and
            // `idle_timeout` to the body. The per-request override falls back
            // to ResponseHeaderTimeout, exactly like `read_h1_response`.
            const auto head_budget = (job->options.head_timeout_set || job->options.head_timeout.count() > 0)
                                         ? job->options.head_timeout
                                         : m_config.response_header_timeout;
            // One absolute deadline for both the first-byte wait here and the
            // rest of the head parsed by the reader.
            job->head_deadline = detail::deadline_after(head_budget);
            if (head_budget.count() > 0) {
                auto [ec] = co_await corosio::timeout(job->response_started.wait(), head_budget);
                if (ec == capy::cond::timeout) {
                    fail_job(make_client_error(ClientErrc::response_head_timeout));
                    finish_loops();
                    break;
                }
                if (ec) {
                    break;
                }
            }
            auto [ec] = co_await job->done.wait();
            if (ec) {
                break;
            }
        }
        finish_loops();
        loop_exited();
    }

    // Idle expiry only: keeping it out of the read loop means no socket read is
    // ever cancelled while the connection stays open.
    capy::task<void> timer_loop([[maybe_unused]] std::shared_ptr<H1ClientConnection> self) {
        while (!m_closed) {
            auto [ec] = co_await corosio::delay(kIdlePoll);
            if (ec || m_closed) {
                break;
            }
            if (!m_awaiting_response && !m_job && idle_expired(m_config.idle_connection_timeout)) {
                close();
                break;
            }
        }
        loop_exited();
    }

    // The last of the three loops closes the stream. That is the only point
    // where no read/write can still reference it.
    void loop_exited() noexcept {
        if (m_running == 0) {
            return;
        }
        if (--m_running == 0) {
            m_stream.reset();
            m_dead = true;
        }
    }

    void finish_loops() {
        m_dead = true;
        close();
        if (m_job) {
            complete_job(make_error_code(std::errc::connection_reset));
        }
    }

    corosio::io_context &m_context;
    std::unique_ptr<ClientByteStream> m_stream;
    ClientConfig m_config;
    std::string m_authority;
    std::string m_absolute_prefix;
    std::string m_proxy_authorization;
    std::stop_source m_stop;
    capy::async_event m_job_ready;
    std::shared_ptr<Job> m_job;
    std::chrono::steady_clock::time_point m_last_used{std::chrono::steady_clock::now()};
    std::uint32_t m_running = 0;
    bool m_awaiting_response = false;
    bool m_started = false;
    bool m_closed = false;
    bool m_dead = false;
};

template <ByteStream Stream>
capy::task<bool> write_frame(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                             std::string_view payload) {
    std::string frame;
    frame.reserve(h2::kH2FrameHeaderSize + payload.size());
    h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
    frame.append(payload);
    co_return co_await write_all(stream, frame);
}

// Injects an operation-owned stop source into an inner stream awaitable while
// forwarding cancellation from the parent coroutine's stop token into the same
// source. Used to abort an in-flight socket write when an H2 session closes.
template <class Awaiter> class client_stop_operation {
  public:
    client_stop_operation(Awaiter &&awaiter, std::stop_source &source)
        : m_source(&source), m_inner(std::move(awaiter)) {}
    client_stop_operation(const client_stop_operation &) = delete;
    client_stop_operation &operator=(const client_stop_operation &) = delete;
    client_stop_operation(client_stop_operation &&other) noexcept(std::is_nothrow_move_constructible_v<Awaiter>)
        : m_source(other.m_source), m_inner_env(other.m_inner_env), m_inner(std::move(other.m_inner)) {}
    client_stop_operation &operator=(client_stop_operation &&) = delete;
    ~client_stop_operation() { destroy_parent_callback(); }

    [[nodiscard]] bool await_ready() { return m_inner.await_ready(); }

    auto await_suspend(std::coroutine_handle<> handle, capy::await_context const *env) {
        new (m_cb_storage) parent_callback(env->stop_token, parent_forwarder{m_source});
        m_cb_active = true;
        m_inner_env = {env->executor, m_source->get_token(), env->frame_allocator, env->chain};
        return m_inner.await_suspend(handle, &m_inner_env);
    }

    decltype(auto) await_resume() {
        decltype(auto) result = m_inner.await_resume();
        destroy_parent_callback();
        return result;
    }

  private:
    struct parent_forwarder {
        std::stop_source *source;
        void operator()() const noexcept { source->request_stop(); }
    };
    using parent_callback = std::stop_callback<parent_forwarder>;

    void destroy_parent_callback() noexcept {
        if (m_cb_active) {
            std::launder(reinterpret_cast<parent_callback *>(m_cb_storage))->~parent_callback();
            m_cb_active = false;
        }
    }

    std::stop_source *m_source;
    capy::await_context m_inner_env{};
    Awaiter m_inner;
    alignas(parent_callback) unsigned char m_cb_storage[sizeof(parent_callback)];
    bool m_cb_active = false;
};

// Write a frame with a progress budget: every positive write re-arms the
// deadline, matching Go http2.Transport.WriteByteTimeout. A timeout closes the
// connection because a partially written frame cannot be resynchronised.
template <ByteStream Stream>
capy::task<bool> write_all_progress(Stream &stream, std::string_view bytes, std::chrono::milliseconds progress,
                                    Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    if (progress.count() <= 0 && !absolute.has_value() && cancel_source == nullptr) {
        co_return co_await write_all(stream, bytes);
    }
    while (!bytes.empty()) {
        const Deadline deadline = operation_deadline(absolute, progress);
        if (deadline.has_value() && expired(deadline)) {
            co_return false;
        }
        const auto buffer = capy::const_buffer(bytes.data(), bytes.size());
        std::size_t n = 0;
        if (cancel_source == nullptr) {
            if (!deadline.has_value()) {
                co_return co_await write_all(stream, bytes);
            }
            auto [ec, written] = co_await corosio::timeout(stream.write_some(buffer), *deadline);
            if (ec || written == 0) {
                co_return false;
            }
            n = written;
        } else if (!deadline.has_value()) {
            auto [ec, written] = co_await client_stop_operation{stream.write_some(buffer), *cancel_source};
            if (ec || written == 0) {
                co_return false;
            }
            n = written;
        } else {
            auto [ec, written] =
                co_await corosio::timeout(client_stop_operation{stream.write_some(buffer), *cancel_source}, *deadline);
            if (ec || written == 0) {
                co_return false;
            }
            n = written;
        }
        bytes.remove_prefix(n);
    }
    co_return true;
}

template <ByteStream Stream>
capy::task<bool> write_frame_progress(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                      std::string_view payload, std::chrono::milliseconds progress,
                                      Deadline absolute = {}, std::stop_source *cancel_source = nullptr) {
    if (progress.count() <= 0 && !absolute.has_value() && cancel_source == nullptr) {
        co_return co_await write_frame(stream, type, flags, id, payload);
    }
    std::string frame;
    frame.reserve(h2::kH2FrameHeaderSize + payload.size());
    h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
    frame.append(payload);
    co_return co_await write_all_progress(stream, frame, progress, absolute, cancel_source);
}

// SETTINGS_ENABLE_PUSH = 0: this client cannot consume a promised stream.
inline std::string h2_client_settings() {
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(h2::H2_SETTINGS_ENABLE_PUSH));
    h2::append_u32(settings, 0);
    return settings;
}

// Runs one boolean write with an optional deadline. A peer that stops reading
// while we upload must not park the client forever.
template <ByteStream Stream>
capy::task<Result<bool>> write_frame_result(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                            std::string_view payload, std::stop_source *cancel_source = nullptr) {
    if (cancel_source == nullptr) {
        co_return Result<bool>{Error{}, co_await write_frame(stream, type, flags, id, payload)};
    }
    std::string frame;
    frame.reserve(h2::kH2FrameHeaderSize + payload.size());
    h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
    frame.append(payload);
    co_return Result<bool>{Error{},
                           co_await write_all_progress(stream, frame, std::chrono::milliseconds{0}, {}, cancel_source)};
}

template <typename Awaitable>
capy::task<Result<bool>> io_with_timeout(Awaitable op, std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0) {
        co_return co_await std::move(op);
    }
    auto [ec, ok] = co_await corosio::timeout(std::move(op), timeout);
    if (ec == capy::cond::timeout) {
        co_return Result<bool>{make_client_error(ClientErrc::body_idle_timeout), false};
    }
    co_return Result<bool>{ec, ok};
}

// Reads h2 frames from a connection, preferring bytes already buffered (the
// h2c-Upgrade path reads the 101 head first, so the server preface may already
// be in that buffer).
template <ByteStream Stream> class H2FrameReader {
  public:
    H2FrameReader(Stream &stream, std::string initial, std::chrono::milliseconds head_timeout = {},
                  std::chrono::milliseconds idle_timeout = {})
        : m_stream(stream), m_buf(std::move(initial)), m_head_timeout(head_timeout), m_idle_timeout(idle_timeout) {
        if (head_timeout.count() > 0) {
            m_head_deadline = deadline_after(head_timeout);
        }
    }

    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_buf.size() - m_read_offset < size) {
            compact();
            std::array<char, io_buffer_size> buffer{};
            auto [ec, n] = co_await read_some(buffer);
            if (ec) {
                co_return Result<std::string>{ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            m_buf.append(buffer.data(), n);
        }
        std::string out{m_buf.data() + m_read_offset, size};
        m_read_offset += size;
        if (m_read_offset == m_buf.size()) {
            m_buf.clear();
            m_read_offset = 0;
        }
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    void head_done() noexcept {
        m_head_done = true;
        m_head_deadline.reset();
    }

    // Arms the absolute head budget. Used by the one-shot h2 path, where Go
    // starts ResponseHeaderTimeout only after the request body is written.
    void start_head_timeout(std::chrono::milliseconds timeout) {
        if (m_head_done || timeout.count() <= 0) {
            return;
        }
        m_head_timeout = timeout;
        m_head_deadline = deadline_after(timeout);
    }

  private:
    capy::task<Result<std::size_t>> read_some(std::array<char, io_buffer_size> &buffer) {
        if (m_head_done) {
            if (m_idle_timeout.count() <= 0) {
                co_return co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            }
            auto [ec, n] = co_await corosio::timeout(
                m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), m_idle_timeout);
            if (ec == capy::cond::timeout) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::body_idle_timeout), 0};
            }
            co_return Result<std::size_t>{ec, n};
        }
        if (m_head_deadline.has_value()) {
            if (expired(m_head_deadline)) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::response_head_timeout), 0};
            }
            auto [ec, n] = co_await corosio::timeout(
                m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), *m_head_deadline);
            if (ec == capy::cond::timeout) {
                co_return Result<std::size_t>{make_client_error(ClientErrc::response_head_timeout), 0};
            }
            co_return Result<std::size_t>{ec, n};
        }
        co_return co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
    }

    // Drop consumed bytes in one move per 4 KiB instead of on every frame.
    void compact() {
        if (m_read_offset < 4096) {
            return;
        }
        m_buf.erase(0, m_read_offset);
        m_read_offset = 0;
    }

    Stream &m_stream;
    std::string m_buf;
    std::size_t m_read_offset{0};
    std::chrono::milliseconds m_head_timeout;
    std::chrono::milliseconds m_idle_timeout;
    Deadline m_head_deadline;
    bool m_head_done{false};
};

// HTTP/2 ignores a malformed or repeated Content-Length (Go does the same);
// HTTP/1 keeps its strict rejection.
inline std::optional<std::size_t> h2_response_content_length(const Headers &headers) {
    if (headers.count(field::content_length) != 1) {
        return std::nullopt;
    }
    const auto value = headers.get(field::content_length);
    std::uint64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(value->data(), value->data() + value->size(), parsed);
    if (ec != std::errc{} || ptr != value->data() + value->size() ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(parsed);
}

inline bool h2_response_has_body(Method method, int status) noexcept {
    return method != Method::Head && method != Method::Connect && status != 204 && status != 304;
}

// std::nullopt: the data seen so far is consistent with Content-Length.
inline std::optional<Error> h2_body_length_error(std::size_t received, std::optional<std::size_t> expected,
                                                 bool end_stream, Method method, int status) {
    if (!expected.has_value() || !h2_response_has_body(method, status)) {
        return std::nullopt;
    }
    if (received > *expected) {
        return make_error_code(std::errc::protocol_error);
    }
    if (end_stream && received < *expected) {
        return make_error_code(std::errc::connection_reset);
    }
    return std::nullopt;
}

// Accumulates the response to stream 1 from HEADERS/CONTINUATION/DATA frames.
// Shared by the plain reader below and by the request-sending loop, which may
// see the response while it is still waiting for window credit.
class H2ResponseReader {
  public:
    H2ResponseReader(std::size_t max_header_bytes, std::size_t max_body_bytes, Method method = Method::Get)
        : m_max_header_bytes(max_header_bytes), m_max_body_bytes(max_body_bytes), m_method(method) {
        m_response.version = Version::Http2;
        m_decoder.set_max_list_size(max_header_bytes != 0 ? max_header_bytes : std::numeric_limits<std::size_t>::max());
    }

    [[nodiscard]] bool headers_done() const noexcept { return m_headers_done; }
    [[nodiscard]] bool in_header_block() const noexcept { return m_header_partial; }

    // 0 = need more, 1 = complete, -1 = error (error()).
    int on_headers(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 1) {
            return 0;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Continuation) && !m_header_partial) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        std::string_view block = payload;
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            // PADDED/PRIORITY are undefined on CONTINUATION and must be ignored.
            if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
                if (block.empty()) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                const std::size_t padding = static_cast<unsigned char>(block.front());
                block.remove_prefix(1);
                if (block.size() < padding) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                block.remove_suffix(padding);
            }
            if ((frame.flags & h2::H2_FLAG_PRIORITY) != 0) {
                if (block.size() < 5) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                block.remove_prefix(5);
            }
        }
        m_header_block.append(block);
        // A compressed block is not a body: bound it before the next read so
        // an endless HEADERS/CONTINUATION run cannot grow the buffer.
        if (m_max_header_bytes != 0 && m_header_block.size() > m_max_header_bytes) {
            m_error = make_error_code(std::errc::message_size);
            return -1;
        }
        if ((frame.flags & h2::H2_FLAG_END_HEADERS) == 0) {
            m_header_partial = true;
            return 0;
        }
        m_header_partial = false;
        std::vector<h2::HpackHeader> fields;
        if (!m_decoder.decode(m_header_block, fields)) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        m_header_block.clear();
        if (m_headers_done) {
            // Trailing HEADERS MUST carry END_STREAM and contain regular fields only.
            if ((frame.flags & h2::H2_FLAG_END_STREAM) == 0) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            for (const auto &field : fields) {
                if (field.name.empty() || field.name.front() == ':' || !is_http_token(field.name) ||
                    contains_invalid_field_value(field.value) || is_connection_specific_field(field.name) ||
                    field.name == field::te || std::any_of(field.name.begin(), field.name.end(), [](unsigned char c) {
                        return c >= 'A' && c <= 'Z';
                    })) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
            }
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        int status = -1;
        bool status_seen = false;
        bool regular_seen = false;
        for (const auto &field : fields) {
            if (field.name.empty()) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            if (field.name.front() == ':') {
                if (regular_seen || field.name != ":status" || status_seen) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                const auto parsed = parse_int(field.value);
                if (!parsed.has_value() || *parsed < 100 || *parsed > 999) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
                status = *parsed;
                status_seen = true;
                continue;
            }
            regular_seen = true;
            if (!is_http_token(field.name) || contains_invalid_field_value(field.value) ||
                is_connection_specific_field(field.name) || field.name == field::te ||
                std::any_of(field.name.begin(), field.name.end(),
                            [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
        }
        if (!status_seen) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        // 101 is not a valid HTTP/2 response status (RFC 9113 §8.1).
        if (status == 101) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        // 1xx is informational, but END_STREAM on it is malformed.
        if (status < 200) {
            if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            return 0;
        }
        m_response.status = status;
        for (const auto &field : fields) {
            if (!field.name.empty() && field.name.front() == ':') {
                continue;
            }
            m_response.headers.add(field.name, field.value);
        }
        m_response_headers = true;
        m_headers_done = true;
        m_content_length = h2_response_content_length(m_response.headers);
        if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        return 0;
    }

    int on_data(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 1) {
            return 0;
        }
        if (!m_response_headers) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        if (!h2_response_has_body(m_method, m_response.status)) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        std::string_view data = payload;
        if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            const std::size_t padding = static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            if (data.size() < padding) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            data.remove_suffix(padding);
        }
        if (m_max_body_bytes != 0 && m_response.body.size() + data.size() > m_max_body_bytes) {
            m_error = make_error_code(std::errc::message_size);
            return -1;
        }
        if (const auto err = h2_body_length_error(m_response.body.size() + data.size(), m_content_length, false,
                                                  m_method, m_response.status)) {
            m_error = *err;
            return -1;
        }
        m_response.body.append(data);
        if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
            if (!m_response_headers) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            if (const auto err =
                    h2_body_length_error(m_response.body.size(), m_content_length, true, m_method, m_response.status)) {
                m_error = *err;
                return -1;
            }
            m_complete = true;
            return 1;
        }
        return 0;
    }

    [[nodiscard]] bool complete() const noexcept { return m_complete; }
    [[nodiscard]] Error error() const noexcept { return m_error; }
    [[nodiscard]] ClientResponse take() { return std::move(m_response); }

  private:
    std::size_t m_max_header_bytes;
    std::size_t m_max_body_bytes;
    Method m_method;
    std::optional<std::size_t> m_content_length;
    h2::HpackDecoder m_decoder;
    ClientResponse m_response;
    std::string m_header_block;
    bool m_header_partial{false};
    bool m_response_headers{false};
    bool m_headers_done{false};
    bool m_complete{false};
    Error m_error{};
};

// One frame read off the wire, with its payload already read.
struct H2ReadFrame {
    h2::H2FrameHeader header;
    std::string payload;
};

// Reads one frame and applies the connection-wide framing checks both response
// drivers share: CONTINUATION ordering and the stream-id rules of RFC 9113 §6.
template <class Reader>
capy::task<Result<H2ReadFrame>> read_h2_frame(Reader &reader, const H2ResponseReader &response) {
    auto [head_ec, head] = co_await reader.read_exact(h2::kH2FrameHeaderSize);
    if (head_ec) {
        co_return Result<H2ReadFrame>{head_ec, {}};
    }
    h2::H2FrameHeader frame;
    if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_recv_frame_size) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    auto [payload_ec, payload] = co_await reader.read_exact(frame.length);
    if (payload_ec) {
        co_return Result<H2ReadFrame>{payload_ec, {}};
    }
    const auto type = static_cast<h2::H2FrameType>(frame.type);
    if (response.in_header_block() && type != h2::H2FrameType::Continuation) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if ((type == h2::H2FrameType::Ping || type == h2::H2FrameType::Settings) && frame.stream_id != 0) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    if ((type == h2::H2FrameType::Data || type == h2::H2FrameType::Headers || type == h2::H2FrameType::RstStream ||
         type == h2::H2FrameType::Priority || type == h2::H2FrameType::PushPromise) &&
        frame.stream_id == 0) {
        co_return Result<H2ReadFrame>{make_error_code(std::errc::protocol_error), {}};
    }
    co_return Result<H2ReadFrame>{Error{}, H2ReadFrame{frame, std::move(payload)}};
}

// Handles the frames that drive the response state machine (HEADERS, DATA,
// RST_STREAM, GOAWAY). Returns the completed response when one of them ends the
// exchange, or nullopt when the caller should keep reading.
template <ByteStream Stream, class Reader>
capy::task<std::optional<Result<ClientResponse>>>
handle_h2_response_frame(Stream &stream, Reader &reader, H2ResponseReader &response, const h2::H2FrameHeader &frame,
                         std::string_view payload) {
    switch (static_cast<h2::H2FrameType>(frame.type)) {
    case h2::H2FrameType::Headers:
    case h2::H2FrameType::Continuation: {
        const int rc = response.on_headers(frame, payload);
        if (rc < 0) {
            co_return std::make_optional(Result<ClientResponse>{response.error(), response.take()});
        }
        if (rc > 0) {
            co_return std::make_optional(Result<ClientResponse>{Error{}, response.take()});
        }
        if (response.headers_done()) {
            reader.head_done();
        }
        break;
    }
    case h2::H2FrameType::Data: {
        const int rc = response.on_data(frame, payload);
        if (rc < 0) {
            co_return std::make_optional(Result<ClientResponse>{response.error(), response.take()});
        }
        if (frame.stream_id == 1 && !payload.empty()) {
            std::string increment;
            h2::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
            (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 0, increment);
            (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 1, increment);
        }
        if (rc > 0) {
            co_return std::make_optional(Result<ClientResponse>{Error{}, response.take()});
        }
        break;
    }
    case h2::H2FrameType::RstStream:
        if (frame.stream_id == 1) {
            co_return std::make_optional(
                Result<ClientResponse>{make_error_code(std::errc::connection_reset), response.take()});
        }
        break;
    case h2::H2FrameType::Goaway: {
        // RFC 9113 §6.8: a GOAWAY with last-stream-id >= 1 (this exchange's
        // only stream) leaves the stream eligible to complete; only a smaller
        // last-stream-id means stream 1 was not processed. Malformed GOAWAY is
        // a protocol error.
        if (frame.stream_id != 0 || payload.size() < 8) {
            co_return std::make_optional(
                Result<ClientResponse>{make_error_code(std::errc::protocol_error), response.take()});
        }
        if ((h2::read_u32(payload, 0) & 0x7fffffffu) < 1) {
            co_return std::make_optional(
                Result<ClientResponse>{make_error_code(std::errc::connection_reset), response.take()});
        }
        break;
    }
    case h2::H2FrameType::Priority:
    case h2::H2FrameType::Settings:
    case h2::H2FrameType::PushPromise:
    case h2::H2FrameType::Ping:
    case h2::H2FrameType::WindowUpdate:
        break;
    default:
        break;
    }
    co_return std::nullopt;
}

// Reads the response to stream 1. Used by the h2c-Upgrade path (where the
// request was already sent as HTTP/1.1 and became stream 1, so no HEADERS frame
// is written here).
template <ByteStream Stream, class Reader>
capy::task<Result<ClientResponse>> read_h2_stream1(Stream &stream, Reader &reader, std::size_t max_header_bytes,
                                                   std::size_t max_body_bytes, Method method = Method::Get) {
    H2ResponseReader response(max_header_bytes, max_body_bytes, method);
    for (;;) {
        auto [frame_ec, f] = co_await read_h2_frame(reader, response);
        if (frame_ec) {
            co_return Result<ClientResponse>{frame_ec, {}};
        }
        switch (static_cast<h2::H2FrameType>(f.header.type)) {
        case h2::H2FrameType::Settings:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {});
            }
            break;
        case h2::H2FrameType::Ping:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, f.payload);
            }
            break;
        case h2::H2FrameType::WindowUpdate:
            break;
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
        case h2::H2FrameType::Data:
        case h2::H2FrameType::RstStream:
        case h2::H2FrameType::Goaway: {
            auto outcome = co_await handle_h2_response_frame(stream, reader, response, f.header, f.payload);
            if (outcome) {
                co_return std::move(*outcome);
            }
            break;
        }
        case h2::H2FrameType::Priority:
        case h2::H2FrameType::PushPromise:
            break;
        default:
            break;
        }
    }
}

// A peer may advertise a larger SETTINGS_MAX_FRAME_SIZE, but 16384 is the
// default every peer must accept before its SETTINGS arrive.
inline constexpr std::size_t h2_default_max_frame_payload = 16384;

// Splits a header block into HEADERS + CONTINUATION frames, none larger than
// the default frame size. END_STREAM belongs to the first frame only, because a
// CONTINUATION cannot carry it.
template <ByteStream Stream>
capy::task<bool> write_header_block_progress(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream,
                                             std::chrono::milliseconds progress, Deadline absolute = {},
                                             std::stop_source *cancel_source = nullptr) {
    std::size_t offset = 0;
    bool first = true;
    do {
        const std::size_t chunk = std::min(h2_default_max_frame_payload, block.size() - offset);
        std::uint8_t flags = 0;
        if (first && end_stream) {
            flags |= h2::H2_FLAG_END_STREAM;
        }
        if (offset + chunk == block.size()) {
            flags |= h2::H2_FLAG_END_HEADERS;
        }
        const auto type = first ? h2::H2FrameType::Headers : h2::H2FrameType::Continuation;
        if (!co_await write_frame_progress(stream, type, flags, id, block.substr(offset, chunk), progress, absolute,
                                           cancel_source)) {
            co_return false;
        }
        first = false;
        offset += chunk;
    } while (offset < block.size());
    co_return true;
}

template <ByteStream Stream>
capy::task<bool> write_header_block(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream) {
    co_return co_await write_header_block_progress(stream, block, id, end_stream, std::chrono::milliseconds{0});
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers,
                                               const std::string &body, const ClientConfig &config,
                                               const RequestOptions &options = {}) {
    if (!co_await write_all(stream, h2::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await write_frame(stream, h2::H2FrameType::Settings, 0, 0, h2_client_settings())) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    const auto authority = h2_request_authority(headers, url.authority);
    if (!authority.has_value()) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    std::string block;
    h2::hpack_append_literal(block, ":method",
                             options.method_token.empty() ? std::string{to_string(method)} : options.method_token);
    h2::hpack_append_literal(block, ":path", url.path_query);
    h2::hpack_append_literal(block, ":scheme", url.tls ? "https" : "http");
    h2::hpack_append_literal(block, ":authority", *authority);
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == field::host || header.first == field::content_length) {
            continue;
        }
        // HPACK cannot split a field, but an invalid name/value is still a
        // request the peer would reject; refuse it here instead of emitting it.
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        h2::hpack_append_literal(block, header.first, header.second);
    }
    if (!body.empty()) {
        h2::hpack_append_literal(block, field::content_length, std::to_string(body.size()));
    }
    if (!co_await write_header_block(stream, block, 1, body.empty())) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    // Send the body within the peer's flow-control windows, reading the frames
    // that grant more credit. A body larger than the initial 65535-byte window
    // must not be pushed out in one burst: the peer would answer with
    // FLOW_CONTROL_ERROR.
    const auto head_budget = (options.head_timeout_set || options.head_timeout.count() > 0)
                                 ? options.head_timeout
                                 : config.response_header_timeout;
    const auto frame_progress = options.idle_timeout.count() > 0 ? options.idle_timeout : config.write_byte_timeout;
    H2FrameReader<Stream> reader(stream, {}, std::chrono::milliseconds{0}, frame_progress);
    H2ResponseReader response(config.max_header_bytes, effective_max_body_bytes(config, options), method);
    constexpr std::int64_t kDefaultWindow = 65535;
    constexpr std::int64_t kMaxWindow = 0x7fffffff;
    std::int64_t conn_window = kDefaultWindow;
    std::int64_t stream_window = kDefaultWindow;
    std::int64_t peer_initial_window = kDefaultWindow;
    std::uint32_t peer_max_frame = h2_default_max_frame_payload;
    std::size_t offset = 0;
    bool body_sent = body.empty();
    bool head_timer_started = false;
    for (;;) {
        while (!body_sent) {
            const auto allowed = std::min({conn_window, stream_window, static_cast<std::int64_t>(peer_max_frame)});
            if (allowed <= 0) {
                break;
            }
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), body.size() - offset);
            const bool last = offset + chunk == body.size();
            auto [write_ec, written] = co_await io_with_timeout(
                write_frame_result(stream, h2::H2FrameType::Data, last ? h2::H2_FLAG_END_STREAM : 0, 1,
                                   std::string_view{body}.substr(offset, chunk)),
                frame_progress);
            if (write_ec) {
                co_return Result<ClientResponse>{write_ec, {}};
            }
            if (!written) {
                co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
            }
            conn_window -= static_cast<std::int64_t>(chunk);
            stream_window -= static_cast<std::int64_t>(chunk);
            offset += chunk;
            if (last) {
                body_sent = true;
            }
        }
        if (body_sent && !head_timer_started) {
            // Go starts ResponseHeaderTimeout once the request body is written.
            reader.start_head_timeout(head_budget);
            head_timer_started = true;
        }
        // A complete early response ends the exchange; keep uploading only the
        // bytes already granted by the current windows.
        if (response.complete()) {
            co_return Result<ClientResponse>{Error{}, response.take()};
        }

        auto [frame_ec, f] = co_await read_h2_frame(reader, response);
        if (frame_ec) {
            co_return Result<ClientResponse>{frame_ec, {}};
        }
        switch (static_cast<h2::H2FrameType>(f.header.type)) {
        case h2::H2FrameType::Settings:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                if (!co_await write_frame(stream, h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {})) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
                }
                const auto settings = h2::parse_settings(f.payload);
                if (!settings) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                if (settings->initial_window_size) {
                    const std::uint32_t value = *settings->initial_window_size;
                    if (value > kMaxWindow) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    stream_window += static_cast<std::int64_t>(value) - peer_initial_window;
                    peer_initial_window = value;
                    if (stream_window > kMaxWindow) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (settings->max_frame_size) {
                    const std::uint32_t value = *settings->max_frame_size;
                    if (value < h2_default_max_frame_payload || value > h2_max_frame_size_setting) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    peer_max_frame = value;
                }
            }
            break;
        case h2::H2FrameType::Ping:
            if ((f.header.flags & h2::H2_FLAG_ACK) == 0) {
                if (!co_await write_frame(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, f.payload)) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
                }
            }
            break;
        case h2::H2FrameType::WindowUpdate: {
            if (f.header.length != 4) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            const std::uint32_t increment = h2::read_u32(f.payload, 0) & 0x7fffffffu;
            if (increment == 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            if (f.header.stream_id == 0) {
                conn_window += increment;
                if (conn_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            } else if (f.header.stream_id == 1) {
                stream_window += increment;
                if (stream_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            }
            break;
        }
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
        case h2::H2FrameType::Data:
        case h2::H2FrameType::RstStream:
        case h2::H2FrameType::Goaway: {
            auto outcome = co_await handle_h2_response_frame(stream, reader, response, f.header, f.payload);
            if (outcome) {
                co_return std::move(*outcome);
            }
            break;
        }
        case h2::H2FrameType::Priority:
        case h2::H2FrameType::PushPromise:
            break;
        default:
            break;
        }
    }
}

// Maps an RST_STREAM error code to the client taxonomy. Shared by the
// streaming transport and the buffered session so a reset is not always
// reported as connection_reset.
inline Error h2_rst_stream_error(std::string_view payload) {
    if (payload.size() != 4) {
        return make_error_code(std::errc::protocol_error);
    }
    switch (h2::read_u32(payload, 0)) {
    case h2::H2_REFUSED_STREAM:
        return make_error_code(std::errc::connection_refused);
    case h2::H2_CANCEL:
        return make_error_code(std::errc::operation_canceled);
    case h2::H2_PROTOCOL_ERROR:
    case h2::H2_FLOW_CONTROL_ERROR:
    case h2::H2_STREAM_CLOSED:
    case h2::H2_FRAME_SIZE_ERROR:
    case h2::H2_COMPRESSION_ERROR:
        return make_error_code(std::errc::protocol_error);
    case h2::H2_ENHANCE_YOUR_CALM:
        return make_error_code(std::errc::resource_unavailable_try_again);
    default:
        return make_error_code(std::errc::connection_reset);
    }
}

// Dedicated-connection streaming transport (used by keep_alive=false and by
// the unit tests that script a single h2 connection). Defined after
// H2SessionStreamTransport and implemented over the same session state machine
// so there is only one HTTP/2 client stream implementation.
class H2StreamTransport;

// RFC 9113 §3.2 h2c Upgrade: send the request as HTTP/1.1 with `Upgrade: h2c`
// and `HTTP2-Settings`, then either read the ordinary HTTP/1.1 answer (the peer
// ignored Upgrade) or, after 101, continue with the original request as
// HTTP/2 stream 1. No HEADERS frame is sent for stream 1.
template <ByteStream Stream>
capy::task<Result<ClientResponse>>
h2c_upgrade_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers, const std::string &body,
                     const ClientConfig &config, const RequestOptions &options = {}) {
    const auto authority = h2_request_authority(headers, url.authority);
    if (!authority.has_value()) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    std::string request;
    request.reserve(320);
    request += options.method_token.empty() ? std::string{to_string(method)} : options.method_token;
    request.push_back(' ');
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += *authority;
    request += "\r\n";
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::content_length ||
               name == field::transfer_encoding || name == field::http2_settings || name == field::connection ||
               name == field::upgrade;
    };
    if (!append_serialized_headers(request, headers, skip)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
    }
    if (!body.empty() || method == Method::Post || method == Method::Put || method == Method::Patch) {
        request += "content-length: ";
        request += std::to_string(body.size());
        request += "\r\n";
    }
    request += "connection: Upgrade, HTTP2-Settings\r\nupgrade: h2c\r\nhttp2-settings: ";
    request += base64_url_encode(detail::h2_client_settings());
    request += "\r\n\r\n";
    if (!co_await detail::write_all(stream, request)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!body.empty() && !co_await detail::write_all(stream, body)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    const auto head_budget = (options.head_timeout_set || options.head_timeout.count() > 0)
                                 ? options.head_timeout
                                 : config.response_header_timeout;
    h1::H1ResponseParser parser{true};
    const H1HeadReadOptions head_options{.max_header_bytes = config.max_header_bytes,
                                         .head_timeout = head_budget,
                                         .skip_informational = true,
                                         .reset_on_read_error = true};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        co_return Result<ClientResponse>{head_ec, {}};
    }

    std::string initial(parser.remainder());
    const std::size_t max_body_bytes = effective_max_body_bytes(config, options);
    if (parser.head().status != status::switching_protocols) {
        co_return co_await detail::finish_h1_response(stream, parser.head(), std::move(initial), method, max_body_bytes,
                                                      config.max_header_bytes, options.idle_timeout);
    }
    bool upgrade_h2c = false;
    parser.head().headers.for_each(
        field::upgrade, [&upgrade_h2c](std::string_view value) { upgrade_h2c = value_has_token(value, "h2c"); });
    if (!upgrade_h2c || parser.head().version != Version::Http11 ||
        !header_has_token(parser.head().headers, field::connection, field::upgrade)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }

    if (!co_await detail::write_all(stream, h2::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await detail::write_frame(stream, h2::H2FrameType::Settings, 0, 0, detail::h2_client_settings())) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    H2FrameReader<Stream> reader(stream, std::move(initial), head_budget, options.idle_timeout);
    co_return co_await read_h2_stream1(stream, reader, config.max_header_bytes, max_body_bytes, method);
}

// One Accept-Encoding value: gzip by default (Go's transport), or the caller's
// explicit list canonicalised the way the decoder later compares it. Coding
// names are case-insensitive, so "GZIP" is advertised as "gzip"; unsupported
// codings are dropped rather than advertised and then passed through raw.
inline std::string accept_encoding_value(const ClientConfig &config) {
    if (config.accept_encodings.empty()) {
        return "gzip";
    }
    std::vector<std::string> canonical;
    for (const auto &coding : config.accept_encodings) {
        const auto parsed = parse_content_coding(coding);
        std::string name;
        if (parsed == ContentCoding::Gzip) {
            name = "gzip";
        } else if (parsed == ContentCoding::Brotli) {
            name = "br";
        } else {
            continue;
        }
        if (std::find(canonical.begin(), canonical.end(), name) == canonical.end()) {
            canonical.push_back(std::move(name));
        }
    }
    if (canonical.empty()) {
        return {};
    }
    std::string out;
    for (const auto &coding : canonical) {
        if (!out.empty()) {
            out += ", ";
        }
        out += coding;
    }
    return out;
}

// Decodes a gzip/br response body the client asked for. Unknown or chained
// codings are left alone (the caller sees the raw bytes), matching Go's
// transport: it only decodes what it negotiated.
inline Error decode_response_body(ClientResponse &response, Method method, std::size_t max_body_bytes) {
    if (method == Method::Head || response.status == 204 || response.status == 304 ||
        (response.status >= 100 && response.status < 200)) {
        return {};
    }
    if (response.headers.count(field::content_encoding) != 1) {
        return {};
    }
    const auto encoding = response.headers.get(field::content_encoding);
    if (!encoding.has_value()) {
        return {};
    }
    const auto coding = parse_content_coding(*encoding);
    if (coding != ContentCoding::Gzip && coding != ContentCoding::Brotli) {
        return {};
    }
    auto decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli);
    if (!decoder) {
        return {};
    }
    // The wire body was already bounded by max_body_bytes, but compression
    // ratios are unbounded: a small gzip stream can expand to gigabytes. Bound
    // the decoded bytes as well (0 = no extra limit, the library-wide meaning).
    const std::size_t cap = max_body_bytes == 0 ? std::numeric_limits<std::size_t>::max() : max_body_bytes;
    auto bounded = decoder->write_bounded(response.body, cap);
    std::string out = std::move(bounded.data);
    if (!bounded.limit_exceeded) {
        auto tail = decoder->finish_bounded(cap - out.size());
        out += tail.data;
        bounded.limit_exceeded = tail.limit_exceeded;
    }
    if (bounded.limit_exceeded) {
        return make_error_code(std::errc::message_size);
    }
    if (decoder->failed()) {
        return make_error_code(std::errc::protocol_error);
    }
    response.body = std::move(out);
    response.uncompressed = true;
    response.headers.erase(field::content_encoding);
    response.headers.erase(field::content_length);
    return {};
}

inline Error configure_client_tls(corosio::tls_context &tls, const ClientConfig &config) {
    if (auto ec =
            tls.set_verify_mode(config.verify_peer ? corosio::tls_verify_mode::peer : corosio::tls_verify_mode::none)) {
        return ec;
    }
    if (!config.ca_file.empty()) {
        // A configured bundle that cannot be read is a configuration error, not
        // "fall back to the system roots": silently doing the latter widens what
        // the caller asked to trust.
        std::ifstream input(config.ca_file, std::ios::binary);
        if (!input) {
            return make_error_code(std::errc::no_such_file_or_directory);
        }
        const std::string ca((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (ca.empty()) {
            return make_error_code(std::errc::invalid_argument);
        }
        if (auto ec = tls.add_certificate_authority(ca)) {
            return ec;
        }
    } else if (config.verify_peer) {
        // The corosio default context loads no trust anchors; without this every
        // public HTTPS connection would fail verification.
        if (auto ec = tls.set_default_verify_paths()) {
            return ec;
        }
    }
    if (!config.certificate_chain_file.empty()) {
        if (auto ec = tls.use_certificate_chain_file(config.certificate_chain_file)) {
            return ec;
        }
    }
    if (!config.private_key_file.empty()) {
        if (auto ec = tls.use_private_key_file(config.private_key_file, corosio::tls_file_format::pem)) {
            return ec;
        }
    }
    return Error{};
}

// Whether `url` bypasses the configured proxy, following Go's httpproxy
// matchers: CIDR, IP, domain suffix, *.domain and host:port; "*" bypasses all.
inline bool no_proxy_is_ip(std::string_view host) { return is_ip_literal(host); }

inline bool no_proxy_ip_equal(std::string_view entry, std::string_view host) {
    in_addr a4{};
    in_addr b4{};
    if (inet_pton_view(AF_INET, entry, &a4) && inet_pton_view(AF_INET, host, &b4)) {
        return a4.s_addr == b4.s_addr;
    }
    in6_addr a6{};
    in6_addr b6{};
    return inet_pton_view(AF_INET6, entry, &a6) && inet_pton_view(AF_INET6, host, &b6) &&
           std::memcmp(&a6, &b6, sizeof(a6)) == 0;
}

inline bool no_proxy_cidr_match(std::string_view cidr, std::string_view host) {
    if (cidr.find('/') == std::string_view::npos) {
        return false;
    }
    const auto ip = parse_ip(host);
    return ip && cidr_contains(cidr, host, *ip);
}

// Go's httpproxy matchers: CIDR and IP entries only match IP-literal hosts;
// domain entries match the host and its subdomains (a leading '.' or '*.'
// restricts them to subdomains); an optional :port narrows the match.
inline bool proxy_bypassed(const ClientConfig &config, const ParsedUrl &url) {
    if (config.proxy.kind == ProxyKind::None) {
        return true;
    }
    if (config.no_proxy.empty()) {
        return false;
    }
    const std::string host = ascii_lower_copy(url.host);
    const std::string port = std::to_string(url.port);
    const bool host_is_ip = no_proxy_is_ip(host);
    for (const auto &raw : config.no_proxy) {
        const std::string entry = ascii_lower_copy(trim_ows(raw));
        if (entry.empty()) {
            continue;
        }
        if (entry == "*") {
            return true;
        }
        if (entry.find('/') != std::string::npos) {
            if (host_is_ip && no_proxy_cidr_match(entry, host)) {
                return true;
            }
            continue;
        }
        const auto [entry_host, entry_port] = split_host_port(entry);
        if (entry_host.empty() || (!entry_port.empty() && entry_port != port)) {
            continue;
        }
        if (no_proxy_is_ip(entry_host)) {
            if (host_is_ip && no_proxy_ip_equal(entry_host, host)) {
                return true;
            }
            continue;
        }
        if (host_is_ip) {
            continue;
        }
        std::string_view domain = entry_host;
        if (domain.starts_with("*.")) {
            domain.remove_prefix(1);
        }
        const bool match_host = !domain.starts_with(".");
        const std::string suffix = domain.starts_with(".") ? std::string(domain) : "." + std::string(domain);
        if (host.size() >= suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
        if (match_host && host == suffix.substr(1)) {
            return true;
        }
    }
    return false;
}

// RFC 3986 §5.2.4.
inline void pop_last_segment(std::string &path) {
    const auto slash = path.rfind('/');
    path.erase(slash == std::string::npos ? 0 : slash);
}

inline std::string remove_dot_segments(std::string_view input) {
    std::string out;
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.remove_prefix(3);
        } else if (input.starts_with("./")) {
            input.remove_prefix(2);
        } else if (input.starts_with("/./")) {
            input.remove_prefix(2);
        } else if (input == "/.") {
            input = "/";
        } else if (input.starts_with("/../")) {
            input.remove_prefix(3);
            pop_last_segment(out);
        } else if (input == "/..") {
            input = "/";
            pop_last_segment(out);
        } else if (input == "." || input == "..") {
            input = {};
        } else {
            const auto end = input.find('/', input.front() == '/' ? 1 : 0);
            out.append(input.substr(0, end));
            input.remove_prefix(end == std::string_view::npos ? input.size() : end);
        }
    }
    return out;
}

inline bool has_uri_scheme(std::string_view reference) noexcept {
    const auto is_alpha = [](char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    if (reference.empty() || !is_alpha(reference.front())) {
        return false;
    }
    for (std::size_t i = 1; i < reference.size(); ++i) {
        const char c = reference[i];
        if (c == ':') {
            return true;
        }
        if (!is_alpha(c) && (c < '0' || c > '9') && c != '+' && c != '-' && c != '.') {
            return false;
        }
    }
    return false;
}

// Resolves a Location reference against the request URL (RFC 3986 §5.2.2).
inline std::string resolve_redirect_location(const ParsedUrl &base, std::string_view reference) {
    if (const auto fragment = reference.find('#'); fragment != std::string_view::npos) {
        reference = reference.substr(0, fragment);
    }
    if (has_uri_scheme(reference)) {
        return std::string(reference);
    }
    if (reference.starts_with("//")) {
        return base.scheme + ":" + std::string(reference);
    }

    std::string_view base_path = base.path_query;
    std::string_view base_query;
    if (const auto query = base_path.find('?'); query != std::string_view::npos) {
        base_query = base_path.substr(query);
        base_path = base_path.substr(0, query);
    }
    std::string_view ref_path = reference;
    std::string_view ref_query;
    if (const auto query = ref_path.find('?'); query != std::string_view::npos) {
        ref_query = ref_path.substr(query);
        ref_path = ref_path.substr(0, query);
    }

    std::string path;
    if (reference.empty()) {
        path = std::string(base_path);
        ref_query = base_query;
    } else if (reference.starts_with("?")) {
        path = std::string(base_path);
    } else if (ref_path.starts_with("/")) {
        path = remove_dot_segments(ref_path);
    } else {
        std::string merged;
        if (base_path.empty()) {
            merged = "/" + std::string(ref_path);
        } else {
            const auto slash = base_path.rfind('/');
            merged.assign(base_path.substr(0, slash == std::string_view::npos ? 0 : slash + 1));
            merged += ref_path;
        }
        path = remove_dot_segments(merged);
    }
    std::string out = base.scheme + "://" + base.authority + path;
    out += ref_query;
    return out;
}

template <ByteStream Stream> capy::task<Result<std::string>> proxy_read_exact(Stream &stream, std::size_t size) {
    std::string out(size, '\0');
    std::size_t have = 0;
    while (have < size) {
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(out.data() + have, size - have));
        if (ec) {
            co_return Result<std::string>{ec, {}};
        }
        if (n == 0) {
            co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
        }
        have += n;
    }
    co_return Result<std::string>{Error{}, std::move(out)};
}

// HTTP CONNECT tunnel (RFC 9110 §9.3.6). The proxy answers with a complete
// response head and then becomes a byte pipe; anything after the head is
// already the upstream's bytes.
// Preserve cancellation so a connect budget reports a timeout, not a proxy
// failure.
inline Error proxy_failure(Error ec) {
    return ec == capy::cond::canceled ? ec : make_client_error(ClientErrc::proxy_error);
}

template <ByteStream Stream> capy::task<Error> proxy_write_all(Stream &stream, std::string_view bytes) {
    co_return co_await stream_write_all(stream, bytes);
}

inline std::string join_host_port(std::string_view host, std::uint16_t port) {
    std::string out;
    if (host.find(':') != std::string_view::npos) {
        out.reserve(host.size() + 9);
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    } else {
        out.reserve(host.size() + 7);
        out.append(host);
    }
    out.push_back(':');
    out.append(std::to_string(port));
    return out;
}

inline std::string authority_with_port(const ParsedUrl &url) { return join_host_port(url.host, url.port); }

template <ByteStream Stream>
capy::task<Error> http_connect_tunnel(Stream &stream, std::string_view authority, const ProxyConfig &proxy) {
    std::string request = "CONNECT ";
    request += authority;
    request += " HTTP/1.1\r\nhost: ";
    request += authority;
    request += "\r\n";
    if (!proxy.username.empty()) {
        request += "proxy-authorization: Basic ";
        request += base64_encode(proxy.username + ":" + proxy.password);
        request += "\r\n";
    }
    request += "\r\n";
    if (const auto ec = co_await proxy_write_all(stream, request)) {
        co_return proxy_failure(ec);
    }
    std::string head;
    // Read the CONNECT response head one byte at a time: anything after
    // CRLFCRLF already belongs to the tunnel (for example an h2c server's
    // SETTINGS coalesced with the proxy's 200), and the generic stream has no
    // pushback buffer to return an over-read.
    std::size_t head_match = 0;
    while (head_match < 4) {
        if (head.size() >= 16 * 1024) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        char byte = 0;
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(&byte, 1));
        if (ec) {
            co_return proxy_failure(ec);
        }
        if (n == 0) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        head.push_back(byte);
        static constexpr std::string_view kHeadEnd = "\r\n\r\n";
        if (byte == kHeadEnd[head_match]) {
            ++head_match;
        } else {
            head_match = byte == '\r' ? 1 : 0;
        }
    }
    const auto line_end = head.find("\r\n");
    const std::string_view status_line{head.data(), line_end == std::string::npos ? head.size() : line_end};
    // "HTTP/1.1 200 ..." -> status 200.
    const auto space = status_line.find(' ');
    const auto status = space == std::string_view::npos ? std::nullopt : parse_int(status_line.substr(space + 1, 3));
    if (!status.has_value() || *status < 200 || *status >= 300) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    co_return Error{};
}

// SOCKS5 CONNECT (RFC 1928), no authentication and username/password (RFC
// 1929) only when the proxy offers it.
template <ByteStream Stream>
capy::task<Error> socks5_tunnel(Stream &stream, const ParsedUrl &url, const ProxyConfig &proxy) {
    // RFC 1928/1929 lengths are one byte.
    constexpr std::size_t kMaxSocksLength = 255;
    if (url.host.size() > kMaxSocksLength || proxy.username.size() > kMaxSocksLength ||
        proxy.password.size() > kMaxSocksLength) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const bool with_auth = !proxy.username.empty();
    std::string greeting;
    greeting.push_back(0x05);
    if (with_auth) {
        greeting.push_back(0x02);
        greeting.push_back(0x00);
        greeting.push_back(0x02);
    } else {
        greeting.push_back(0x01);
        greeting.push_back(0x00);
    }
    if (const auto ec = co_await proxy_write_all(stream, greeting)) {
        co_return proxy_failure(ec);
    }
    auto [method_ec, method] = co_await proxy_read_exact(stream, 2);
    if (method_ec) {
        co_return proxy_failure(method_ec);
    }
    if (method.size() != 2 || static_cast<unsigned char>(method[0]) != 0x05) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const auto chosen = static_cast<unsigned char>(method[1]);
    if (chosen == 0x02) {
        if (!with_auth) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        std::string auth;
        auth.push_back(0x01);
        auth.push_back(static_cast<char>(proxy.username.size()));
        auth += proxy.username;
        auth.push_back(static_cast<char>(proxy.password.size()));
        auth += proxy.password;
        if (const auto ec = co_await proxy_write_all(stream, auth)) {
            co_return proxy_failure(ec);
        }
        auto [auth_ec, reply] = co_await proxy_read_exact(stream, 2);
        if (auth_ec) {
            co_return proxy_failure(auth_ec);
        }
        if (reply.size() != 2 || static_cast<unsigned char>(reply[0]) != 0x01 ||
            static_cast<unsigned char>(reply[1]) != 0x00) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
    } else if (chosen != 0x00) {
        co_return make_client_error(ClientErrc::proxy_error);
    }

    std::string request;
    request.push_back(0x05);
    request.push_back(0x01); // CONNECT
    request.push_back(0x00); // reserved
    in_addr v4{};
    in6_addr v6{};
    if (::inet_pton(AF_INET, url.host.c_str(), &v4) == 1) {
        request.push_back(0x01);
        request.append(reinterpret_cast<const char *>(&v4), 4);
    } else if (::inet_pton(AF_INET6, url.host.c_str(), &v6) == 1) {
        request.push_back(0x04);
        request.append(reinterpret_cast<const char *>(&v6), 16);
    } else {
        request.push_back(0x03);
        request.push_back(static_cast<char>(url.host.size()));
        request += url.host;
    }
    request.push_back(static_cast<char>((url.port >> 8) & 0xFF));
    request.push_back(static_cast<char>(url.port & 0xFF));
    if (const auto ec = co_await proxy_write_all(stream, request)) {
        co_return proxy_failure(ec);
    }
    auto [reply_ec, reply] = co_await proxy_read_exact(stream, 4);
    if (reply_ec) {
        co_return proxy_failure(reply_ec);
    }
    if (reply.size() != 4 || static_cast<unsigned char>(reply[0]) != 0x05 ||
        static_cast<unsigned char>(reply[1]) != 0x00) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const auto atyp = static_cast<unsigned char>(reply[3]);
    std::size_t address_len = 0;
    if (atyp == 0x01) {
        address_len = 4;
    } else if (atyp == 0x04) {
        address_len = 16;
    } else if (atyp == 0x03) {
        auto [len_ec, len] = co_await proxy_read_exact(stream, 1);
        if (len_ec) {
            co_return proxy_failure(len_ec);
        }
        if (len.size() != 1) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        address_len = static_cast<unsigned char>(len[0]);
    } else {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    auto [skip_ec, skipped] = co_await proxy_read_exact(stream, address_len + 2);
    if (skip_ec) {
        co_return proxy_failure(skip_ec);
    }
    if (skipped.size() != address_len + 2) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    co_return Error{};
}

// RFC 6455 §4.1: the server may select at most one of the client's offered
// subprotocols. A missing response field means "none selected"; a field with
// an unoffered/multiple token or more than one field line is a handshake error.
inline Error websocket_response_subprotocol(const Headers &offer, const Headers &response, std::string &selected) {
    selected.clear();
    const auto values = response.get_all(field::sec_websocket_protocol);
    if (values.empty()) {
        return Error{};
    }
    if (values.size() != 1) {
        return make_error_code(std::errc::protocol_error);
    }
    const std::string_view token = trim_ows(values.front());
    if (token.empty() || !is_http_token(token)) {
        return make_error_code(std::errc::protocol_error);
    }
    bool offered = false;
    offer.for_each(field::sec_websocket_protocol, [&](std::string_view value) {
        std::size_t pos = 0;
        while (pos <= value.size()) {
            const std::size_t comma = value.find(',', pos);
            const std::string_view item =
                trim_ows(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
            if (item == token) {
                offered = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    });
    if (!offered) {
        return make_error_code(std::errc::protocol_error);
    }
    selected.assign(token);
    return Error{};
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<WebSocket>>>
websocket_handshake(Stream stream, const ParsedUrl &url, WebSocketOptions options, Headers headers,
                    std::size_t max_header_bytes = 64 * 1024, std::chrono::milliseconds handshake_timeout = {},
                    std::shared_ptr<ClientObservation> observation = nullptr) {
    // The budget starts after dial/TLS, mirroring gorilla's Dialer.
    const detail::Deadline handshake_deadline = detail::deadline_after(handshake_timeout);

    std::array<unsigned char, 16> nonce{};
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::io_error), nullptr};
    }
    const std::string key = base64_encode(std::string_view{reinterpret_cast<const char *>(nonce.data()), nonce.size()});

    std::string request;
    request.reserve(256);
    request += "GET ";
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += url.authority;
    request += "\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-key: ";
    request += key;
    request += "\r\nsec-websocket-version: 13\r\n";
    if (options.deflate.enabled) {
        // Gorilla's offer: both no-context-takeover modes.
        request += "sec-websocket-extensions: permessage-deflate; server_no_context_takeover; "
                   "client_no_context_takeover\r\n";
    }
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::upgrade ||
               name == field::connection || name == field::sec_websocket_key || name == field::sec_websocket_version ||
               name == field::sec_websocket_extensions;
    };
    if (!append_serialized_headers(request, headers, skip)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    request += "\r\n";
    if (handshake_deadline.has_value()) {
        if (std::chrono::steady_clock::now() >= *handshake_deadline) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        auto [ec, written] = co_await corosio::timeout(
            capy::write(stream, capy::const_buffer(request.data(), request.size())), *handshake_deadline);
        (void)written;
        if (ec == capy::cond::timeout) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        if (ec) {
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
    } else if (!co_await write_all(stream, request)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::broken_pipe), nullptr};
    }
    if (observation) {
        observation->note_wrote_headers();
        observation->note_wrote_request(Error{});
    }

    auto head_timeout = std::chrono::milliseconds{0};
    if (handshake_deadline.has_value()) {
        if (std::chrono::steady_clock::now() >= *handshake_deadline) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        head_timeout = remaining_budget(handshake_deadline);
    }
    h1::H1ResponseParser parser;
    const H1HeadReadOptions head_options{.max_header_bytes = max_header_bytes,
                                         .head_timeout = head_timeout,
                                         .skip_informational = true,
                                         .reset_on_read_error = true};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        if (handshake_deadline.has_value() && head_ec == make_client_error(ClientErrc::response_head_timeout)) {
            co_return Result<std::unique_ptr<WebSocket>>{make_client_error(ClientErrc::websocket_handshake_timeout),
                                                         nullptr};
        }
        co_return Result<std::unique_ptr<WebSocket>>{head_ec, nullptr};
    }
    if (observation) {
        observation->note_response_head(parser.head().status, parser.head().version, parser.head().headers);
    }
    if (parser.head().status != 101) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto accept = parser.head().headers.get(field::sec_websocket_accept);
    const auto expected_accept = websocket_accept_key(key);
    if (!accept.has_value() || !expected_accept.has_value() || *accept != *expected_accept) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    bool connection_upgrade = false;
    parser.head().headers.for_each(field::connection, [&connection_upgrade](std::string_view value) {
        connection_upgrade = connection_upgrade || value_has_token(value, "upgrade");
    });
    bool upgrade_websocket = false;
    parser.head().headers.for_each(field::upgrade, [&upgrade_websocket](std::string_view value) {
        upgrade_websocket = upgrade_websocket || value_has_token(value, "websocket");
    });
    if (!connection_upgrade || !upgrade_websocket) {
        // RFC 6455 §4.1: a 101 without these tokens is not a WebSocket upgrade.
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }

    {
        const auto negotiation =
            detail::websocket_client_deflate_negotiation_headers(parser.head().headers, options.deflate.enabled);
        if (negotiation == WebSocketDeflateClientNegotiation::invalid) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        if (negotiation == WebSocketDeflateClientNegotiation::accepted) {
            // The class names fields from the server's view: server_* drives
            // our encoder, client_* our decoder. Both modes were negotiated.
            options.deflate.enabled = true;
            options.deflate.server_no_context_takeover = true;
            options.deflate.client_no_context_takeover = true;
        } else {
            options.deflate.enabled = false;
        }
    }

    std::string selected_protocol;
    if (const auto sub_ec = websocket_response_subprotocol(headers, parser.head().headers, selected_protocol)) {
        co_return Result<std::unique_ptr<WebSocket>>{sub_ec, nullptr};
    }

    std::string initial(parser.remainder());
    options.expect_masked = false;
    options.mask_frames = true;
    auto owned = [&] {
        if constexpr (std::same_as<std::decay_t<Stream>, ClientByteStream>) {
            return std::move(stream).into_any();
        } else {
            return capy::any_stream(std::move(stream));
        }
    }();
    co_return Result<std::unique_ptr<WebSocket>>{
        Error{},
        std::make_unique<WebSocket>(std::move(owned), options, std::move(initial), std::move(selected_protocol))};
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<SseStream>>>
sse_handshake(Stream stream, const ParsedUrl &url, SseOptions options, std::size_t max_header_bytes = 64 * 1024,
              std::string_view absolute_target = {}, std::string_view proxy_authorization = {},
              std::chrono::milliseconds head_timeout = {}, std::shared_ptr<H1StreamLease> lease = nullptr,
              std::shared_ptr<ClientObservation> observation = nullptr) {
    std::string host{url.authority};
    if (const auto explicit_host = options.headers.get(field::host); explicit_host.has_value()) {
        if (!valid_request_authority(*explicit_host)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        if (!explicit_host->empty()) {
            host.assign(*explicit_host);
        }
    }
    std::string request;
    request.reserve(256);
    request += "GET ";
    request += absolute_target.empty() ? url.path_query : absolute_target;
    request += " HTTP/1.1\r\nhost: ";
    request += host;
    request += "\r\naccept: text/event-stream\r\ncache-control: no-cache\r\n";
    if (!options.last_event_id.empty()) {
        if (contains_invalid_field_value(options.last_event_id)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += "last-event-id: ";
        request += options.last_event_id;
        request += "\r\n";
    }
    const auto skip = [](std::string_view name) {
        return is_hop_by_hop_field(name) || name == field::host || name == field::accept ||
               name == field::cache_control || name == "last-event-id";
    };
    if (!append_serialized_headers(request, options.headers, skip)) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    if (!proxy_authorization.empty()) {
        request += "proxy-authorization: ";
        request += proxy_authorization;
        request += "\r\n";
    }
    request += "\r\n";
    // One absolute budget covers the head and body, like http.Client.Timeout.
    // Start it before the request write so a peer that stops reading cannot
    // park the handshake (the timer only covers the read side).
    const detail::Deadline request_deadline = detail::deadline_after(options.request_timeout);
    if (request_deadline.has_value()) {
        if (remaining_budget(request_deadline).count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        auto [ec, written] = co_await corosio::timeout(
            capy::write(stream, capy::const_buffer(request.data(), request.size())), *request_deadline);
        (void)written;
        if (ec == capy::cond::timeout) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        if (ec) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::broken_pipe), nullptr};
        }
    } else if (!co_await write_all(stream, request)) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::broken_pipe), nullptr};
    }
    if (observation) {
        observation->note_wrote_headers();
        observation->note_wrote_request(Error{});
    }

    h1::H1ResponseParser parser;
    auto effective_head_timeout = head_timeout;
    bool head_limited_by_request = false;
    if (request_deadline.has_value()) {
        const auto left = remaining_budget(request_deadline);
        if (left.count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        if (effective_head_timeout.count() <= 0 || left < effective_head_timeout) {
            effective_head_timeout = left;
            head_limited_by_request = true;
        }
    }
    const H1HeadReadOptions head_options{.max_header_bytes = max_header_bytes,
                                         .head_timeout = effective_head_timeout,
                                         .skip_informational = true,
                                         .reset_on_read_error = true};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        // The whole-request budget, not ResponseHeaderTimeout, produced this.
        if (head_ec == make_client_error(ClientErrc::response_head_timeout) && head_limited_by_request) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        co_return Result<std::unique_ptr<SseStream>>{head_ec, nullptr};
    }
    const auto &head = parser.head();
    if (observation) {
        observation->note_response_head(head.status, head.version, head.headers);
    }
    if (head.status != 200) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto content_type = head.headers.get(field::content_type);
    if (options.require_event_stream) {
        const std::string_view media_type =
            content_type.has_value() ? trim_ows(content_type->substr(0, content_type->find(';'))) : std::string_view{};
        if (!iequals_ci(media_type, "text/event-stream")) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
    }

    SseStream::Mode mode = SseStream::Mode::eof;
    std::uint64_t length = 0;
    const auto cl = head.headers.get(field::content_length);
    if (head.version == Version::Http11 && head.headers.contains(field::transfer_encoding)) {
        const auto te = head.headers.get(field::transfer_encoding);
        if (head.headers.count(field::transfer_encoding) != 1 || cl.has_value() || !te.has_value() ||
            !transfer_encoding_is_chunked(*te)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        mode = SseStream::Mode::chunked;
    } else if (cl.has_value()) {
        if (head.headers.count(field::content_length) != 1) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        std::uint64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(cl->data(), cl->data() + cl->size(), parsed);
        if (ec != std::errc{} || ptr != cl->data() + cl->size()) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        mode = SseStream::Mode::length;
        length = parsed;
    }

    Headers headers = head.headers;
    std::string initial(parser.remainder());
    auto owned = ClientByteStream(std::move(stream));
    // Carry the remaining part of the entry-time budget into the body instead
    // of restarting a fresh request_timeout after the head.
    auto body_budget = options.request_timeout;
    if (request_deadline.has_value()) {
        const auto left = remaining_budget(request_deadline);
        if (left.count() <= 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        body_budget = left;
    }
    const bool connection_close = header_has_token(head.headers, field::connection, "close");
    const bool connection_keep_alive = header_has_token(head.headers, field::connection, "keep-alive");
    const bool response_keep_alive = head.version == Version::Http11 ? !connection_close : connection_keep_alive;
    co_return Result<std::unique_ptr<SseStream>>{
        Error{},
        std::make_unique<SseStream>(std::move(owned), mode, length, head.status, std::move(headers), std::move(initial),
                                    body_budget, std::move(lease), response_keep_alive, std::move(observation))};
}

// Set-Cookie field name (the first "name=value" pair), or empty when malformed.
inline std::string set_cookie_field_name(std::string_view header) {
    const std::size_t semi = header.find(';');
    const std::string_view first = trim_ows(header.substr(0, semi));
    const std::size_t eq = first.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const std::string_view name = trim_ows(first.substr(0, eq));
    return is_http_token(name) ? std::string{name} : std::string{};
}

// Removes a caller-supplied Cookie header entry by name after a redirect
// response sets the same cookie (Go net/http issue 17494).
inline void erase_manual_cookie(std::string &cookie_header, std::string_view name) {
    std::string out;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t semi = cookie_header.find(';', pos);
        const std::string_view item =
            trim_ows(cookie_header.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        if (!item.empty()) {
            const std::size_t eq = item.find('=');
            const std::string_view item_name = trim_ows(item.substr(0, eq));
            if (item_name != name) {
                if (!out.empty()) {
                    out += "; ";
                }
                out.append(item);
            }
        }
        if (semi == std::string::npos) {
            break;
        }
        pos = semi + 1;
    }
    cookie_header = std::move(out);
}

class H2SessionStreamTransport;

// Persistent HTTP/2 connection: one socket, many concurrent streams. The read
// loop dispatches frames and owns the connection-scoped HPACK table; writes are
// serialized by an async mutex. Modelled on Go's http2 ClientConn. The read loop
// is parked on the socket; close() cancels it through the session stop token.
// The timer loop (not the read loop) polls idle expiry and GOAWAY reclamation.
class H2ClientSession : public std::enable_shared_from_this<H2ClientSession> {
    friend class H2SessionStreamTransport;

  public:
    H2ClientSession(corosio::io_context &context, std::unique_ptr<ClientByteStream> stream, ClientConfig config,
                    std::string authority, std::string scheme)
        : m_context(context), m_stream(std::move(stream)), m_config(std::move(config)),
          m_authority(std::move(authority)), m_scheme(std::move(scheme)) {
        // 0 means no extra limit, matching the h1 path.
        m_decoder.set_max_list_size(m_config.max_header_bytes != 0 ? m_config.max_header_bytes
                                                                   : std::numeric_limits<std::size_t>::max());
    }
    H2ClientSession(corosio::io_context &context, std::unique_ptr<capy::any_stream> stream, ClientConfig config,
                    std::string authority, std::string scheme)
        : H2ClientSession(context, std::make_unique<ClientByteStream>(std::move(stream)), std::move(config),
                          std::move(authority), std::move(scheme)) {}

    void start() {
        m_started = true;
        m_loops_running += 4;
        const auto token = m_stop.get_token();
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), write_preface(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), control_writer(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), read_loop(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), timer_loop(shared_from_this())));
    }

    [[nodiscard]] bool usable() const noexcept { return m_started && !m_closed && !m_goaway; }
    [[nodiscard]] bool peer_enable_connect_protocol() const noexcept { return m_peer_enable_connect_protocol; }

    [[nodiscard]] bool idle_expired(std::chrono::milliseconds timeout) const noexcept {
        return m_active == 0 && timeout.count() > 0 && std::chrono::steady_clock::now() - m_last_used >= timeout;
    }

    void close(Error reason = make_error_code(std::errc::connection_reset)) noexcept {
        if (!m_closed) {
            m_closed = true;
            m_stop.request_stop();
            m_control_ready.set();
            // Wake every stream waiter (slot, flow-control, head, done).
            fail_all(reason);
            maybe_release_transport();
        }
    }

    capy::task<Result<ClientResponse>> request(Method method, std::string path_query, Headers headers, std::string body,
                                               RequestOptions options,
                                               std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        // Keep the session alive for the whole exchange even if the pool drops
        // its reference while the request is in flight.
        [[maybe_unused]] auto keep = shared_from_this();
        if (const auto ready_ec = co_await wait_ready()) {
            co_return Result<ClientResponse>{ready_ec, {}};
        }
        if (!usable()) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        const auto authority = h2_request_authority(headers, m_authority);
        if (!authority.has_value()) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }

        // Wait for a stream slot under the peer's SETTINGS_MAX_CONCURRENT_STREAMS.
        for (;;) {
            m_slot_event.clear();
            if (!usable()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            if (m_peer_max_concurrent == kUnlimitedStreams || m_active < m_peer_max_concurrent) {
                break;
            }
            auto [ec] = co_await m_slot_event.wait();
            if (ec) {
                co_return Result<ClientResponse>{ec, {}};
            }
        }
        if (m_next_stream_id == 0 || m_next_stream_id > 0x7fffffffu - 2) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        ++m_active;
        m_last_used = std::chrono::steady_clock::now();
        auto state = std::make_shared<StreamState>();
        state->id = m_next_stream_id;
        state->method = method;
        m_next_stream_id += 2;
        state->send_window = m_peer_initial_window;
        state->max_body = options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
        state->observation = observation;
        m_streams[state->id] = state;
        struct Cleanup {
            H2ClientSession *session;
            std::uint32_t id;
            ~Cleanup() { session->finish_stream(id); }
        } cleanup{this, state->id};

        std::string block;
        h2::hpack_append_literal(block, ":method",
                                 options.method_token.empty() ? std::string{to_string(method)} : options.method_token);
        h2::hpack_append_literal(block, ":path", path_query);
        h2::hpack_append_literal(block, ":scheme", m_scheme);
        h2::hpack_append_literal(block, ":authority", *authority);
        for (const auto &field : headers.fields()) {
            if (is_hop_by_hop_field(field.first) || field.first == field::host ||
                field.first == field::content_length || field.first == field::connection) {
                continue;
            }
            if (!is_http_token(field.first) || contains_invalid_field_value(field.second)) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }
        if (!body.empty()) {
            h2::hpack_append_literal(block, field::content_length, std::to_string(body.size()));
        }
        if (const auto ec = co_await send_header_block(state->id, block, body.empty(), {}, state.get())) {
            co_return Result<ClientResponse>{ec, {}};
        }
        state->headers_sent = true;
        if (observation) {
            observation->note_wrote_headers();
        }
        struct WroteRequestGuard {
            std::shared_ptr<detail::ClientObservation> observation;
            bool done = false;
            ~WroteRequestGuard() {
                if (observation && !done) {
                    observation->note_wrote_request(make_error_code(std::errc::operation_canceled));
                }
            }
            void finish(Error ec = {}) {
                if (observation && !done) {
                    done = true;
                    observation->note_wrote_request(ec);
                }
            }
        } wrote_guard{observation};
        const auto partial_response = [&state]() noexcept -> ClientResponse {
            return state->headers_done ? std::move(state->response) : ClientResponse{};
        };
        if (body.empty()) {
            wrote_guard.finish();
        }

        std::size_t offset = 0;
        bool upload_aborted = false;
        while (offset < body.size() && !upload_aborted) {
            for (;;) {
                // The peer may have answered (and reset or ended the stream)
                // while we were uploading. `finish_state` wakes the window
                // waiter, so re-check it here instead of parking forever.
                if (state->finished) {
                    if (state->error) {
                        co_return Result<ClientResponse>{state->error, std::move(state->response)};
                    }
                    // Go stops uploading on a non-2xx early response and
                    // resets with NO_ERROR; a 2xx early end keeps the upload.
                    if (state->response.status >= 300 || state->reset_after_finish) {
                        if (!state->reset_after_finish) {
                            schedule_reset(state->id, kRstNoError);
                        }
                        co_return Result<ClientResponse>{Error{}, std::move(state->response)};
                    }
                }
                // A non-2xx final response head stops the upload even while
                // the response body is still in flight (no END_STREAM yet).
                if (state->headers_done && state->response.status >= 300) {
                    upload_aborted = true;
                    break;
                }
                if (m_closed) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), partial_response()};
                }
                // GOAWAY covers streams up to last-stream-id; keep uploading those.
                if (m_goaway && state->id > m_goaway_last) {
                    (void)co_await send_rst_stream(state->id);
                    co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), partial_response()};
                }
                const auto allowed =
                    std::min({m_conn_send_window, state->send_window, static_cast<std::int64_t>(m_peer_max_frame)});
                if (allowed > 0) {
                    break;
                }
                state->window.clear();
                if (m_conn_send_window > 0 && state->send_window > 0) {
                    continue; // the frame size, not the window, was the limit
                }
                // An upload parked on flow control is bounded by the body idle
                // budget, not by ResponseHeaderTimeout (which starts only once
                // the request body is fully written). `finish_state` wakes this
                // wait, so an early response or reset is observed as well.
                if (options.idle_timeout.count() > 0) {
                    auto [wait_ec] = co_await corosio::timeout(state->window.wait(), options.idle_timeout);
                    if (wait_ec == capy::cond::timeout) {
                        const auto idle_error = make_client_error(ClientErrc::body_idle_timeout);
                        finish_state(*state, idle_error);
                        (void)co_await send_rst_stream(state->id);
                        co_return Result<ClientResponse>{idle_error, partial_response()};
                    }
                    if (wait_ec) {
                        schedule_cancel_reset(*state);
                        co_return Result<ClientResponse>{wait_ec, partial_response()};
                    }
                } else {
                    auto [ec] = co_await state->window.wait();
                    if (ec) {
                        schedule_cancel_reset(*state);
                        co_return Result<ClientResponse>{ec, partial_response()};
                    }
                }
            }
            if (upload_aborted) {
                break;
            }
            const auto allowed =
                std::min({m_conn_send_window, state->send_window, static_cast<std::int64_t>(m_peer_max_frame)});
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), body.size() - offset);
            const bool last = offset + chunk == body.size();
            // Reserve the credit before awaiting the write mutex. Decrementing
            // after the write lets concurrent streams compute `allowed` from
            // the same stale window and over-commit the connection.
            m_conn_send_window -= static_cast<std::int64_t>(chunk);
            state->send_window -= static_cast<std::int64_t>(chunk);
            // Bound the write like the one-shot path.
            auto [write_ec, wrote] = co_await send_data(state->id, last, std::string_view{body}.substr(offset, chunk),
                                                        options.idle_timeout, *state);
            if (write_ec || !wrote) {
                m_conn_send_window += static_cast<std::int64_t>(chunk);
                state->send_window += static_cast<std::int64_t>(chunk);
                if (write_ec == capy::cond::canceled) {
                    schedule_cancel_reset(*state);
                }
                co_return Result<ClientResponse>{write_ec ? write_ec : make_error_code(std::errc::broken_pipe),
                                                 partial_response()};
            }
            offset += chunk;
        }

        wrote_guard.finish(upload_aborted ? make_error_code(std::errc::operation_canceled) : Error{});
        // The request body is fully written; the response-header budget starts
        // now, matching Go's Transport.ResponseHeaderTimeout and the one-shot
        // h2_exchange path.
        const bool head_budget = options.head_timeout.count() > 0;
        const auto head_deadline_opt = detail::deadline_after(options.head_timeout);
        const auto head_deadline = head_deadline_opt.value_or(std::chrono::steady_clock::time_point::max());

        // The final HEADERS are still outstanding; bound them with the same
        // head budget the one-shot path honors.
        while (head_budget && !state->headers_done && !state->finished) {
            const auto now = std::chrono::steady_clock::now();
            const auto timeout_error = make_client_error(ClientErrc::response_head_timeout);
            if (now >= head_deadline) {
                finish_state(*state, timeout_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{timeout_error, {}};
            }
            auto [ec] = co_await corosio::timeout(state->head_ready.wait(), head_deadline - now);
            if (ec == capy::cond::timeout) {
                finish_state(*state, timeout_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{timeout_error, {}};
            }
            if (ec) {
                schedule_cancel_reset(*state);
                co_return Result<ClientResponse>{ec, {}};
            }
        }
        if (state->finished) {
            if (state->error) {
                co_return Result<ClientResponse>{state->error, std::move(state->response)};
            }
            co_return Result<ClientResponse>{Error{}, std::move(state->response)};
        }

        // Body idle budget: measured per gap, not as a total, so a healthy slow
        // download is not capped by `idle_timeout`. Start the first gap now so a
        // long upload is not mistaken for response silence.
        if (options.idle_timeout.count() > 0) {
            state->last_activity = std::chrono::steady_clock::now();
            for (;;) {
                auto [ec] = co_await corosio::timeout(state->done.wait(), options.idle_timeout);
                if (!ec) {
                    break;
                }
                if (ec != capy::cond::timeout) {
                    schedule_cancel_reset(*state);
                    co_return Result<ClientResponse>{ec, partial_response()};
                }
                if (std::chrono::steady_clock::now() - state->last_activity < options.idle_timeout) {
                    continue;
                }
                const auto idle_error = make_client_error(ClientErrc::body_idle_timeout);
                finish_state(*state, idle_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{idle_error, partial_response()};
            }
        } else {
            auto [done_ec] = co_await state->done.wait();
            if (done_ec) {
                // The RESET is written by a session-owned task, so it does not
                // inherit the cancelled request's stop token.
                schedule_cancel_reset(*state);
                co_return Result<ClientResponse>{done_ec, partial_response()};
            }
        }
        if (upload_aborted && !state->reset_after_finish) {
            // The request body was left incomplete; once the full response is
            // in hand, tell the peer to close the stream cleanly.
            schedule_reset(state->id, kRstNoError);
        }
        if (state->error) {
            co_return Result<ClientResponse>{state->error, std::move(state->response)};
        }
        co_return Result<ClientResponse>{Error{}, std::move(state->response)};
    }

  private:
    static constexpr std::uint32_t kUnlimitedStreams = 0xffffffffu;
    static constexpr std::uint32_t kRstNoError = 0x0;
    static constexpr std::uint32_t kRstCancel = 0x8;
    static constexpr std::int64_t kDefaultWindow = 65535;
    static constexpr std::int64_t kMaxWindow = 0x7fffffff;
    static constexpr std::chrono::milliseconds kIdlePoll{1000};

    struct StreamState {
        std::uint32_t id = 0;
        Method method = Method::Get;
        capy::async_event done;
        capy::async_event window;
        capy::async_event head_ready;
        capy::async_event body_ready;
        bool streaming = false;
        bool extended_connect = false;
        bool finished = false;
        bool headers_done = false;
        bool headers_sent = false;
        bool reset_after_finish = false;
        bool request_ended = false;
        bool reset_queued = false;
        std::shared_ptr<detail::ClientObservation> observation;
        std::function<capy::task<Error>(int, Headers)> on_informational;
        std::optional<std::size_t> content_length;
        Error error;
        ClientResponse response;
        Headers trailers;
        std::deque<std::string> body_queue;
        std::size_t body_bytes = 0;
        std::size_t trailer_bytes = 0;
        std::int64_t recv_window = kDefaultWindow;
        std::int64_t send_window = kDefaultWindow;
        std::size_t max_body = 0;
        std::chrono::steady_clock::time_point last_activity{std::chrono::steady_clock::now()};
    };

    // Runs one session-owned loop and accounts for its exit so a closed
    // session can drop the underlying stream once every loop has stopped.
    static capy::task<void> tracked_task(std::shared_ptr<H2ClientSession> self, capy::task<void> work) {
        co_await std::move(work);
        self->loop_exited();
    }

    void loop_exited() noexcept {
        if (m_loops_running > 0) {
            --m_loops_running;
        }
        maybe_release_transport();
    }

    void note_io_started() noexcept { ++m_io_inflight; }

    void note_io_finished() noexcept {
        if (m_io_inflight > 0) {
            --m_io_inflight;
        }
        maybe_release_transport();
    }

    // close() only flips flags and stops the session loops; the socket is
    // released once no loop or external write can still touch it.
    void maybe_release_transport() noexcept {
        if (m_closed && m_loops_running == 0 && m_io_inflight == 0 && m_stream) {
            m_stream.reset();
        }
    }

    [[nodiscard]] Error write_abort_error(const StreamState *state) const noexcept {
        if (m_closed) {
            return make_error_code(std::errc::connection_reset);
        }
        if (state != nullptr && state->error) {
            return state->error;
        }
        return Error{};
    }

    capy::task<Error> wait_ready() {
        auto [ec] = co_await m_ready.wait();
        if (ec) {
            co_return ec;
        }
        if (m_start_error) {
            co_return m_start_error;
        }
        if (!m_started || m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return Error{};
    }

    struct ControlFrame {
        h2::H2FrameType type;
        std::uint8_t flags;
        std::uint32_t id;
        std::string payload;
    };

    void enqueue_control(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id, std::string_view payload) {
        if (m_closed) {
            return;
        }
        m_control_frames.push_back(ControlFrame{type, flags, id, std::string(payload)});
        m_control_ready.set();
    }

    capy::task<void> control_writer(std::shared_ptr<H2ClientSession> self) {
        for (;;) {
            if (m_control_frames.empty()) {
                if (m_closed) {
                    co_return;
                }
                m_control_ready.clear();
                if (!m_control_frames.empty()) {
                    continue;
                }
                if (m_closed) {
                    co_return;
                }
                auto [ec] = co_await m_control_ready.wait();
                if (ec) {
                    co_return;
                }
                continue;
            }
            ControlFrame frame = std::move(m_control_frames.front());
            m_control_frames.pop_front();
            Error lock_ec;
            bool written = false;
            {
                auto [ec, guard] = co_await m_write.scoped_lock();
                lock_ec = ec;
                if (!ec) {
                    written = co_await write_frame_progress(*m_stream, frame.type, frame.flags, frame.id, frame.payload,
                                                            m_config.write_byte_timeout);
                }
            }
            if (lock_ec) {
                if (lock_ec == capy::cond::canceled) {
                    co_return;
                }
                continue;
            }
            if (!written) {
                close(make_error_code(std::errc::broken_pipe));
                co_return;
            }
        }
        (void)self;
    }

    capy::task<void> write_preface(std::shared_ptr<H2ClientSession> self) {
        Error lock_ec;
        bool ok = false;
        {
            auto [ec, guard] = co_await m_write.scoped_lock();
            lock_ec = ec;
            if (!ec) {
                ok = co_await write_all_progress(*m_stream, h2::kH2ClientPreface, m_config.write_byte_timeout);
                if (ok) {
                    ok = co_await write_frame_progress(*m_stream, h2::H2FrameType::Settings, 0, 0, h2_client_settings(),
                                                       m_config.write_byte_timeout);
                }
            }
        }
        if (lock_ec || !ok) {
            m_start_error = lock_ec ? lock_ec : make_error_code(std::errc::broken_pipe);
            m_closed = true;
            // The read loop may already be parked on the socket; stop it too.
            m_stop.request_stop();
        }
        m_ready.set();
        (void)self;
    }

    // Blocks until `size` bytes are buffered. close() cancels the read through
    // the session stop token; a healthy session never has its read cancelled.
    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_read_buffer.size() - m_read_offset < size) {
            // Drop consumed bytes in one move per 4 KiB instead of on every frame.
            if (m_read_offset >= 4096) {
                m_read_buffer.erase(0, m_read_offset);
                m_read_offset = 0;
            }
            std::array<char, io_buffer_size> chunk{};
            auto [ec, n] = co_await m_stream->read_some(capy::mutable_buffer(chunk.data(), chunk.size()));
            if (ec) {
                co_return Result<std::string>{ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            m_read_buffer.append(chunk.data(), n);
        }
        std::string out{m_read_buffer.data() + m_read_offset, size};
        m_read_offset += size;
        if (m_read_offset == m_read_buffer.size()) {
            m_read_buffer.clear();
            m_read_offset = 0;
        }
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    capy::task<void> read_loop(std::shared_ptr<H2ClientSession> self) {
        // Do not consume server frames before the client preface and SETTINGS
        // are on the wire (a request may also be waiting on m_ready before it
        // registers its stream). wait_ready() observes start failures too.
        if (const auto ready_ec = co_await wait_ready()) {
            close();
            co_return;
        }
        for (;;) {
            if (m_closed) {
                break;
            }
            auto [head_ec, head] = co_await read_exact(h2::kH2FrameHeaderSize);
            if (head_ec) {
                if (head_ec != make_error_code(std::errc::operation_canceled)) {
                    fail_all(head_ec);
                }
                break;
            }
            h2::H2FrameHeader frame;
            if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_recv_frame_size) {
                fail_all(make_error_code(std::errc::protocol_error));
                break;
            }
            auto [payload_ec, payload] = co_await read_exact(frame.length);
            if (payload_ec) {
                if (payload_ec != make_error_code(std::errc::operation_canceled)) {
                    fail_all(payload_ec);
                }
                break;
            }
            if (const auto ec = co_await dispatch(frame, payload)) {
                fail_all(ec);
                break;
            }
        }
        // Wake every session-owned task (including control_writer parked on
        // m_control_ready) before the read loop returns.
        close();
        (void)self;
    }

    // Idle/GOAWAY reclamation and the read-idle PING health check. Kept out of
    // the read loop so a healthy read is never cancelled.
    capy::task<void> timer_loop(std::shared_ptr<H2ClientSession> self) {
        const auto ping_budget = m_config.ping_timeout.count() > 0 ? m_config.ping_timeout : h2_default_ping_timeout;
        while (!m_closed) {
            auto poll = kIdlePoll;
            if (const auto read_idle = m_config.read_idle_timeout; read_idle.count() > 0 && read_idle < poll) {
                poll = read_idle;
            }
            if (m_ping_sent.has_value() && ping_budget < poll) {
                poll = ping_budget;
            }
            if (poll.count() <= 0) {
                poll = std::chrono::milliseconds{1};
            }
            auto [ec] = co_await corosio::delay(poll);
            if (ec || m_closed) {
                break;
            }

            const auto now = std::chrono::steady_clock::now();
            if (m_config.read_idle_timeout.count() > 0) {
                if (m_ping_sent.has_value()) {
                    if (now - *m_ping_sent >= ping_budget) {
                        close();
                        break;
                    }
                } else if (now - m_last_frame_received >= m_config.read_idle_timeout) {
                    // Unique per ping so a stale or unrelated ACK cannot satisfy
                    // the health check (Go uses a random 8-byte payload).
                    std::string payload(8, '\0');
                    ++m_ping_nonce;
                    for (int shift = 0; shift < 8; ++shift) {
                        payload[7 - shift] = static_cast<char>((m_ping_nonce >> (8 * shift)) & 0xFF);
                    }
                    // Record the payload before the write: the read loop may
                    // dispatch the ACK while send_control is still suspended
                    // (Go arms the ACK match together with the PING write).
                    m_ping_payload = payload;
                    m_ping_sent = std::chrono::steady_clock::now();
                    if (const auto ping_ec = co_await send_control(h2::H2FrameType::Ping, 0, 0, payload)) {
                        m_ping_sent.reset();
                        close();
                        break;
                    }
                }
            }

            if (m_streams.empty() && m_active == 0 && (m_goaway || idle_expired(m_config.idle_connection_timeout))) {
                close();
                break;
            }
        }
        (void)self;
    }

    capy::task<Error> dispatch(const h2::H2FrameHeader &frame, std::string_view payload) {
        const auto type = static_cast<h2::H2FrameType>(frame.type);
        m_last_frame_received = std::chrono::steady_clock::now();
        if (type == h2::H2FrameType::Ping && (frame.flags & h2::H2_FLAG_ACK) != 0) {
            if (payload == std::string_view(m_ping_payload)) {
                m_ping_sent.reset();
            }
        }
        // Only CONTINUATION may follow a HEADERS frame without END_HEADERS.
        if (m_header_in_progress && type != h2::H2FrameType::Continuation) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if ((type == h2::H2FrameType::Ping || type == h2::H2FrameType::Settings) && frame.stream_id != 0) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if ((type == h2::H2FrameType::Data || type == h2::H2FrameType::Headers || type == h2::H2FrameType::RstStream ||
             type == h2::H2FrameType::Priority || type == h2::H2FrameType::PushPromise) &&
            frame.stream_id == 0) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if (frame.stream_id != 0 && (type == h2::H2FrameType::Headers || type == h2::H2FrameType::Data)) {
            const auto stream_it = m_streams.find(frame.stream_id);
            if (stream_it != m_streams.end() && stream_it->second->observation) {
                stream_it->second->observation->note_got_first_response_byte();
            }
        }
        switch (type) {
        case h2::H2FrameType::Settings:
            co_return co_await on_settings(frame, payload);
        case h2::H2FrameType::Ping:
            if (frame.length != 8) {
                co_return make_error_code(std::errc::protocol_error);
            }
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                enqueue_control(h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, payload);
            }
            co_return Error{};
        case h2::H2FrameType::WindowUpdate:
            co_return on_window_update(frame, payload);
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
            co_return co_await on_headers(frame, payload);
        case h2::H2FrameType::Data:
            co_return co_await on_data(frame, payload);
        case h2::H2FrameType::RstStream:
            co_return on_rst_stream(frame, payload);
        case h2::H2FrameType::Goaway:
            co_return on_goaway(frame, payload);
        case h2::H2FrameType::PushPromise:
            // Push is disabled in our SETTINGS, so a promised stream is a
            // protocol error.
            co_return make_error_code(std::errc::protocol_error);
        case h2::H2FrameType::Priority:
            if (frame.length != 5) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        default:
            co_return Error{};
        }
    }

    capy::task<Error> on_settings(const h2::H2FrameHeader &frame, std::string_view payload) {
        if ((frame.flags & h2::H2_FLAG_ACK) != 0) {
            if (frame.length != 0) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        }
        const auto settings = h2::parse_settings(payload);
        if (!settings) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if (settings->initial_window_size) {
            const std::uint32_t value = *settings->initial_window_size;
            if (value > static_cast<std::uint32_t>(kMaxWindow)) {
                co_return make_error_code(std::errc::protocol_error);
            }
            const auto delta = static_cast<std::int64_t>(value) - m_peer_initial_window;
            for (auto &entry : m_streams) {
                auto &state = entry.second;
                state->send_window += delta;
                if (state->send_window > kMaxWindow) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                state->window.set();
            }
            m_peer_initial_window = value;
        }
        if (settings->max_frame_size) {
            const std::uint32_t value = *settings->max_frame_size;
            if (value < h2_default_max_frame_payload || value > h2_max_frame_size_setting) {
                co_return make_error_code(std::errc::protocol_error);
            }
            m_peer_max_frame = value;
        }
        if (settings->max_concurrent_streams) {
            m_peer_max_concurrent = *settings->max_concurrent_streams;
            m_slot_event.set();
        }
        if (settings->enable_connect_protocol) {
            m_peer_enable_connect_protocol = *settings->enable_connect_protocol != 0;
        }
        m_peer_settings_received = true;
        m_peer_settings.set();
        enqueue_control(h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {});
        co_return Error{};
    }

    Error on_window_update(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.length != 4) {
            return make_error_code(std::errc::protocol_error);
        }
        const std::uint32_t increment = h2::read_u32(payload, 0) & 0x7fffffffu;
        if (increment == 0) {
            return make_error_code(std::errc::protocol_error);
        }
        if (frame.stream_id == 0) {
            m_conn_send_window += increment;
            if (m_conn_send_window > kMaxWindow) {
                return make_error_code(std::errc::protocol_error);
            }
            for (auto &entry : m_streams) {
                entry.second->window.set();
            }
            return Error{};
        }
        const auto it = m_streams.find(frame.stream_id);
        if (it == m_streams.end()) {
            if ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id) {
                return make_error_code(std::errc::protocol_error);
            }
            return Error{}; // a closed stream: the credit is irrelevant
        }
        it->second->send_window += increment;
        if (it->second->send_window > kMaxWindow) {
            return make_error_code(std::errc::protocol_error);
        }
        it->second->window.set();
        return Error{};
    }

    capy::task<Error> on_headers(const h2::H2FrameHeader &frame, std::string_view payload) {
        std::string_view block = payload;
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            // PADDED/PRIORITY are undefined on CONTINUATION and must be ignored.
            if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
                if (block.empty()) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                const std::size_t padding = static_cast<unsigned char>(block.front());
                block.remove_prefix(1);
                if (block.size() < padding) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                block.remove_suffix(padding);
            }
            if ((frame.flags & h2::H2_FLAG_PRIORITY) != 0) {
                if (block.size() < 5) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                block.remove_prefix(5);
            }
            if (m_header_in_progress) {
                co_return make_error_code(std::errc::protocol_error);
            }
            m_header_in_progress = true;
            m_pending_stream = frame.stream_id;
            m_pending_end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
            m_pending_block.assign(block);
            if (m_config.max_header_bytes != 0 && m_pending_block.size() > m_config.max_header_bytes) {
                co_return make_error_code(std::errc::message_size);
            }
        } else {
            if (!m_header_in_progress || m_pending_stream != frame.stream_id) {
                co_return make_error_code(std::errc::protocol_error);
            }
            m_pending_block.append(block);
            if (m_config.max_header_bytes != 0 && m_pending_block.size() > m_config.max_header_bytes) {
                co_return make_error_code(std::errc::message_size);
            }
        }
        if ((frame.flags & h2::H2_FLAG_END_HEADERS) == 0) {
            co_return Error{};
        }
        m_header_in_progress = false;
        const std::uint32_t stream_id = m_pending_stream;
        const bool header_end_stream = m_pending_end_stream || (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        m_pending_end_stream = false;
        std::string block_bytes = std::move(m_pending_block);
        m_pending_block.clear();

        // Decode even for a stream the caller cancelled: the dynamic table is
        // connection-scoped, so skipping a block would desynchronise HPACK.
        std::vector<h2::HpackHeader> fields;
        if (!m_decoder.decode(block_bytes, fields)) {
            if (m_decoder.header_list_too_large()) {
                // The block was fully consumed, so the HPACK table stays in
                // sync; fail only this stream (RFC 9113 §6.5.2).
                const auto failed = m_streams.find(stream_id);
                if (failed != m_streams.end() && !failed->second->finished) {
                    fail_stream(*failed->second, make_error_code(std::errc::message_size), 0xb /* ENHANCE_YOUR_CALM */);
                }
                co_return Error{};
            }
            co_return make_error_code(std::errc::protocol_error);
        }
        const auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            // Server-initiated streams are even (push is disabled); a frame on
            // an idle stream is a connection error. Frames for already-closed
            // client streams are ignored.
            if ((stream_id & 1u) == 0 || stream_id >= m_next_stream_id) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        }
        auto &state = *it->second;
        const auto reject = [&](Error ec, std::uint32_t code = h2::H2_PROTOCOL_ERROR) {
            fail_stream(state, ec, code);
            return Error{};
        };
        if (!state.headers_done) {
            int status = -1;
            bool status_seen = false;
            bool regular_seen = false;
            for (const auto &field : fields) {
                if (field.name.empty()) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (field.name.front() == ':') {
                    if (regular_seen || field.name != ":status" || status_seen) {
                        co_return reject(make_error_code(std::errc::protocol_error));
                    }
                    // Like the h1 parser, accept any three-digit status: Go's net/http
                    // and the reference server surface codes outside 100..599 (600).
                    const auto parsed = parse_int(field.value);
                    if (!parsed.has_value() || *parsed < 100 || *parsed > 999) {
                        co_return reject(make_error_code(std::errc::protocol_error));
                    }
                    status = *parsed;
                    status_seen = true;
                    continue;
                }
                regular_seen = true;
                // RFC 9113 §8.2.1, the same rules the one-shot reader and the
                // h2/h3 engines apply. Storing a CR/LF value here would let an
                // application forward it into its own HTTP/1.1 response.
                if (!is_http_token(field.name) || contains_invalid_field_value(field.value) ||
                    is_connection_specific_field(field.name) || field.name == field::te ||
                    std::any_of(field.name.begin(), field.name.end(),
                                [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
            }
            if (!status_seen) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            if (status == 101) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            if (status < 200) {
                if (header_end_stream) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (state.on_informational) {
                    Headers info;
                    for (const auto &field : fields) {
                        if (!field.name.empty() && field.name.front() != ':') {
                            info.add(field.name, field.value);
                        }
                    }
                    if (const Error cb_ec = co_await state.on_informational(status, std::move(info))) {
                        fail_stream(state, cb_ec, h2::H2_CANCEL);
                    }
                }
                co_return Error{}; // 1xx informational; the final head follows
            }
            state.response.status = status;
            state.response.version = Version::Http2;
            for (const auto &field : fields) {
                if (!field.name.empty() && field.name.front() == ':') {
                    continue;
                }
                state.response.headers.add(field.name, field.value);
            }
            state.last_activity = std::chrono::steady_clock::now();
            state.content_length = h2_response_content_length(state.response.headers);
            if (state.streaming && state.response.headers.contains(field::content_length) &&
                !state.content_length.has_value()) {
                // A malformed Content-Length is a stream error; keep sibling
                // streams on the shared session alive.
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            state.headers_done = true;
            state.head_ready.set();
            if (state.response.status >= 300) {
                // An early non-2xx response aborts an upload parked on flow
                // control even before the response END_STREAM arrives.
                state.window.set();
            }
        } else {
            // Trailing HEADERS: must end the stream and carry regular fields only.
            if (!header_end_stream) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            for (const auto &field : fields) {
                if (field.name.empty() || field.name.front() == ':' || !is_http_token(field.name) ||
                    contains_invalid_field_value(field.value) || is_connection_specific_field(field.name) ||
                    field.name == field::te || std::any_of(field.name.begin(), field.name.end(), [](unsigned char c) {
                        return c >= 'A' && c <= 'Z';
                    })) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (state.streaming) {
                    state.trailer_bytes += field.name.size() + field.value.size();
                    if (m_config.max_header_bytes != 0 && state.trailer_bytes > m_config.max_header_bytes) {
                        co_return reject(make_error_code(std::errc::message_size));
                    }
                    state.trailers.add(field.name, field.value);
                }
            }
        }
        if (header_end_stream) {
            if (const auto err = h2_body_length_error(state.body_bytes, state.content_length, true, state.method,
                                                      state.response.status)) {
                fail_stream(state, *err);
            } else {
                finish_state(state, Error{});
            }
        }
        co_return Error{};
    }

    capy::task<Error> on_data(const h2::H2FrameHeader &frame, std::string_view payload) {
        const std::size_t flow_frame = payload.size();
        m_conn_recv_window -= static_cast<std::int64_t>(flow_frame);
        if (m_conn_recv_window < 0) {
            co_return make_error_code(std::errc::protocol_error); // connection FLOW_CONTROL_ERROR
        }
        std::string_view data = payload;
        if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                co_return make_error_code(std::errc::protocol_error);
            }
            const std::size_t padding = static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            if (data.size() < padding) {
                co_return make_error_code(std::errc::protocol_error);
            }
            data.remove_suffix(padding);
        }
        const auto it = m_streams.find(frame.stream_id);
        if (it == m_streams.end() && ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id)) {
            co_return make_error_code(std::errc::protocol_error);
        }
        const bool end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        if (it != m_streams.end() && !it->second->finished) {
            auto &state = *it->second;
            // RFC 9113 §8.1: a response starts with HEADERS. Accepting DATA
            // first would surface as a successful status-0 response.
            if (!state.headers_done) {
                fail_stream(state, make_error_code(std::errc::protocol_error));
            } else if (!state.extended_connect && !h2_response_has_body(state.method, state.response.status)) {
                fail_stream(state, make_error_code(std::errc::protocol_error));
            } else if (state.streaming) {
                // Per-stream flow control bounds the queue: credit for data
                // is returned only when the caller consumes it. Connection
                // credit is returned below on arrival so one slow stream
                // cannot stall its siblings.
                state.recv_window -= static_cast<std::int64_t>(payload.size());
                if (state.recv_window < 0) {
                    fail_stream(state, make_error_code(std::errc::protocol_error), h2::H2_FLOW_CONTROL_ERROR);
                } else {
                    const std::size_t padding = payload.size() - data.size();
                    if (padding != 0) {
                        state.recv_window += static_cast<std::int64_t>(padding);
                        enqueue_control(h2::H2FrameType::WindowUpdate, 0, state.id, make_window_increment(padding));
                    }
                    state.last_activity = std::chrono::steady_clock::now();
                    if (!data.empty()) {
                        if (const auto err = h2_body_length_error(state.body_bytes + data.size(), state.content_length,
                                                                  false, state.method, state.response.status)) {
                            fail_stream(state, *err);
                        } else {
                            state.body_bytes += data.size();
                            state.body_queue.emplace_back(data);
                            state.body_ready.set();
                            if (end_stream) {
                                if (const auto tail_err =
                                        h2_body_length_error(state.body_bytes, state.content_length, true, state.method,
                                                             state.response.status)) {
                                    fail_stream(state, *tail_err);
                                } else {
                                    finish_state(state, Error{});
                                }
                            }
                        }
                    } else if (end_stream) {
                        if (const auto err = h2_body_length_error(state.body_bytes, state.content_length, true,
                                                                  state.method, state.response.status)) {
                            fail_stream(state, *err);
                        } else {
                            finish_state(state, Error{});
                        }
                    }
                }
            } else {
                // Buffered responses consume DATA into memory; validate the
                // receive window before returning equivalent credit below.
                state.recv_window -= static_cast<std::int64_t>(payload.size());
                if (state.recv_window < 0) {
                    fail_stream(state, make_error_code(std::errc::protocol_error), h2::H2_FLOW_CONTROL_ERROR);
                } else if (!data.empty()) {
                    state.last_activity = std::chrono::steady_clock::now();
                    if (state.max_body != 0 && state.response.body.size() + data.size() > state.max_body) {
                        fail_stream(state, make_error_code(std::errc::message_size));
                    } else if (const auto err =
                                   h2_body_length_error(state.response.body.size() + data.size(), state.content_length,
                                                        false, state.method, state.response.status)) {
                        fail_stream(state, *err);
                    } else {
                        state.response.body.append(data);
                        state.body_bytes += data.size();
                        if (end_stream) {
                            if (const auto tail_err =
                                    h2_body_length_error(state.response.body.size(), state.content_length, true,
                                                         state.method, state.response.status)) {
                                fail_stream(state, *tail_err);
                            } else {
                                finish_state(state, Error{});
                            }
                        }
                    }
                } else if (end_stream) {
                    if (const auto err = h2_body_length_error(state.response.body.size(), state.content_length, true,
                                                              state.method, state.response.status)) {
                        fail_stream(state, *err);
                    } else {
                        finish_state(state, Error{});
                    }
                }
                if (!state.error) {
                    state.recv_window += static_cast<std::int64_t>(payload.size());
                }
            }
        }
        // Flow control counts the whole DATA payload, padding included. Credit
        // the connection even for a stream we no longer track. Queueing keeps
        // the read loop free while a DATA upload holds the write lock.
        if (!payload.empty()) {
            m_conn_recv_window += static_cast<std::int64_t>(flow_frame);
            enqueue_control(h2::H2FrameType::WindowUpdate, 0, 0, make_window_increment(payload.size()));
            const auto stream_it = m_streams.find(frame.stream_id);
            // A stream failed on this DATA frame is about to be reset; only the
            // connection-level credit is needed (RFC 9113 §6.9). Streaming
            // streams already returned padding credit and return DATA credit
            // when read_body() pops the chunk.
            if (stream_it != m_streams.end() && !stream_it->second->error && !stream_it->second->streaming) {
                enqueue_control(h2::H2FrameType::WindowUpdate, 0, frame.stream_id,
                                make_window_increment(payload.size()));
            }
        }
        co_return Error{};
    }

    Error on_rst_stream(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.length != 4) {
            return make_error_code(std::errc::protocol_error);
        }
        (void)payload;
        const auto it = m_streams.find(frame.stream_id);
        if (it != m_streams.end()) {
            auto &state = *it->second;
            if (state.finished) {
                // RESET after END_STREAM: stop a still-running upload but keep
                // the already-complete response.
                state.reset_after_finish = true;
                state.window.set();
                state.head_ready.set();
            } else {
                finish_state(state, h2_rst_stream_error(payload));
            }
        } else if ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id) {
            return make_error_code(std::errc::protocol_error);
        }
        return Error{};
    }

    Error on_goaway(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.length < 8) {
            return make_error_code(std::errc::protocol_error);
        }
        const std::uint32_t last_stream = h2::read_u32(payload, 0) & 0x7fffffffu;
        m_goaway = true;
        m_goaway_last = last_stream;
        for (auto &[stream_id, state] : m_streams) {
            if (stream_id > last_stream) {
                finish_state(*state, make_error_code(std::errc::connection_reset));
            } else {
                state->window.set(); // wake uploads to re-check eligibility
            }
        }
        m_slot_event.set();
        return Error{};
    }

    static void finish_state(StreamState &state, Error ec) {
        if (state.finished) {
            return;
        }
        state.finished = true;
        state.error = ec;
        state.done.set();
        // Wake an upload parked on flow control: the stream will never accept
        // more DATA now, so the waiter must observe `finished` instead of
        // sleeping until a WINDOW_UPDATE that will not come.
        state.window.set();
        state.head_ready.set();
        state.body_ready.set();
    }

    void fail_all(Error ec) {
        for (auto &entry : m_streams) {
            finish_state(*entry.second, ec);
        }
        m_slot_event.set(); // no stream may remain to wake a parked slot waiter
    }

    void finish_stream(std::uint32_t id) {
        if (m_streams.erase(id) > 0) {
            if (m_active > 0) {
                --m_active;
            }
            m_last_used = std::chrono::steady_clock::now();
            m_slot_event.set();
        }
    }

    static std::string make_window_increment(std::size_t n) {
        std::string payload;
        h2::append_u32(payload, static_cast<std::uint32_t>(n));
        return payload;
    }

    // A co_return does not run the destructors of frame locals; only leaving an
    // inner scope does. The lock guard therefore lives in a nested block, so it
    // unlocks before the coroutine suspends at co_return.
    // A failed or cancelled frame write may have left the frame only partly on
    // the wire. HTTP/2 has no way to resynchronise, so the session dies; it is
    // never handed out again.
    capy::task<Error> send_control(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id, std::string_view payload,
                                   Deadline absolute = {}, const StreamState *state = nullptr) {
        note_io_started();
        const auto ec = co_await send_control_impl(type, flags, id, payload, absolute, state);
        note_io_finished();
        co_return ec;
    }

    capy::task<Error> send_control_impl(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                        std::string_view payload, Deadline absolute, const StreamState *state) {
        Error lock_ec;
        Error abort_ec;
        bool written = false;
        bool timed_out = false;
        bool started = false;
        {
            auto [ec, guard] = co_await m_write.scoped_lock();
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(state);
                if (abort_ec) {
                    // The stream was reset or the session closed while this
                    // write waited for the shared mutex; write nothing.
                } else if (expired(absolute)) {
                    timed_out = true;
                } else {
                    started = true;
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    written = co_await write_frame_progress(*m_stream, type, flags, id, payload,
                                                            m_config.write_byte_timeout, absolute, &write_stop);
                    if (!written && expired(absolute)) {
                        timed_out = true;
                    }
                }
            }
        }
        if (lock_ec) {
            // Cancelled while waiting for the write mutex: nothing was written,
            // so the shared session is still healthy. Closing it here would
            // abort every concurrent stream for one request's timeout.
            co_return lock_ec;
        }
        if (abort_ec) {
            co_return abort_ec;
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(state)) {
                co_return post_abort;
            }
        }
        if (timed_out) {
            if (started) {
                close(make_error_code(std::errc::timed_out)); // a half-written frame leaves the session unusable
            }
            co_return make_error_code(std::errc::timed_out);
        }
        if (!written) {
            close(make_error_code(std::errc::broken_pipe));
            co_return make_error_code(std::errc::broken_pipe);
        }
        co_return Error{};
    }

    // Upload DATA under the request's idle budget, like the one-shot path.
    capy::task<Result<bool>> send_data(std::uint32_t id, bool end_stream, std::string_view payload,
                                       std::chrono::milliseconds idle_timeout, const StreamState &state) {
        note_io_started();
        const auto result = co_await send_data_impl(id, end_stream, payload, idle_timeout, state);
        note_io_finished();
        co_return result;
    }

    capy::task<Result<bool>> send_data_impl(std::uint32_t id, bool end_stream, std::string_view payload,
                                            std::chrono::milliseconds idle_timeout, const StreamState &state) {
        const std::uint8_t flags = end_stream ? h2::H2_FLAG_END_STREAM : 0;
        if (idle_timeout.count() <= 0) {
            const auto ec = co_await send_control(h2::H2FrameType::Data, flags, id, payload, {}, &state);
            co_return Result<bool>{ec, !ec};
        }
        // Waiting for the shared write mutex is not part of this stream's
        // idle budget: only the actual frame write may time out. Closing on a
        // lock wait would abort every concurrent stream.
        Error lock_ec;
        Error abort_ec;
        Error write_ec;
        bool written = false;
        bool timed_out = false;
        {
            auto [ec, guard] = co_await m_write.scoped_lock();
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(&state);
                if (!abort_ec) {
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    auto [tec, wrote] = co_await corosio::timeout(
                        write_frame_result(*m_stream, h2::H2FrameType::Data, flags, id, payload, &write_stop),
                        idle_timeout);
                    if (tec == capy::cond::timeout) {
                        timed_out = true;
                    } else {
                        write_ec = tec;
                        written = wrote;
                    }
                }
            }
        }
        if (lock_ec) {
            co_return Result<bool>{lock_ec, false}; // nothing was written
        }
        if (abort_ec) {
            co_return Result<bool>{abort_ec, false};
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(&state)) {
                co_return Result<bool>{post_abort, false};
            }
        }
        if (timed_out) {
            close(); // a half-written frame leaves the session unusable
            co_return Result<bool>{make_client_error(ClientErrc::body_idle_timeout), false};
        }
        if (write_ec || !written) {
            close();
            co_return Result<bool>{write_ec ? write_ec : make_error_code(std::errc::broken_pipe), false};
        }
        co_return Result<bool>{Error{}, true};
    }

    capy::task<Error> send_header_block(std::uint32_t id, std::string_view block, bool end_stream,
                                        Deadline absolute = {}, const StreamState *state = nullptr) {
        note_io_started();
        const auto ec = co_await send_header_block_impl(id, block, end_stream, absolute, state);
        note_io_finished();
        co_return ec;
    }

    capy::task<Error> send_header_block_impl(std::uint32_t id, std::string_view block, bool end_stream,
                                             Deadline absolute, const StreamState *state) {
        Error lock_ec;
        Error abort_ec;
        bool written = false;
        bool timed_out = false;
        bool started = false;
        {
            auto [ec, guard] = co_await m_write.scoped_lock();
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(state);
                if (abort_ec) {
                    // Stream reset or session closed while waiting for the
                    // shared mutex; write nothing.
                } else if (expired(absolute)) {
                    timed_out = true;
                } else {
                    started = true;
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    written = co_await write_header_block_progress(*m_stream, block, id, end_stream,
                                                                   m_config.write_byte_timeout, absolute, &write_stop);
                    if (!written && expired(absolute)) {
                        timed_out = true;
                    }
                }
            }
        }
        if (lock_ec) {
            // Same as send_control: no frame bytes reached the wire.
            co_return lock_ec;
        }
        if (abort_ec) {
            co_return abort_ec;
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(state)) {
                co_return post_abort;
            }
        }
        if (timed_out) {
            if (started) {
                close(make_error_code(std::errc::timed_out));
            }
            co_return make_error_code(std::errc::timed_out);
        }
        if (!written) {
            close(make_error_code(std::errc::broken_pipe));
            co_return make_error_code(std::errc::broken_pipe);
        }
        co_return Error{};
    }

    // Streaming exchanges share this session with buffered requests. The slot
    // wait and request-head write are the only setup work; the stream stays in
    // `m_streams` until the transport releases it so incoming frames can be
    // dispatched to its queue.
    capy::task<Result<std::shared_ptr<StreamState>>>
    open_stream_exchange(Method method, std::string path_query, const Headers &headers, Deadline open_deadline,
                         bool end_stream, std::shared_ptr<detail::ClientObservation> observation = nullptr,
                         std::string_view method_token = {}, std::optional<std::size_t> content_length = std::nullopt,
                         std::string_view connect_protocol = {}, bool te_trailers = false,
                         std::function<capy::task<Error>(int, Headers)> on_informational = {}) {
        auto keep = shared_from_this();
        if (const auto ready_ec = co_await wait_ready()) {
            co_return Result<std::shared_ptr<StreamState>>{ready_ec, {}};
        }
        if (!connect_protocol.empty()) {
            if (!m_peer_settings_received) {
                if (open_deadline.has_value()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= *open_deadline) {
                        co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                    }
                    auto [wait_ec] = co_await corosio::timeout(m_peer_settings.wait(), *open_deadline - now);
                    if (wait_ec == capy::cond::timeout) {
                        co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                    }
                    if (wait_ec) {
                        co_return Result<std::shared_ptr<StreamState>>{wait_ec, {}};
                    }
                } else {
                    auto [wait_ec] = co_await m_peer_settings.wait();
                    if (wait_ec) {
                        co_return Result<std::shared_ptr<StreamState>>{wait_ec, {}};
                    }
                }
            }
            if (!m_peer_settings_received || !peer_enable_connect_protocol()) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::operation_not_supported), {}};
            }
        }
        if (!usable()) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
        }
        if (open_deadline.has_value() && std::chrono::steady_clock::now() >= *open_deadline) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
        }
        const auto authority = h2_request_authority(headers, m_authority);
        if (!authority.has_value()) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
        }
        std::string block;
        h2::hpack_append_literal(block, ":method",
                                 method_token.empty() ? std::string{to_string(method)} : std::string{method_token});
        h2::hpack_append_literal(block, ":path", path_query);
        h2::hpack_append_literal(block, ":scheme", m_scheme);
        h2::hpack_append_literal(block, ":authority", *authority);
        if (content_length.has_value()) {
            h2::hpack_append_literal(block, field::content_length, std::to_string(*content_length));
        }
        if (!connect_protocol.empty()) {
            if (!is_http_token(connect_protocol)) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
            }
            h2::hpack_append_literal(block, ":protocol", connect_protocol);
        }
        if (te_trailers) {
            h2::hpack_append_literal(block, field::te, "trailers");
        }
        for (const auto &field : headers.fields()) {
            if (is_hop_by_hop_field(field.first) || field.first == field::host ||
                field.first == field::content_length || field.first == field::connection) {
                continue;
            }
            if (!is_http_token(field.first) || contains_invalid_field_value(field.second)) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }

        for (;;) {
            m_slot_event.clear();
            if (!usable()) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
            }
            if (m_peer_max_concurrent == kUnlimitedStreams || m_active < m_peer_max_concurrent) {
                break;
            }
            if (open_deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= *open_deadline) {
                    co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                }
                auto [ec] = co_await corosio::timeout(m_slot_event.wait(), *open_deadline - now);
                if (ec == capy::cond::timeout) {
                    co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                }
                if (ec) {
                    co_return Result<std::shared_ptr<StreamState>>{ec, {}};
                }
            } else {
                auto [ec] = co_await m_slot_event.wait();
                if (ec) {
                    co_return Result<std::shared_ptr<StreamState>>{ec, {}};
                }
            }
        }
        if (m_next_stream_id == 0 || m_next_stream_id > 0x7fffffffu - 2) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
        }
        if (open_deadline.has_value() && std::chrono::steady_clock::now() >= *open_deadline) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
        }
        auto state = std::make_shared<StreamState>();
        state->id = m_next_stream_id;
        state->method = method;
        state->extended_connect = !connect_protocol.empty();
        state->streaming = true;
        state->send_window = m_peer_initial_window;
        state->max_body = 0; // streams have no wire cap; ClientStream bounds decoded bytes
        state->response.version = Version::Http2;
        state->observation = observation;
        state->on_informational = std::move(on_informational);
        m_next_stream_id += 2;
        m_streams[state->id] = state;
        ++m_active;
        m_last_used = std::chrono::steady_clock::now();
        if (const auto ec = co_await send_header_block(state->id, block, end_stream, open_deadline, state.get())) {
            finish_state(*state, ec);
            release_stream_state(*state);
            co_return Result<std::shared_ptr<StreamState>>{ec, {}};
        }
        if (state->error) {
            // A reset/GOAWAY/close raced the HEADERS write.
            const auto ec = state->error;
            release_stream_state(*state);
            co_return Result<std::shared_ptr<StreamState>>{ec, {}};
        }
        state->headers_sent = true;
        state->request_ended = end_stream;
        if (observation) {
            observation->note_wrote_headers();
            if (end_stream) {
                observation->note_wrote_request(Error{});
            }
        }
        co_return Result<std::shared_ptr<StreamState>>{Error{}, std::move(state)};
    }

    void fail_stream(StreamState &state, Error ec, std::uint32_t code = h2::H2_PROTOCOL_ERROR) {
        finish_state(state, ec);
        if (state.headers_sent && !state.reset_queued) {
            queue_stream_reset(state, code);
        }
    }

    void queue_stream_reset(StreamState &state, std::uint32_t code) {
        if (state.reset_queued) {
            return;
        }
        state.reset_queued = true;
        std::string payload;
        h2::append_u32(payload, code);
        enqueue_control(h2::H2FrameType::RstStream, 0, state.id, payload);
    }

    void release_stream_state(StreamState &state) noexcept {
        const auto it = m_streams.find(state.id);
        if (it == m_streams.end() || it->second.get() != &state) {
            return;
        }
        m_streams.erase(it);
        if (m_active > 0) {
            --m_active;
        }
        m_last_used = std::chrono::steady_clock::now();
        m_slot_event.set();
    }

    void stream_consume_credit(StreamState &state, std::size_t n) {
        if (n == 0) {
            return;
        }
        state.recv_window += static_cast<std::int64_t>(n);
        const auto it = m_streams.find(state.id);
        if (!m_closed && it != m_streams.end() && it->second.get() == &state && !state.finished) {
            enqueue_control(h2::H2FrameType::WindowUpdate, 0, state.id, make_window_increment(n));
        }
    }

    capy::task<Error> send_stream_data(StreamState &state, bool end_stream, std::string_view payload,
                                       Deadline absolute = {}) {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (m_goaway && state.id > m_goaway_last) {
            co_return make_error_code(std::errc::connection_reset);
        }
        const std::uint8_t flags = end_stream ? h2::H2_FLAG_END_STREAM : 0;
        co_return co_await send_control(h2::H2FrameType::Data, flags, state.id, payload, absolute, &state);
    }

    capy::task<Error> send_stream_headers(StreamState &state, std::string_view block, Deadline absolute = {}) {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (m_goaway && state.id > m_goaway_last) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await send_header_block(state.id, block, true, absolute, &state);
    }

    // The RESET is written by a session-owned task so it does not inherit a
    // cancelled request's stop token.
    void schedule_reset(std::uint32_t id, std::uint32_t code) {
        auto keep = shared_from_this();
        capy::run_async(m_context.get_executor(), m_stop.get_token())(reset_task(std::move(keep), id, code));
    }

    static capy::task<> reset_task(std::shared_ptr<H2ClientSession> self, std::uint32_t id, std::uint32_t code) {
        (void)co_await self->send_rst_stream(id, code);
    }

    void schedule_cancel_reset(StreamState &state) {
        // A cancelled request must close its stream even when the body was
        // already sent; otherwise the server keeps the stream open (Go's
        // writeRequest sends RST_STREAM(CANCEL) whenever headers went out).
        if (state.headers_sent && !state.finished && !state.reset_after_finish) {
            schedule_reset(state.id, kRstCancel);
        }
    }

    capy::task<Error> send_rst_stream(std::uint32_t id, std::uint32_t code = kRstCancel) {
        std::string payload;
        h2::append_u32(payload, code);
        enqueue_control(h2::H2FrameType::RstStream, 0, id, payload);
        co_return Error{};
    }

    corosio::io_context &m_context;
    std::unique_ptr<ClientByteStream> m_stream;
    ClientConfig m_config;
    std::string m_authority;
    std::string m_scheme;

    h2::HpackDecoder m_decoder;
    capy::async_mutex m_write;
    std::deque<ControlFrame> m_control_frames;
    capy::async_event m_control_ready;
    capy::async_event m_ready;
    capy::async_event m_slot_event;

    std::unordered_map<std::uint32_t, std::shared_ptr<StreamState>> m_streams;
    std::string m_read_buffer;
    std::size_t m_read_offset{0};
    std::string m_pending_block;
    std::uint32_t m_pending_stream = 0;
    bool m_header_in_progress = false;
    bool m_pending_end_stream = false;

    std::uint32_t m_next_stream_id = 1;
    std::uint32_t m_active = 0;
    // Go uses 100 until the peer's SETTINGS_MAX_CONCURRENT_STREAMS arrives.
    static constexpr std::uint32_t kInitialPeerMaxConcurrent = 100;
    std::uint32_t m_peer_max_concurrent = kInitialPeerMaxConcurrent;
    bool m_peer_enable_connect_protocol = false;
    bool m_peer_settings_received = false;
    capy::async_event m_peer_settings;
    std::int64_t m_peer_initial_window = kDefaultWindow;
    std::uint32_t m_peer_max_frame = h2_default_max_frame_payload;
    std::int64_t m_conn_send_window = kDefaultWindow;
    std::int64_t m_conn_recv_window = kDefaultWindow;

    std::stop_source m_stop;
    std::uint32_t m_loops_running = 0;
    std::uint32_t m_io_inflight = 0;
    bool m_started = false;
    bool m_closed = false;
    bool m_goaway = false;
    std::uint32_t m_goaway_last = 0;
    Error m_start_error;
    std::chrono::steady_clock::time_point m_last_used{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point m_last_frame_received{std::chrono::steady_clock::now()};
    std::optional<std::chrono::steady_clock::time_point> m_ping_sent;
    std::string m_ping_payload;
    std::uint64_t m_ping_nonce = 0;
};

// Streaming transport backed by a shared H2ClientSession. Unlike
// H2StreamTransport (which owns a dedicated connection), this opens one stream
// on the pooled session so open_stream()/open_sse() multiplex with concurrent
// streams to the same origin, mirroring Go's http2 transport.
class H2SessionStreamTransport final : public StreamingTransport,
                                       public std::enable_shared_from_this<H2SessionStreamTransport> {
  public:
    H2SessionStreamTransport(std::shared_ptr<H2ClientSession> session, Method method, std::string path_query,
                             StreamOptions options, ClientConfig config, bool end_stream,
                             std::shared_ptr<ClientObservation> observation = nullptr)
        : m_session(std::move(session)), m_method(method), m_path_query(std::move(path_query)),
          m_options(std::move(options)), m_config(std::move(config)), m_end_stream(end_stream),
          m_observation(std::move(observation)) {}

    ~H2SessionStreamTransport() override { close(); }

    capy::task<Error> start(corosio::io_context &context) {
        auto self = shared_from_this();
        m_request_deadline =
            m_options.request_timeout.count() > 0 ? deadline_after(m_options.request_timeout) : Deadline{};
        auto [ec, state] = co_await m_session->open_stream_exchange(
            m_method, std::move(m_path_query), m_options.headers, m_request_deadline, m_end_stream, m_observation,
            m_options.method_token, m_options.request_content_length, m_options.connect_protocol, m_options.te_trailers,
            m_on_informational);
        if (ec) {
            co_return ec;
        }
        m_state = std::move(state);
        if (m_on_informational) {
            m_state->on_informational = m_on_informational;
        }
        m_request_ended = m_end_stream || !m_options.connect_protocol.empty();
        if (m_request_ended) {
            arm_head_deadline();
        }
        if (m_request_deadline.has_value()) {
            const auto left = remaining_budget(m_request_deadline);
            if (left.count() <= 0) {
                const auto err = make_error_code(std::errc::timed_out);
                fail_state(err);
                maybe_release();
                co_return err;
            }
            capy::run_async(context.get_executor(), m_deadline_stop.get_token())(deadline_watch(std::move(self), left));
        }
        co_return Error{};
    }

    void set_informational_handler(InformationalHandler handler) override {
        m_on_informational = std::move(handler);
        if (m_state) {
            m_state->on_informational = m_on_informational;
        }
    }

    void close() noexcept override {
        if (m_closed) {
            return;
        }
        m_closed = true;
        m_deadline_stop.request_stop();
        if (m_session && m_state) {
            const bool prior_error = static_cast<bool>(m_state->error);
            const bool complete = m_state->finished && m_state->request_ended && !m_state->error;
            if (!m_state->finished) {
                m_session->finish_state(*m_state, make_error_code(std::errc::connection_reset));
            }
            if (!complete && !prior_error && !m_state->reset_queued && m_state->headers_sent) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->release_stream_state(*m_state);
        }
    }

    capy::task<Error> write(std::string_view data) override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_state->request_ended) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_error) {
            co_return m_error;
        }
        std::size_t offset = 0;
        while (offset < data.size()) {
            for (;;) {
                if (m_error) {
                    co_return m_error;
                }
                if (m_state->error) {
                    note_request_write(m_state->error);
                    maybe_release();
                    co_return m_state->error;
                }
                if (m_state->finished) {
                    maybe_release();
                    co_return make_error_code(std::errc::broken_pipe);
                }
                if (m_state->headers_done && m_state->response.status >= 300) {
                    co_return make_error_code(std::errc::broken_pipe);
                }
                if (expired(m_request_deadline)) {
                    const auto err = make_error_code(std::errc::timed_out);
                    fail_state(err);
                    note_request_write(err);
                    maybe_release();
                    co_return err;
                }
                const auto allowed = std::min({m_session->m_conn_send_window, m_state->send_window,
                                               static_cast<std::int64_t>(m_session->m_peer_max_frame)});
                if (allowed > 0) {
                    break;
                }
                m_state->window.clear();
                if (m_state->error) {
                    continue;
                }
                if (m_state->finished) {
                    continue;
                }
                if (m_state->headers_done && m_state->response.status >= 300) {
                    continue;
                }
                auto [ec] = co_await m_state->window.wait();
                if (ec) {
                    co_return ec;
                }
            }
            const auto allowed = std::min({m_session->m_conn_send_window, m_state->send_window,
                                           static_cast<std::int64_t>(m_session->m_peer_max_frame)});
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), data.size() - offset);
            m_session->m_conn_send_window -= static_cast<std::int64_t>(chunk);
            m_state->send_window -= static_cast<std::int64_t>(chunk);
            const auto ec =
                co_await m_session->send_stream_data(*m_state, false, data.substr(offset, chunk), m_request_deadline);
            if (ec) {
                m_session->m_conn_send_window += static_cast<std::int64_t>(chunk);
                m_state->send_window += static_cast<std::int64_t>(chunk);
                if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                    m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
                }
                m_session->finish_state(*m_state, ec);
                m_error = ec;
                m_deadline_stop.request_stop();
                note_request_write(ec);
                maybe_release();
                co_return ec;
            }
            if (const auto post = post_write_error()) {
                m_error = post;
                m_deadline_stop.request_stop();
                note_request_write(post);
                maybe_release();
                co_return post;
            }
            offset += chunk;
        }
        co_return Error{};
    }

    capy::task<Error> finish() override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_state->request_ended) {
            co_return Error{};
        }
        if (m_error) {
            co_return m_error;
        }
        if (m_state->error) {
            note_request_write(m_state->error);
            maybe_release();
            co_return m_state->error;
        }
        if (expired(m_request_deadline)) {
            const auto err = make_error_code(std::errc::timed_out);
            fail_state(err);
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        const auto ec = co_await m_session->send_stream_data(*m_state, true, {}, m_request_deadline);
        if (ec) {
            note_request_write(ec);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, ec);
            m_error = ec;
            m_deadline_stop.request_stop();
            maybe_release();
            co_return ec;
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            m_deadline_stop.request_stop();
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        m_state->request_ended = true;
        m_request_ended = true;
        note_request_write(Error{});
        arm_head_deadline();
        maybe_release();
        co_return Error{};
    }

    capy::task<Error> finish_trailers(Headers fields) override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_state->request_ended) {
            co_return Error{};
        }
        if (m_error) {
            co_return m_error;
        }
        if (m_state->error) {
            maybe_release();
            co_return m_state->error;
        }
        std::string block;
        for (const auto &field : fields.fields()) {
            if (field.first.empty() || field.first.front() == ':' || !is_http_token(field.first) ||
                is_forbidden_trailer_field(field.first) || contains_invalid_field_value(field.second)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }
        if (expired(m_request_deadline)) {
            const auto err = make_error_code(std::errc::timed_out);
            fail_state(err);
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        const auto ec = co_await m_session->send_stream_headers(*m_state, block, m_request_deadline);
        if (ec) {
            note_request_write(ec);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, ec);
            m_error = ec;
            m_deadline_stop.request_stop();
            maybe_release();
            co_return ec;
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            m_deadline_stop.request_stop();
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        m_state->request_ended = true;
        m_request_ended = true;
        note_request_write(Error{});
        arm_head_deadline();
        maybe_release();
        co_return Error{};
    }

    capy::task<Error> read_head() override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        for (;;) {
            if (m_state->headers_done) {
                m_head.status = m_state->response.status;
                m_head.version = Version::Http2;
                m_head.headers = m_state->response.headers;
                co_return Error{};
            }
            if (m_error) {
                co_return m_error;
            }
            if (m_state->finished) {
                maybe_release();
                co_return m_state->error ? m_state->error : make_error_code(std::errc::connection_reset);
            }
            if (m_request_ended && m_head_deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= *m_head_deadline) {
                    const auto err = head_timeout_error();
                    fail_state(err);
                    maybe_release();
                    co_return err;
                }
                m_state->head_ready.clear();
                if (m_state->headers_done || m_state->finished || m_error) {
                    continue;
                }
                auto [ec] = co_await corosio::timeout(m_state->head_ready.wait(), *m_head_deadline - now);
                if (ec == capy::cond::timeout) {
                    const auto err = head_timeout_error();
                    fail_state(err);
                    maybe_release();
                    co_return err;
                }
                if (ec) {
                    co_return ec;
                }
            } else {
                m_state->head_ready.clear();
                if (m_state->headers_done || m_state->finished || m_error) {
                    continue;
                }
                auto [ec] = co_await m_state->head_ready.wait();
                if (ec) {
                    co_return ec;
                }
            }
        }
    }

    capy::task<Result<ReadResult>> read_body() override {
        if (m_closed) {
            co_return Result<ReadResult>{make_error_code(std::errc::connection_reset), {}};
        }
        if (!m_state) {
            co_return Result<ReadResult>{make_error_code(std::errc::operation_not_permitted), {}};
        }
        for (;;) {
            if (!m_state->body_queue.empty()) {
                std::string data = std::move(m_state->body_queue.front());
                m_state->body_queue.pop_front();
                m_session->stream_consume_credit(*m_state, data.size());
                maybe_release();
                co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(data))};
            }
            if (m_error) {
                maybe_release();
                co_return Result<ReadResult>{m_error, {}};
            }
            if (m_state->finished) {
                maybe_release();
                if (m_state->error) {
                    co_return Result<ReadResult>{m_state->error, {}};
                }
                co_return Result<ReadResult>{Error{}, ReadResult::end()};
            }
            m_state->body_ready.clear();
            if (!m_state->body_queue.empty() || m_state->finished || m_error) {
                continue;
            }
            auto [ec] = co_await m_state->body_ready.wait();
            if (ec) {
                co_return Result<ReadResult>{ec, {}};
            }
        }
    }

    [[nodiscard]] const StreamHead &head() const override { return m_head; }
    [[nodiscard]] const Headers &trailers() const override { return m_state ? m_state->trailers : m_empty_trailers; }
    [[nodiscard]] bool finished() const override { return m_state && m_state->finished && !m_state->error && !m_error; }

  private:
    static capy::task<void> deadline_watch(std::shared_ptr<H2SessionStreamTransport> self,
                                           std::chrono::milliseconds budget) {
        auto [ec] = co_await corosio::delay(budget);
        if (ec || self->m_closed || !self->m_state || self->m_state->finished) {
            co_return;
        }
        self->fail_state(make_error_code(std::errc::timed_out));
        self->maybe_release();
    }

    void fail_state(Error ec) {
        if (!m_error) {
            m_error = ec;
        }
        m_deadline_stop.request_stop();
        if (m_state && m_session) {
            if (!(m_state->finished && m_state->error)) {
                m_session->finish_state(*m_state, m_error);
                if (m_state->headers_sent && !m_state->reset_queued) {
                    m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
                }
            }
        }
    }

    void note_request_write(Error ec = {}) noexcept {
        if (m_observation && !m_request_noted) {
            m_request_noted = true;
            m_observation->note_wrote_request(ec);
        }
    }

    void maybe_release() noexcept {
        if (!m_session || !m_state || !m_state->finished) {
            return;
        }
        m_deadline_stop.request_stop();
        if (m_state->request_ended || m_state->error) {
            m_session->release_stream_state(*m_state);
        }
    }

    [[nodiscard]] Error post_write_error() const noexcept {
        if (m_closed) {
            return make_error_code(std::errc::connection_reset);
        }
        if (m_state && m_state->error) {
            return m_state->error;
        }
        return m_error;
    }

    Error head_timeout_error() const {
        return m_head_deadline_is_response_header_timeout ? make_client_error(ClientErrc::response_head_timeout)
                                                          : make_error_code(std::errc::timed_out);
    }

    void arm_head_deadline() {
        if (!m_state) {
            return;
        }
        const auto budget = effective_stream_head_timeout(m_config);
        m_head_deadline = budget.count() > 0 ? deadline_after(budget) : Deadline{};
        const bool rht_enabled = m_config.response_header_timeout.count() > 0;
        const bool rht_is_cap =
            m_config.request_timeout.count() <= 0 || m_config.response_header_timeout <= m_config.request_timeout;
        m_head_deadline_is_response_header_timeout = rht_enabled && rht_is_cap;
        m_state->head_ready.set();
    }

    std::shared_ptr<H2ClientSession> m_session;
    std::shared_ptr<H2ClientSession::StreamState> m_state;
    Method m_method = Method::Get;
    std::string m_path_query;
    StreamOptions m_options;
    InformationalHandler m_on_informational;
    ClientConfig m_config;
    bool m_end_stream = false;
    bool m_request_ended = false;
    bool m_request_noted = false;
    std::shared_ptr<ClientObservation> m_observation;
    bool m_closed = false;
    Error m_error{};
    std::stop_source m_deadline_stop;
    Deadline m_request_deadline;
    Deadline m_head_deadline;
    bool m_head_deadline_is_response_header_timeout = false;
    StreamHead m_head;
    Headers m_empty_trailers;
};

// Dedicated-connection flavour of the streaming transport. It owns one private
// H2ClientSession (never pooled) and delegates the single stream to the same
// H2SessionStreamTransport state machine used by pooled multiplexed streams.
class H2StreamTransport final : public StreamingTransport, public std::enable_shared_from_this<H2StreamTransport> {
  public:
    H2StreamTransport(std::unique_ptr<ClientByteStream> stream, ParsedUrl url, StreamOptions options,
                      ClientConfig config, bool end_stream, std::shared_ptr<ClientObservation> observation = nullptr)
        : m_dedicated_stream(std::move(stream)), m_url(std::move(url)), m_options(std::move(options)),
          m_config(std::move(config)), m_end_stream(end_stream), m_observation(std::move(observation)) {}
    H2StreamTransport(std::unique_ptr<capy::any_stream> stream, ParsedUrl url, StreamOptions options,
                      ClientConfig config, bool end_stream, std::shared_ptr<ClientObservation> observation = nullptr)
        : H2StreamTransport(std::make_unique<ClientByteStream>(std::move(stream)), std::move(url), std::move(options),
                            std::move(config), end_stream, std::move(observation)) {}

    ~H2StreamTransport() override { close(); }

    capy::task<Error> start(corosio::io_context &context) {
        if (!m_dedicated_stream) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        auto session = std::make_shared<H2ClientSession>(context, std::move(m_dedicated_stream), m_config,
                                                         m_url.authority, m_url.scheme);
        m_session = session;
        session->start();
        m_inner = std::make_shared<H2SessionStreamTransport>(session, m_options.method, m_url.path_query, m_options,
                                                             m_config, m_end_stream, m_observation);
        if (m_on_informational) {
            m_inner->set_informational_handler(m_on_informational);
        }
        const auto ec = co_await m_inner->start(context);
        if (ec) {
            close();
        }
        co_return ec;
    }

    void set_informational_handler(InformationalHandler handler) override {
        m_on_informational = std::move(handler);
        if (m_inner) {
            m_inner->set_informational_handler(m_on_informational);
        }
    }

    void close() noexcept override {
        if (m_closed) {
            return;
        }
        m_closed = true;
        if (m_inner) {
            m_inner->close();
        }
        if (m_session) {
            m_session->close();
        }
    }

    capy::task<Error> write(std::string_view data) override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->write(data);
    }

    capy::task<Error> finish() override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->finish();
    }

    capy::task<Error> finish_trailers(Headers fields) override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->finish_trailers(std::move(fields));
    }

    capy::task<Error> read_head() override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->read_head();
    }

    capy::task<Result<ReadResult>> read_body() override {
        if (!m_inner) {
            co_return Result<ReadResult>{make_error_code(std::errc::connection_reset), {}};
        }
        co_return co_await m_inner->read_body();
    }

    [[nodiscard]] const StreamHead &head() const override { return m_inner ? m_inner->head() : m_empty_head; }
    [[nodiscard]] const Headers &trailers() const override { return m_inner ? m_inner->trailers() : m_empty_trailers; }
    [[nodiscard]] bool finished() const override { return m_inner ? m_inner->finished() : false; }

  private:
    std::unique_ptr<ClientByteStream> m_dedicated_stream;
    ParsedUrl m_url;
    StreamOptions m_options;
    InformationalHandler m_on_informational;
    ClientConfig m_config;
    bool m_end_stream = false;
    std::shared_ptr<ClientObservation> m_observation;
    std::shared_ptr<H2ClientSession> m_session;
    std::shared_ptr<H2SessionStreamTransport> m_inner;
    bool m_closed = false;
    StreamHead m_empty_head;
    Headers m_empty_trailers;
};

} // namespace detail

class Client;

class RequestBuilder {
  public:
    RequestBuilder(Client &client, Method method, std::string url)
        : m_client(client), m_method(method), m_url(std::move(url)) {}

    RequestBuilder &header(std::string name, std::string value) {
        m_headers.add(std::move(name), std::move(value));
        return *this;
    }
    template <typename Name>
        requires std::same_as<Name, std::string_view>
    RequestBuilder &header(Name name, std::string value) {
        return header(std::string{name}, std::move(value));
    }
    RequestBuilder &content_type(std::string_view type) { return header(field::content_type, std::string(type)); }
    RequestBuilder &body(std::string body) {
        m_body = std::move(body);
        return *this;
    }
    RequestBuilder &basic_auth(std::string_view user, std::string_view password) {
        const std::string encoded = base64_encode(std::string(user) + ":" + std::string(password));
        return header(field::authorization, "Basic " + encoded);
    }
    RequestBuilder &bearer_auth(std::string_view token) {
        return header(field::authorization, "Bearer " + std::string(token));
    }
    // Per-request protocol policy (e.g. opt into the h2c upgrade for one call).
    RequestBuilder &version(HttpVersionPolicy policy) {
        m_options.version = policy;
        return *this;
    }
    RequestBuilder &max_body_bytes(std::size_t limit) {
        m_options.max_body_bytes = limit;
        return *this;
    }
    // Overrides ClientConfig::max_redirects for this request; 0 disables
    // following redirects.
    RequestBuilder &max_redirects(int limit) {
        m_options.max_redirects = limit;
        return *this;
    }
    // Bounds the wait for the response head and the silence between body
    // chunks. Zero disables the corresponding budget.
    RequestBuilder &timeout(std::chrono::milliseconds head, std::chrono::milliseconds idle = {}) {
        m_options.head_timeout = head;
        m_options.head_timeout_set = true;
        m_options.idle_timeout = idle;
        return *this;
    }
    // Opt this GET/HEAD into HTTP/3 0-RTT when a cached ticket exists. Other
    // methods are rejected by send() with std::errc::invalid_argument.
    RequestBuilder &allow_zero_rtt() {
        m_allow_zero_rtt = true;
        return *this;
    }
    RequestBuilder &user_context(std::shared_ptr<void> context) {
        m_options.user_context = std::move(context);
        return *this;
    }
    [[nodiscard]] capy::task<Result<ClientResponse>> send();

  private:
    Client &m_client;
    Method m_method;
    std::string m_url;
    Headers m_headers;
    std::string m_body;
    RequestOptions m_options;
    bool m_allow_zero_rtt = false;
};

class Client {
  public:
    explicit Client(corosio::io_context &context, ClientConfig config = {})
        : m_context(context), m_config(std::move(config)), m_budget(std::make_shared<PoolBudget>()) {
        m_stream_pool = std::make_shared<StreamPool>(context, m_config, m_budget, this);
    }

    // Sessions may outlive the pool entry while their read loop holds a
    // reference; close() makes that loop exit at its next poll.
    // Closes pooled connections and persistent sessions. Call while the bound
    // io_context is still running so their coroutines can unwind; the
    // destructor does the same but cannot wait for that to happen.
    void shutdown() noexcept {
        m_shutdown = true;
        for (auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            for (auto *waiter : entry.second->waiters) {
                waiter->set();
            }
            entry.second->waiters.clear();
            if (entry.second->handoff) {
                entry.second->handoff->close();
                entry.second->handoff.reset();
            }
            for (auto &idle : entry.second->idle) {
                if (idle.conn) {
                    idle.conn->close();
                }
            }
        }
        m_pool.clear();
        m_budget->idle_total = 0;
        for (auto &entry : m_h2_sessions) {
            if (!entry.second) {
                continue;
            }
            wake_h2_waiters(*entry.second);
            if (entry.second->session) {
                entry.second->session->close();
            }
        }
        m_h2_sessions.clear();
        if (m_stream_pool) {
            m_stream_pool->shutdown();
        }
        m_budget->conns.clear();
        m_budget->idle_conns.clear();
        m_budget->idle_total = 0;
        m_budget->idle_order = 0;
    }

    ~Client() { shutdown(); }

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;

    RequestBuilder get(std::string url) { return RequestBuilder(*this, Method::Get, std::move(url)); }
    // GET/HEAD that may be sent as HTTP/3 0-RTT when a cached ticket exists.
    RequestBuilder get_zero_rtt(std::string url) { return RequestBuilder(*this, Method::Get0RTT, std::move(url)); }
    RequestBuilder head_zero_rtt(std::string url) { return RequestBuilder(*this, Method::Head0RTT, std::move(url)); }
    RequestBuilder post(std::string url) { return RequestBuilder(*this, Method::Post, std::move(url)); }
    RequestBuilder put(std::string url) { return RequestBuilder(*this, Method::Put, std::move(url)); }
    RequestBuilder del(std::string url) { return RequestBuilder(*this, Method::Delete, std::move(url)); }
    RequestBuilder head(std::string url) { return RequestBuilder(*this, Method::Head, std::move(url)); }
    RequestBuilder patch(std::string url) { return RequestBuilder(*this, Method::Patch, std::move(url)); }
    RequestBuilder request(Method method, std::string url) { return RequestBuilder(*this, method, std::move(url)); }

    [[nodiscard]] Version initial_observation_version(const std::optional<HttpVersionPolicy> &policy) const noexcept {
        const auto resolved = policy.value_or(m_config.default_version);
        if (resolved == HttpVersionPolicy::Http3) {
            return Version::Http3;
        }
        if (resolved == HttpVersionPolicy::Http2) {
            return Version::Http2;
        }
        return Version::Http11;
    }

    using WebSocketResult = Result<std::unique_ptr<WebSocket>>;

    capy::task<WebSocketResult> open_websocket(std::string url, Headers headers = {}) {
        return open_websocket(std::move(url), WebSocketOptions{}, std::move(headers));
    }

    capy::task<WebSocketResult> open_websocket(std::string url, WebSocketOptions options, Headers headers = {}) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "ws" && parsed->scheme != "wss")) {
            co_return WebSocketResult{make_error_code(std::errc::invalid_argument), nullptr};
        }
        auto observation = detail::ClientObservation::start(
            m_config.observer, Method::Get, {}, parsed->tls ? "https" : "http", parsed->authority, parsed->path_query,
            m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed), options.user_context,
            headers, Version::Http11);
        auto [ec, ws] =
            co_await open_websocket_negotiated(*parsed, std::move(options), std::move(headers), observation);
        if (observation) {
            if (ec) {
                observation->finish(ec);
            } else {
                observation->finish(Error{}, false, true, false);
            }
        }
        co_return WebSocketResult{ec, std::move(ws)};
    }

    capy::task<WebSocketResult> open_websocket_negotiated(const detail::ParsedUrl &parsed, WebSocketOptions options,
                                                          Headers headers,
                                                          std::shared_ptr<detail::ClientObservation> observation) {
        if (observation) {
            observation->note_get_conn();
        }
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(parsed, true, raw, observation)) {
            co_return WebSocketResult{ec, nullptr};
        }
        const auto handshake_timeout = options.handshake_timeout;
        if (!parsed.tls) {
            if (observation) {
                observation->note_got_conn(false);
            }
            co_return co_await detail::websocket_handshake(std::move(raw), parsed, std::move(options),
                                                           std::move(headers), m_config.max_header_bytes,
                                                           handshake_timeout, std::move(observation));
        }

        if (const auto ec = ensure_tls_context(false)) {
            co_return WebSocketResult{ec, nullptr};
        }
        auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
        if (!tls) {
            co_return WebSocketResult{make_error_code(std::errc::connection_reset), nullptr};
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return WebSocketResult{handshake_ec, nullptr};
        }
        if (observation) {
            observation->note_got_conn(false);
        }
        co_return co_await detail::websocket_handshake(std::move(*tls), parsed, std::move(options), std::move(headers),
                                                       m_config.max_header_bytes, handshake_timeout,
                                                       std::move(observation));
    }

    capy::task<Result<ClientResponse>> send(Method method, std::string url, Headers headers, std::string body,
                                            RequestOptions options = {}) {
        const std::string_view method_text =
            options.method_token.empty() ? std::string_view{to_string(method)} : std::string_view{options.method_token};
        if (!is_http_token(method_text)) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        // 0-RTT replays the request before the handshake, so only safe methods
        // are accepted (RFC 9114 §9.2.1 / RFC 9110 §9.2.2).
        if (is_zero_rtt(method)) {
            options.allow_zero_rtt = true;
        }
        method = wire_method(method);
        if (options.allow_zero_rtt && (method != Method::Get && method != Method::Head
                                           ? true
                                           : (!options.method_token.empty() && options.method_token != "GET" &&
                                              options.method_token != "HEAD"))) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        auto observation_slot = std::make_shared<SendObservationSlot>();
        if (m_config.request_timeout.count() > 0) {
            auto [ec, response] = co_await corosio::timeout(
                send_impl(method, std::move(url), std::move(headers), std::move(body), options, observation_slot),
                m_config.request_timeout);
            if (observation_slot->observation && !observation_slot->observation->finished()) {
                const Error final_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                observation_slot->observation->finish(final_ec, ec == capy::cond::canceled ||
                                                                    ec == std::errc::operation_canceled);
                observation_slot->observation.reset();
            }
            // A body-phase failure still carries the parsed head; only a timeout
            // (or a failure before the head) leaves status == 0.
            co_return Result<ClientResponse>{ec, std::move(response)};
        }
        auto [ec, response] =
            co_await send_impl(method, std::move(url), std::move(headers), std::move(body), options, observation_slot);
        if (observation_slot->observation && !observation_slot->observation->finished()) {
            observation_slot->observation->finish(ec,
                                                  ec == capy::cond::canceled || ec == std::errc::operation_canceled);
            observation_slot->observation.reset();
        }
        co_return Result<ClientResponse>{ec, std::move(response)};
    }

    using SseResult = Result<std::unique_ptr<SseStream>>;

    capy::task<SseResult> open_sse(std::string url, SseOptions options = {}) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
        }
        maybe_sweep();
        auto observation = detail::ClientObservation::start(
            m_config.observer, Method::Get, {}, parsed->scheme, parsed->authority, parsed->path_query,
            m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed), options.user_context,
            options.headers, initial_observation_version(options.version));
        const auto request_deadline = detail::deadline_after(options.request_timeout);
        auto [ec, stream] = co_await open_sse_negotiated(*parsed, std::move(options), observation, request_deadline);
        if (ec && observation) {
            observation->finish(ec);
        }
        co_return SseResult{ec, std::move(stream)};
    }

    capy::task<SseResult> open_sse_negotiated(const detail::ParsedUrl &parsed, SseOptions options,
                                              std::shared_ptr<detail::ClientObservation> observation,
                                              detail::Deadline request_deadline = {}) {
        if (observation) {
            observation->note_get_conn();
        }
        const auto apply_remaining = [&]() -> Error {
            if (!request_deadline.has_value()) {
                return Error{};
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= *request_deadline) {
                return make_error_code(std::errc::timed_out);
            }
            options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(*request_deadline - now);
            return Error{};
        };
        const HttpVersionPolicy policy = options.version.value_or(HttpVersionPolicy::Http11);
        if (policy == HttpVersionPolicy::Http3 || policy == HttpVersionPolicy::Http2Upgrade) {
            co_return SseResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        const bool auto_policy = policy == HttpVersionPolicy::Auto;
        const bool want_h2 = policy == HttpVersionPolicy::Http2 || (auto_policy && m_config.enable_http2);
        if (want_h2 && m_config.keep_alive) {
            const ConnectionKey h2_key = connection_key(parsed);
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, parsed, session, alpn_h2, session_reused,
                                                                h1_stream, observation, request_deadline)) {
                    co_return SseResult{ec, nullptr};
                }
                if (!session) {
                    if (!auto_policy) {
                        co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                    if (const auto budget_ec = apply_remaining()) {
                        co_return SseResult{budget_ec, nullptr};
                    }
                    co_return co_await open_sse_h1(parsed, std::move(options), std::move(h1_stream), observation);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                StreamOptions stream_options;
                stream_options.method = Method::Get;
                stream_options.headers = options.headers;
                // Same precedence as the h1 handshake: SSE owns these fields.
                stream_options.headers.erase(field::accept);
                stream_options.headers.erase(field::cache_control);
                stream_options.headers.erase("last-event-id");
                stream_options.headers.add_lower(field::accept, "text/event-stream");
                stream_options.headers.add_lower(field::cache_control, "no-cache");
                if (!options.last_event_id.empty()) {
                    if (contains_invalid_field_value(options.last_event_id)) {
                        co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
                    }
                    stream_options.headers.add_lower("last-event-id", options.last_event_id);
                }
                stream_options.max_header_bytes = m_config.max_header_bytes;
                if (const auto budget_ec = apply_remaining()) {
                    co_return SseResult{budget_ec, nullptr};
                }
                stream_options.request_timeout = options.request_timeout;
                auto transport = std::make_shared<detail::H2SessionStreamTransport>(
                    session, Method::Get, parsed.path_query, std::move(stream_options), m_config, /*end_stream=*/true,
                    observation);
                if (const auto ec = co_await transport->start(m_context)) {
                    transport->close();
                    if (attempt == 0 && detail::is_retryable_transport_error(ec)) {
                        continue;
                    }
                    co_return SseResult{ec, nullptr};
                }
                if (const auto ec = co_await transport->read_head()) {
                    transport->close();
                    co_return SseResult{ec, nullptr};
                }
                const int status = transport->head().status;
                const Headers response_headers = transport->head().headers;
                if (observation) {
                    observation->note_response_head(status, Version::Http2, response_headers);
                }
                if (status != 200) {
                    transport->close();
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (options.require_event_stream) {
                    const auto content_type = response_headers.get(field::content_type);
                    const std::string_view media_type = content_type.has_value()
                                                            ? trim_ows(content_type->substr(0, content_type->find(';')))
                                                            : std::string_view{};
                    if (!content_type.has_value() || !iequals_ci(media_type, "text/event-stream")) {
                        transport->close();
                        co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                }
                co_return SseResult{
                    Error{}, std::make_unique<SseStream>(std::move(transport), status, response_headers, observation)};
            }
        }
        if (want_h2) {
            std::unique_ptr<ClientByteStream> h2_stream;
            bool alpn_h2 = false;
            Error connect_ec{};
            if (request_deadline.has_value()) {
                if (*request_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [wait_ec] = co_await corosio::timeout(
                    dial_result(connect_stream(parsed, true, h2_stream, alpn_h2, observation)),
                    detail::remaining_budget(*request_deadline));
                connect_ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
            } else {
                connect_ec = co_await connect_stream(parsed, true, h2_stream, alpn_h2, observation);
            }
            if (connect_ec) {
                co_return SseResult{connect_ec, nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            if (parsed.tls && !alpn_h2) {
                if (!auto_policy) {
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return SseResult{budget_ec, nullptr};
                }
                co_return co_await detail::sse_handshake(std::move(*h2_stream), parsed, std::move(options),
                                                         m_config.max_header_bytes, {}, {},
                                                         effective_stream_head_timeout(m_config), nullptr, observation);
            }
            StreamOptions stream_options;
            stream_options.method = Method::Get;
            stream_options.headers = std::move(options.headers);
            // Same precedence as the h1 handshake: SSE owns these fields.
            stream_options.headers.erase(field::accept);
            stream_options.headers.erase(field::cache_control);
            stream_options.headers.erase("last-event-id");
            stream_options.headers.add_lower(field::accept, "text/event-stream");
            stream_options.headers.add_lower(field::cache_control, "no-cache");
            if (!options.last_event_id.empty()) {
                if (contains_invalid_field_value(options.last_event_id)) {
                    co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
                }
                stream_options.headers.add_lower("last-event-id", options.last_event_id);
            }
            stream_options.max_header_bytes = m_config.max_header_bytes;
            if (const auto budget_ec = apply_remaining()) {
                co_return SseResult{budget_ec, nullptr};
            }
            stream_options.request_timeout = options.request_timeout;
            auto transport = std::make_shared<detail::H2StreamTransport>(
                std::move(h2_stream), parsed, std::move(stream_options), m_config, /*end_stream=*/true, observation);
            if (const auto ec = co_await transport->start(m_context)) {
                transport->close();
                co_return SseResult{ec, nullptr};
            }
            if (const auto ec = co_await transport->read_head()) {
                transport->close();
                co_return SseResult{ec, nullptr};
            }
            const auto &head = transport->head();
            if (observation) {
                observation->note_response_head(head.status, Version::Http2, head.headers);
            }
            if (head.status != 200) {
                transport->close();
                co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
            }
            if (options.require_event_stream) {
                const auto content_type = head.headers.get(field::content_type);
                const std::string_view media_type = content_type.has_value()
                                                        ? trim_ows(content_type->substr(0, content_type->find(';')))
                                                        : std::string_view{};
                if (!content_type.has_value() || !iequals_ci(media_type, "text/event-stream")) {
                    transport->close();
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
            }
            co_return SseResult{
                Error{}, std::make_unique<SseStream>(std::move(transport), head.status, head.headers, observation)};
        }

        if (const auto budget_ec = apply_remaining()) {
            co_return SseResult{budget_ec, nullptr};
        }
        co_return co_await open_sse_h1(parsed, std::move(options), nullptr, observation);
    }

    using StreamResult = Result<std::unique_ptr<ClientStream>>;

    capy::task<StreamResult> open_stream(std::string url, StreamOptions options) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
        }
        if (!options.method_token.empty()) {
            if (!is_http_token(options.method_token)) {
                co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
            }
            options.method = method_from_string(options.method_token);
        }
        if (!options.host_header.empty()) {
            if (!detail::valid_request_authority(options.host_header)) {
                co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
            }
            options.headers.erase(field::host);
            options.headers.add_lower(field::host, options.host_header);
        }
        maybe_sweep();
        options.max_header_bytes = m_config.max_header_bytes;
        // Go's transport advertises gzip itself and decodes the streamed body;
        // an explicit Accept-Encoding belongs to the caller.
        if (m_config.auto_decompress && options.connect_protocol.empty() && options.method != Method::Head &&
            !options.headers.contains(field::accept_encoding) && !options.headers.contains(field::range)) {
            const std::string value = detail::accept_encoding_value(m_config);
            if (!value.empty()) {
                options.headers.add(field::accept_encoding, value);
                options.auto_decompress = true;
                if (options.max_body_bytes == 0) {
                    options.max_body_bytes = m_config.max_body_bytes;
                }
            }
        }

        options.expect_continue_timeout = m_config.expect_continue_timeout;
        auto observation = detail::ClientObservation::start(
            m_config.observer, options.method, {}, parsed->scheme, parsed->authority, parsed->path_query,
            m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed), options.user_context,
            options.headers);
        const auto request_deadline = detail::deadline_after(options.request_timeout);
        auto [ec, stream] = co_await open_stream_negotiated(*parsed, std::move(options), observation, request_deadline);
        if (ec && observation) {
            observation->finish(ec);
        }
        co_return StreamResult{ec, std::move(stream)};
    }

    capy::task<StreamResult> open_stream_negotiated(const detail::ParsedUrl &parsed, StreamOptions options,
                                                    std::shared_ptr<detail::ClientObservation> observation,
                                                    detail::Deadline request_deadline = {}) {
        if (observation) {
            observation->note_get_conn();
        }
        const auto apply_remaining = [&]() -> Error {
            if (!request_deadline.has_value()) {
                return Error{};
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= *request_deadline) {
                return make_error_code(std::errc::timed_out);
            }
            options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(*request_deadline - now);
            return Error{};
        };
        const HttpVersionPolicy policy = options.version.value_or(HttpVersionPolicy::Http11);
        if (policy == HttpVersionPolicy::Http3 || policy == HttpVersionPolicy::Http2Upgrade) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        const bool auto_policy = policy == HttpVersionPolicy::Auto;
        const bool want_h2 = policy == HttpVersionPolicy::Http2 || (auto_policy && m_config.enable_http2);
        if (!options.connect_protocol.empty() && !want_h2) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        if (want_h2 && m_config.keep_alive) {
            const Method method = options.method;
            const bool auto_decompress = options.auto_decompress;
            const std::size_t max_body_bytes = options.max_body_bytes;
            const std::size_t max_header_bytes = options.max_header_bytes;
            const ConnectionKey h2_key = connection_key(parsed);
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, parsed, session, alpn_h2, session_reused,
                                                                h1_stream, observation, request_deadline)) {
                    co_return StreamResult{ec, nullptr};
                }
                if (!session) {
                    if (!auto_policy) {
                        co_return StreamResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                    if (!options.connect_protocol.empty()) {
                        co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
                    }
                    if (const auto budget_ec = apply_remaining()) {
                        co_return StreamResult{budget_ec, nullptr};
                    }
                    co_return co_await open_stream_h1(parsed, std::move(options), std::move(h1_stream), observation);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return StreamResult{budget_ec, nullptr};
                }
                auto transport = std::make_shared<detail::H2SessionStreamTransport>(
                    session, method, parsed.path_query, options, m_config, /*end_stream=*/false, observation);
                if (const auto ec = co_await transport->start(m_context)) {
                    transport->close();
                    if (attempt == 0 && is_idempotent(method) && detail::is_retryable_transport_error(ec)) {
                        continue;
                    }
                    co_return StreamResult{ec, nullptr};
                }
                co_return StreamResult{Error{},
                                       std::make_unique<ClientStream>(std::move(transport), method, auto_decompress,
                                                                      max_body_bytes, max_header_bytes, observation)};
            }
        }
        if (want_h2) {
            std::unique_ptr<ClientByteStream> h2_stream;
            bool alpn_h2 = false;
            Error connect_ec{};
            if (request_deadline.has_value()) {
                if (*request_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [wait_ec] = co_await corosio::timeout(
                    dial_result(connect_stream(parsed, true, h2_stream, alpn_h2, observation)),
                    detail::remaining_budget(*request_deadline));
                connect_ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
            } else {
                connect_ec = co_await connect_stream(parsed, true, h2_stream, alpn_h2, observation);
            }
            if (connect_ec) {
                co_return StreamResult{connect_ec, nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            if (parsed.tls && !alpn_h2) {
                if (!auto_policy) {
                    co_return StreamResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (!options.connect_protocol.empty()) {
                    co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return StreamResult{budget_ec, nullptr};
                }
                // ALPN chose http/1.1: reuse the connection for the h1 stream.
                co_return co_await detail::stream_handshake(std::move(*h2_stream), parsed, std::move(options), {}, {},
                                                            effective_stream_head_timeout(m_config), nullptr,
                                                            observation);
            }
            const Method method = options.method;
            const bool auto_decompress = options.auto_decompress;
            const std::size_t max_body_bytes = options.max_body_bytes;
            const std::size_t max_header_bytes = options.max_header_bytes;
            if (const auto budget_ec = apply_remaining()) {
                co_return StreamResult{budget_ec, nullptr};
            }
            auto transport =
                std::make_shared<detail::H2StreamTransport>(std::move(h2_stream), parsed, std::move(options), m_config,
                                                            /*end_stream=*/false, observation);
            if (const auto ec = co_await transport->start(m_context)) {
                co_return StreamResult{ec, nullptr};
            }
            co_return StreamResult{Error{},
                                   std::make_unique<ClientStream>(std::move(transport), method, auto_decompress,
                                                                  max_body_bytes, max_header_bytes, observation)};
        }

        if (!options.connect_protocol.empty()) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        if (const auto budget_ec = apply_remaining()) {
            co_return StreamResult{budget_ec, nullptr};
        }
        co_return co_await open_stream_h1(parsed, std::move(options), nullptr, observation);
    }

    capy::task<StreamResult> open_extended_connect(std::string url, std::string protocol, Headers headers = {},
                                                   StreamOptions options = {}) {
        options.method = Method::Connect;
        options.method_token = "CONNECT";
        options.connect_protocol = std::move(protocol);
        options.headers = std::move(headers);
        options.request_has_body = false;
        return open_stream(std::move(url), std::move(options));
    }

    capy::task<StreamResult> open_stream(std::string url, Method method = Method::Get, Headers headers = {}) {
        StreamOptions options;
        options.method = method;
        options.headers = std::move(headers);
        return open_stream(std::move(url), std::move(options));
    }

  private:
    // Applied after connect() on every client-owned TCP socket: set_option
    // needs an open descriptor. Failure is ignored; TCP_NODELAY is a latency
    // optimisation, not a correctness requirement.
    void configure_socket(corosio::tcp_socket &socket) const {
        if (m_config.tcp_no_delay) {
            (void)socket.set_option(corosio::socket_option::no_delay{true});
        }
    }

    // Enable keepalive through corosio's socket option; no native descriptor
    // access is needed.
    void configure_keepalive(corosio::tcp_socket &socket) const {
        if (m_config.tcp_keep_alive) {
            (void)socket.set_option(corosio::socket_option::keep_alive{true});
        }
    }

    // Idle HTTP/1.1 connections keyed by connect method (Go net/http model).
    // The Client is single-executor, so no mutex is needed: requests either take
    // an idle stream, dial, or park on an async_event until a slot frees.
    struct ConnectionKey {
        bool tls = false;
        std::string host;
        std::uint16_t port = 0;
        bool via_proxy = false;
        ProxyKind proxy_kind = ProxyKind::None;
        std::string proxy_host;
        std::uint16_t proxy_port = 0;

        bool operator==(const ConnectionKey &) const = default;
    };

    struct ConnectionKeyHash {
        std::size_t operator()(const ConnectionKey &key) const noexcept {
            std::size_t h = std::hash<std::string>{}(key.host);
            const auto mix = [&h](std::size_t value) { h ^= value + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
            mix(key.tls ? 1u : 0u);
            mix(key.port);
            mix(key.via_proxy ? 1u : 0u);
            mix(static_cast<std::size_t>(key.proxy_kind));
            mix(std::hash<std::string>{}(key.proxy_host));
            mix(key.proxy_port);
            return h;
        }
    };

    // Shared connection budget across the send() pool and the streaming pool.
    // `conns` counts dialing + active + idle connections per key; `idle_total`
    // and `idle_order` give both pools one global idle cap and LRU clock.
    struct PoolBudget {
        std::unordered_map<ConnectionKey, std::size_t, ConnectionKeyHash> conns;
        std::unordered_map<ConnectionKey, std::size_t, ConnectionKeyHash> idle_conns;
        std::size_t idle_total = 0;
        std::uint64_t idle_order = 0;
    };

    // HTTP/1.1 streaming connections are owned directly by ClientStream /
    // SseStream while active; once both request and a self-delimited response
    // complete they return here for reuse by later streams. The pool keeps its
    // own shared state so a stream's release hook stays valid even after the
    // Client is gone (the stream then simply closes its socket).
    struct IdleStreamMonitor {
        std::stop_source stop;
        capy::async_event done;
        bool started = false;
        bool finished = false;
        bool detached = false;
        bool bad = false; // watcher observed EOF/data/error before/without our detach
    };

    struct IdleStreamSlot {
        explicit IdleStreamSlot(ClientByteStream s) : stream(std::move(s)) {}
        ClientByteStream stream;
        IdleStreamMonitor monitor;
    };

    struct IdleStreamConnection {
        std::shared_ptr<IdleStreamSlot> slot;
        std::chrono::steady_clock::time_point idle_since{};
        std::uint64_t order = 0;
    };

    struct StreamPoolState {
        ConnectionKey key;
        std::deque<IdleStreamConnection> idle;
        std::size_t conns = 0; // dialing + active + idle
        std::deque<capy::async_event *> waiters;
        std::unique_ptr<ClientByteStream> handoff;
    };

    class StreamPool : public std::enable_shared_from_this<StreamPool> {
      public:
        StreamPool(corosio::io_context &context, const ClientConfig &config, std::shared_ptr<PoolBudget> budget,
                   Client *owner)
            : m_context(context), m_config(config), m_budget(std::move(budget)), m_owner(owner) {}

        struct Lease final : detail::H1StreamLease {
            std::shared_ptr<StreamPool> pool;
            ConnectionKey key;
            bool released = false;

            ~Lease() override {
                if (!released && pool) {
                    pool->release_slot(key);
                }
            }
            void release(ClientByteStream stream, bool reusable) noexcept override {
                released = true;
                if (pool) {
                    pool->release_stream(key, std::move(stream), reusable);
                }
            }
        };

        std::shared_ptr<detail::H1StreamLease> make_lease(const ConnectionKey &key) {
            auto lease = std::make_shared<Lease>();
            lease->pool = shared_from_this();
            lease->key = key;
            return lease;
        }

        void claim_slot(const ConnectionKey &key) {
            auto state = state_for(key);
            inc_conns(*state);
        }

        void ensure_timer() {
            if (m_timer_running || m_shutdown || m_config.idle_connection_timeout.count() <= 0) {
                return;
            }
            m_timer_running = true;
            auto self = shared_from_this();
            capy::run_async(m_context.get_executor(), m_stop.get_token())(timer_loop(std::move(self)));
        }

        std::shared_ptr<StreamPoolState> state_for(const ConnectionKey &key) {
            auto &slot = m_states[key];
            if (!slot) {
                slot = std::make_shared<StreamPoolState>();
                slot->key = key;
            }
            return slot;
        }

        [[nodiscard]] std::size_t conns_for(const ConnectionKey &key) const {
            const auto it = m_budget->conns.find(key);
            return it == m_budget->conns.end() ? 0 : it->second;
        }

        void inc_conns(StreamPoolState &state) {
            auto &count = m_budget->conns[state.key];
            ++state.conns;
            ++count;
        }

        void dec_conns(StreamPoolState &state) noexcept {
            if (state.conns > 0) {
                --state.conns;
            }
            if (auto it = m_budget->conns.find(state.key); it != m_budget->conns.end() && it->second > 0) {
                if (--it->second == 0) {
                    m_budget->conns.erase(it);
                }
            }
            if (m_owner != nullptr) {
                m_owner->wake_pool_waiters(state.key);
            }
        }

        [[nodiscard]] bool has_waiters(const ConnectionKey &key) const {
            const auto it = m_states.find(key);
            return it != m_states.end() && it->second && !it->second->waiters.empty();
        }

        void wake_waiters(const ConnectionKey &key) {
            const auto it = m_states.find(key);
            if (it != m_states.end() && it->second) {
                wake_one(*it->second);
            }
        }

        [[nodiscard]] std::uint64_t oldest_idle_order() const {
            std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
            for (const auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                for (const auto &idle : entry.second->idle) {
                    oldest = std::min(oldest, idle.order);
                }
            }
            return oldest;
        }

        static void wake_one(StreamPoolState &state) {
            if (state.waiters.empty()) {
                return;
            }
            capy::async_event *event = state.waiters.front();
            state.waiters.pop_front();
            event->set();
        }

        [[nodiscard]] bool idle_expired(const IdleStreamConnection &conn) const noexcept {
            return m_config.idle_connection_timeout.count() > 0 &&
                   std::chrono::steady_clock::now() - conn.idle_since >= m_config.idle_connection_timeout;
        }

        void note_idle_added(const ConnectionKey &key) {
            ++m_budget->idle_total;
            ++m_budget->idle_conns[key];
        }

        void note_idle_removed(const ConnectionKey &key) noexcept {
            if (m_budget->idle_total > 0) {
                --m_budget->idle_total;
            }
            if (auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end() && it->second > 0) {
                if (--it->second == 0) {
                    m_budget->idle_conns.erase(it);
                }
            }
        }

        [[nodiscard]] std::size_t idle_conns_for(const ConnectionKey &key) const {
            const auto it = m_budget->idle_conns.find(key);
            return it == m_budget->idle_conns.end() ? 0 : it->second;
        }

        static void detach_monitor(const std::shared_ptr<IdleStreamSlot> &slot) noexcept {
            if (!slot) {
                return;
            }
            slot->monitor.detached = true;
            if (slot->monitor.started && !slot->monitor.finished) {
                slot->monitor.stop.request_stop();
            }
        }

        capy::task<Result<std::unique_ptr<ClientByteStream>>> pop_idle(const ConnectionKey &key,
                                                                       StreamPoolState &state) {
            while (!state.idle.empty()) {
                IdleStreamConnection candidate = std::move(state.idle.back());
                state.idle.pop_back();
                note_idle_removed(key);
                if (!candidate.slot || idle_expired(candidate)) {
                    detach_monitor(candidate.slot);
                    dec_conns(state);
                    continue;
                }
                auto &monitor = candidate.slot->monitor;
                monitor.detached = true;
                if (monitor.started && !monitor.finished) {
                    monitor.stop.request_stop();
                    auto [wait_ec] = co_await monitor.done.wait();
                    if (wait_ec) {
                        // Cancellation: do not move the stream from under the
                        // watcher's still-parked read. The watcher owns the slot
                        // and will close it once its read unwinds.
                        dec_conns(state);
                        prune_empty(key, state);
                        co_return Result<std::unique_ptr<ClientByteStream>>{wait_ec, nullptr};
                    }
                }
                if (monitor.bad) {
                    dec_conns(state);
                    continue;
                }
                co_return Result<std::unique_ptr<ClientByteStream>>{
                    Error{}, std::make_unique<ClientByteStream>(std::move(candidate.slot->stream))};
            }
            co_return Result<std::unique_ptr<ClientByteStream>>{Error{}, nullptr};
        }

        void prune_empty(const ConnectionKey &key, const StreamPoolState &state) noexcept {
            if (state.conns != 0 || !state.idle.empty() || !state.waiters.empty()) {
                return;
            }
            auto it = m_states.find(key);
            if (it != m_states.end() && it->second.get() == &state) {
                m_states.erase(it);
            }
        }

        void release_slot(const ConnectionKey &key) noexcept {
            auto it = m_states.find(key);
            if (it == m_states.end()) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            dec_conns(*state);
            wake_one(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                m_states.erase(it);
            }
        }

        // Closes one idle connection for `key` (oldest first) to free a shared
        // slot for a waiter in the send pool.
        bool evict_idle_for(const ConnectionKey &key) {
            auto it = m_states.find(key);
            if (it == m_states.end() || !it->second) {
                return false;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            if (state->idle.empty()) {
                return false;
            }
            std::size_t index = 0;
            for (std::size_t i = 1; i < state->idle.size(); ++i) {
                if (state->idle[i].order < state->idle[index].order) {
                    index = i;
                }
            }
            detach_monitor(state->idle[index].slot);
            state->idle.erase(state->idle.begin() + static_cast<std::ptrdiff_t>(index));
            note_idle_removed(key);
            dec_conns(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                m_states.erase(it);
            }
            return true;
        }

        void drop_oldest_idle() {
            std::shared_ptr<StreamPoolState> victim;
            ConnectionKey victim_key;
            std::size_t index = 0;
            std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
            for (auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                StreamPoolState &state = *entry.second;
                for (std::size_t i = 0; i < state.idle.size(); ++i) {
                    if (state.idle[i].order < oldest) {
                        oldest = state.idle[i].order;
                        victim = entry.second;
                        victim_key = entry.first;
                        index = i;
                    }
                }
            }
            if (victim) {
                detach_monitor(victim->idle[index].slot);
                victim->idle.erase(victim->idle.begin() + static_cast<std::ptrdiff_t>(index));
                note_idle_removed(victim_key);
                dec_conns(*victim);
                wake_one(*victim);
                if (victim->conns == 0 && victim->idle.empty() && victim->waiters.empty()) {
                    m_states.erase(victim_key);
                }
            }
        }

        void release_stream(const ConnectionKey &key, ClientByteStream stream, bool reusable) noexcept {
            auto it = m_states.find(key);
            if (it == m_states.end()) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            if (m_shutdown || !reusable || !m_config.keep_alive) {
                dec_conns(*state);
                wake_one(*state);
                if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                    m_states.erase(it);
                }
                return;
            }
            std::shared_ptr<IdleStreamSlot> held;
            try {
                held = std::make_shared<IdleStreamSlot>(std::move(stream));
            } catch (...) {
                // noexcept release: drop the connection instead of terminating.
                dec_conns(*state);
                wake_one(*state);
                if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                    m_states.erase(it);
                }
                return;
            }
            const auto park_idle = [&] {
                if (state->idle.size() < m_config.max_idle_connections_per_host &&
                    idle_conns_for(state->key) < m_config.max_idle_connections_per_host) {
                    if (m_config.max_idle_connections != 0 && m_budget->idle_total >= m_config.max_idle_connections) {
                        if (m_owner != nullptr) {
                            m_owner->evict_oldest_idle();
                        } else {
                            drop_oldest_idle();
                        }
                    }
                    if (m_config.max_connections_per_host != 0 &&
                        conns_for(state->key) >= m_config.max_connections_per_host && state->waiters.empty() &&
                        m_owner != nullptr && m_owner->pool_has_waiters(state->key)) {
                        held.reset();
                        dec_conns(*state);
                        return;
                    }
                    bool pushed = false;
                    try {
                        state->idle.push_back(
                            IdleStreamConnection{held, std::chrono::steady_clock::now(), ++m_budget->idle_order});
                        pushed = true;
                        note_idle_added(state->key);
                    } catch (...) {
                        if (pushed) {
                            state->idle.pop_back();
                        }
                        held.reset();
                        dec_conns(*state);
                        return;
                    }
                    // Park a read on each idle socket like Go's persistConn
                    // reader, so a peer FIN is noticed before the slot is
                    // handed to the next request.
                    auto self = shared_from_this();
                    auto &monitor = held->monitor;
                    monitor.started = true;
                    try {
                        capy::run_async(m_context.get_executor(),
                                        monitor.stop.get_token())(watch_idle(std::move(self), state->key, held));
                    } catch (...) {
                        monitor.started = false;
                    }
                } else {
                    held.reset();
                    dec_conns(*state);
                }
            };
            if (!state->waiters.empty()) {
                if (!state->handoff) {
                    try {
                        state->handoff = std::make_unique<ClientByteStream>(std::move(held->stream));
                    } catch (...) {
                        held.reset();
                        dec_conns(*state);
                    }
                } else {
                    park_idle();
                    ensure_timer();
                }
            } else {
                park_idle();
                ensure_timer();
            }
            wake_one(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                m_states.erase(it);
            }
        }

        void sweep() {
            for (auto it = m_states.begin(); it != m_states.end();) {
                if (!it->second) {
                    it = m_states.erase(it);
                    continue;
                }
                StreamPoolState &state = *it->second;
                for (auto jt = state.idle.begin(); jt != state.idle.end();) {
                    if (!jt->slot || idle_expired(*jt)) {
                        detach_monitor(jt->slot);
                        jt = state.idle.erase(jt);
                        note_idle_removed(state.key);
                        dec_conns(state);
                    } else {
                        ++jt;
                    }
                }
                if (state.conns == 0 && state.idle.empty() && state.waiters.empty()) {
                    it = m_states.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void shutdown() noexcept {
            if (m_shutdown) {
                return;
            }
            m_shutdown = true;
            m_timer_running = false;
            m_stop.request_stop();
            for (auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                StreamPoolState &state = *entry.second;
                for (auto *waiter : state.waiters) {
                    waiter->set();
                }
                state.waiters.clear();
                state.handoff.reset();
                for (auto &idle : state.idle) {
                    detach_monitor(idle.slot);
                }
                state.idle.clear();
            }
            m_states.clear();
            m_owner = nullptr;
            m_budget->idle_conns.clear();
            m_budget->idle_total = 0;
        }

        [[nodiscard]] bool shutdown_requested() const noexcept { return m_shutdown; }

      private:
        void remove_idle_slot(const ConnectionKey &key, const std::shared_ptr<IdleStreamSlot> &slot) {
            auto it = m_states.find(key);
            if (it == m_states.end() || !it->second) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            for (auto jt = state->idle.begin(); jt != state->idle.end(); ++jt) {
                if (jt->slot == slot) {
                    detach_monitor(slot);
                    state->idle.erase(jt);
                    note_idle_removed(key);
                    dec_conns(*state);
                    if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                        m_states.erase(key);
                    }
                    return;
                }
            }
        }

        static capy::task<void> watch_idle(std::shared_ptr<StreamPool> self, ConnectionKey key,
                                           std::shared_ptr<IdleStreamSlot> slot) {
            std::array<char, 1> probe{};
            auto [ec, n] = co_await slot->stream.read_some(capy::mutable_buffer(probe.data(), probe.size()));
            auto &monitor = slot->monitor;
            // A read that completed with EOF/data/error is a poisoned
            // connection. Only cancellation caused by our own detach is benign.
            const bool stopped =
                monitor.detached && (ec == capy::cond::canceled || ec == std::errc::operation_canceled);
            monitor.bad = !stopped;
            monitor.finished = true;
            if (!monitor.detached) {
                self->remove_idle_slot(key, slot);
            }
            monitor.done.set();
        }

        static capy::task<void> timer_loop(std::shared_ptr<StreamPool> self) {
            while (!self->m_shutdown) {
                if (self->m_budget->idle_total == 0) {
                    self->m_timer_running = false;
                    co_return;
                }
                auto poll = std::chrono::milliseconds{1000};
                if (const auto timeout = self->m_config.idle_connection_timeout;
                    timeout.count() > 0 && timeout < poll) {
                    poll = timeout;
                }
                if (poll.count() <= 0) {
                    poll = std::chrono::milliseconds{1};
                }
                auto [ec] = co_await corosio::delay(poll);
                if (ec || self->m_shutdown) {
                    break;
                }
                self->sweep();
            }
            self->m_timer_running = false;
        }

        corosio::io_context &m_context;
        ClientConfig m_config;
        std::shared_ptr<PoolBudget> m_budget;
        Client *m_owner = nullptr;
        std::unordered_map<ConnectionKey, std::shared_ptr<StreamPoolState>, ConnectionKeyHash> m_states;
        std::stop_source m_stop;
        bool m_timer_running = false;
        bool m_shutdown = false;
    };

    // An idle connection owned by its reader/writer coroutines.
    struct IdleConnection {
        std::shared_ptr<detail::H1ClientConnection> conn;
        std::chrono::steady_clock::time_point idle_since{};
        std::uint64_t order = 0; // global LRU order for the MaxIdleConns cap
    };

    struct PoolState {
        ConnectionKey key;
        std::vector<IdleConnection> idle;
        std::size_t conns = 0; // dialing + active + idle
        std::deque<capy::async_event *> waiters;
        // A released connection reserved for the head waiter, so a new request
        // cannot steal it before that waiter resumes.
        std::shared_ptr<detail::H1ClientConnection> handoff;
    };

    struct PoolLease {
        std::shared_ptr<detail::H1ClientConnection> conn; // null: caller holds a slot to dial
        bool reused = false;
    };

    // Go sends plaintext HTTP through an HTTP proxy in absolute-form (TLS and
    // explicit tunnels use CONNECT).
    [[nodiscard]] bool http_proxy_plaintext(const detail::ParsedUrl &url) const noexcept {
        return !url.tls && m_config.proxy.kind == ProxyKind::Http && !detail::proxy_bypassed(m_config, url);
    }

    // Per-request targets append the path to this prefix.
    [[nodiscard]] std::string absolute_request_prefix(const detail::ParsedUrl &url) const {
        return url.scheme + "://" + url.authority;
    }

    [[nodiscard]] std::string proxy_authorization_value() const {
        if (m_config.proxy.username.empty()) {
            return {};
        }
        return "Basic " + base64_encode(m_config.proxy.username + ":" + m_config.proxy.password);
    }

    // Plain HTTP/1.1 streaming path, shared by the HTTP/1.1 entry and the
    // ALPN/keep_alive fallbacks out of the HTTP/2 branches.
    capy::task<StreamResult> open_stream_h1(const detail::ParsedUrl &parsed, StreamOptions options,
                                            std::unique_ptr<ClientByteStream> initial = nullptr,
                                            std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        std::string target;
        std::string authorization;
        if (plain_proxy) {
            target = absolute_request_prefix(parsed) + parsed.path_query;
            authorization = proxy_authorization_value();
        }
        const auto budget_deadline = detail::deadline_after(options.request_timeout);
        if (!m_config.keep_alive) {
            ClientByteStream raw;
            Error dial_ec{};
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [ec] = co_await corosio::timeout(dial_result(dial_stream(parsed, !plain_proxy, raw, observation)),
                                                      *budget_deadline);
                dial_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                dial_ec = co_await dial_stream(parsed, !plain_proxy, raw, observation);
            }
            if (dial_ec) {
                co_return StreamResult{dial_ec, nullptr};
            }
            const auto apply_remaining_budget = [&]() -> bool {
                if (!budget_deadline) {
                    return true;
                }
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    return false;
                }
                options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
                return true;
            };
            if (!parsed.tls) {
                if (!apply_remaining_budget()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                if (observation) {
                    observation->note_got_conn(false);
                }
                co_return co_await detail::stream_handshake(std::move(raw), parsed, std::move(options), target,
                                                            authorization, effective_stream_head_timeout(m_config),
                                                            nullptr, observation);
            }
            if (const auto ec = ensure_tls_context(false)) {
                co_return StreamResult{ec, nullptr};
            }
            auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
            if (!tls) {
                co_return StreamResult{make_error_code(std::errc::connection_reset), nullptr};
            }
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [handshake_ec] = co_await corosio::timeout(handshake(*tls, observation), *budget_deadline);
                if (handshake_ec) {
                    co_return StreamResult{handshake_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out)
                                                                               : handshake_ec,
                                           nullptr};
                }
            } else if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
                co_return StreamResult{handshake_ec, nullptr};
            }
            if (!apply_remaining_budget()) {
                co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            co_return co_await detail::stream_handshake(std::move(*tls), parsed, std::move(options), target,
                                                        authorization, effective_stream_head_timeout(m_config), nullptr,
                                                        observation);
        }

        maybe_sweep();
        const ConnectionKey key = connection_key(parsed);
        std::unique_ptr<ClientByteStream> pending = std::move(initial);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (budget_deadline && *budget_deadline <= std::chrono::steady_clock::now()) {
                co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
            }
            std::unique_ptr<ClientByteStream> stream;
            bool reused = false;
            if (pending) {
                stream = std::move(pending);
                m_stream_pool->claim_slot(key);
            } else {
                auto outcome = co_await acquire_stream_lease(key, attempt > 0, budget_deadline);
                if (outcome.ec) {
                    co_return StreamResult{outcome.ec, nullptr};
                }
                reused = outcome.reused;
                stream = std::move(outcome.stream);
            }
            auto lease = m_stream_pool->make_lease(key);
            if (!stream) {
                Error connect_ec{};
                if (budget_deadline) {
                    if (*budget_deadline <= std::chrono::steady_clock::now()) {
                        co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                    }
                    auto [ec] = co_await corosio::timeout(
                        dial_result(connect_h1_stream_any(parsed, stream, observation)), *budget_deadline);
                    connect_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                } else {
                    connect_ec = co_await connect_h1_stream_any(parsed, stream, observation);
                }
                if (connect_ec) {
                    stream.reset();
                    co_return StreamResult{connect_ec, nullptr};
                }
            }
            if (observation) {
                observation->note_got_conn(reused);
            }
            StreamOptions attempt_options = options;
            if (budget_deadline) {
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                attempt_options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
            }
            auto raw = std::move(*stream);
            stream.reset();
            if (observation) {
                observation->set_retry_attempt(attempt);
            }
            auto [ec, client] = co_await detail::stream_handshake(
                std::move(raw), parsed, attempt_options, target, authorization, effective_stream_head_timeout(m_config),
                std::move(lease), observation);
            if (!ec) {
                co_return StreamResult{Error{}, std::move(client)};
            }
            if (attempt == 0 && reused && is_idempotent(options.method) && detail::is_retryable_transport_error(ec)) {
                continue;
            }
            co_return StreamResult{ec, nullptr};
        }
        co_return StreamResult{make_error_code(std::errc::connection_reset), nullptr};
    }

    capy::task<SseResult> open_sse_h1(const detail::ParsedUrl &parsed, SseOptions options,
                                      std::unique_ptr<ClientByteStream> initial = nullptr,
                                      std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        std::string target;
        std::string authorization;
        if (plain_proxy) {
            target = absolute_request_prefix(parsed) + parsed.path_query;
            authorization = proxy_authorization_value();
        }
        const auto budget_deadline = detail::deadline_after(options.request_timeout);
        if (!m_config.keep_alive) {
            ClientByteStream raw;
            Error dial_ec{};
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [ec] = co_await corosio::timeout(dial_result(dial_stream(parsed, !plain_proxy, raw, observation)),
                                                      *budget_deadline);
                dial_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                dial_ec = co_await dial_stream(parsed, !plain_proxy, raw, observation);
            }
            if (dial_ec) {
                co_return SseResult{dial_ec, nullptr};
            }
            const auto apply_remaining_budget = [&]() -> bool {
                if (!budget_deadline) {
                    return true;
                }
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    return false;
                }
                options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
                return true;
            };
            if (!parsed.tls) {
                if (!apply_remaining_budget()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                if (observation) {
                    observation->note_got_conn(false);
                }
                co_return co_await detail::sse_handshake(std::move(raw), parsed, std::move(options),
                                                         m_config.max_header_bytes, target, authorization,
                                                         effective_stream_head_timeout(m_config), nullptr, observation);
            }
            if (const auto ec = ensure_tls_context(false)) {
                co_return SseResult{ec, nullptr};
            }
            auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
            if (!tls) {
                co_return SseResult{make_error_code(std::errc::connection_reset), nullptr};
            }
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [handshake_ec] = co_await corosio::timeout(handshake(*tls, observation), *budget_deadline);
                if (handshake_ec) {
                    co_return SseResult{handshake_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out)
                                                                            : handshake_ec,
                                        nullptr};
                }
            } else if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
                co_return SseResult{handshake_ec, nullptr};
            }
            if (!apply_remaining_budget()) {
                co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            co_return co_await detail::sse_handshake(std::move(*tls), parsed, std::move(options),
                                                     m_config.max_header_bytes, target, authorization,
                                                     effective_stream_head_timeout(m_config), nullptr, observation);
        }

        maybe_sweep();
        const ConnectionKey key = connection_key(parsed);
        std::unique_ptr<ClientByteStream> pending = std::move(initial);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (budget_deadline && *budget_deadline <= std::chrono::steady_clock::now()) {
                co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
            }
            std::unique_ptr<ClientByteStream> stream;
            bool reused = false;
            if (pending) {
                stream = std::move(pending);
                m_stream_pool->claim_slot(key);
            } else {
                auto outcome = co_await acquire_stream_lease(key, attempt > 0, budget_deadline);
                if (outcome.ec) {
                    co_return SseResult{outcome.ec, nullptr};
                }
                reused = outcome.reused;
                stream = std::move(outcome.stream);
            }
            auto lease = m_stream_pool->make_lease(key);
            if (!stream) {
                Error connect_ec{};
                if (budget_deadline) {
                    if (*budget_deadline <= std::chrono::steady_clock::now()) {
                        co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                    }
                    auto [ec] = co_await corosio::timeout(
                        dial_result(connect_h1_stream_any(parsed, stream, observation)), *budget_deadline);
                    connect_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                } else {
                    connect_ec = co_await connect_h1_stream_any(parsed, stream, observation);
                }
                if (connect_ec) {
                    stream.reset();
                    co_return SseResult{connect_ec, nullptr};
                }
            }
            if (observation) {
                observation->note_got_conn(reused);
            }
            SseOptions attempt_options = options;
            if (budget_deadline) {
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                attempt_options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
            }
            auto raw = std::move(*stream);
            stream.reset();
            if (observation) {
                observation->set_retry_attempt(attempt);
            }
            auto [ec, sse] = co_await detail::sse_handshake(
                std::move(raw), parsed, attempt_options, m_config.max_header_bytes, target, authorization,
                effective_stream_head_timeout(m_config), std::move(lease), observation);
            if (!ec) {
                co_return SseResult{Error{}, std::move(sse)};
            }
            if (attempt == 0 && reused && detail::is_retryable_transport_error(ec)) {
                continue;
            }
            co_return SseResult{ec, nullptr};
        }
        co_return SseResult{make_error_code(std::errc::connection_reset), nullptr};
    }

    ConnectionKey connection_key(const detail::ParsedUrl &url) const {
        ConnectionKey key;
        key.tls = url.tls;
        key.host = url.host;
        key.port = url.port;
        if (!detail::proxy_bypassed(m_config, url)) {
            key.via_proxy = true;
            key.proxy_kind = m_config.proxy.kind;
            key.proxy_host = m_config.proxy.host;
            key.proxy_port = m_config.proxy.port;
        }
        return key;
    }

    [[nodiscard]] bool idle_expired(const IdleConnection &conn) const {
        return m_config.idle_connection_timeout.count() > 0 &&
               std::chrono::steady_clock::now() - conn.idle_since >= m_config.idle_connection_timeout;
    }

    // Pops the most recently used live connection. Expired or dead ones close
    // here and give their slot back.
    std::shared_ptr<detail::H1ClientConnection> pop_idle(PoolState &state) {
        while (!state.idle.empty()) {
            IdleConnection candidate = std::move(state.idle.back());
            state.idle.pop_back();
            note_idle_removed(state.key);
            if (!candidate.conn || idle_expired(candidate) || !candidate.conn->usable()) {
                if (candidate.conn) {
                    candidate.conn->close();
                }
                dec_pool_conns(state);
                continue;
            }
            return std::move(candidate.conn);
        }
        return nullptr;
    }

    static void wake_one(PoolState &state) {
        if (state.waiters.empty()) {
            return;
        }
        capy::async_event *event = state.waiters.front();
        state.waiters.pop_front();
        event->set();
    }

    // Finds or creates the pool entry. The returned shared_ptr keeps the state
    // alive even if another path erases the map entry while a waiter resumes.
    std::shared_ptr<PoolState> state_for(const ConnectionKey &key) {
        auto &slot = m_pool[key];
        if (!slot) {
            slot = std::make_shared<PoolState>();
            slot->key = key;
        }
        return slot;
    }

    [[nodiscard]] std::size_t budget_conns(const ConnectionKey &key) const {
        const auto it = m_budget->conns.find(key);
        return it == m_budget->conns.end() ? 0 : it->second;
    }

    [[nodiscard]] std::size_t idle_conns_for(const ConnectionKey &key) const {
        const auto it = m_budget->idle_conns.find(key);
        return it == m_budget->idle_conns.end() ? 0 : it->second;
    }

    void note_idle_added(const ConnectionKey &key) {
        ++m_budget->idle_total;
        ++m_budget->idle_conns[key];
    }

    void note_idle_removed(const ConnectionKey &key) noexcept {
        if (m_budget->idle_total > 0) {
            --m_budget->idle_total;
        }
        if (auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end() && it->second > 0) {
            if (--it->second == 0) {
                m_budget->idle_conns.erase(it);
            }
        }
    }

    void inc_pool_conns(PoolState &state) {
        auto &count = m_budget->conns[state.key];
        ++state.conns;
        ++count;
    }

    void dec_pool_conns(PoolState &state) noexcept {
        if (state.conns > 0) {
            --state.conns;
        }
        if (auto it = m_budget->conns.find(state.key); it != m_budget->conns.end() && it->second > 0) {
            if (--it->second == 0) {
                m_budget->conns.erase(it);
            }
        }
        wake_pool_waiters(state.key);
    }

    void wake_pool_waiters(const ConnectionKey &key) {
        if (const auto it = m_pool.find(key); it != m_pool.end() && it->second) {
            wake_one(*it->second);
        }
        if (m_stream_pool) {
            m_stream_pool->wake_waiters(key);
        }
    }

    [[nodiscard]] bool pool_has_waiters(const ConnectionKey &key) const {
        const auto it = m_pool.find(key);
        return it != m_pool.end() && it->second && !it->second->waiters.empty();
    }

    void release_slot(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        dec_pool_conns(*state);
        wake_one(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Closes the globally least recently idle connection (Go's MaxIdleConns
    // eviction) across both the send pool and the streaming pool.
    void drop_oldest_idle() {
        PoolState *victim = nullptr;
        ConnectionKey victim_key;
        std::size_t index = 0;
        std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
        for (auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            PoolState &state = *entry.second;
            for (std::size_t i = 0; i < state.idle.size(); ++i) {
                if (state.idle[i].order < oldest) {
                    oldest = state.idle[i].order;
                    victim = &state;
                    victim_key = entry.first;
                    index = i;
                }
            }
        }
        if (victim != nullptr) {
            if (victim->idle[index].conn) {
                victim->idle[index].conn->close();
            }
            victim->idle.erase(victim->idle.begin() + static_cast<std::ptrdiff_t>(index));
            note_idle_removed(victim_key);
            dec_pool_conns(*victim);
            wake_one(*victim);
            if (victim->conns == 0 && victim->idle.empty() && victim->waiters.empty()) {
                m_pool.erase(victim_key);
            }
        }
    }

    // Closes one idle connection for `key` (oldest first) to free a shared
    // slot for a waiter in the streaming pool.
    bool evict_main_idle_for(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end() || !it->second) {
            return false;
        }
        std::shared_ptr<PoolState> state = it->second;
        if (state->idle.empty()) {
            return false;
        }
        std::size_t index = 0;
        for (std::size_t i = 1; i < state->idle.size(); ++i) {
            if (state->idle[i].order < state->idle[index].order) {
                index = i;
            }
        }
        if (state->idle[index].conn) {
            state->idle[index].conn->close();
        }
        state->idle.erase(state->idle.begin() + static_cast<std::ptrdiff_t>(index));
        note_idle_removed(key);
        dec_pool_conns(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
        return true;
    }

    void evict_oldest_idle() {
        std::uint64_t main_oldest = std::numeric_limits<std::uint64_t>::max();
        for (const auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            for (const auto &idle : entry.second->idle) {
                main_oldest = std::min(main_oldest, idle.order);
            }
        }
        const std::uint64_t stream_oldest =
            m_stream_pool ? m_stream_pool->oldest_idle_order() : std::numeric_limits<std::uint64_t>::max();
        if (main_oldest <= stream_oldest && main_oldest != std::numeric_limits<std::uint64_t>::max()) {
            drop_oldest_idle();
        } else if (stream_oldest != std::numeric_limits<std::uint64_t>::max()) {
            m_stream_pool->drop_oldest_idle();
        }
    }

    // Returns a connection to the pool (or closes it) and wakes one waiter.
    void release(const ConnectionKey &key, std::shared_ptr<detail::H1ClientConnection> conn, bool reusable) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            if (conn) {
                conn->close();
            }
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        const auto park_idle = [&] {
            if (state->idle.size() < m_config.max_idle_connections_per_host &&
                idle_conns_for(key) < m_config.max_idle_connections_per_host) {
                if (m_config.max_idle_connections != 0 && m_budget->idle_total >= m_config.max_idle_connections) {
                    evict_oldest_idle();
                }
                if (m_config.max_connections_per_host != 0 && budget_conns(key) >= m_config.max_connections_per_host &&
                    state->waiters.empty() && m_stream_pool && m_stream_pool->has_waiters(key)) {
                    conn->close();
                    dec_pool_conns(*state);
                    return;
                }
                state->idle.push_back(
                    IdleConnection{std::move(conn), std::chrono::steady_clock::now(), ++m_budget->idle_order});
                note_idle_added(key);
            } else {
                conn->close();
                dec_pool_conns(*state);
            }
        };
        if (reusable && conn && m_config.keep_alive) {
            if (!state->waiters.empty()) {
                // Hand the connection straight to the head waiter. A second
                // release in the same turn must not overwrite an unconsumed
                // handoff: park it for the next waiter instead of dropping it.
                if (!state->handoff) {
                    state->handoff = std::move(conn);
                } else {
                    park_idle();
                }
            } else {
                park_idle();
            }
        } else {
            if (conn) {
                conn->close();
            }
            dec_pool_conns(*state);
        }
        wake_one(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Closes every idle connection for one origin after a pooled request
    // failed; without a probe, its siblings are suspect too.
    void drop_idle_for(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        for (auto &idle : state->idle) {
            if (idle.conn) {
                idle.conn->close();
            }
        }
        const auto count = state->idle.size();
        state->idle.clear();
        const auto removed = std::min(state->conns, count);
        if (removed > 0) {
            state->conns -= removed;
            if (auto bit = m_budget->conns.find(key); bit != m_budget->conns.end()) {
                const auto sub = std::min(bit->second, removed);
                bit->second -= sub;
                if (bit->second == 0) {
                    m_budget->conns.erase(bit);
                }
            }
            wake_pool_waiters(key);
        }
        if (const auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end()) {
            const auto sub = std::min(it->second, count);
            it->second -= sub;
            if (it->second == 0) {
                m_budget->idle_conns.erase(it);
            }
        }
        m_budget->idle_total -= std::min(m_budget->idle_total, count);
        if (state->conns == 0 && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Sweeping the whole pool on every request is O(pool size), so throttle it.
    void maybe_sweep() {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_last_sweep >= kSweepInterval) {
            m_last_sweep = now;
            sweep_idle();
        }
    }

    // Drops expired or already-dead idle connections.
    void sweep_idle() {
        for (auto it = m_pool.begin(); it != m_pool.end();) {
            if (!it->second) {
                it = m_pool.erase(it);
                continue;
            }
            PoolState &state = *it->second;
            for (auto jt = state.idle.begin(); jt != state.idle.end();) {
                if (idle_expired(*jt) || !jt->conn || !jt->conn->usable()) {
                    if (jt->conn) {
                        jt->conn->close();
                    }
                    jt = state.idle.erase(jt);
                    note_idle_removed(state.key);
                    dec_pool_conns(state);
                } else {
                    ++jt;
                }
            }
            if (state.conns == 0 && state.idle.empty() && state.waiters.empty()) {
                it = m_pool.erase(it);
            } else {
                ++it;
            }
        }
        // Drop dead or expired h2 sessions. In-flight requests keep their own
        // reference and finish on the old connection.
        for (auto it = m_h2_sessions.begin(); it != m_h2_sessions.end();) {
            auto &entry = it->second;
            if (!entry) {
                it = m_h2_sessions.erase(it);
            } else if (entry->connecting) {
                ++it;
            } else if (!entry->session) {
                it = entry->h1_only ? std::next(it) : m_h2_sessions.erase(it);
            } else {
                const bool expired = entry->session->idle_expired(m_config.idle_connection_timeout);
                if (expired) {
                    entry->session->close();
                }
                if (expired || !entry->session->usable()) {
                    entry->session.reset();
                    it = m_h2_sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (m_stream_pool) {
            m_stream_pool->sweep();
        }
    }

    // Takes a live connection, or claims a slot to dial, or parks FIFO until a
    // connection is returned or a slot is freed. `avoid_idle` forces a dial,
    // used after a pooled request failed.
    capy::task<Result<PoolLease>> acquire(const ConnectionKey &key, bool avoid_idle = false) {
        bool waited = false;
        for (;;) {
            if (m_shutdown) {
                co_return Result<PoolLease>{make_error_code(std::errc::connection_reset), PoolLease{}};
            }
            std::shared_ptr<PoolState> state = state_for(key);
            bool park_now = false;
            if (state->handoff) {
                if (!waited) {
                    // Reserved for the head waiter; do not steal it.
                    park_now = true;
                } else {
                    co_return Result<PoolLease>{Error{}, PoolLease{std::move(state->handoff), true}};
                }
            }
            if (!park_now && !waited && !state->waiters.empty()) {
                park_now = true; // queue behind existing waiters (FIFO)
            }
            if (!park_now && !avoid_idle) {
                if (auto conn = pop_idle(*state)) {
                    co_return Result<PoolLease>{Error{}, PoolLease{std::move(conn), true}};
                }
            }
            if (!park_now &&
                (m_config.max_connections_per_host == 0 || budget_conns(key) < m_config.max_connections_per_host)) {
                inc_pool_conns(*state);
                co_return Result<PoolLease>{Error{}, PoolLease{nullptr, false}};
            }
            if (!park_now && m_config.max_connections_per_host != 0 && m_stream_pool &&
                m_stream_pool->evict_idle_for(key)) {
                inc_pool_conns(*state);
                co_return Result<PoolLease>{Error{}, PoolLease{nullptr, false}};
            }

            capy::async_event event;
            state->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{state->waiters, event};
            waited = true;
            auto [ec] = co_await event.wait();
            if (ec) {
                guard.remove();
                if (state->handoff) {
                    auto conn = std::move(state->handoff);
                    if (conn && m_config.keep_alive && state->idle.size() < m_config.max_idle_connections_per_host &&
                        idle_conns_for(key) < m_config.max_idle_connections_per_host) {
                        state->idle.push_back(
                            IdleConnection{std::move(conn), std::chrono::steady_clock::now(), ++m_budget->idle_order});
                        note_idle_added(key);
                    } else {
                        if (conn) {
                            conn->close();
                        }
                        dec_pool_conns(*state);
                    }
                    wake_one(*state);
                }
                co_return Result<PoolLease>{ec, PoolLease{}};
            }
        }
    }

    struct StreamAcquireOutcome {
        Error ec;
        std::unique_ptr<ClientByteStream> stream;
        bool reused = false;
    };

    // Acquires a raw HTTP/1.1 connection for a streaming request, or claims a
    // slot to dial a fresh one (`stream == nullptr`).
    capy::task<StreamAcquireOutcome> acquire_stream_lease(const ConnectionKey &key, bool avoid_idle = false,
                                                          detail::Deadline deadline = detail::Deadline{}) {
        bool waited = false;
        for (;;) {
            if (deadline.has_value() && *deadline <= std::chrono::steady_clock::now()) {
                co_return StreamAcquireOutcome{make_error_code(std::errc::timed_out), nullptr, false};
            }
            if (m_shutdown || !m_stream_pool || m_stream_pool->shutdown_requested()) {
                co_return StreamAcquireOutcome{make_error_code(std::errc::connection_reset), nullptr, false};
            }
            std::shared_ptr<StreamPoolState> state = m_stream_pool->state_for(key);
            bool park_now = false;
            if (state->handoff) {
                if (!waited) {
                    park_now = true;
                } else {
                    co_return StreamAcquireOutcome{Error{}, std::move(state->handoff), true};
                }
            }
            if (!park_now && !waited && !state->waiters.empty()) {
                park_now = true;
            }
            if (!park_now && !avoid_idle) {
                auto [pop_ec, stream] = co_await m_stream_pool->pop_idle(key, *state);
                if (pop_ec) {
                    co_return StreamAcquireOutcome{pop_ec, nullptr, false};
                }
                if (stream) {
                    co_return StreamAcquireOutcome{Error{}, std::move(stream), true};
                }
            }
            if (!park_now && (m_config.max_connections_per_host == 0 ||
                              m_stream_pool->conns_for(key) < m_config.max_connections_per_host)) {
                m_stream_pool->inc_conns(*state);
                co_return StreamAcquireOutcome{Error{}, nullptr, false};
            }
            if (!park_now && m_config.max_connections_per_host != 0 && evict_main_idle_for(key)) {
                m_stream_pool->inc_conns(*state);
                co_return StreamAcquireOutcome{Error{}, nullptr, false};
            }

            capy::async_event event;
            state->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{state->waiters, event};
            waited = true;
            Error wait_ec{};
            if (deadline.has_value()) {
                auto [ec] = co_await corosio::timeout(event.wait(), *deadline);
                wait_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                auto [ec] = co_await event.wait();
                wait_ec = ec;
            }
            if (wait_ec) {
                guard.remove();
                if (state->handoff) {
                    auto stream = std::move(state->handoff);
                    if (stream) {
                        m_stream_pool->release_stream(key, std::move(*stream), true);
                    }
                } else {
                    m_stream_pool->prune_empty(key, *state);
                }
                co_return StreamAcquireOutcome{wait_ec, nullptr, false};
            }
        }
    }

    // Dials a raw HTTP/1.1 streaming connection, honoring the configured HTTP
    // proxy in absolute-form for plaintext and CONNECT for TLS.
    capy::task<Error> connect_h1_stream_any(const detail::ParsedUrl &parsed, std::unique_ptr<ClientByteStream> &out,
                                            std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(parsed, !plain_proxy, raw, observation)) {
            co_return ec;
        }
        if (!parsed.tls) {
            out = std::make_unique<ClientByteStream>(std::move(raw));
            co_return Error{};
        }
        if (const auto ec = ensure_tls_context(false)) {
            co_return ec;
        }
        auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
        if (!tls) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return handshake_ec;
        }
        out = std::make_unique<ClientByteStream>(std::move(*tls));
        co_return Error{};
    }

    // corosio::timeout requires a results-returning awaitable.
    static capy::task<Result<>> dial_result(capy::task<Error> dial) { co_return Result<>{co_await std::move(dial)}; }

    capy::task<Error> dial_hook(std::string_view host, std::uint16_t port, ClientByteStream &out,
                                std::shared_ptr<detail::ClientObservation> observation) {
        out.reset();
        const std::string address = detail::join_host_port(host, port);
        if (observation) {
            observation->note_connect_start();
        }
        auto [ec, raw] = co_await m_config.dial_context(std::string_view{"tcp"}, std::string_view{address});
        if (observation) {
            observation->note_connect_done(ec);
        }
        if (ec) {
            co_return ec;
        }
        if (!raw) {
            co_return make_error_code(std::errc::connection_reset);
        }
        out = std::move(raw);
        co_return Error{};
    }

    // Builds the TLS stream directly over a concrete TCP socket when possible so
    // openssl_stream keeps its cancel() hook instead of erasing it into any_stream.
    [[nodiscard]] std::unique_ptr<corosio::openssl_stream>
    make_tls_stream(ClientByteStream raw, corosio::tls_context &ctx, std::string_view host) {
        if (auto *socket_stream = raw.socket()) {
            auto tls = std::make_unique<corosio::openssl_stream>(std::move(*socket_stream), ctx);
            tls->set_hostname(host);
            return tls;
        }
        auto *erased_stream = raw.erased();
        if (erased_stream == nullptr || !*erased_stream) {
            return nullptr;
        }
        auto tls = std::make_unique<corosio::openssl_stream>(std::move(*erased_stream), ctx);
        tls->set_hostname(host);
        return tls;
    }

    // Dials one raw connection for `url` through the configured proxy (with
    // its CONNECT/SOCKS5 handshake when required). The dial_context hook, when
    // set, replaces resolution + the TCP socket exactly like Go's
    // Transport.DialContext; TLS and connection pooling stay above this layer.
    capy::task<Error> dial_stream(const detail::ParsedUrl &url, bool tunnel_plaintext, ClientByteStream &out,
                                  std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        if (m_config.connect_timeout.count() <= 0) {
            co_return co_await dial_stream_impl(url, tunnel_plaintext, out, observation);
        }
        auto [ec] = co_await corosio::timeout(dial_result(dial_stream_impl(url, tunnel_plaintext, out, observation)),
                                              m_config.connect_timeout);
        co_return ec;
    }

    capy::task<Error> dial_stream_impl(const detail::ParsedUrl &url, bool tunnel_plaintext, ClientByteStream &out,
                                       std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        out.reset();
        if (!detail::proxy_bypassed(m_config, url)) {
            const bool http_proxy = m_config.proxy.kind == ProxyKind::Http;
            if (m_config.dial_context) {
                if (const auto hook_ec = co_await dial_hook(m_config.proxy.host, m_config.proxy.port, out, observation);
                    hook_ec) {
                    co_return hook_ec;
                }
                // Go sends plaintext HTTP through an HTTP proxy in absolute-form;
                // TLS and explicit tunnels (h2, WS, SSE, streams) use CONNECT.
                if (http_proxy && !url.tls && !tunnel_plaintext) {
                    co_return Error{};
                }
                if (!out) {
                    co_return make_error_code(std::errc::connection_reset);
                }
                const auto tunnel_ec =
                    http_proxy
                        ? co_await detail::http_connect_tunnel(out, detail::authority_with_port(url), m_config.proxy)
                        : co_await detail::socks5_tunnel(out, url, m_config.proxy);
                if (tunnel_ec) {
                    out.reset();
                    co_return tunnel_ec;
                }
                co_return Error{};
            }
            if (observation) {
                observation->note_dns_start();
            }
            auto [proxy_ec, proxy_endpoints] =
                co_await resolve_endpoints(m_context, m_config.resolve, m_config.proxy.host, m_config.proxy.port);
            if (observation) {
                observation->note_dns_done(proxy_ec);
            }
            if (proxy_ec) {
                co_return detail::proxy_failure(proxy_ec);
            }
            if (proxy_endpoints.empty()) {
                co_return make_client_error(ClientErrc::proxy_error);
            }
            if (observation) {
                observation->note_connect_start();
            }
            corosio::tcp_socket socket(m_context);
            auto [proxy_connect_ec] = co_await socket.connect(proxy_endpoints.front());
            if (observation) {
                observation->note_connect_done(proxy_connect_ec);
            }
            if (proxy_connect_ec) {
                co_return detail::proxy_failure(proxy_connect_ec);
            }
            configure_socket(socket);
            configure_keepalive(socket);
            if (!(http_proxy && !url.tls && !tunnel_plaintext)) {
                const auto tunnel_ec =
                    http_proxy
                        ? co_await detail::http_connect_tunnel(socket, detail::authority_with_port(url), m_config.proxy)
                        : co_await detail::socks5_tunnel(socket, url, m_config.proxy);
                if (tunnel_ec) {
                    co_return tunnel_ec;
                }
            }
            out = ClientByteStream(std::move(socket));
            co_return Error{};
        }
        if (m_config.dial_context) {
            co_return co_await dial_hook(url.host, url.port, out, observation);
        }
        if (observation) {
            observation->note_dns_start();
        }
        auto [resolve_ec, endpoints] = co_await resolve_endpoints(m_context, m_config.resolve, url.host, url.port);
        if (observation) {
            observation->note_dns_done(resolve_ec);
        }
        if (resolve_ec) {
            co_return resolve_ec;
        }
        if (endpoints.empty()) {
            co_return make_error_code(std::errc::host_unreachable);
        }
        if (observation) {
            observation->note_connect_start();
        }
        corosio::tcp_socket socket(m_context);
        auto [origin_connect_ec] = co_await socket.connect(endpoints.front());
        if (observation) {
            observation->note_connect_done(origin_connect_ec);
        }
        if (origin_connect_ec) {
            co_return origin_connect_ec;
        }
        configure_socket(socket);
        configure_keepalive(socket);
        out = ClientByteStream(std::move(socket));
        co_return Error{};
    }

    // Bound the client-side TLS handshake (Go's TLSHandshakeTimeout).
    capy::task<capy::results<>> handshake(corosio::openssl_stream &tls,
                                          std::shared_ptr<detail::ClientObservation> observation = nullptr) const {
        if (observation)
            observation->note_tls_handshake_start();
        if (m_config.tls_handshake_timeout.count() > 0) {
            auto [ec] =
                co_await corosio::timeout(tls.handshake(corosio::tls_role::client), m_config.tls_handshake_timeout);
            if (observation)
                observation->note_tls_handshake_done(ec);
            co_return capy::results<>{ec};
        }
        auto [ec] = co_await tls.handshake(corosio::tls_role::client);
        if (observation)
            observation->note_tls_handshake_done(ec);
        co_return capy::results<>{ec};
    }

    // Dial + (for https) TLS handshake, type-erased so the same value can feed
    // the h1 exchange and then sit in the pool.
    capy::task<Error> connect_stream(const detail::ParsedUrl &url, bool want_h2, std::unique_ptr<ClientByteStream> &out,
                                     bool &alpn_h2, std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        alpn_h2 = false;
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(url, want_h2, raw, observation)) {
            co_return ec;
        }
        if (!url.tls) {
            out = std::make_unique<ClientByteStream>(std::move(raw));
            co_return Error{};
        }
        if (const auto ec = ensure_tls_context(want_h2)) {
            co_return ec;
        }
        auto tls = make_tls_stream(std::move(raw), want_h2 ? *m_tls_h2 : *m_tls_h1, url.host);
        if (!tls) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return handshake_ec;
        }
        alpn_h2 = want_h2 && tls->alpn_protocol() == "h2";
        out = std::make_unique<ClientByteStream>(std::move(*tls));
        co_return Error{};
    }

    // One persistent h2 session per (scheme, authority, proxy). Concurrent
    // first requests for a key wait for the single dial (`connecting`) instead
    // of each opening a connection, like hyper's `connecting` set.
    struct H2PoolEntry {
        std::shared_ptr<detail::H2ClientSession> session;
        bool connecting = false;
        // The peer's ALPN chose http/1.1. Remember it so later requests go
        // straight to the h1 pool instead of re-probing h2 every time.
        bool h1_only = false;
        std::deque<capy::async_event *> waiters;
    };

    static void wake_h2_waiters(H2PoolEntry &entry) {
        while (!entry.waiters.empty()) {
            capy::async_event *event = entry.waiters.front();
            entry.waiters.pop_front();
            event->set();
        }
    }

    // Returns a usable session in `out`. An empty `out` with no error means a
    // TLS peer selected http/1.1 during ALPN: the caller falls back to h1.
    // On success `out` is the session. When TLS ALPN negotiates http/1.1
    // instead, `out` stays null and `h1_stream` carries the connection that was
    // just established, so the caller does not have to dial a second time.
    capy::task<Error> acquire_h2_session(const ConnectionKey &key, const detail::ParsedUrl &url,
                                         std::shared_ptr<detail::H2ClientSession> &out, bool &alpn_h2, bool &reused,
                                         std::unique_ptr<ClientByteStream> &h1_stream,
                                         std::shared_ptr<detail::ClientObservation> observation = nullptr,
                                         detail::Deadline budget = {}) {
        alpn_h2 = false;
        reused = false;
        h1_stream.reset();
        for (;;) {
            if (m_shutdown) {
                co_return make_error_code(std::errc::connection_reset);
            }
            if (budget.has_value() && *budget <= std::chrono::steady_clock::now()) {
                co_return make_error_code(std::errc::timed_out);
            }
            // Keep the entry alive across suspension; sweep/shutdown may erase the node.
            std::shared_ptr<H2PoolEntry> entry;
            {
                auto &slot = m_h2_sessions[key];
                if (!slot) {
                    slot = std::make_shared<H2PoolEntry>();
                }
                entry = slot;
            }
            if (entry->h1_only) {
                co_return Error{}; // caller falls back to the h1 pool
            }
            if (entry->session) {
                if (entry->session->usable() && !entry->session->idle_expired(m_config.idle_connection_timeout)) {
                    out = entry->session;
                    alpn_h2 = true;
                    reused = true;
                    co_return Error{};
                }
                // An idle session is safe to close; a GOAWAY/dead one may still
                // have streams in flight, so only drop the pool's reference and
                // let those requests finish on the old connection.
                if (entry->session->idle_expired(m_config.idle_connection_timeout)) {
                    entry->session->close();
                }
                entry->session.reset();
            }
            if (!entry->connecting) {
                entry->connecting = true;
                std::unique_ptr<ClientByteStream> stream;
                bool negotiated_h2 = false;
                Error ec{};
                if (budget.has_value()) {
                    const auto left = simple_http::detail::remaining_budget(*budget);
                    if (left.count() <= 0) {
                        entry->connecting = false;
                        wake_h2_waiters(*entry);
                        co_return make_error_code(std::errc::timed_out);
                    }
                    auto [wait_ec] = co_await corosio::timeout(
                        dial_result(connect_stream(url, true, stream, negotiated_h2, observation)), left);
                    ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
                } else {
                    ec = co_await connect_stream(url, true, stream, negotiated_h2, observation);
                }
                if (ec || !stream) {
                    entry->connecting = false;
                    wake_h2_waiters(*entry);
                    co_return ec ? ec : make_error_code(std::errc::connection_reset);
                }
                // shutdown() during dial/TLS: do not start a session the pool no
                // longer tracks; drop the connection and fail the request.
                if (m_shutdown) {
                    stream.reset();
                    entry->connecting = false;
                    wake_h2_waiters(*entry);
                    co_return make_error_code(std::errc::connection_reset);
                }
                if (url.tls && !negotiated_h2) {
                    entry->connecting = false;
                    entry->h1_only = true;
                    h1_stream = std::move(stream);
                    wake_h2_waiters(*entry);
                    co_return Error{}; // out stays empty: ALPN chose h1
                }
                auto session = std::make_shared<detail::H2ClientSession>(m_context, std::move(stream), m_config,
                                                                         url.authority, url.scheme);
                entry->session = session;
                session->start();
                entry->connecting = false;
                wake_h2_waiters(*entry);
                out = session;
                alpn_h2 = true;
                co_return Error{};
            }
            capy::async_event event;
            entry->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{entry->waiters, event};
            Error wait_ec{};
            if (budget.has_value()) {
                const auto left = simple_http::detail::remaining_budget(*budget);
                if (left.count() <= 0) {
                    guard.remove();
                    co_return make_error_code(std::errc::timed_out);
                }
                auto [ec] = co_await corosio::timeout(event.wait(), left);
                wait_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                auto [ec] = co_await event.wait();
                wait_ec = ec;
            }
            if (wait_ec) {
                guard.remove();
                co_return wait_ec;
            }
        }
    }

    // One TLS context per ALPN profile; the Client is single-executor, so a
    // shared SSL_CTX never races with another handshake.
    [[nodiscard]] Error ensure_tls_context(bool h2) {
        auto &slot = h2 ? m_tls_h2 : m_tls_h1;
        if (slot) {
            return Error{};
        }
        auto ctx = std::make_unique<corosio::tls_context>();
        if (const auto ec = detail::configure_client_tls(*ctx, m_config)) {
            return ec;
        }
        const Error alpn_ec = h2 ? ctx->set_alpn({"h2", "http/1.1"}) : ctx->set_alpn({"http/1.1"});
        if (alpn_ec) {
            return alpn_ec;
        }
        slot = std::move(ctx);
        return Error{};
    }

    // Go's shouldCopyHeaderOnRedirect: sensitive headers follow the
    // host/subdomain rule, so the scheme and port are not compared. The
    // CookieJar still applies each cookie's own scope.
    static bool copies_credentials_to(const detail::ParsedUrl &initial, const detail::ParsedUrl &dest) {
        if (iequals_ci(initial.host, dest.host)) {
            return true;
        }
        // isDomainOrSubdomain: dest is a subdomain only when it ends in
        // ".<initial>"; an address with ':' is not a hostname.
        if (dest.host.size() <= initial.host.size() || dest.host.find(':') != std::string::npos) {
            return false;
        }
        const std::size_t suffix = dest.host.size() - initial.host.size();
        return dest.host[suffix - 1] == '.' && iequals_ci(dest.host.substr(suffix), initial.host);
    }

    struct SendObservationSlot {
        std::shared_ptr<detail::ClientObservation> observation;
        ~SendObservationSlot() {
            if (observation && !observation->finished()) {
                observation->finish(make_error_code(std::errc::operation_canceled), true);
            }
        }
    };

    capy::task<Result<ClientResponse>> send_impl(Method method, std::string url, Headers headers, std::string body,
                                                 RequestOptions options,
                                                 std::shared_ptr<SendObservationSlot> observation_slot = {}) {
        // Idle connections close themselves from their timer loop; sweeping the
        // whole pool on every request is O(pool size), so throttle it.
        maybe_sweep();
        // Inject the negotiation header once, for the whole redirect chain, and
        // only remember whether we own the decoding. An explicit
        // Accept-Encoding or a Range request disables both, like Go.
        bool decode_encoding = false;
        if (m_config.auto_decompress && method != Method::Head && !headers.contains(field::accept_encoding) &&
            !headers.contains(field::range)) {
            const std::string value = detail::accept_encoding_value(m_config);
            if (!value.empty()) {
                headers.add(field::accept_encoding, value);
                decode_encoding = true;
            }
        }
        // A caller-supplied Cookie header is preserved (Go appends jar cookies
        // to it) until a redirect to a non-matching host drops it.
        std::string manual_cookie;
        if (m_config.cookies) {
            headers.for_each(field::cookie, [&manual_cookie](std::string_view value) {
                if (!manual_cookie.empty()) {
                    manual_cookie += "; ";
                }
                manual_cookie.append(value);
            });
        }
        bool copy_manual_cookie = true;
        // net/http re-derives Referer from the URL of the request that produced
        // each redirect, unless the caller set one explicitly on the first
        // request; an automatically-set value must not be mistaken for that.
        const auto explicit_referer_view = headers.get(field::referer);
        const std::string explicit_referer =
            explicit_referer_view ? std::string{*explicit_referer_view} : std::string{};
        int redirects = 0;
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        // net/http compares every redirect target with the *initial* request
        // URL (reqs[0]), not with the previous hop, before latching the strip.
        const detail::ParsedUrl initial_parsed = *parsed;
        struct HopObservationGuard {
            std::shared_ptr<detail::ClientObservation> observation;
            std::shared_ptr<SendObservationSlot> slot;
            HopObservationGuard(std::shared_ptr<detail::ClientObservation> observation,
                                std::shared_ptr<SendObservationSlot> slot)
                : observation(std::move(observation)), slot(std::move(slot)) {
                if (this->slot) {
                    this->slot->observation = this->observation;
                }
            }
            ~HopObservationGuard() {
                if (observation && !observation->finished()) {
                    if (slot) {
                        slot->observation = observation;
                    } else {
                        observation->finish(make_error_code(std::errc::operation_canceled), true);
                    }
                }
            }
        };
        for (;;) {
            if (m_config.cookies) {
                headers.erase(field::cookie);
                std::string cookie = copy_manual_cookie ? manual_cookie : std::string{};
                const std::string jar = m_cookies.cookie_header(url);
                if (!jar.empty()) {
                    if (!cookie.empty()) {
                        cookie += "; ";
                    }
                    cookie += jar;
                }
                if (!cookie.empty()) {
                    headers.add(field::cookie, std::move(cookie));
                }
            }
            const bool via_proxy = m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed);
            const auto requested_policy = options.version.value_or(m_config.default_version);
            const Version initial_version = requested_policy == HttpVersionPolicy::Http3   ? Version::Http3
                                            : requested_policy == HttpVersionPolicy::Http2 ? Version::Http2
                                                                                           : Version::Http11;
            HopObservationGuard observation_guard(
                detail::ClientObservation::start(m_config.observer, method, options.method_token, parsed->scheme,
                                                 parsed->authority, parsed->path_query, via_proxy, options.user_context,
                                                 headers, initial_version, redirects),
                observation_slot);
            auto &observation = observation_guard.observation;
            ClientResponse response;
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                auto [ec, attempt_response] = co_await send_once(*parsed, method, headers, body, options, observation);
                if (ec) {
                    // A body-phase failure still carries the parsed head, like
                    // Go's resp + Body.Read error pair.
                    if (observation) {
                        if (attempt_response.status != 0) {
                            observation->note_response_head(attempt_response.status, attempt_response.version,
                                                            attempt_response.headers);
                            observation->set_request_body_bytes(body.size());
                            observation->set_response_body_bytes(attempt_response.body.size());
                        }
                        if (observation_slot && (ec == capy::cond::canceled || ec == capy::cond::timeout ||
                                                 ec == std::errc::operation_canceled)) {
                            // The timeout/cancel wrapper in send() owns the
                            // final error classification.
                            observation_slot->observation = observation;
                        } else {
                            observation->finish(ec);
                        }
                    }
                    co_return Result<ClientResponse>{ec, std::move(attempt_response)};
                }
                response = std::move(attempt_response);
                const bool retry_status = std::find(m_config.retry_statuses.begin(), m_config.retry_statuses.end(),
                                                    response.status) != m_config.retry_statuses.end();
                const bool replay_safe = is_idempotent(method) || m_config.retry_non_idempotent;
                if (!retry_status || attempt >= m_config.max_retries || !replay_safe) {
                    break;
                }
                std::chrono::milliseconds wait = m_config.retry_initial_backoff;
                if (const auto after = response.headers.get(field::retry_after); after.has_value()) {
                    int seconds = 0;
                    const auto [ptr, parse_ec] = std::from_chars(after->data(), after->data() + after->size(), seconds);
                    if (parse_ec == std::errc{} && ptr == after->data() + after->size() && seconds > 0) {
                        wait = std::chrono::seconds{seconds};
                        if (wait > max_retry_after) {
                            wait = max_retry_after;
                        }
                    }
                }
                if (wait.count() > 0) {
                    (void)co_await corosio::delay(wait);
                }
            }
            if (observation) {
                if (observation->wants_body_events()) {
                    observation->note_request_body_write(body.size());
                } else {
                    observation->set_request_body_bytes(body.size());
                }
                observation->note_response_head(response.status, response.version, response.headers);
            }
            if (decode_encoding) {
                const std::size_t decoded_cap =
                    options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
                if (const auto ec = detail::decode_response_body(response, method, decoded_cap)) {
                    if (observation) {
                        observation->finish(ec);
                    }
                    co_return Result<ClientResponse>{ec, std::move(response)};
                }
            }
            if (observation) {
                if (observation->wants_body_events()) {
                    observation->note_response_body_read(response.body.size());
                } else {
                    observation->set_response_body_bytes(response.body.size());
                }
                observation->note_eof();
                observation->finish();
            }
            if (m_config.cookies) {
                m_cookies.store(url, response.headers);
                if (copy_manual_cookie && !manual_cookie.empty()) {
                    for (const auto &[name, value] : response.headers) {
                        if (name != field::set_cookie) {
                            continue;
                        }
                        const auto cookie_name = detail::set_cookie_field_name(value);
                        if (!cookie_name.empty()) {
                            detail::erase_manual_cookie(manual_cookie, cookie_name);
                        }
                    }
                }
            }
            const bool redirect_status = response.status == 301 || response.status == 302 || response.status == 303 ||
                                         response.status == 307 || response.status == 308;
            const int max_redirects = options.max_redirects.value_or(m_config.max_redirects);
            if (!redirect_status || max_redirects <= 0) {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            const auto location = response.headers.get(field::location);
            if (!location.has_value()) {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            std::string next_url = detail::resolve_redirect_location(*parsed, *location);
            // Go allows one follow per max_redirects; the next 3xx over the
            // budget is an error, not the last response.
            if (redirects >= max_redirects) {
                co_return Result<ClientResponse>{make_client_error(ClientErrc::too_many_redirects), {}};
            }
            ++redirects;
            // Go resets a caller-supplied Host unless the Location is relative
            // (url.Parse(loc).IsAbs(), i.e. it has a scheme). A "://" in the
            // query or fragment of a relative Location must not count.
            if (detail::has_uri_scheme(*location)) {
                headers.erase(field::host);
            }
            auto next_parsed = detail::parse_url(next_url);
            if (!next_parsed.has_value() || (next_parsed->scheme != "http" && next_parsed->scheme != "https")) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            // Match net/http: an auto-derived Referer uses the URL that produced
            // the redirect (without userinfo) and is suppressed on an https ->
            // http downgrade; a caller-supplied Referer is copied on every hop,
            // including the downgrade (copyHeaders runs before refererForURL).
            const bool secure_downgrade = parsed->scheme == "https" && next_parsed->scheme == "http";
            std::string referer;
            if (!explicit_referer.empty()) {
                referer = explicit_referer;
            } else if (!secure_downgrade) {
                referer = parsed->scheme + "://" + parsed->authority + parsed->path_query;
            }
            headers.erase(field::referer);
            if (!referer.empty()) {
                headers.add(field::referer, std::move(referer));
            }
            if (!copies_credentials_to(initial_parsed, *next_parsed)) {
                // Go net/http drops these only when the target is not the
                // initial host or a subdomain of it; a port or scheme change
                // keeps them.
                headers.erase(field::authorization);
                headers.erase(field::cookie);
                headers.erase(field::proxy_authorization);
                copy_manual_cookie = false;
            }
            // Go's redirectBehavior: 301/302/303 always drop the body and its
            // representation headers; a non-GET/HEAD method also becomes GET.
            if (response.status == 301 || response.status == 302 || response.status == 303) {
                if (method != Method::Get && method != Method::Head) {
                    method = Method::Get;
                    options.method_token.clear();
                }
                body.clear();
                headers.erase(field::content_type);
                headers.erase(field::content_length);
                headers.erase(field::content_encoding);
                headers.erase(field::content_language);
                headers.erase("content-location");
            }
            url = std::move(next_url);
            parsed = std::move(*next_parsed);
        }
    }

    capy::task<Result<ClientResponse>> send_once(const detail::ParsedUrl &url, Method method, Headers headers,
                                                 const std::string &body, RequestOptions options,
                                                 std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const auto policy = options.version.value_or(m_config.default_version);
        if (policy == HttpVersionPolicy::Http3) {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
            if (!url.tls) {
                // QUIC carries its own TLS 1.3; there is no plaintext form.
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            if (m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, url)) {
                co_return Result<ClientResponse>{make_error_code(std::errc::operation_not_supported), {}};
            }
            h3::H3Request request;
            request.method = method;
            request.method_token = options.method_token;
            request.path_query = url.path_query;
            request.authority = url.authority;
            request.headers = std::move(headers);
            request.body = body;
            h3::H3ClientConfig h3_config;
            h3_config.verify_peer = m_config.verify_peer;
            h3_config.ca_file = m_config.ca_file;
            h3_config.certificate_chain_file = m_config.certificate_chain_file;
            h3_config.private_key_file = m_config.private_key_file;
            h3_config.max_header_bytes = m_config.max_header_bytes;
            h3_config.max_body_bytes = options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
            h3_config.max_udp_payload_size = m_config.quic_max_udp_payload_size;
            h3_config.resolve = m_config.resolve;
            h3_config.session_cache = m_h3_sessions;
            h3_config.session_key = "https://" + url.authority;
            h3_config.allow_zero_rtt = options.allow_zero_rtt && m_config.h3_enable_zero_rtt;
            h3_config.timeout = m_config.request_timeout;
            h3_config.head_timeout = (options.head_timeout_set || options.head_timeout.count() > 0)
                                         ? options.head_timeout
                                         : m_config.response_header_timeout;
            h3_config.idle_timeout = options.idle_timeout;
            h3_config.connect_timeout = m_config.connect_timeout;
            h3_config.tls_handshake_timeout = m_config.tls_handshake_timeout;
            if (observation) {
                h3_config.trace_phase = [observation](std::string_view phase, bool reused, Error error) {
                    if (phase == "get_conn") {
                        observation->note_get_conn();
                    } else if (phase == "got_conn") {
                        observation->note_got_conn(reused);
                    } else if (phase == "dns_start") {
                        observation->note_dns_start();
                    } else if (phase == "dns_done") {
                        observation->note_dns_done(error);
                    } else if (phase == "connect_start") {
                        observation->note_connect_start();
                    } else if (phase == "connect_done") {
                        observation->note_connect_done(error);
                    } else if (phase == "tls_handshake_start") {
                        observation->note_tls_handshake_start();
                    } else if (phase == "tls_handshake_done") {
                        observation->note_tls_handshake_done(error);
                    } else if (phase == "wrote_headers") {
                        observation->note_wrote_headers();
                    } else if (phase == "wrote_request") {
                        observation->note_wrote_request(error);
                    } else if (phase == "got_first_response_byte") {
                        observation->note_got_first_response_byte();
                    }
                };
            }
            auto [h3_ec, h3_response] =
                co_await h3::exchange(m_context, url.host, url.port, std::move(request), std::move(h3_config));
            // Like h1/h2, keep the parsed head when the failure happened after
            // the response header section.
            if (h3_ec && h3_response.status == 0) {
                co_return Result<ClientResponse>{h3_ec, {}};
            }
            ClientResponse response;
            response.status = h3_response.status;
            response.version = Version::Http3;
            response.headers = std::move(h3_response.headers);
            response.body = std::move(h3_response.body);
            response.used_zero_rtt = h3_response.used_zero_rtt;
            co_return Result<ClientResponse>{h3_ec, std::move(response)};
#else
            // This build has no HTTP/3 client.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
#endif
        }
        if (policy == HttpVersionPolicy::Http2Upgrade && url.tls) {
            // h2c is a plaintext-only upgrade; TLS negotiates h2 with ALPN.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }

        // ResponseHeaderTimeout covers transparent HTTP/2 too, but h3 has its
        // own whole-exchange budget and must not inherit a header-only one.
        // The h1 paths fall back to the same value on their own.
        if (!options.head_timeout_set && options.head_timeout.count() <= 0) {
            options.head_timeout = m_config.response_header_timeout;
        }
        if (observation) {
            observation->note_get_conn();
        }

        const bool h2 =
            policy == HttpVersionPolicy::Http2 || (policy == HttpVersionPolicy::Auto && m_config.enable_http2);
        // A previous h2 attempt on this origin negotiated http/1.1. Skip the
        // ALPN probe and use the h1 pool directly.
        bool h2_h1_only = false;
        if (h2 && m_config.keep_alive) {
            const auto it = m_h2_sessions.find(connection_key(url));
            h2_h1_only = it != m_h2_sessions.end() && it->second && it->second->h1_only;
        }

        if (policy == HttpVersionPolicy::Http2Upgrade) {
            // The 101 response and the server's h2 preface share this byte
            // stream, so Upgrade never runs on a pooled connection.
            ClientByteStream raw;
            if (const auto connect_ec = co_await dial_stream(url, true, raw, observation)) {
                co_return Result<ClientResponse>{connect_ec, {}};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            co_return co_await detail::h2c_upgrade_exchange(raw, method, url, std::move(headers), body, m_config,
                                                            options);
        }
        if (policy == HttpVersionPolicy::Http2 && h2_h1_only) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }

        // Persistent HTTP/2 session: one connection carries concurrent streams.
        // keep_alive=false keeps the old one-shot h2_exchange below.
        if (h2 && m_config.keep_alive && !h2_h1_only) {
            const ConnectionKey h2_key = connection_key(url);
            for (int attempt = 0; attempt < 2; ++attempt) {
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, url, session, alpn_h2, session_reused,
                                                                h1_stream, observation)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                if (!session) {
                    if (policy == HttpVersionPolicy::Http2 && url.tls) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    // ALPN chose http/1.1. Reuse (and pool) the connection that
                    // was just negotiated instead of dialing a second one.
                    if (h1_stream) {
                        auto pool_state = state_for(h2_key);
                        inc_pool_conns(*pool_state);
                        auto conn = std::make_shared<detail::H1ClientConnection>(m_context, std::move(h1_stream),
                                                                                 m_config, url.authority);
                        conn->start();
                        if (observation) {
                            observation->note_got_conn(false);
                        }
                        std::size_t written = 0;
                        auto [request_ec, response] =
                            co_await conn->send(method, url.path_query, headers, body, options, &written, observation);
                        const bool reusable = !request_ec && conn->usable();
                        release(h2_key, std::move(conn), reusable);
                        if (observation) {
                            observation->note_put_idle_conn(reusable && m_config.keep_alive
                                                                ? Error{}
                                                                : make_error_code(std::errc::connection_reset));
                        }
                        co_return Result<ClientResponse>{request_ec, std::move(response)};
                    }
                    std::unique_ptr<ClientByteStream> stream;
                    bool ignored = false;
                    if (const auto connect_ec = co_await connect_stream(url, false, stream, ignored, observation)) {
                        co_return Result<ClientResponse>{connect_ec, {}};
                    }
                    if (observation) {
                        observation->note_got_conn(false);
                    }
                    co_return co_await detail::exchange(*stream, method, url, headers, body, m_config, options);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                auto [request_ec, response] =
                    co_await session->request(method, url.path_query, headers, body, options, observation);
                // A dead/draining session or a reset stream: idempotent requests
                // may be replayed; acquire_h2_session rebuilds when necessary.
                if (request_ec && attempt == 0 &&
                    (is_idempotent(method) || request_ec == std::errc::connection_refused) &&
                    detail::is_retryable_transport_error(request_ec)) {
                    continue;
                }
                co_return Result<ClientResponse>{request_ec, std::move(response)};
            }
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }

        // HTTP/1.1 connections are pooled by origin (+ proxy); a one-shot h2
        // exchange (keep_alive=false or an ALPN h1 fallback) uses a fresh
        // connection.
        const bool pooled = m_config.keep_alive && (!h2 || h2_h1_only);
        const ConnectionKey key = pooled ? connection_key(url) : ConnectionKey{};

        if (pooled) {
            std::shared_ptr<detail::H1ClientConnection> conn;
            bool reused = false;
            bool force_fresh = false;
            for (int attempt = 0; attempt < 2; ++attempt) {
                if (!conn) {
                    auto [lease_ec, lease] = co_await acquire(key, force_fresh);
                    if (lease_ec) {
                        co_return Result<ClientResponse>{lease_ec, {}};
                    }
                    conn = std::move(lease.conn);
                    reused = lease.reused;
                    if (!conn) {
                        std::unique_ptr<ClientByteStream> stream;
                        bool alpn_h2 = false;
                        if (const auto connect_ec =
                                co_await connect_stream(url, h2 && !h2_h1_only, stream, alpn_h2, observation)) {
                            release_slot(key);
                            co_return Result<ClientResponse>{connect_ec, {}};
                        }
                        std::string target;
                        std::string authorization;
                        if (http_proxy_plaintext(url)) {
                            target = absolute_request_prefix(url);
                            authorization = proxy_authorization_value();
                        }
                        conn = std::make_shared<detail::H1ClientConnection>(m_context, std::move(stream), m_config,
                                                                            url.authority, std::move(target),
                                                                            std::move(authorization));
                        conn->start();
                    }
                }
                if (observation) {
                    observation->note_got_conn(reused);
                }
                std::size_t written = 0;
                auto [request_ec, response] =
                    co_await conn->send(method, url.path_query, headers, body, options, &written, observation);
                if (request_ec && reused && attempt == 0 && detail::is_retryable_transport_error(request_ec) &&
                    (is_idempotent(method) || written == 0)) {
                    conn->close();
                    drop_idle_for(key);
                    release_slot(key);
                    conn.reset();
                    reused = false;
                    force_fresh = true;
                    continue;
                }
                const bool reusable = !request_ec && conn->usable();
                release(key, std::move(conn), reusable);
                if (observation) {
                    observation->note_put_idle_conn(
                        reusable && m_config.keep_alive ? Error{} : make_error_code(std::errc::connection_reset));
                }
                co_return Result<ClientResponse>{request_ec, std::move(response)};
            }
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }

        // One-shot path: keep_alive=false, or an h2 exchange when the ALPN
        // fallback below prefers h1.
        std::unique_ptr<ClientByteStream> stream;
        bool alpn_h2 = false;
        if (const auto connect_ec = co_await connect_stream(url, h2, stream, alpn_h2, observation)) {
            co_return Result<ClientResponse>{connect_ec, {}};
        }
        if (observation) {
            observation->note_got_conn(false);
        }
        if (h2 && (!url.tls || alpn_h2)) {
            co_return co_await detail::h2_exchange(*stream, method, url, std::move(headers), body, m_config, options);
        }
        if (policy == HttpVersionPolicy::Http2 && url.tls) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        std::string target;
        std::string authorization;
        if (http_proxy_plaintext(url)) {
            target = absolute_request_prefix(url) + url.path_query;
            authorization = proxy_authorization_value();
        }
        co_return co_await detail::exchange(*stream, method, url, headers, body, m_config, options, nullptr, nullptr,
                                            target, authorization);
    }

    corosio::io_context &m_context;
    ClientConfig m_config;
    CookieJar m_cookies;
    std::unique_ptr<corosio::tls_context> m_tls_h1;
    std::unique_ptr<corosio::tls_context> m_tls_h2;
    // PoolState is shared: a woken waiter keeps a reference while it resumes,
    // so erasing the map entry must not free the state it is still using.
    bool m_shutdown = false;
    std::shared_ptr<PoolBudget> m_budget;
    std::unordered_map<ConnectionKey, std::shared_ptr<PoolState>, ConnectionKeyHash> m_pool;
    // In-flight requests hold their own shared_ptr; sweep/shutdown may erase the node.
    std::unordered_map<ConnectionKey, std::shared_ptr<H2PoolEntry>, ConnectionKeyHash> m_h2_sessions;
    std::shared_ptr<StreamPool> m_stream_pool;
    static constexpr std::chrono::milliseconds kSweepInterval{1000};

    std::chrono::steady_clock::time_point m_last_sweep{};
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
    // Per-Client resumption state; a null pointer in the exchange config makes
    // a request stateless.
    std::shared_ptr<h3::SessionCache> m_h3_sessions{std::make_shared<h3::SessionCache>()};
#endif
};

inline capy::task<Result<ClientResponse>> RequestBuilder::send() {
    m_options.allow_zero_rtt = is_zero_rtt(m_method) || m_allow_zero_rtt;
    return m_client.send(wire_method(m_method), m_url, std::move(m_headers), std::move(m_body), m_options);
}

} // namespace simple_http
