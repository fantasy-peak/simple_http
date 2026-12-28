#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/client/config.h"
#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/detail/h1_head_read.h"
#include "simple_http/client/errors.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/chunked_line.h"
#include "simple_http/engine/h1/parser.h"
#include "simple_http/proto/headers.h"

namespace simple_http::detail {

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
capy::task<Error> write_all_counted(Stream &stream, std::string_view bytes, std::size_t &written) {
    while (!bytes.empty()) {
        auto [ec, n] = co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
        if (ec) {
            co_return ec;
        }
        if (n == 0) {
            co_return make_error_code(std::errc::broken_pipe);
        }
        written += n;
        bytes.remove_prefix(n);
    }
    co_return Error{};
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
                                          std::error_code idle_ec = {}, std::size_t max_read = io_buffer_size) {
    std::array<char, io_buffer_size> buffer{};
    const std::size_t want = std::min<std::size_t>(buffer.size(), max_read);
    if (idle_timeout.count() > 0) {
        auto [ec, n] =
            co_await corosio::timeout(stream.read_some(capy::mutable_buffer(buffer.data(), want)), idle_timeout);
        if (ec == capy::cond::timeout) {
            co_return Result<std::size_t>{idle_ec ? idle_ec : make_error_code(std::errc::timed_out), 0};
        }
        if (ec) {
            co_return Result<std::size_t>{ec, 0};
        }
        out.append(buffer.data(), n);
        co_return Result<std::size_t>{Error{}, n};
    }
    auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(buffer.data(), want));
    if (ec) {
        co_return Result<std::size_t>{ec, 0};
    }
    out.append(buffer.data(), n);
    co_return Result<std::size_t>{Error{}, n};
}

inline Error map_body_eof(Error ec) noexcept {
    return ec == capy::cond::eof ? make_error_code(std::errc::connection_reset) : ec;
}

