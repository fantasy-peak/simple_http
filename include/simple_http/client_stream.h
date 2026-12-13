#pragma once

// Client-side HTTP/1.1 streaming exchange: chunked request upload and a
// framed response body that can be read incrementally. The response head is
// read lazily so a handler waiting for the request body cannot deadlock.

#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "simple_http/body.h"
#include "simple_http/client_errors.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/h1_head_read.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/h1_parser.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

// A chunk-size or trailer line is framing, not body; bound it so a peer that
// never sends CRLF cannot grow the read buffer.
inline constexpr std::size_t max_stream_chunk_line_bytes = 8 * 1024;
inline constexpr std::size_t max_stream_trailer_bytes = 64 * 1024;

// True only for a Transfer-Encoding value whose single coding is `chunked`.
// A substring test would accept `xchunked`, and a different final coding means
// this client would otherwise frame the body as EOF-delimited.
inline bool transfer_encoding_is_chunked(std::string_view value) noexcept {
    bool seen = false;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t comma = value.find(',', pos);
        const std::string_view token =
            trim_ows(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
        if (!token.empty()) {
            if (seen || !iequals_ci(token, "chunked")) {
                return false;
            }
            seen = true;
        }
        if (comma == std::string_view::npos) {
            return seen;
        }
        pos = comma + 1;
    }
}

struct StreamHead {
    int status = 0;
    Version version = Version::Http11;
    Headers headers;
};

struct StreamOptions {
    Method method = Method::Get;
    Headers headers;
    // Send `Expect: 100-continue` before the body and wait for the interim
    // response; a final response instead surfaces as expectation_failed.
    // HTTP/2 streams ignore this: 100-continue is an HTTP/1.1 mechanism.
    bool auto_expect_continue = false;
    // Go Transport.ExpectContinueTimeout: wait this long for 100 Continue, then
    // send the body anyway. 0 sends immediately. Ignored unless
    // auto_expect_continue is set.
    std::chrono::milliseconds expect_continue_timeout{1000};
    // Decode a gzip/br body while reading. Client::open_stream enables this
    // only when it injected Accept-Encoding (Go transport semantics).
    bool auto_decompress = false;
    // Whole-stream deadline from the first I/O; 0 disables. This is Go's
    // http.Client.Timeout applied to a streaming body, where the deadline
    // covers body reads as well as the head.
    std::chrono::milliseconds request_timeout{0};
    // Decoded-body cap; 0 leaves it to read_all()'s limit.
    std::size_t max_body_bytes = 0;
    std::size_t max_header_bytes = 64 * 1024;
    // Protocol selection. Unset keeps the historical HTTP/1.1 behavior; Auto
    // negotiates h2 over TLS (when enabled) and falls back to h1; Http2 forces
    // ALPN h2 over TLS and prior knowledge over plaintext.
    std::optional<HttpVersionPolicy> version{};
};

namespace detail {

// Protocol transport behind ClientStream. The HTTP/1.1 implementation is
// ClientStream itself; Client::open_stream installs an HTTP/2 stream instead
// so the public streaming API is version-independent. The HTTP/2 transport
// runs its own read pump, so one read() and one write() may run concurrently
// (Go's client model); the HTTP/1.1 implementation stays sequential.
class StreamingTransport {
  public:
    StreamingTransport() = default;
    virtual ~StreamingTransport() = default;
    StreamingTransport(const StreamingTransport &) = delete;
    StreamingTransport &operator=(const StreamingTransport &) = delete;
    StreamingTransport(StreamingTransport &&) = delete;
    StreamingTransport &operator=(StreamingTransport &&) = delete;

    // Stops any background work and wakes suspended operations. Called by
    // ClientStream/SseStream destruction; idempotent.
    virtual void close() noexcept = 0;
    virtual capy::task<Error> write(std::string_view data) = 0;
    virtual capy::task<Error> finish() = 0;
    virtual capy::task<Error> finish_trailers(Headers fields) = 0;
    virtual capy::task<Error> read_head() = 0;
    // One wire body chunk; `eof` marks the end of the response body.
    virtual capy::task<Result<ReadResult>> read_body() = 0;
    [[nodiscard]] virtual const StreamHead &head() const = 0;
    [[nodiscard]] virtual const Headers &trailers() const = 0;
    [[nodiscard]] virtual bool finished() const = 0;
};

} // namespace detail

