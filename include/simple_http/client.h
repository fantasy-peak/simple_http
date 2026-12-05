#pragma once

// Coroutine-native client: HTTP/1.1, h2c/ALPN h2 and HTTP/3 (Linux builds with
// SIMPLE_HTTP_ENABLE_HTTP3), buffered requests and responses with redirects.
// One connection per request — there is no pool yet.

#include <boost/capy/cond.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "simple_http/client_errors.h"
#include "simple_http/client_stream.h"
#include "simple_http/config.h"
#include "simple_http/cookie_jar.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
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
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
#include "simple_http/detail/h3_client.h"
#endif

namespace simple_http {

inline constexpr std::size_t io_buffer_size = 8192;
// A chunk-size or trailer line is framing, not a body: bound it so a peer that
// never sends CRLF cannot grow the read buffer without limit.
inline constexpr std::size_t max_chunk_line_bytes = 8 * 1024;
inline constexpr std::uint32_t max_h2_frame_size = 16 * 1024 * 1024;

enum class HttpVersionPolicy {
    Auto,         // TLS: ALPN (h2 when `http2` is set); plaintext: HTTP/1.1
    Http11,       // always HTTP/1.1
    Http2,        // h2 prior knowledge (plaintext) / ALPN h2 (TLS)
    Http2Upgrade, // plaintext h2c Upgrade, RFC 9113 §3.2
    Http3,        // explicit HTTP/3 (Linux builds with SIMPLE_HTTP_ENABLE_HTTP3)
};

enum class ProxyKind { None, Http, Socks5 };

struct ProxyConfig {
    ProxyKind kind = ProxyKind::None;
    std::string host;
    std::uint16_t port = 0;
    std::string username;
    std::string password;
};

struct ClientConfig {
    bool verify_peer = true;
    std::string ca_file;
    std::string cert_chain_file;
    std::string private_key_file;
    int max_redirects = 10;
    bool http2 = false;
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
    std::chrono::milliseconds retry_initial_backoff{0};
    // Whole-request deadline (0 = disabled). Go's http.Client.Timeout.
    std::chrono::milliseconds request_timeout{0};
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_body_bytes = 64 * 1024 * 1024;
    // What HTTP/3 advertises as its UDP payload size (and sizes receive
    // buffers from); 1200 is QUIC's minimum and the Go client's default.
    std::uint32_t quic_max_udp_payload_size = 1200;
    // Outbound proxy and its bypass list. Entries are matched against the
    // origin host ("127.0.0.1") or host:port ("127.0.0.1:7811"); wildcards and
    // CIDR blocks are not interpreted.
    ProxyConfig proxy;
    std::vector<std::string> no_proxy;
    // Optional name-resolution hook (cache / DoH / private upstream). Empty
    // means corosio::resolver.
    ResolveFn resolve;
    // Offer HTTP/3 0-RTT for requests that opt in (get_0rtt / head_0rtt or
    // allow_0rtt) when a ticket from this Client's cache can be resumed.
    bool h3_enable_0rtt = true;
};

struct ClientResponse {
    int status = 0;
    Version version = Version::Http11;
    Headers headers;
    std::string body;
    bool uncompressed = false;
    // HTTP/3 only: the request was sent as 0-RTT and the server accepted it.
    bool used_0rtt = false;

    [[nodiscard]] bool ok() const noexcept { return status >= 200 && status < 300; }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const { return headers.get(name); }
};

// Per-call overrides layered over ClientConfig by RequestBuilder. A default
// instance means "use the client's configuration".
struct RequestOptions {
    std::optional<HttpVersionPolicy> version;
    std::size_t max_body_bytes = 0; // 0 = ClientConfig::max_body_bytes
    std::chrono::milliseconds head_timeout{0};
    std::chrono::milliseconds idle_timeout{0};
    // HTTP/3 only: offer cached resumption state as 0-RTT early data.
    bool allow_0rtt = false;
};

namespace detail {

template <ByteStream Stream> capy::task<bool> write_all(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, written] = co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || written == 0) {
            co_return false;
        }
        bytes.remove_prefix(written);
    }
    co_return true;
}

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

inline bool chunked(std::string_view value) {
    std::size_t pos = 0;
    while (pos <= value.size()) {
        const std::size_t comma = value.find(',', pos);
        const std::string_view item =
            trim_ows(value.substr(pos, comma == std::string_view::npos ? value.size() - pos : comma - pos));
        if (iequals_ci(item, "chunked")) {
            return true;
        }
        if (comma == std::string_view::npos) {
            return false;
        }
        pos = comma + 1;
    }
    return false;
}