template <ByteStream Stream>
capy::task<Result<std::string>>
read_body(Stream &stream, std::string initial, std::size_t content_length, bool chunked_body, std::size_t max_bytes,
          std::chrono::milliseconds idle_timeout = {}, std::size_t max_trailer_bytes = 0) {
    const auto idle_ec = make_client_error(ClientErrc::body_idle_timeout);
    std::string out = std::move(initial);
    if (!chunked_body) {
        if (out.size() > content_length) {
            // Bytes past Content-Length belong to the next message or are
            // malformed; never silently discard them and reuse the connection.
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        if (max_bytes != 0 && content_length > max_bytes) {
            co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
        }
        while (out.size() < content_length) {
            const std::size_t before = out.size();
            const std::size_t remaining = content_length - out.size();
            auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec, remaining);
            if (read_ec) {
                co_return Result<std::string>{map_body_eof(read_ec), {}};
            }
            if (n == 0 || out.size() == before) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
        }
        co_return Result<std::string>{Error{}, std::move(out)};
    }
    if (max_bytes != 0 && out.size() > max_bytes) {
        co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
    }

    std::string decoded;
    std::size_t pos = 0;
    for (;;) {
        std::size_t line_end = out.find("\r\n", pos);
        while (line_end == std::string::npos) {
            auto [read_ec, n] = co_await read_some(stream, out, idle_timeout, idle_ec);
            if (read_ec) {
                co_return Result<std::string>{map_body_eof(read_ec), {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            if (chunk_line_over_limit(std::string_view{out}.substr(pos), max_chunk_line_bytes)) {
                co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
            }
            line_end = out.find("\r\n", pos);
        }
        if (line_end - pos > max_chunk_line_bytes) {
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        const std::string_view line = std::string_view{out}.substr(pos, line_end - pos);
        std::uint64_t chunk_size = 0;
        if (!parse_chunk_size_line(line, chunk_size)) {
            co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
        }
        const std::size_t size = static_cast<std::size_t>(chunk_size);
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
                        co_return Result<std::string>{map_body_eof(read_ec), {}};
                    }
                    if (n == 0) {
                        co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
                    }
                    trailer_end = out.find("\r\n", pos);
                    if (trailer_end == std::string::npos &&
                        chunk_line_over_limit(std::string_view{out}.substr(pos), max_chunk_line_bytes)) {
                        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (trailer_end - pos > max_chunk_line_bytes) {
                    co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                }
                const bool empty = trailer_end == pos;
                if (!empty) {
                    const std::string_view line{out.data() + pos, trailer_end - pos};
                    const std::size_t colon = line.find(':');
                    if (colon == std::string_view::npos) {
                        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                    }
                    const std::string_view name = line.substr(0, colon);
                    const std::string_view value = trim_ows(line.substr(colon + 1));
                    if (!is_http_token(name) || contains_invalid_field_value(value) ||
                        is_forbidden_trailer_field(name)) {
                        co_return Result<std::string>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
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
                co_return Result<std::string>{map_body_eof(read_ec), {}};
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
        // TE and Trailer are meaningful request fields, not proxy hop-by-hop
        // metadata the client should strip.
        return (is_hop_by_hop_field(name) && name != field::te && name != field::trailer) || name == field::host ||
               name == field::content_length || name == field::transfer_encoding;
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
                                                    bool *reusable = nullptr, Deadline absolute_head_deadline = {},
                                                    std::shared_ptr<detail::ClientObservation> observation = nullptr) {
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
                                         .skip_informational = true,
                                         .observation = observation};
    if (const auto head_ec = co_await read_h1_response_head(stream, parser, head_options)) {
        co_return Result<ClientResponse>{head_ec, {}};
    }

    const std::size_t max_body_bytes = effective_max_body_bytes(config, options);

    const auto &head = parser.head();
    if (observation) {
        // The response head is known now; report it before reading the body so
        // a body timeout still records status/headers_received/first-byte.
        observation->note_response_head(head.status, head.version, head.headers);
    }
    const bool connection_close = header_has_token(head.headers, field::connection, "close");
    const bool connection_keep_alive = header_has_token(head.headers, field::connection, "keep-alive");
    const bool response_keep_alive = head.version == Version::Http11 ? !connection_close : connection_keep_alive;
    bool can_reuse = config.keep_alive && response_keep_alive && head.status != 101;
    const bool no_body = method == Method::Head || head.status == 204 || head.status == 304 || head.status == 101;
    if (!no_body) {
        const auto transfer_encoding = head.headers.get(field::transfer_encoding);
        const bool body_chunked = head.version == Version::Http11 && transfer_encoding.has_value() &&
                                  transfer_encoding_is_chunked(*transfer_encoding);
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
capy::task<Result<ClientResponse>>
exchange(Stream &stream, Method method, const detail::ParsedUrl &url, Headers headers, const std::string &body,
         const ClientConfig &config, const RequestOptions &options = {}, bool *reusable = nullptr,
         std::size_t *bytes_written = nullptr, std::string_view absolute_target = {},
         std::string_view proxy_authorization = {}, std::shared_ptr<detail::ClientObservation> observation = nullptr) {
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
        if (observation) {
            observation->note_wrote_request(build_ec);
        }
        co_return Result<ClientResponse>{build_ec, {}};
    }
    std::size_t written = 0;
    Error write_ec = co_await detail::write_all_counted(stream, request, written);
    if (!write_ec) {
        if (observation) {
            observation->note_wrote_headers();
        }
        if (!body.empty()) {
            write_ec = co_await detail::write_all_counted(stream, body, written);
        }
    }
    if (bytes_written != nullptr) {
        *bytes_written = written;
    }
    if (write_ec) {
        if (observation) {
            observation->note_wrote_request(write_ec);
        }
        co_return Result<ClientResponse>{write_ec, {}};
    }
    if (observation) {
        observation->note_wrote_request(Error{});
    }
    co_return co_await detail::read_h1_response(stream, method, config, options, {}, reusable, {}, observation);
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
            if (m_stream) {
                // Cancel a parked read/write on a cancellable transport; an
                // erased user stream ignores cancel() and relies on its own
                // completion.
                m_stream->cancel();
            }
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
            auto [response_ec, response] =
                co_await read_h1_response(*m_stream, job->method, m_config, job->options, std::move(initial), &reusable,
                                          job->head_deadline, job->observation);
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
                if (const auto write_ec = co_await write_all_counted(*m_stream, request, job->written)) {
                    job->write_finished = true;
                    job->write_done.set();
                    if (job->observation) {
                        job->observation->note_wrote_request(write_ec);
                    }
                    co_await fail_write(job);
                    break;
                }
                if (job->observation) {
                    job->observation->note_wrote_headers();
                }
                if (!job->body.empty()) {
                    if (const auto write_ec = co_await write_all_counted(*m_stream, job->body, job->written)) {
                        job->write_finished = true;
                        job->write_done.set();
                        if (job->observation) {
                            job->observation->note_wrote_request(write_ec);
                        }
                        co_await fail_write(job);
                        break;
                    }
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

} // namespace simple_http::detail