class ClientStream {
  public:
    enum class Mode { chunked, length, eof, none };
    // Whether a read failure should be collapsed to connection_reset.
    enum class ReadErrorPolicy { reset, preserve };

    ClientStream(capy::any_stream stream, Method method, bool request_chunked, bool expect_continue = false,
                 bool auto_decompress = false, std::size_t max_body_bytes = 0, std::size_t max_header_bytes = 64 * 1024,
                 std::chrono::milliseconds head_timeout = {},
                 std::chrono::milliseconds expect_continue_timeout = std::chrono::milliseconds{1000},
                 std::chrono::milliseconds request_timeout = {})
        : m_stream(std::move(stream)), m_method(method), m_request_chunked(request_chunked), m_expect(expect_continue),
          m_auto_decompress(auto_decompress), m_max_body_bytes(max_body_bytes), m_max_header_bytes(max_header_bytes),
          m_head_timeout(head_timeout), m_expect_continue_timeout(expect_continue_timeout),
          m_request_deadline(request_timeout.count() > 0 ? std::optional<std::chrono::steady_clock::time_point>(
                                                               std::chrono::steady_clock::now() + request_timeout)
                                                         : std::nullopt) {}

    // The transport-backed stream takes the same decoding/framing settings as
    // the HTTP/1.1 constructor; Client::open_stream fills them from the
    // StreamOptions it negotiated.
    ClientStream(std::shared_ptr<detail::StreamingTransport> transport, Method method, bool auto_decompress = false,
                 std::size_t max_body_bytes = 0, std::size_t max_header_bytes = 64 * 1024)
        : m_transport(std::move(transport)), m_method(method), m_auto_decompress(auto_decompress),
          m_max_body_bytes(max_body_bytes), m_max_header_bytes(max_header_bytes) {}

    ~ClientStream() {
        if (m_transport) {
            m_transport->close();
        }
    }

    ClientStream(const ClientStream &) = delete;
    ClientStream &operator=(const ClientStream &) = delete;
    ClientStream(ClientStream &&) = delete;
    ClientStream &operator=(ClientStream &&) = delete;

    // Valid after read_head() (or the first read()).
    [[nodiscard]] const StreamHead &head() const noexcept { return m_head; }
    [[nodiscard]] int status() const noexcept { return m_head.status; }
    [[nodiscard]] bool finished() const noexcept { return m_done || (m_transport && m_transport->finished()); }
    // Trailing fields received after the chunked body (valid after EOF).
    [[nodiscard]] const Headers &trailers() const noexcept {
        return m_transport ? m_transport->trailers() : m_trailers;
    }