template <ByteStream Stream>
capy::task<Result<std::string>> read_body(Stream &stream, std::string initial, std::size_t content_length,
                                          bool chunked_body, std::size_t max_bytes,
                                          std::chrono::milliseconds idle_timeout = {}) {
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
            // Trailers: consume through the blank line.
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
                    if (out.size() - pos > max_chunk_line_bytes) {
                        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                    }
                    trailer_end = out.find("\r\n", pos);
                }
                const bool empty = trailer_end == pos;
                pos = trailer_end + 2;
                // Compact per line: an unterminated trailer section must not
                // grow the buffer without bound.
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
                                                      std::string initial, Method method, const ClientConfig &config,
                                                      std::chrono::milliseconds idle_timeout = {}) {
    ClientResponse response;
    response.status = head.status;
    response.version = head.version;
    response.headers = head.headers;

    const bool no_body = method == Method::Head || response.status == 204 || response.status == 304;
    if (no_body) {
        co_return Result<ClientResponse>{Error{}, std::move(response)};
    }

    const bool has_te = response.headers.contains("transfer-encoding");
    // TE and CL together, or a repeated framing field, let two readers disagree
    // about where the body ends; refuse rather than pick one.
    if (has_te && response.headers.contains("content-length")) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }
    if (has_te && response.headers.count("transfer-encoding") != 1) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }
    const bool is_chunked = has_te && detail::chunked(*response.headers.get("transfer-encoding"));
    std::size_t length = 0;
    if (!is_chunked) {
        if (const auto value = response.headers.get("content-length"); value.has_value()) {
            if (response.headers.count("content-length") != 1) {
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
    if (!is_chunked && !response.headers.contains("content-length")) {
        // EOF-delimited.
        std::string all = std::move(initial);
        for (;;) {
            auto [read_ec, n] =
                co_await detail::read_some(stream, all, idle_timeout, make_client_error(ClientErrc::body_idle_timeout));
            if (read_ec) {
                co_return Result<ClientResponse>{read_ec, {}};
            }
            if (n == 0) {
                break;
            }
            if (config.max_body_bytes != 0 && all.size() > config.max_body_bytes) {
                co_return Result<ClientResponse>{make_error_code(std::errc::message_size), {}};
            }
        }
        response.body = std::move(all);
        co_return Result<ClientResponse>{Error{}, std::move(response)};
    }

    auto [body_ec, decoded] =
        co_await detail::read_body(stream, std::move(initial), length, is_chunked, config.max_body_bytes, idle_timeout);
    if (body_ec) {
        co_return Result<ClientResponse>{body_ec, {}};
    }
    response.body = std::move(decoded);
    co_return Result<ClientResponse>{Error{}, std::move(response)};
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> exchange(Stream &stream, Method method, const detail::ParsedUrl &url,
                                            Headers headers, const std::string &body, const ClientConfig &config,
                                            const RequestOptions &options = {}) {
    std::string request;
    request.reserve(256 + body.size());
    request += to_string(method);
    request += ' ';
    request += url.path_query;
    request += " HTTP/1.1\r\n";
    if (!headers.contains("host")) {
        request += "host: ";
        request += url.authority;
        request += "\r\n";
    }
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == "content-length" ||
            header.first == "transfer-encoding") {
            continue;
        }
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    request += "connection: close\r\n";
    if (!body.empty() || method == Method::Post || method == Method::Put || method == Method::Patch) {
        request += "content-length: ";
        request += std::to_string(body.size());
        request += "\r\n";
    }
    request += "\r\n";
    request += body;
    if (!co_await detail::write_all(stream, request)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    h1::H1ResponseParser parser{true};
    const auto head_deadline = std::chrono::steady_clock::now() + options.head_timeout;
    for (;;) {
        // parse_head() is only idempotent while it returns NeedMore; parsing a
        // completed head again re-appends every field. Keep the final state.
        auto state = parser.parse_head();
        while (state == h1::H1ResponseParser::State::NeedMore) {
            if (parser.buffered() >= config.max_header_bytes) {
                co_return Result<ClientResponse>{make_error_code(std::errc::message_size), {}};
            }
            const std::size_t before = parser.buffered();
            std::array<char, io_buffer_size> buffer{};
            std::size_t n = 0;
            if (options.head_timeout.count() > 0) {
                auto [ec, got] = co_await corosio::timeout(
                    stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), head_deadline);
                if (ec == capy::cond::timeout) {
                    co_return Result<ClientResponse>{make_client_error(ClientErrc::response_head_timeout), {}};
                }
                if (ec) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                n = got;
            } else {
                auto [ec, got] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
                if (ec) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                n = got;
            }
            if (n == 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            parser.feed(std::string_view(buffer.data(), n));
            if (parser.buffered() == before) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            state = parser.parse_head();
        }
        if (state == h1::H1ResponseParser::State::Error) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        // 1xx is informational (103 Early Hints, 100 Continue, ...). Consume it
        // and parse the final head that follows; 101 is left as final for the
        // WebSocket path, which never reaches here.
        if (parser.head().status >= 200 || parser.head().status == 101) {
            break;
        }
        parser.reset_after_head();
    }

    ClientConfig effective = config;
    if (options.max_body_bytes != 0) {
        effective.max_body_bytes = options.max_body_bytes;
    }
    co_return co_await detail::finish_h1_response(stream, parser.head(), std::string(parser.remainder()), method,
                                                  effective, options.idle_timeout);
}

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

// Runs one boolean write with an optional deadline. A peer that stops reading
// while we upload must not park the client forever.
template <ByteStream Stream>
capy::task<Result<bool>> write_frame_result(Stream &stream, h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                            std::string_view payload) {
    co_return Result<bool>{Error{}, co_await write_frame(stream, type, flags, id, payload)};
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
        : m_stream(stream), m_buf(std::move(initial)), m_head_timeout(head_timeout), m_idle_timeout(idle_timeout) {}

    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_buf.size() < size) {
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
        std::string out = m_buf.substr(0, size);
        m_buf.erase(0, size);
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    void head_done() noexcept { m_head_done = true; }

  private:
    capy::task<Result<std::size_t>> read_some(std::array<char, io_buffer_size> &buffer) {
        const auto timeout = m_head_done ? m_idle_timeout : m_head_timeout;
        if (timeout.count() <= 0) {
            co_return co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        }
        auto [ec, n] =
            co_await corosio::timeout(m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), timeout);
        if (ec == capy::cond::timeout) {
            co_return Result<std::size_t>{
                make_client_error(m_head_done ? ClientErrc::body_idle_timeout : ClientErrc::response_head_timeout), 0};
        }
        co_return Result<std::size_t>{ec, n};
    }

    Stream &m_stream;
    std::string m_buf;
    std::chrono::milliseconds m_head_timeout;
    std::chrono::milliseconds m_idle_timeout;
    bool m_head_done{false};
};

// Accumulates the response to stream 1 from HEADERS/CONTINUATION/DATA frames.
// Shared by the plain reader below and by the request-sending loop, which may
// see the response while it is still waiting for window credit.
class H2ResponseReader {
  public:
    explicit H2ResponseReader(const ClientConfig &config)
        : m_max_header_bytes(config.max_header_bytes), m_max_body_bytes(config.max_body_bytes) {
        m_response.version = Version::Http2;
    }

    [[nodiscard]] bool headers_done() const noexcept { return m_headers_done; }

    // 0 = need more, 1 = complete, -1 = error (error()).
    int on_headers(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 1) {
            return 0;
        }
        std::string_view block = payload;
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
        m_header_block.append(block);
        // A compressed block is not a body: bound it before the next read so
        // an endless HEADERS/CONTINUATION run cannot grow the buffer.
        if (m_max_header_bytes != 0 && m_header_block.size() > m_max_header_bytes) {
            m_error = make_error_code(std::errc::message_size);
            return -1;
        }
        if ((frame.flags & h2::H2_FLAG_END_HEADERS) == 0) {
            return 0;
        }
        std::vector<h2::HpackHeader> fields;
        if (!m_decoder.decode(m_header_block, fields)) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        m_header_block.clear();
        if (m_headers_done) {
            // Trailing HEADERS carries END_STREAM; ignoring it hangs the read.
            if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
                m_complete = true;
                return 1;
            }
            return 0;
        }
        std::optional<int> block_status;
        for (const auto &field : fields) {
            if (field.name == ":status") {
                block_status = parse_int(field.value);
                if (!block_status.has_value()) {
                    m_error = make_error_code(std::errc::protocol_error);
                    return -1;
                }
            }
        }
        if (!block_status.has_value()) {
            m_error = make_error_code(std::errc::protocol_error);
            return -1;
        }
        // 1xx (Early Hints, Continue, ...) is informational: discard it and
        // keep waiting for the final head. 101 is treated as final here; the
        // WebSocket path has its own handshake.
        if (*block_status < 200 && *block_status != 101) {
            return 0;
        }
        m_response.status = *block_status;
        for (const auto &field : fields) {
            if (field.name.empty() || field.name.front() == ':') {
                continue;
            }
            if (!is_http_token(field.name) || contains_invalid_field_value(field.value) ||
                std::any_of(field.name.begin(), field.name.end(),
                            [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                m_error = make_error_code(std::errc::protocol_error);
                return -1;
            }
            m_response.headers.add(field.name, field.value);
        }
        m_response_headers = true;
        m_headers_done = true;
        if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
            m_complete = true;
            return 1;
        }
        return 0;
    }

    int on_data(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 1) {
            return 0;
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
        m_response.body.append(data);
        if ((frame.flags & h2::H2_FLAG_END_STREAM) != 0) {
            if (!m_response_headers) {
                m_error = make_error_code(std::errc::protocol_error);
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
    h2::HpackDecoder m_decoder;
    ClientResponse m_response;
    std::string m_header_block;
    bool m_response_headers{false};
    bool m_headers_done{false};
    bool m_complete{false};
    Error m_error{};
};

// Reads the response to stream 1. Used by the h2c-Upgrade path (where the
// request was already sent as HTTP/1.1 and became stream 1, so no HEADERS frame
// is written here).
template <ByteStream Stream, class Reader>
capy::task<Result<ClientResponse>> read_h2_stream1(Stream &stream, Reader &reader, const ClientConfig &config) {
    H2ResponseReader response(config);
    for (;;) {
        auto [head_ec, head] = co_await reader.read_exact(h2::kH2FrameHeaderSize);
        if (head_ec) {
            co_return Result<ClientResponse>{head_ec, {}};
        }
        h2::H2FrameHeader frame;
        if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_frame_size) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        auto [payload_ec, payload] = co_await reader.read_exact(frame.length);
        if (payload_ec) {
            co_return Result<ClientResponse>{payload_ec, {}};
        }
        switch (static_cast<h2::H2FrameType>(frame.type)) {
        case h2::H2FrameType::Settings:
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {});
            }
            break;
        case h2::H2FrameType::Ping:
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, payload);
            }
            break;
        case h2::H2FrameType::WindowUpdate:
            break;
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation: {
            const int rc = response.on_headers(frame, payload);
            if (rc < 0) {
                co_return Result<ClientResponse>{response.error(), {}};
            }
            if (rc > 0) {
                co_return Result<ClientResponse>{Error{}, response.take()};
            }
            if (response.headers_done()) {
                reader.head_done();
            }
            break;
        }
        case h2::H2FrameType::Data: {
            const int rc = response.on_data(frame, payload);
            if (rc < 0) {
                co_return Result<ClientResponse>{response.error(), {}};
            }
            if (frame.stream_id == 1 && !payload.empty()) {
                std::string increment;
                h2::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
                (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 0, increment);
                (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 1, increment);
            }
            if (rc > 0) {
                co_return Result<ClientResponse>{Error{}, response.take()};
            }
            break;
        }
        case h2::H2FrameType::RstStream:
            if (frame.stream_id == 1) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            break;
        case h2::H2FrameType::Goaway:
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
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
capy::task<bool> write_header_block(Stream &stream, std::string_view block, std::uint32_t id, bool end_stream) {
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
        if (!co_await write_frame(stream, type, flags, id, block.substr(offset, chunk))) {
            co_return false;
        }
        first = false;
        offset += chunk;
    } while (offset < block.size());
    co_return true;
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers,
                                               const std::string &body, const ClientConfig &config,
                                               const RequestOptions &options = {}) {
    if (!co_await write_all(stream, h2::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await write_frame(stream, h2::H2FrameType::Settings, 0, 0, {})) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    std::string block;
    h2::hpack_append_literal(block, ":method", to_string(method));
    h2::hpack_append_literal(block, ":path", url.path_query);
    h2::hpack_append_literal(block, ":scheme", url.tls ? "https" : "http");
    h2::hpack_append_literal(block, ":authority", url.authority);
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == "host" || header.first == "content-length") {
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
        h2::hpack_append_literal(block, "content-length", std::to_string(body.size()));
    }
    if (!co_await write_header_block(stream, block, 1, body.empty())) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    // Send the body within the peer's flow-control windows, reading the frames
    // that grant more credit. A body larger than the initial 65535-byte window
    // must not be pushed out in one burst: the peer would answer with
    // FLOW_CONTROL_ERROR.
    H2FrameReader<Stream> reader(stream, {}, options.head_timeout, options.idle_timeout);
    H2ResponseReader response(config);
    constexpr std::int64_t kDefaultWindow = 65535;
    constexpr std::int64_t kMaxWindow = 0x7fffffff;
    std::int64_t conn_window = kDefaultWindow;
    std::int64_t stream_window = kDefaultWindow;
    std::int64_t peer_initial_window = kDefaultWindow;
    std::uint32_t peer_max_frame = h2_default_max_frame_payload;
    std::size_t offset = 0;
    bool body_sent = body.empty();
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
                options.idle_timeout);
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
        if (body_sent && response.complete()) {
            co_return Result<ClientResponse>{Error{}, response.take()};
        }

        auto [head_ec, head] = co_await reader.read_exact(h2::kH2FrameHeaderSize);
        if (head_ec) {
            co_return Result<ClientResponse>{head_ec, {}};
        }
        h2::H2FrameHeader frame;
        if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_frame_size) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        auto [payload_ec, payload] = co_await reader.read_exact(frame.length);
        if (payload_ec) {
            co_return Result<ClientResponse>{payload_ec, {}};
        }
        switch (static_cast<h2::H2FrameType>(frame.type)) {
        case h2::H2FrameType::Settings:
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                if (!co_await write_frame(stream, h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {})) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
                }
                if (payload.size() % 6 != 0) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                for (std::size_t pos = 0; pos < payload.size(); pos += 6) {
                    const auto id = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[pos]) << 8) |
                                                               static_cast<unsigned char>(payload[pos + 1]));
                    const std::uint32_t value = h2::read_u32(payload, pos + 2);
                    if (id == h2::H2_SETTINGS_INITIAL_WINDOW_SIZE) {
                        if (value > kMaxWindow) {
                            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                        }
                        stream_window += static_cast<std::int64_t>(value) - peer_initial_window;
                        peer_initial_window = value;
                        if (stream_window > kMaxWindow) {
                            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                        }
                    } else if (id == h2::H2_SETTINGS_MAX_FRAME_SIZE) {
                        if (value < 16384 || value > 16777215) {
                            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                        }
                        peer_max_frame = value;
                    }
                }
            }
            break;
        case h2::H2FrameType::Ping:
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                if (!co_await write_frame(stream, h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, payload)) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
                }
            }
            break;
        case h2::H2FrameType::WindowUpdate: {
            if (frame.length != 4) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            const std::uint32_t increment = h2::read_u32(payload, 0) & 0x7fffffffu;
            if (increment == 0) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            if (frame.stream_id == 0) {
                conn_window += increment;
                if (conn_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            } else if (frame.stream_id == 1) {
                stream_window += increment;
                if (stream_window > kMaxWindow) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
            }
            break;
        }
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation: {
            const int rc = response.on_headers(frame, payload);
            if (rc < 0) {
                co_return Result<ClientResponse>{response.error(), {}};
            }
            if (rc > 0) {
                co_return Result<ClientResponse>{Error{}, response.take()};
            }
            if (response.headers_done()) {
                reader.head_done();
            }
            break;
        }
        case h2::H2FrameType::Data: {
            const int rc = response.on_data(frame, payload);
            if (rc < 0) {
                co_return Result<ClientResponse>{response.error(), {}};
            }
            if (frame.stream_id == 1 && !payload.empty()) {
                std::string increment;
                h2::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
                (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 0, increment);
                (void)co_await write_frame(stream, h2::H2FrameType::WindowUpdate, 0, 1, increment);
            }
            if (rc > 0) {
                co_return Result<ClientResponse>{Error{}, response.take()};
            }
            break;
        }
        case h2::H2FrameType::RstStream:
            if (frame.stream_id == 1) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            break;
        case h2::H2FrameType::Goaway:
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        default:
            break;
        }
    }
}

