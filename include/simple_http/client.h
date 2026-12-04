#pragma once

// Coroutine-native client: HTTP/1.1, h2c/ALPN h2 and HTTP/3 (Linux builds with
// SIMPLE_HTTP_ENABLE_HTTP3), buffered requests and responses with redirects.
// One connection per request — there is no pool yet.

#include <boost/capy/cond.hpp>
#include <boost/corosio/timeout.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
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
#include <boost/corosio/timeout.hpp>
#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
#include "simple_http/detail/h3_client.h"
#endif

namespace simple_http {

inline constexpr std::size_t io_buffer_size = 8192;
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

inline std::string read_file(std::string_view path) {
    std::ifstream input(std::string(path), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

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
    if (!chunked_body && out.size() > max_bytes) {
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
            if (out.size() > max_bytes) {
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
                    trailer_end = out.find("\r\n", pos);
                }
                const bool empty = trailer_end == pos;
                pos = trailer_end + 2;
                if (empty) {
                    co_return Result<std::string>{Error{}, std::move(decoded)};
                }
            }
        }
        while (out.size() < pos + size + 2) {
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
        if (decoded.size() > max_bytes) {
            co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
        }
        pos += size + 2;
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
capy::task<Result<ClientResponse>> finish_h1_response(Stream &stream, const ParsedResponseHead &head,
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

    const bool is_chunked = response.headers.get("transfer-encoding").has_value() &&
                            detail::chunked(*response.headers.get("transfer-encoding"));
    std::size_t length = 0;
    if (!is_chunked) {
        if (const auto value = response.headers.get("content-length"); value.has_value()) {
            try {
                length = std::stoull(std::string(*value));
            } catch (...) {
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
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
            if (all.size() > config.max_body_bytes) {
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

    H1ResponseParser parser{true};
    // parse_head() is only idempotent while it returns NeedMore; parsing a
    // completed head again re-appends every field. Keep the final state.
    auto state = parser.parse_head();
    const auto head_deadline = std::chrono::steady_clock::now() + options.head_timeout;
    while (state == H1ResponseParser::State::NeedMore) {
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
    if (state == H1ResponseParser::State::Error) {
        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
    }

    ClientConfig effective = config;
    if (options.max_body_bytes != 0) {
        effective.max_body_bytes = options.max_body_bytes;
    }
    co_return co_await detail::finish_h1_response(stream, parser.head(), std::string(parser.remainder()), method,
                                                  effective, options.idle_timeout);
}

template <ByteStream Stream> capy::task<Result<std::string>> read_exact(Stream &stream, std::size_t size) {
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

template <ByteStream Stream>
capy::task<bool> write_frame(Stream &stream, codec::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                             std::string_view payload) {
    std::string frame;
    frame.reserve(codec::kH2FrameHeaderSize + payload.size());
    codec::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                                  flags, id);
    frame.append(payload);
    co_return co_await write_all(stream, frame);
}

// Reads h2 frames from a connection, preferring bytes already buffered (the
// h2c-Upgrade path reads the 101 head first, so the server preface may already
// be in that buffer).
template <ByteStream Stream> class H2FrameReader {
  public:
    H2FrameReader(Stream &stream, std::string initial) : m_stream(stream), m_buf(std::move(initial)) {}

    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_buf.size() < size) {
            std::array<char, io_buffer_size> buffer{};
            auto [ec, n] = co_await m_stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            m_buf.append(buffer.data(), n);
        }
        std::string out = m_buf.substr(0, size);
        m_buf.erase(0, size);
        co_return Result<std::string>{Error{}, std::move(out)};
    }

  private:
    Stream &m_stream;
    std::string m_buf;
};

// Reads the response to stream 1. Used by prior-knowledge h2/h2c and by the
// h2c-Upgrade path (where the request was already sent as HTTP/1.1 and became
// stream 1, so no HEADERS frame is written here).
template <ByteStream Stream, class Reader>
capy::task<Result<ClientResponse>> read_h2_stream1(Stream &stream, Reader &reader, const ClientConfig &config) {
    codec::HpackDecoder decoder;
    ClientResponse response;
    response.version = Version::Http2;
    std::string header_block;
    bool response_headers = false;
    bool headers_done = false;
    for (;;) {
        auto [head_ec, head] = co_await reader.read_exact(codec::kH2FrameHeaderSize);
        if (head_ec) {
            co_return Result<ClientResponse>{head_ec, {}};
        }
        codec::H2FrameHeader frame;
        if (!codec::parse_frame_header(head, frame) || frame.length > max_h2_frame_size) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        auto [payload_ec, payload] = co_await reader.read_exact(frame.length);
        if (payload_ec) {
            co_return Result<ClientResponse>{payload_ec, {}};
        }
        switch (static_cast<codec::H2FrameType>(frame.type)) {
        case codec::H2FrameType::Settings:
            if ((frame.flags & codec::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, codec::H2FrameType::Settings, codec::H2_FLAG_ACK, 0, {});
            }
            break;
        case codec::H2FrameType::Ping:
            if ((frame.flags & codec::H2_FLAG_ACK) == 0) {
                (void)co_await write_frame(stream, codec::H2FrameType::Ping, codec::H2_FLAG_ACK, 0, payload);
            }
            break;
        case codec::H2FrameType::WindowUpdate:
            break;
        case codec::H2FrameType::Headers:
        case codec::H2FrameType::Continuation:
            if (frame.stream_id != 1) {
                break;
            }
            header_block.append(payload);
            if ((frame.flags & codec::H2_FLAG_END_HEADERS) != 0) {
                std::vector<codec::HpackHeader> fields;
                if (!decoder.decode(header_block, fields)) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                }
                header_block.clear();
                if (!headers_done) {
                    for (const auto &field : fields) {
                        if (field.name == ":status") {
                            const auto status = parse_int(field.value);
                            if (!status.has_value()) {
                                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                            }
                            response.status = *status;
                        } else if (!field.name.empty() && field.name.front() != ':') {
                            response.headers.add(field.name, field.value);
                        }
                    }
                    response_headers = true;
                    headers_done = true;
                }
            }
            if (response_headers && (frame.flags & codec::H2_FLAG_END_STREAM) != 0) {
                co_return Result<ClientResponse>{Error{}, std::move(response)};
            }
            break;
        case codec::H2FrameType::Data:
            if (frame.stream_id != 1) {
                break;
            }
            if (response.body.size() + payload.size() > config.max_body_bytes) {
                co_return Result<ClientResponse>{make_error_code(std::errc::message_size), {}};
            }
            response.body.append(payload);
            if (!payload.empty()) {
                std::string increment;
                codec::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
                (void)co_await write_frame(stream, codec::H2FrameType::WindowUpdate, 0, 0, increment);
                (void)co_await write_frame(stream, codec::H2FrameType::WindowUpdate, 0, 1, increment);
            }
            if ((frame.flags & codec::H2_FLAG_END_STREAM) != 0) {
                co_return Result<ClientResponse>{
                    response_headers ? Error{} : make_error_code(std::errc::protocol_error), std::move(response)};
            }
            break;
        case codec::H2FrameType::RstStream:
            if (frame.stream_id == 1) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            break;
        case codec::H2FrameType::Goaway:
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), std::move(response)};
        default:
            break;
        }
    }
}

template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2_exchange(Stream &stream, Method method, const ParsedUrl &url, Headers headers,
                                               const std::string &body, const ClientConfig &config) {
    if (!co_await write_all(stream, codec::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await write_frame(stream, codec::H2FrameType::Settings, 0, 0, {})) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    std::string block;
    codec::hpack_append_literal(block, ":method", to_string(method));
    codec::hpack_append_literal(block, ":path", url.path_query);
    codec::hpack_append_literal(block, ":scheme", url.tls ? "https" : "http");
    codec::hpack_append_literal(block, ":authority", url.authority);
    for (const auto &header : headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == "host" || header.first == "content-length") {
            continue;
        }
        codec::hpack_append_literal(block, header.first, header.second);
    }
    if (!body.empty()) {
        codec::hpack_append_literal(block, "content-length", std::to_string(body.size()));
    }
    std::uint8_t flags = codec::H2_FLAG_END_HEADERS;
    if (body.empty()) {
        flags |= codec::H2_FLAG_END_STREAM;
    }
    if (!co_await write_frame(stream, codec::H2FrameType::Headers, flags, 1, block)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!body.empty() && !co_await write_frame(stream, codec::H2FrameType::Data, codec::H2_FLAG_END_STREAM, 1, body)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }

    H2FrameReader<Stream> reader(stream, {});
    co_return co_await read_h2_stream1(stream, reader, config);
}

// RFC 9113 §3.2 h2c Upgrade: send the request as HTTP/1.1 with `Upgrade: h2c`
// and `HTTP2-Settings`, then either read the ordinary HTTP/1.1 answer (the peer
// ignored Upgrade) or, after 101, continue with the original request as
// HTTP/2 stream 1. No HEADERS frame is sent for stream 1.
template <ByteStream Stream>
capy::task<Result<ClientResponse>> h2c_upgrade_exchange(Stream &stream, Method method, const ParsedUrl &url,
                                                        Headers headers, const std::string &body,
                                                        const ClientConfig &config) {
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

    H1ResponseParser parser{true};
    auto state = parser.parse_head();
    while (state == H1ResponseParser::State::NeedMore) {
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
    if (state == H1ResponseParser::State::Error) {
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

    if (!co_await detail::write_all(stream, codec::kH2ClientPreface)) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    if (!co_await detail::write_frame(stream, codec::H2FrameType::Settings, 0, 0, {})) {
        co_return Result<ClientResponse>{make_error_code(std::errc::broken_pipe), {}};
    }
    H2FrameReader<Stream> reader(stream, std::move(initial));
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
inline Error decode_response_body(ClientResponse &response, Method method) {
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
    std::string out = decoder->write(response.body);
    out += decoder->finish();
    if (decoder->failed()) {
        return make_error_code(std::errc::protocol_error);
    }
    response.body = std::move(out);
    response.uncompressed = true;
    response.headers.erase("content-encoding");
    response.headers.erase("content-length");
    return {};
}

inline void configure_client_tls(corosio::tls_context &tls, const ClientConfig &config) {
    (void)tls.set_verify_mode(config.verify_peer ? corosio::tls_verify_mode::peer : corosio::tls_verify_mode::none);
    if (!config.ca_file.empty()) {
        (void)tls.add_certificate_authority(read_file(config.ca_file));
    }
    if (!config.cert_chain_file.empty()) {
        (void)tls.use_certificate_chain_file(config.cert_chain_file);
    }
    if (!config.private_key_file.empty()) {
        (void)tls.use_private_key_file(config.private_key_file, corosio::tls_file_format::pem);
    }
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

inline bool wants_h2(const ClientConfig &config) {
    return config.default_version == HttpVersionPolicy::Http2 ||
           (config.default_version == HttpVersionPolicy::Auto && config.http2);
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
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    request += "\r\n";
    if (!co_await write_all(stream, request)) {
        co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::broken_pipe), nullptr};
    }

    H1ResponseParser parser;
    auto state = parser.parse_head();
    while (state == H1ResponseParser::State::NeedMore) {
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
    if (state == H1ResponseParser::State::Error || parser.head().status != 101) {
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
        request += "last-event-id: ";
        request += options.last_event_id;
        request += "\r\n";
    }
    for (const auto &header : options.headers.fields()) {
        if (header.first == "host" || header.first == "accept" || header.first == "cache-control" ||
            header.first == "last-event-id") {
            continue;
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

    H1ResponseParser parser;
    auto state = parser.parse_head();
    while (state == H1ResponseParser::State::NeedMore) {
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
    if (state == H1ResponseParser::State::Error) {
        co_return Result<std::unique_ptr<SseStream>>{make_error_code(std::errc::protocol_error), nullptr};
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

        corosio::tls_context tls_context;
        detail::configure_client_tls(tls_context, m_config);
        (void)tls_context.set_alpn({"http/1.1"});
        corosio::openssl_stream tls(std::move(socket), tls_context);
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

        corosio::tls_context tls_context;
        detail::configure_client_tls(tls_context, m_config);
        (void)tls_context.set_alpn({"http/1.1"});
        corosio::openssl_stream tls(std::move(socket), tls_context);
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

        corosio::tls_context tls_context;
        detail::configure_client_tls(tls_context, m_config);
        (void)tls_context.set_alpn({"http/1.1"});
        corosio::openssl_stream tls(std::move(socket), tls_context);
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
                if (const auto ec = detail::decode_response_body(response, method)) {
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

        const bool h2 = policy == HttpVersionPolicy::Http2 || (policy == HttpVersionPolicy::Auto && m_config.http2);
        if (!url.tls) {
            if (policy == HttpVersionPolicy::Http2Upgrade) {
                co_return co_await detail::h2c_upgrade_exchange(socket, method, url, std::move(headers), body,
                                                                m_config);
            }
            if (h2) {
                co_return co_await detail::h2_exchange(socket, method, url, std::move(headers), body, m_config);
            }
            co_return co_await detail::exchange(socket, method, url, std::move(headers), body, m_config, options);
        }

        corosio::tls_context tls_context;
        detail::configure_client_tls(tls_context, m_config);
        if (h2) {
            (void)tls_context.set_alpn({"h2", "http/1.1"});
        } else {
            (void)tls_context.set_alpn({"http/1.1"});
        }
        corosio::openssl_stream tls(std::move(socket), tls_context);
        tls.set_hostname(url.host);
        if (auto [handshake_ec] = co_await tls.handshake(corosio::tls_role::client); handshake_ec) {
            co_return Result<ClientResponse>{handshake_ec, {}};
        }
        if (h2 && tls.alpn_protocol() == "h2") {
            co_return co_await detail::h2_exchange(tls, method, url, std::move(headers), body, m_config);
        }
        co_return co_await detail::exchange(tls, method, url, std::move(headers), body, m_config, options);
    }

    corosio::io_context &m_context;
    ClientConfig m_config;
    CookieJar m_cookies;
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