    capy::task<Error> write(std::string_view data) {
        if (m_transport) {
            co_return co_await m_transport->write(data);
        }
        if (!m_request_chunked) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_request_finished) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                co_return ec;
            }
        }
        std::string frame;
        frame.reserve(data.size() + 24);
        append_hex(frame, data.size());
        frame.append("\r\n");
        frame.append(data);
        frame.append("\r\n");
        co_return co_await write_all(frame);
    }

    capy::task<Error> finish() {
        if (m_transport) {
            co_return co_await m_transport->finish();
        }
        if (!m_request_chunked || m_request_finished) {
            co_return Error{};
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                co_return ec;
            }
        }
        m_request_finished = true;
        co_return co_await write_all("0\r\n\r\n");
    }

    // Terminates the chunked request with a trailer section:
    //   0\r\n<name>: <value>\r\n...\r\n
    capy::task<Error> finish_trailers(Headers fields) {
        if (m_transport) {
            co_return co_await m_transport->finish_trailers(std::move(fields));
        }
        if (!m_request_chunked || m_request_finished) {
            co_return Error{};
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                co_return ec;
            }
        }
        m_request_finished = true;
        std::string frame = "0\r\n";
        for (const auto &field : fields.fields()) {
            if (is_forbidden_trailer_field(field.first) || !is_http_token(field.first) ||
                contains_invalid_field_value(field.second)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            frame += field.first;
            frame += ": ";
            frame += field.second;
            frame += "\r\n";
        }
        frame += "\r\n";
        co_return co_await write_all(frame);
    }

    // Parses one response head from the stream, seeding the parser with any
    // bytes left over (e.g. the tail of a 100-continue response).
    // `apply_response_head_timeout` is false while waiting for 100-continue:
    // Go starts ResponseHeaderTimeout only after the request body is written,
    // so it must not cut the ExpectContinueTimeout wait short.
    capy::task<Result<h1::ParsedResponseHead>> read_one_head(ReadErrorPolicy policy = ReadErrorPolicy::reset,
                                                             bool apply_response_head_timeout = true,
                                                             detail::Deadline phase_deadline = {}) {
        // Keep the parser on the object: the expect-continue budget cancels the
        // inner read mid-head, and bytes already consumed must survive so the
        // final head can be resumed instead of parsed from a broken suffix.
        if (!m_head_parser_active) {
            m_head_parser = h1::H1ResponseParser{true};
            if (!m_raw.empty()) {
                m_head_parser.feed(m_raw);
                m_raw.clear();
            }
            m_head_parser_active = true;
        }
        auto &parser = m_head_parser;
        // A phase deadline spans every 1xx head; without one, start a fresh
        // ResponseHeaderTimeout for this call.
        detail::Deadline head_deadline = apply_response_head_timeout ? phase_deadline : detail::Deadline{};
        if (apply_response_head_timeout && !head_deadline.has_value() && m_head_timeout.count() > 0) {
            head_deadline = detail::deadline_after(m_head_timeout);
        }
        bool request_limited = false;
        if (m_request_deadline.has_value()) {
            if (request_expired()) {
                co_return Result<h1::ParsedResponseHead>{make_error_code(std::errc::timed_out), {}};
            }
            if (!head_deadline.has_value() || *m_request_deadline < *head_deadline) {
                head_deadline = m_request_deadline;
                request_limited = true;
            }
        }
        const detail::H1HeadReadOptions head_options{.max_header_bytes = m_max_header_bytes,
                                                     .absolute_deadline = head_deadline,
                                                     .reset_on_read_error = policy == ReadErrorPolicy::reset};
        if (const auto head_ec = co_await detail::read_h1_response_head(*m_stream, parser, head_options)) {
            // A head timeout caused by the whole-stream budget is a request
            // deadline, not the narrower ResponseHeaderTimeout.
            if (head_ec == make_client_error(ClientErrc::response_head_timeout) && m_request_deadline.has_value() &&
                (request_limited || request_expired())) {
                co_return Result<h1::ParsedResponseHead>{make_error_code(std::errc::timed_out), {}};
            }
            co_return Result<h1::ParsedResponseHead>{head_ec, {}};
        }
        h1::ParsedResponseHead head = parser.head();
        m_raw = std::string(parser.remainder());
        m_head_parser_active = false;
        co_return Result<h1::ParsedResponseHead>{Error{}, std::move(head)};
    }

    // Adopts a final response head: records status/headers and the body framing.
    // On success m_head_read is set, so read()/read_head() use it directly.
    Error apply_head(const h1::ParsedResponseHead &head) {
        m_head = StreamHead{head.status, head.version, head.headers};
        const bool no_body = m_method == Method::Head || head.status == 204 || head.status == 304;
        if (no_body) {
            m_mode = Mode::none;
        } else if (head.headers.contains("transfer-encoding")) {
            const auto te = head.headers.get("transfer-encoding");
            // Two framings or a coding this client cannot decode make the body
            // boundary ambiguous; refuse rather than guess.
            if (head.headers.count("transfer-encoding") != 1 || head.headers.contains("content-length") ||
                !te.has_value() || !transfer_encoding_is_chunked(*te)) {
                return make_error_code(std::errc::protocol_error);
            }
            m_mode = Mode::chunked;
        } else if (const auto cl = head.headers.get("content-length"); cl.has_value()) {
            if (head.headers.count("content-length") != 1) {
                return make_error_code(std::errc::protocol_error);
            }
            std::uint64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(cl->data(), cl->data() + cl->size(), parsed);
            if (ec != std::errc{} || ptr != cl->data() + cl->size() ||
                parsed > std::numeric_limits<std::size_t>::max()) {
                return make_error_code(std::errc::protocol_error);
            }
            m_mode = Mode::length;
            m_remaining = parsed;
        } else {
            m_mode = Mode::eof;
        }
        m_head_read = true;
        return configure_decoder(no_body);
    }

    Error configure_decoder(bool no_body) {
        if (!m_auto_decompress || no_body) {
            return Error{};
        }
        if (const auto encoding = m_head.headers.get("content-encoding")) {
            const auto coding = parse_content_coding(*encoding);
            if (coding == ContentCoding::Gzip || coding == ContentCoding::Brotli) {
                m_decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli);
                if (m_decoder) {
                    // Mirror Go's Transport: the body is decoded and the wire
                    // framing fields no longer describe it.
                    m_head.headers.erase("content-encoding");
                    m_head.headers.erase("content-length");
                }
            }
        }
        return Error{};
    }

    // Expect: 100-continue. Sends nothing; reads the interim response. A 100
    // continues the body, any final response is stored for read_head() and
    // reported as expectation_failed.
    capy::task<Error> await_continue() {
        // Go's waitForContinue: with a zero timeout the timer fires at once, so
        // the body is sent without waiting.
        if (m_expect_continue_timeout.count() <= 0) {
            m_continue_done = true;
            co_return Error{};
        }
        const auto deadline = std::chrono::steady_clock::now() + m_expect_continue_timeout;
        for (;;) {
            if (std::chrono::steady_clock::now() >= deadline) {
                m_continue_done = true;
                co_return Error{};
            }
            // Go arms ResponseHeaderTimeout only after the request body is
            // written, so the 100-continue wait is bounded by
            // ExpectContinueTimeout alone. Do not collapse a cancelled read
            // into connection_reset: the outer timeout has to recognize its
            // own cancellation and let the request body go out, exactly like
            // Go's waitForContinue.
            auto [ec, head] = co_await corosio::timeout(
                read_one_head(ReadErrorPolicy::preserve, /*apply_response_head_timeout=*/false), deadline);
            if (ec == capy::cond::timeout) {
                // The peer may still send 100 later; per Go the body is sent
                // anyway and the interim response is ignored.
                m_continue_done = true;
                co_return Error{};
            }
            if (ec) {
                co_return ec;
            }
            if (head.status == 100) {
                m_continue_done = true;
                co_return Error{};
            }
            if (head.status >= 200 || head.status == 101) {
                m_continue_done = true;
                m_request_finished = true;
                if (auto head_ec = apply_head(head)) {
                    co_return head_ec;
                }
                co_return make_client_error(ClientErrc::expectation_failed);
            }
            // Other 1xx (e.g. 103 Early Hints) are informational; keep reading.
        }
    }

    capy::task<Error> read_head() {
        if (m_transport) {
            if (auto ec = co_await m_transport->read_head()) {
                co_return ec;
            }
            m_head = m_transport->head();
            m_head_read = true;
            co_return configure_decoder(m_method == Method::Head || m_head.status == 204 || m_head.status == 304);
        }
        if (m_head_read) {
            co_return Error{};
        }
        // One ResponseHeaderTimeout covers the whole head phase, including any
        // 1xx responses; do not restart it for each informational head.
        const detail::Deadline phase_deadline =
            m_head_timeout.count() > 0 ? detail::deadline_after(m_head_timeout) : detail::Deadline{};
        for (;;) {
            auto [ec, head] = co_await read_one_head(ReadErrorPolicy::reset, true, phase_deadline);
            if (ec) {
                co_return ec;
            }
            // 1xx is informational; the final head follows it. A 100 that the
            // caller explicitly waited for is consumed by await_continue().
            if (head.status >= 200 || head.status == 101) {
                co_return apply_head(head);
            }
        }
    }

    // An empty chunk with eof=false means no body bytes are available yet.
    capy::task<Result<ReadResult>> read() {
        if (!m_head_read) {
            if (auto ec = co_await read_head()) {
                co_return Result<ReadResult>{ec, {}};
            }
        }
        if (m_done) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        auto [ec, chunk] = co_await read_body();
        if (ec) {
            co_return Result<ReadResult>{ec, {}};
        }
        if (chunk.eof) {
            m_done = true;
        }
        if (m_decoder) {
            std::string decoded;
            if (const auto decode_ec = decode_chunk(chunk.data, chunk.eof, decoded)) {
                co_return Result<ReadResult>{decode_ec, {}};
            }
            chunk.data = std::move(decoded);
        }
        if (!chunk.data.empty()) {
            co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(chunk.data))};
        }
        if (m_done) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        co_return Result<ReadResult>{Error{}, ReadResult::chunk({})};
    }

    capy::task<Result<std::string>> read_all(std::size_t max_bytes = 0) {
        std::string out;
        for (;;) {
            auto [ec, result] = co_await read();
            if (ec) {
                co_return Result<std::string>{ec, {}};
            }
            if (result.eof) {
                co_return Result<std::string>{Error{}, std::move(out)};
            }
            if (max_bytes != 0 && (out.size() > max_bytes || result.data.size() > max_bytes - out.size())) {
                co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
            }
            out.append(result.data);
        }
    }

  private:
    struct BodyChunk {
        std::string data;
        bool eof{false};
    };

    Error decode_chunk(std::string_view input, bool eof, std::string &out) {
        const std::size_t cap = m_max_body_bytes;
        const auto remaining = [&]() noexcept {
            return cap == 0 ? std::numeric_limits<std::size_t>::max() : cap - std::min(cap, m_decoded_bytes);
        };
        bool exceeded = false;
        out = m_decoder->write_bounded(input, remaining(), exceeded);
        if (exceeded) {
            return make_error_code(std::errc::message_size);
        }
        m_decoded_bytes += out.size();
        if (m_decoder->failed()) {
            return make_error_code(std::errc::protocol_error);
        }
        if (eof) {
            auto tail = m_decoder->finish_bounded(remaining(), exceeded);
            if (exceeded) {
                return make_error_code(std::errc::message_size);
            }
            m_decoded_bytes += tail.size();
            out += tail;
            if (m_decoder->failed()) {
                return make_error_code(std::errc::protocol_error);
            }
        }
        return Error{};
    }

    static void append_hex(std::string &out, std::size_t size) {
        char digits[32];
        std::size_t count = 0;
        do {
            const unsigned digit = static_cast<unsigned>(size & 0x0FU);
            digits[count++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
            size >>= 4;
        } while (size != 0);
        while (count != 0) {
            out.push_back(digits[--count]);
        }
    }

    [[nodiscard]] bool request_expired() const noexcept {
        return m_request_deadline.has_value() && *m_request_deadline <= std::chrono::steady_clock::now();
    }

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer) {
        if (request_expired()) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        if (!m_request_deadline.has_value()) {
            co_return co_await m_stream->read_some(buffer);
        }
        auto [ec, n] = co_await corosio::timeout(m_stream->read_some(buffer), *m_request_deadline);
        if (ec == capy::cond::timeout) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        co_return std::tuple<Error, std::size_t>{ec, n};
    }

    capy::task<std::tuple<Error, std::size_t>> write_some(capy::const_buffer buffer) {
        if (request_expired()) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        if (!m_request_deadline.has_value()) {
            co_return co_await m_stream->write_some(buffer);
        }
        auto [ec, n] = co_await corosio::timeout(m_stream->write_some(buffer), *m_request_deadline);
        if (ec == capy::cond::timeout) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        co_return std::tuple<Error, std::size_t>{ec, n};
    }

    capy::task<Error> write_all(std::string_view bytes) {
        while (!bytes.empty()) {
            auto [ec, written] = co_await write_some(capy::const_buffer(bytes.data(), bytes.size()));
            if (ec) {
                co_return ec;
            }
            if (written == 0) {
                co_return make_error_code(std::errc::broken_pipe);
            }
            bytes.remove_prefix(written);
        }
        co_return Error{};
    }

    capy::task<Result<BodyChunk>> read_body() {
        if (m_transport) {
            auto [ec, result] = co_await m_transport->read_body();
            if (ec) {
                co_return Result<BodyChunk>{ec, {}};
            }
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(result.data), result.eof}};
        }
        co_return co_await read_h1_body();
    }

    capy::task<Result<BodyChunk>> read_h1_body() {
        switch (m_mode) {
        case Mode::none:
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        case Mode::length:
            co_return co_await read_length();
        case Mode::eof:
            co_return co_await read_until_eof();
        case Mode::chunked:
            co_return co_await read_chunked();
        }
        co_return Result<BodyChunk>{make_error_code(std::errc::invalid_argument), {}};
    }

    capy::task<Result<BodyChunk>> read_length() {
        if (m_remaining == 0) {
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        }
        std::string data;
        if (!m_raw.empty()) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, m_raw.size()));
            data.assign(m_raw, 0, take);
            m_raw.erase(0, take);
            m_remaining -= take;
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), m_remaining == 0}};
        }
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return Result<BodyChunk>{ec ? ec : make_error_code(std::errc::connection_reset), {}};
        }
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, n));
        data.assign(buffer.data(), take);
        if (take < n) {
            m_raw.append(buffer.data() + take, n - take);
        }
        m_remaining -= take;
        co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), m_remaining == 0}};
    }

    capy::task<Result<BodyChunk>> read_until_eof() {
        if (!m_raw.empty()) {
            std::string data = std::move(m_raw);
            m_raw.clear();
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), false}};
        }
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            co_return Result<BodyChunk>{ec, {}};
        }
        if (n == 0) {
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        }
        co_return Result<BodyChunk>{Error{}, BodyChunk{std::string(buffer.data(), n), false}};
    }

    capy::task<Result<BodyChunk>> read_chunked() {
        for (;;) {
            if (m_phase == Phase::size) {
                std::size_t line_end = m_raw.find("\r\n");
                while (line_end == std::string::npos) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{m_io_error.value_or(make_error_code(std::errc::connection_reset)),
                                                    {}};
                    }
                    line_end = m_raw.find("\r\n");
                    if (line_end == std::string::npos && m_raw.size() > max_stream_chunk_line_bytes) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                const std::string_view line{m_raw.data(), line_end};
                const std::string_view size_text = line.substr(0, line.find(';'));
                std::size_t size = 0;
                const auto [ptr, ec] = std::from_chars(size_text.data(), size_text.data() + size_text.size(), size, 16);
                if (ec != std::errc{} || ptr != size_text.data() + size_text.size()) {
                    co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, line_end + 2);
                m_chunk_remaining = size;
                m_phase = size == 0 ? Phase::trailers : Phase::data;
                continue;
            }
            if (m_phase == Phase::data) {
                if (m_chunk_remaining == 0) {
                    m_phase = Phase::data_crlf;
                    continue;
                }
                if (m_raw.empty() && !co_await fill_raw()) {
                    co_return Result<BodyChunk>{m_io_error.value_or(make_error_code(std::errc::connection_reset)), {}};
                }
                const std::size_t take =
                    static_cast<std::size_t>(std::min<std::uint64_t>(m_chunk_remaining, m_raw.size()));
                std::string data = m_raw.substr(0, take);
                m_raw.erase(0, take);
                m_chunk_remaining -= take;
                co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), false}};
            }
            if (m_phase == Phase::data_crlf) {
                while (m_raw.size() < 2) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{m_io_error.value_or(make_error_code(std::errc::connection_reset)),
                                                    {}};
                    }
                }
                if (m_raw[0] != '\r' || m_raw[1] != '\n') {
                    co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, 2);
                m_phase = Phase::size;
                continue;
            }
            for (;;) {
                std::size_t line_end = m_raw.find("\r\n");
                while (line_end == std::string::npos) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{m_io_error.value_or(make_error_code(std::errc::connection_reset)),
                                                    {}};
                    }
                    line_end = m_raw.find("\r\n");
                    if (line_end == std::string::npos && m_raw.size() > max_stream_chunk_line_bytes) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                const bool empty = line_end == 0;
                if (!empty) {
                    m_trailer_bytes += line_end + 2;
                    if (m_trailer_bytes > max_stream_trailer_bytes) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::message_size), {}};
                    }
                    const std::string_view line{m_raw.data(), line_end};
                    const std::size_t colon = line.find(':');
                    if (colon == std::string_view::npos) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    const std::string_view name = line.substr(0, colon);
                    const std::string_view value = trim_ows(line.substr(colon + 1));
                    if (!is_http_token(name) || contains_invalid_field_value(value)) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    m_trailers.add(std::string{name}, std::string{value});
                }
                m_raw.erase(0, line_end + 2);
                if (empty) {
                    co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
                }
            }
        }
    }

    capy::task<bool> fill_raw() {
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            if (ec) {
                m_io_error = ec;
            }
            co_return false;
        }
        m_raw.append(buffer.data(), n);
        co_return true;
    }

    enum class Phase { size, data, data_crlf, trailers };

    std::optional<capy::any_stream> m_stream;
    std::shared_ptr<detail::StreamingTransport> m_transport;
    Method m_method = Method::Get;
    StreamHead m_head;
    Mode m_mode = Mode::none;
    std::uint64_t m_remaining = 0;
    std::uint64_t m_chunk_remaining = 0;
    Phase m_phase = Phase::size;
    bool m_request_chunked = true;
    bool m_request_finished = false;
    bool m_head_read = false;
    bool m_done = false;
    bool m_expect = false;
    bool m_continue_done = false;
    Headers m_trailers;
    std::size_t m_trailer_bytes = 0;
    bool m_auto_decompress = false;
    std::size_t m_max_body_bytes = 0;
    std::size_t m_max_header_bytes = 64 * 1024;
    std::chrono::milliseconds m_head_timeout{0};
    std::chrono::milliseconds m_expect_continue_timeout{1000};
    detail::Deadline m_request_deadline;
    std::optional<Error> m_io_error;
    std::size_t m_decoded_bytes = 0;
    std::unique_ptr<ContentDecoder> m_decoder;
    std::string m_raw;
    h1::H1ResponseParser m_head_parser{true};
    bool m_head_parser_active = false;
};