// RFC 9113 §3.2 h2c Upgrade: send the request as HTTP/1.1 with `Upgrade: h2c`
// and `HTTP2-Settings`, then either read the ordinary HTTP/1.1 answer (the peer
// ignored Upgrade) or, after 101, continue with the original request as
// HTTP/2 stream 1. No HEADERS frame is sent for stream 1.
template <ByteStream Stream>
capy::task<Result<ClientResponse>>
h2c_upgrade_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers, const std::string &body,
                     const ClientConfig &config, const RequestOptions &options = {}) {
    std::string request;
    request.reserve(320 + body.size());
    request += to_string(method);
    request.push_back(' ');
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += url.authority;
    request += "\r\n";
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == "host" || header.first == "content-length" ||
            header.first == "transfer-encoding" || header.first == "http2-settings" || header.first == "connection" ||
            header.first == "upgrade") {
            continue;
        }
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    if (!body.empty() || method == Method::Post || method == Method::Put || method == Method::Patch) {
        request += "content-length: ";
        request += std::to_string(body.size());
        request += "\r\n";
    }
    request += "connection: Upgrade, HTTP2-Settings\r\nupgrade: h2c\r\nhttp2-settings: ";
    request += base64_url_encode(std::string_view{});
    request += "\r\n\r\n";
    request += body;
    if (!co_await detail::write_all(stream, request)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    h1::H1ResponseParser parser{true};
    auto state = parser.parse_head();
    while (state == h1::H1ResponseParser::State::NeedMore) {
        if (parser.buffered() >= config.max_header_bytes) {
            co_return Result<ClientResponse>{make_error_code(std::errc::message_size), {}};
        }
        std::array<char, io_buffer_size> buffer{};
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        parser.feed(std::string_view(buffer.data(), n));
        state = parser.parse_head();
    }
    if (state == h1::H1ResponseParser::State::Error) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }

    std::string initial(parser.remainder());
    if (parser.head().status != status::switching_protocols) {
        co_return co_await detail::finish_h1_response(stream, parser.head(), std::move(initial), method, config);
    }
    bool upgrade_h2c = false;
    parser.head().headers.for_each(
        "upgrade", [&upgrade_h2c](std::string_view value) { upgrade_h2c = value_has_token(value, "h2c"); });
    if (!upgrade_h2c || parser.head().version != Version::Http11) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }

    if (!co_await detail::write_all(stream, h2::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await detail::write_frame(stream, h2::H2FrameType::Settings, 0, 0, {})) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    H2FrameReader<Stream> reader(stream, std::move(initial), options.head_timeout, options.idle_timeout);
    co_return co_await read_h2_stream1(stream, reader, config);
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
    if (method == Method::Head || response.status == 204 || response.status == 304) {
        return {};
    }
    const auto encoding = response.headers.get("content-encoding");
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
    bool exceeded = false;
    std::string out = decoder->write_bounded(response.body, cap, exceeded);
    if (!exceeded) {
        out += decoder->finish_bounded(cap - out.size(), exceeded);
    }
    if (exceeded) {
        return make_error_code(std::errc::message_size);
    }
    if (decoder->failed()) {
        return make_error_code(std::errc::protocol_error);
    }
    response.body = std::move(out);
    response.uncompressed = true;
    response.headers.erase("content-encoding");
    response.headers.erase("content-length");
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
    if (!config.cert_chain_file.empty()) {
        if (auto ec = tls.use_certificate_chain_file(config.cert_chain_file)) {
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

// Whether `url` bypasses the configured proxy. NO_PROXY entries are compared
// verbatim against the host and host:port; "*" bypasses everything. CIDR and
// wildcard matching is deliberately not interpreted (documented limitation).
inline bool proxy_bypassed(const ClientConfig &config, const ParsedUrl &url) {
    if (config.proxy.kind == ProxyKind::None) {
        return true;
    }
    const std::string host_port = url.host + ":" + std::to_string(url.port);
    for (const auto &entry : config.no_proxy) {
        if (entry == "*" || iequals_ci(entry, url.host) || entry == host_port) {
            return true;
        }
    }
    return false;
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
template <ByteStream Stream> capy::task<Error> http_connect_tunnel(Stream &stream, std::string_view authority) {
    std::string request = "CONNECT ";
    request += authority;
    request += " HTTP/1.1\r\nhost: ";
    request += authority;
    request += "\r\n\r\n";
    if (!co_await write_all(stream, request)) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        if (head.size() >= 16 * 1024) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        std::array<char, 512> buffer{};
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        head.append(buffer.data(), n);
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
    if (!co_await write_all(stream, greeting)) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    auto [method_ec, method] = co_await proxy_read_exact(stream, 2);
    if (method_ec || method.size() != 2 || static_cast<unsigned char>(method[0]) != 0x05) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    const auto chosen = static_cast<unsigned char>(method[1]);
    if (chosen == 0x02) {
        std::string auth;
        auth.push_back(0x01);
        auth.push_back(static_cast<char>(proxy.username.size()));
        auth += proxy.username;
        auth.push_back(static_cast<char>(proxy.password.size()));
        auth += proxy.password;
        if (!co_await write_all(stream, auth)) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        auto [auth_ec, reply] = co_await proxy_read_exact(stream, 2);
        if (auth_ec || reply.size() != 2 || static_cast<unsigned char>(reply[1]) != 0x00) {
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
    if (::inet_pton(AF_INET, url.host.c_str(), &v4) == 1) {
        request.push_back(0x01);
        request.append(reinterpret_cast<const char *>(&v4), 4);
    } else {
        request.push_back(0x03);
        request.push_back(static_cast<char>(url.host.size()));
        request += url.host;
    }
    request.push_back(static_cast<char>((url.port >> 8) & 0xFF));
    request.push_back(static_cast<char>(url.port & 0xFF));
    if (!co_await write_all(stream, request)) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    auto [reply_ec, reply] = co_await proxy_read_exact(stream, 4);
    if (reply_ec || reply.size() != 4 || static_cast<unsigned char>(reply[0]) != 0x05 ||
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
        if (len_ec || len.size() != 1) {
            co_return make_client_error(ClientErrc::proxy_error);
        }
        address_len = static_cast<unsigned char>(len[0]);
    } else {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    auto [skip_ec, skipped] = co_await proxy_read_exact(stream, address_len + 2);
    if (skip_ec || skipped.size() != address_len + 2) {
        co_return make_client_error(ClientErrc::proxy_error);
    }
    co_return Error{};
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<WebSocket>>> websocket_handshake(Stream stream, const ParsedUrl &url,
                                                                   Headers headers) {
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
    for (const auto &header : headers.fields()) {
        if (header.first == "host" || header.first == "upgrade" || header.first == "connection" ||
            header.first == "sec-websocket-key" || header.first == "sec-websocket-version") {
            continue;
        }
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    request += "\r\n";
    if (!co_await write_all(stream, request)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::broken_pipe), nullptr};
    }

    h1::H1ResponseParser parser;
    auto state = parser.parse_head();
    while (state == h1::H1ResponseParser::State::NeedMore) {
        if (parser.buffered() >= 64 * 1024) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::message_size), nullptr};
        }
        std::array<char, io_buffer_size> buffer{};
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::connection_reset), nullptr};
        }
        parser.feed(std::string_view(buffer.data(), n));
        state = parser.parse_head();
    }
    if (state == h1::H1ResponseParser::State::Error || parser.head().status != 101) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto accept = parser.head().headers.get("sec-websocket-accept");
    if (!accept.has_value() || *accept != ws_accept_key(key)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::protocol_error), nullptr};
    }

    std::string initial(parser.remainder());
    WsOptions options;
    options.expect_masked = false;
    options.mask_frames = true;
    auto owned = capy::any_stream(std::move(stream));
    co_return Result<std::unique_ptr<WebSocket>>{
        Error{}, std::make_unique<WebSocket>(std::move(owned), options, std::move(initial))};
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<SseStream>>> sse_handshake(Stream stream, const ParsedUrl &url, SseOptions options) {
    std::string request;
    request.reserve(256);
    request += "GET ";
    request += url.path_query;
    request += " HTTP/1.1\r\nhost: ";
    request += url.authority;
    request += "\r\naccept: text/event-stream\r\ncache-control: no-cache\r\n";
    if (!options.last_event_id.empty()) {
        if (contains_invalid_field_value(options.last_event_id)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += "last-event-id: ";
        request += options.last_event_id;
        request += "\r\n";
    }
    for (const auto &header : options.headers.fields()) {
        if (header.first == "host" || header.first == "accept" || header.first == "cache-control" ||
            header.first == "last-event-id") {
            continue;
        }
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    request += "\r\n";
    if (!co_await write_all(stream, request)) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::broken_pipe), nullptr};
    }

    h1::H1ResponseParser parser;
    for (;;) {
        auto state = parser.parse_head();
        while (state == h1::H1ResponseParser::State::NeedMore) {
            if (parser.buffered() >= 64 * 1024) {
                co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::message_size), nullptr};
            }
            std::array<char, io_buffer_size> buffer{};
            auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::connection_reset), nullptr};
            }
            parser.feed(std::string_view(buffer.data(), n));
            state = parser.parse_head();
        }
        if (state == h1::H1ResponseParser::State::Error) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        // 1xx is informational; the event stream is the final head.
        if (parser.head().status >= 200 || parser.head().status == 101) {
            break;
        }
        parser.reset_after_head();
    }
    const auto &head = parser.head();
    if (head.status != 200) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
    }
    const auto content_type = head.headers.get("content-type");
    if (options.require_event_stream &&
        (!content_type.has_value() || content_type->find("text/event-stream") == std::string_view::npos)) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
    }

    SseStream::Mode mode = SseStream::Mode::eof;
    std::uint64_t length = 0;
    if (const auto te = head.headers.get("transfer-encoding"); te.has_value() && chunked(*te)) {
        mode = SseStream::Mode::chunked;
    } else if (const auto cl = head.headers.get("content-length"); cl.has_value()) {
        const auto parsed = parse_int(*cl);
        if (!parsed.has_value() || *parsed < 0) {
            co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
        }
        mode = SseStream::Mode::length;
        length = static_cast<std::uint64_t>(*parsed);
    }

    Headers headers = head.headers;
    std::string initial(parser.remainder());
    auto owned = capy::any_stream(std::move(stream));
    co_return Result<std::unique_ptr<SseStream>>{Error{}, std::make_unique<SseStream>(std::move(owned), mode, length,
                                                                                      head.status, std::move(headers),
                                                                                      std::move(initial))};
}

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
    RequestBuilder &content_type(std::string_view type) { return header("content-type", std::string(type)); }
    RequestBuilder &body(std::string body) {
        m_body = std::move(body);
        return *this;
    }
    RequestBuilder &basic_auth(std::string_view user, std::string_view password) {
        const std::string encoded = base64_encode(std::string(user) + ":" + std::string(password));
        return header("authorization", "Basic " + encoded);
    }
    RequestBuilder &bearer_auth(std::string_view token) {
        return header("authorization", "Bearer " + std::string(token));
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
    // Bounds the wait for the response head and the silence between body
    // chunks. Zero disables the corresponding budget.
    RequestBuilder &timeout(std::chrono::milliseconds head, std::chrono::milliseconds idle = {}) {
        m_options.head_timeout = head;
        m_options.idle_timeout = idle;
        return *this;
    }
    // Opt this GET/HEAD into HTTP/3 0-RTT when a cached ticket exists. Other
    // methods are rejected by send() with std::errc::invalid_argument.
    RequestBuilder &allow_0rtt() {
        m_allow_0rtt = true;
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
    bool m_allow_0rtt = false;
};

class Client {
  public:
    explicit Client(corosio::io_context &context, ClientConfig config = {})
        : m_context(context), m_config(std::move(config)) {}

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;

    RequestBuilder get(std::string url) { return RequestBuilder(*this, Method::Get, std::move(url)); }
    // GET/HEAD that may be sent as HTTP/3 0-RTT when a cached ticket exists.
    RequestBuilder get_0rtt(std::string url) { return RequestBuilder(*this, Method::Get0RTT, std::move(url)); }
    RequestBuilder head_0rtt(std::string url) { return RequestBuilder(*this, Method::Head0RTT, std::move(url)); }
    RequestBuilder post(std::string url) { return RequestBuilder(*this, Method::Post, std::move(url)); }
    RequestBuilder put(std::string url) { return RequestBuilder(*this, Method::Put, std::move(url)); }
    RequestBuilder del(std::string url) { return RequestBuilder(*this, Method::Delete, std::move(url)); }
    RequestBuilder head(std::string url) { return RequestBuilder(*this, Method::Head, std::move(url)); }
    RequestBuilder patch(std::string url) { return RequestBuilder(*this, Method::Patch, std::move(url)); }
    RequestBuilder request(Method method, std::string url) { return RequestBuilder(*this, method, std::move(url)); }

    using WebSocketResult = Result<std::unique_ptr<WebSocket>>;

    capy::task<WebSocketResult> open_websocket(std::string url, Headers headers = {}) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "ws" && parsed->scheme != "wss")) {
            co_return WebSocketResult{make_error_code(std::errc::invalid_argument), nullptr};
        }

        auto [resolve_ec, endpoints] =
            co_await resolve_endpoints(m_context, m_config.resolve, parsed->host, parsed->port);
        if (resolve_ec || endpoints.empty()) {
            co_return WebSocketResult{resolve_ec ? resolve_ec : make_error_code(std::errc::host_unreachable), nullptr};
        }
        corosio::tcp_socket socket(m_context);
        if (auto [connect_ec] = co_await socket.connect(endpoints.front()); connect_ec) {
            co_return WebSocketResult{connect_ec, nullptr};
        }
        if (!parsed->tls) {
            co_return co_await detail::websocket_handshake(std::move(socket), *parsed, std::move(headers));
        }

        if (const auto ec = ensure_tls_context(false)) {
            co_return WebSocketResult{ec, nullptr};
        }
        corosio::openssl_stream tls(std::move(socket), *m_tls_h1);
        tls.set_hostname(parsed->host);
        if (auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::client); handshake_ec) {
            co_return WebSocketResult{handshake_ec, nullptr};
        }
        co_return co_await detail::websocket_handshake(std::move(tls), *parsed, std::move(headers));
    }

    capy::task<Result<ClientResponse>> send(Method method, std::string url, Headers headers, std::string body,
                                            RequestOptions options = {}) {
        // 0-RTT replays the request before the handshake, so only safe methods
        // are accepted (RFC 9114 §9.2.1 / RFC 9110 §9.2.2).
        if (is_0rtt(method)) {
            options.allow_0rtt = true;
        }
        method = wire_method(method);
        if (options.allow_0rtt && method != Method::Get && method != Method::Head) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        if (m_config.request_timeout.count() > 0) {
            auto [ec, response] = co_await corosio::timeout(
                send_impl(method, std::move(url), std::move(headers), std::move(body), options),
                m_config.request_timeout);
            if (ec) {
                co_return Result<ClientResponse>{ec, {}};
            }
            co_return Result<ClientResponse>{Error{}, std::move(response)};
        }
        co_return co_await send_impl(method, std::move(url), std::move(headers), std::move(body), options);
    }

    using SseResult = Result<std::unique_ptr<SseStream>>;

    capy::task<SseResult> open_sse(std::string url, SseOptions options = {}) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
        }

        auto [resolve_ec, endpoints] =
            co_await resolve_endpoints(m_context, m_config.resolve, parsed->host, parsed->port);
        if (resolve_ec || endpoints.empty()) {
            co_return SseResult{resolve_ec ? resolve_ec : make_error_code(std::errc::host_unreachable), nullptr};
        }
        corosio::tcp_socket socket(m_context);
        if (auto [connect_ec] = co_await socket.connect(endpoints.front()); connect_ec) {
            co_return SseResult{connect_ec, nullptr};
        }
        if (!parsed->tls) {
            co_return co_await detail::sse_handshake(std::move(socket), *parsed, std::move(options));
        }

        if (const auto ec = ensure_tls_context(false)) {
            co_return SseResult{ec, nullptr};
        }
        corosio::openssl_stream tls(std::move(socket), *m_tls_h1);
        tls.set_hostname(parsed->host);
        if (auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::client); handshake_ec) {
            co_return SseResult{handshake_ec, nullptr};
        }
        co_return co_await detail::sse_handshake(std::move(tls), *parsed, std::move(options));
    }

    using StreamResult = Result<std::unique_ptr<ClientStream>>;

    capy::task<StreamResult> open_stream(std::string url, StreamOptions options) {
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
        }
        // Go's transport advertises gzip on streaming requests too, even though
        // a streamed response body is handed to the caller as-is.
        if (m_config.auto_decompress && options.method != Method::Head &&
            !options.headers.contains("accept-encoding") && !options.headers.contains("range")) {
            const std::string value = detail::accept_encoding_value(m_config);
            if (!value.empty()) {
                options.headers.add("accept-encoding", value);
            }
        }

        auto [resolve_ec, endpoints] =
            co_await resolve_endpoints(m_context, m_config.resolve, parsed->host, parsed->port);
        if (resolve_ec || endpoints.empty()) {
            co_return StreamResult{resolve_ec ? resolve_ec : make_error_code(std::errc::host_unreachable), nullptr};
        }
        corosio::tcp_socket socket(m_context);
        if (auto [connect_ec] = co_await socket.connect(endpoints.front()); connect_ec) {
            co_return StreamResult{connect_ec, nullptr};
        }
        if (!parsed->tls) {
            co_return co_await detail::stream_handshake(std::move(socket), *parsed, std::move(options));
        }

        if (const auto ec = ensure_tls_context(false)) {
            co_return StreamResult{ec, nullptr};
        }
        corosio::openssl_stream tls(std::move(socket), *m_tls_h1);
        tls.set_hostname(parsed->host);
        if (auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::client); handshake_ec) {
            co_return StreamResult{handshake_ec, nullptr};
        }
        co_return co_await detail::stream_handshake(std::move(tls), *parsed, std::move(options));
    }

    capy::task<StreamResult> open_stream(std::string url, Method method = Method::Get, Headers headers = {}) {
        StreamOptions options;
        options.method = method;
        options.headers = std::move(headers);
        return open_stream(std::move(url), std::move(options));
    }

  private:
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

    static bool same_origin(const detail::ParsedUrl &a, const detail::ParsedUrl &b) {
        return a.tls == b.tls && a.port == b.port && iequals_ci(a.host, b.host);
    }

    capy::task<Result<ClientResponse>> send_impl(Method method, std::string url, Headers headers, std::string body,
                                                 RequestOptions options) {
        // Inject the negotiation header once, for the whole redirect chain, and
        // only remember whether we own the decoding. An explicit
        // Accept-Encoding or a Range request disables both, like Go.
        bool decode_encoding = false;
        if (m_config.auto_decompress && method != Method::Head && !headers.contains("accept-encoding") &&
            !headers.contains("range")) {
            const std::string value = detail::accept_encoding_value(m_config);
            if (!value.empty()) {
                headers.add("accept-encoding", value);
                decode_encoding = true;
            }
        }
        int redirects = 0;
        for (;;) {
            auto parsed = detail::parse_url(url);
            if (!parsed.has_value()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            if (m_config.cookies) {
                headers.erase("cookie");
                const std::string cookie = m_cookies.cookie_header(url);
                if (!cookie.empty()) {
                    headers.add("cookie", cookie);
                }
            }
            ClientResponse response;
            for (int attempt = 0;; ++attempt) {
                auto [ec, attempt_response] = co_await send_once(*parsed, method, headers, body, options);
                if (ec) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                response = std::move(attempt_response);
                const bool retry_status = std::find(m_config.retry_statuses.begin(), m_config.retry_statuses.end(),
                                                    response.status) != m_config.retry_statuses.end();
                if (!retry_status || attempt >= m_config.max_retries) {
                    break;
                }
                std::chrono::milliseconds wait = m_config.retry_initial_backoff;
                if (const auto after = response.headers.get("retry-after"); after.has_value()) {
                    int seconds = 0;
                    const auto [ptr, parse_ec] = std::from_chars(after->data(), after->data() + after->size(), seconds);
                    if (parse_ec == std::errc{} && ptr == after->data() + after->size() && seconds > 0) {
                        wait = std::chrono::seconds(seconds);
                    }
                }
                if (wait.count() > 0) {
                    co_await corosio::delay(wait);
                }
            }
            if (decode_encoding) {
                const std::size_t decoded_cap =
                    options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
                if (const auto ec = detail::decode_response_body(response, method, decoded_cap)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
            }
            if (m_config.cookies) {
                m_cookies.store(url, response.headers);
            }
            const bool redirect_status = response.status == 301 || response.status == 302 || response.status == 303 ||
                                         response.status == 307 || response.status == 308;
            if (!redirect_status || m_config.max_redirects <= 0) {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            const auto location = response.headers.get("location");
            if (!location.has_value()) {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            std::string next_url;
            if (location->find("://") != std::string_view::npos) {
                next_url = std::string(*location);
            } else if (!location->empty() && location->front() == '/') {
                next_url = parsed->scheme + "://" + parsed->authority + std::string(*location);
            } else {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            // Go allows one follow per max_redirects; the next 3xx over the
            // budget is an error, not the last response.
            if (redirects >= m_config.max_redirects) {
                co_return Result<ClientResponse>{make_client_error(ClientErrc::too_many_redirects), {}};
            }
            ++redirects;
            const auto next_parsed = detail::parse_url(next_url);
            if (next_parsed.has_value() && !same_origin(*parsed, *next_parsed)) {
                // RFC 9110 §4.3.1: credentials are scoped to the origin.
                headers.erase("authorization");
                headers.erase("cookie");
                headers.erase("proxy-authorization");
            }
            if (response.status == 303 ||
                ((response.status == 301 || response.status == 302) && method == Method::Post)) {
                method = Method::Get;
                body.clear();
                headers.erase("content-type");
                headers.erase("content-length");
            }
            url = std::move(next_url);
        }
    }

    capy::task<Result<ClientResponse>> send_once(const detail::ParsedUrl &url, Method method, Headers headers,
                                                 const std::string &body, const RequestOptions &options) {
        const auto policy = options.version.value_or(m_config.default_version);
        if (policy == HttpVersionPolicy::Http3) {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
            if (!url.tls) {
                // QUIC carries its own TLS 1.3; there is no plaintext form.
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            h3::H3Request request;
            request.method = method;
            request.path_query = url.path_query;
            request.authority = url.authority;
            request.headers = std::move(headers);
            request.body = body;
            h3::H3ClientConfig h3_config;
            h3_config.verify_peer = m_config.verify_peer;
            h3_config.ca_file = m_config.ca_file;
            h3_config.cert_chain_file = m_config.cert_chain_file;
            h3_config.private_key_file = m_config.private_key_file;
            h3_config.max_header_bytes = m_config.max_header_bytes;
            h3_config.max_body_bytes = options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
            h3_config.max_udp_payload_size = m_config.quic_max_udp_payload_size;
            h3_config.resolve = m_config.resolve;
            h3_config.session_cache = m_h3_sessions;
            h3_config.session_key = "https://" + url.authority;
            h3_config.allow_0rtt = options.allow_0rtt && m_config.h3_enable_0rtt;
            h3_config.timeout =
                options.head_timeout.count() > 0
                    ? options.head_timeout
                    : (m_config.request_timeout.count() > 0 ? m_config.request_timeout : std::chrono::seconds{30});
            auto [h3_ec, h3_response] =
                co_await h3::exchange(m_context, url.host, url.port, std::move(request), std::move(h3_config));
            if (h3_ec) {
                co_return Result<ClientResponse>{h3_ec, {}};
            }
            ClientResponse response;
            response.status = h3_response.status;
            response.version = Version::Http3;
            response.headers = std::move(h3_response.headers);
            response.body = std::move(h3_response.body);
            response.used_0rtt = h3_response.used_0rtt;
            co_return Result<ClientResponse>{Error{}, std::move(response)};
#else
            // This build has no HTTP/3 client.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
#endif
        }
        if (policy == HttpVersionPolicy::Http2Upgrade && url.tls) {
            // h2c is a plaintext-only upgrade; TLS negotiates h2 with ALPN.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }

        corosio::tcp_socket socket(m_context);
        if (!detail::proxy_bypassed(m_config, url)) {
            const bool http_proxy = m_config.proxy.kind == ProxyKind::Http;
            auto [proxy_ec, proxy_endpoints] =
                co_await resolve_endpoints(m_context, m_config.resolve, m_config.proxy.host, m_config.proxy.port);
            if (proxy_ec || proxy_endpoints.empty()) {
                co_return Result<ClientResponse>{make_client_error(ClientErrc::proxy_error), {}};
            }
            if (auto [connect_ec] = co_await socket.connect(proxy_endpoints.front()); connect_ec) {
                co_return Result<ClientResponse>{make_client_error(ClientErrc::proxy_error), {}};
            }
            const auto tunnel_ec = http_proxy ? co_await detail::http_connect_tunnel(socket, url.authority)
                                              : co_await detail::socks5_tunnel(socket, url, m_config.proxy);
            if (tunnel_ec) {
                co_return Result<ClientResponse>{tunnel_ec, {}};
            }
        } else {
            auto [resolve_ec, endpoints] = co_await resolve_endpoints(m_context, m_config.resolve, url.host, url.port);
            if (resolve_ec) {
                co_return Result<ClientResponse>{resolve_ec, {}};
            }
            if (endpoints.empty()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::host_unreachable), {}};
            }
            if (auto [connect_ec] = co_await socket.connect(endpoints.front()); connect_ec) {
                co_return Result<ClientResponse>{connect_ec, {}};
            }
        }

        ClientConfig effective = m_config;
        if (options.max_body_bytes != 0) {
            effective.max_body_bytes = options.max_body_bytes;
        }
        const bool h2 = policy == HttpVersionPolicy::Http2 || (policy == HttpVersionPolicy::Auto && m_config.http2);
        if (!url.tls) {
            if (policy == HttpVersionPolicy::Http2Upgrade) {
                co_return co_await detail::h2c_upgrade_exchange(socket, method, url, std::move(headers), body,
                                                                effective, options);
            }
            if (h2) {
                co_return co_await detail::h2_exchange(socket, method, url, std::move(headers), body, effective,
                                                       options);
            }
            co_return co_await detail::exchange(socket, method, url, std::move(headers), body, m_config, options);
        }

        if (const auto ec = ensure_tls_context(h2)) {
            co_return Result<ClientResponse>{ec, {}};
        }
        auto &tls_context = h2 ? *m_tls_h2 : *m_tls_h1;
        corosio::openssl_stream tls(std::move(socket), tls_context);
        tls.set_hostname(url.host);
        if (auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::client); handshake_ec) {
            co_return Result<ClientResponse>{handshake_ec, {}};
        }
        if (h2 && tls.alpn_protocol() == "h2") {
            co_return co_await detail::h2_exchange(tls, method, url, std::move(headers), body, effective, options);
        }
        co_return co_await detail::exchange(tls, method, url, std::move(headers), body, m_config, options);
    }

    corosio::io_context &m_context;
    ClientConfig m_config;
    CookieJar m_cookies;
    std::unique_ptr<corosio::tls_context> m_tls_h1;
    std::unique_ptr<corosio::tls_context> m_tls_h2;
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
    // Per-Client resumption state; a null pointer in the exchange config makes
    // a request stateless.
    std::shared_ptr<h3::SessionCache> m_h3_sessions{std::make_shared<h3::SessionCache>()};
#endif
};

inline capy::task<Result<ClientResponse>> RequestBuilder::send() {
    m_options.allow_0rtt = is_0rtt(m_method) || m_allow_0rtt;
    return m_client.send(wire_method(m_method), m_url, std::move(m_headers), std::move(m_body), m_options);
}

} // namespace simple_http