namespace detail {

template <ByteStream Stream> capy::task<bool> cs_write_all(Stream &stream, std::string_view bytes) {
    co_return !static_cast<bool>(co_await stream_write_all(stream, bytes));
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<ClientStream>>>
stream_handshake(Stream stream, const ParsedUrl &url, StreamOptions options, std::string_view absolute_target = {},
                 std::string_view proxy_authorization = {}, std::chrono::milliseconds head_timeout = {}) {
    std::string request;
    request.reserve(256);
    request += to_string(options.method);
    request += ' ';
    request += absolute_target.empty() ? url.path_query : absolute_target;
    request += " HTTP/1.1\r\nhost: ";
    request += url.authority;
    request += "\r\n";
    for (const auto &header : options.headers.fields()) {
        if (is_hop_by_hop_field(header.first) || header.first == "host" || header.first == "content-length" ||
            header.first == "transfer-encoding" || header.first == "expect") {
            continue;
        }
        if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::invalid_argument), nullptr};
        }
        request += header.first;
        request += ": ";
        request += header.second;
        request += "\r\n";
    }
    if (!proxy_authorization.empty()) {
        request += "proxy-authorization: ";
        request += proxy_authorization;
        request += "\r\n";
    }
    if (options.auto_expect_continue) {
        request += "expect: 100-continue\r\n";
    }
    request += "transfer-encoding: chunked\r\n\r\n";
    // The whole-stream budget starts at the first I/O: bound the request-head
    // write here, then hand the remaining budget to the stream so head/body
    // reads share one absolute deadline.
    const Deadline request_deadline =
        options.request_timeout.count() > 0 ? deadline_after(options.request_timeout) : Deadline{};
    if (request_deadline.has_value()) {
        if (expired(request_deadline)) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        auto [ec, written] = co_await corosio::timeout(
            capy::write(stream, capy::const_buffer(request.data(), request.size())), *request_deadline);
        (void)written;
        if (ec == capy::cond::timeout) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
        if (ec) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::broken_pipe), nullptr};
        }
    } else if (!co_await cs_write_all(stream, request)) {
        co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::broken_pipe), nullptr};
    }

    auto body_request_timeout = options.request_timeout;
    if (request_deadline.has_value()) {
        body_request_timeout = remaining_budget(request_deadline);
        if (body_request_timeout.count() <= 0) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
    }

    auto owned = capy::any_stream(std::move(stream));
    co_return Result<std::unique_ptr<ClientStream>>{
        Error{},
        std::make_unique<ClientStream>(std::move(owned), options.method, true, options.auto_expect_continue,
                                       options.auto_decompress, options.max_body_bytes, options.max_header_bytes,
                                       head_timeout, options.expect_continue_timeout, body_request_timeout)};
}

} // namespace detail
} // namespace simple_http
