#pragma once

// Client-side HTTP/1.1 streaming exchange: chunked request upload and a
// framed response body that can be read incrementally. The response head is
// read lazily so a handler waiting for the request body cannot deadlock.

#include "simple_http/client/byte_stream.h"
#include <boost/capy/io/write.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/detail/h1_body_reader.h"
#include "simple_http/client/detail/h1_head_read.h"
#include "simple_http/client/errors.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_version.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_cancel.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/encoding/content_encoding.h"
#include "simple_http/engine/h1/parser.h"
#include "simple_http/http/body.h"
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
    // Raw wire method token; empty uses to_string(method).
    std::string method_token;
    // Explicit Host header override (HTTP/1.1 request line / h2 :authority).
    std::string host_header;
    // Non-empty requests an HTTP/2 extended CONNECT (:method CONNECT with
    // :protocol) carrying this protocol token (e.g. "websocket").
    std::string connect_protocol;
    Headers headers;
    // Whether this request carries a body. false omits chunked framing
    // entirely (GET/HEAD) so the exchange can be reused immediately.
    bool request_has_body = true;
    // Forward `TE: trailers` (the only request TE coding allowed in h2).
    bool te_trailers = false;
    // Known request body length. When set with request_has_body, HTTP/1.1
    // sends Content-Length instead of chunked and write() emits raw bytes.
    std::optional<std::size_t> request_content_length;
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
    // Per-read body inactivity budget; 0 disables. Applies after the response
    // head so a long-lived body (SSE) must raise or disable it explicitly.
    std::chrono::milliseconds body_idle_timeout{0};
    std::size_t max_header_bytes = 64 * 1024;
    // Protocol selection. Unset keeps the historical HTTP/1.1 behavior; Auto
    // negotiates h2 over TLS (when enabled) and falls back to h1; Http2 forces
    // ALPN h2 over TLS and prior knowledge over plaintext.
    std::optional<HttpVersionPolicy> version{};
    // Explicit request-scoped context for observers.
    std::shared_ptr<void> user_context;
    // Explicit cancellation token bound to the open/handshake phase and the
    // returned stream; absolute deadline caps the whole stream lifetime.
    CancelToken cancel_token;
    Deadline deadline;
};

namespace detail {

// Returns a finished HTTP/1.1 streaming connection to its owner. `reusable`
// is true only when both the request and a self-delimited response completed
// cleanly and the peer did not close the connection.
class H1StreamLease {
  public:
    H1StreamLease() = default;
    virtual ~H1StreamLease() = default;
    H1StreamLease(const H1StreamLease &) = delete;
    H1StreamLease &operator=(const H1StreamLease &) = delete;
    H1StreamLease(H1StreamLease &&) = delete;
    H1StreamLease &operator=(H1StreamLease &&) = delete;

    virtual void release(ClientByteStream stream, bool reusable) noexcept = 0;
};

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
    using InformationalHandler = std::function<capy::task<Error>(int, Headers)>;
    virtual void set_informational_handler(InformationalHandler handler) { (void)handler; }
    [[nodiscard]] virtual const StreamHead &head() const = 0;
    [[nodiscard]] virtual const Headers &trailers() const = 0;
    [[nodiscard]] virtual bool finished() const = 0;
};

} // namespace detail

class ClientStream {
  public:
    using Mode = detail::H1BodyReader::Mode;
    // Whether a read failure should be collapsed to connection_reset.
    enum class ReadErrorPolicy { reset, preserve };

    ClientStream(ClientByteStream stream, Method method, bool request_chunked, bool expect_continue = false,
                 bool auto_decompress = false, std::size_t max_body_bytes = 0, std::size_t max_header_bytes = 64 * 1024,
                 std::chrono::milliseconds head_timeout = {},
                 std::chrono::milliseconds expect_continue_timeout = std::chrono::milliseconds{1000},
                 std::chrono::milliseconds request_timeout = {}, std::shared_ptr<detail::H1StreamLease> lease = nullptr,
                 std::shared_ptr<detail::ClientObservation> observation = nullptr, bool request_has_body = true,
                 std::optional<std::size_t> request_content_length = std::nullopt,
                 std::chrono::milliseconds body_idle_timeout = {}, Deadline request_deadline = {},
                 bool head_timeout_is_request_cap = false)
        : m_stream(std::move(stream)), m_lease(std::move(lease)), m_observation(std::move(observation)),
          m_method(method), m_request_chunked(request_chunked), m_request_has_body(request_has_body),
          m_request_length(request_content_length), m_expect(expect_continue), m_auto_decompress(auto_decompress),
          m_max_body_bytes(max_body_bytes), m_max_header_bytes(max_header_bytes), m_head_timeout(head_timeout),
          m_head_timeout_is_request_cap(head_timeout_is_request_cap),
          m_expect_continue_timeout(expect_continue_timeout),
          m_request_deadline(request_deadline.has_value() ? request_deadline : detail::deadline_after(request_timeout)),
          m_body_idle_timeout(body_idle_timeout) {
        if (!m_request_has_body) {
            m_request_finished = true;
            m_request_complete = true;
        } else if (m_request_length.has_value()) {
            m_request_remaining = *m_request_length;
        }
    }

    // The transport-backed stream takes the same decoding/framing settings as
    // the HTTP/1.1 constructor; Client::open_stream fills them from the
    // StreamOptions it negotiated.
    ClientStream(std::shared_ptr<detail::StreamingTransport> transport, Method method, bool auto_decompress = false,
                 std::size_t max_body_bytes = 0, std::size_t max_header_bytes = 64 * 1024,
                 std::shared_ptr<detail::ClientObservation> observation = nullptr,
                 std::chrono::milliseconds body_idle_timeout = {})
        : m_transport(std::move(transport)), m_observation(std::move(observation)), m_method(method),
          m_auto_decompress(auto_decompress), m_max_body_bytes(max_body_bytes), m_max_header_bytes(max_header_bytes),
          m_body_idle_timeout(body_idle_timeout) {}

    ~ClientStream() {
        m_cancel_binding.clear();
        finish_observation();
        if (m_transport) {
            m_transport->close();
        } else if (m_lease && m_stream) {
            auto stream = std::move(*m_stream);
            m_stream.reset();
            m_lease->release(std::move(stream), reusable());
        }
    }

    ClientStream(const ClientStream &) = delete;
    ClientStream &operator=(const ClientStream &) = delete;
    ClientStream(ClientStream &&) = delete;
    ClientStream &operator=(ClientStream &&) = delete;

    // Informational (1xx) heads are forwarded here while waiting for the
    // final response head. The handler runs on the stream's executor.
    // Keeps a shared lifetime guard (for example a connection-budget permit)
    // until after the underlying stream has been closed on destruction.
    void hold_resource(std::shared_ptr<void> resource) noexcept { m_resource_guard = std::move(resource); }

    void set_informational_handler(std::function<capy::task<Error>(int, Headers)> handler) {
        if (m_transport) {
            m_transport->set_informational_handler(std::move(handler));
        } else {
            m_on_informational = std::move(handler);
        }
    }

    // Valid after read_head() (or the first read()).
    [[nodiscard]] const StreamHead &head() const noexcept { return m_head; }
    [[nodiscard]] int status() const noexcept { return m_head.status; }
    [[nodiscard]] bool finished() const noexcept { return m_done || (m_transport && m_transport->finished()); }
    // Trailing fields received after the chunked body (valid after EOF).
    [[nodiscard]] const Headers &trailers() const noexcept {
        return m_transport ? m_transport->trailers() : m_trailers;
    }

    // Abort the exchange, waking any parked read/write and releasing the
    // underlying stream. Idempotent; subsequent reads/writes report
    // operation_canceled.
    void cancel() noexcept { cancel_with_reason(CancelReason::CallerCanceled); }

    // Bind a CancelToken to cancel() for the lifetime of this stream.
    void bind_cancel_token(const CancelToken &token, corosio::io_context &io) {
        m_cancel_binding.bind(token, io, [this, token] {
            cancel_with_reason(token.cause() == CancelReason::None ? CancelReason::CallerCanceled : token.cause());
        });
    }

    capy::task<Error> write(std::string_view data) {
        if (m_cancelled) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_transport) {
            Error ec = co_await m_transport->write(data);
            if (ec) {
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
            } else if (!data.empty()) {
                note_request_bytes(data.size());
            }
            co_return ec;
        }
        if (m_request_error) {
            co_return m_request_error;
        }
        if (m_request_refused || m_request_finished) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (data.empty()) {
            co_return Error{};
        }
        if (!m_request_has_body) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
                co_return ec;
            }
        }
        if (!m_request_chunked) {
            // Fixed-length body: raw bytes, bounded by the declared length.
            if (m_request_remaining < data.size()) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            Error raw_ec = co_await write_all(data);
            if (raw_ec && m_cancelled) {
                raw_ec = make_error_code(std::errc::operation_canceled);
            }
            if (const Error ec = raw_ec) {
                m_request_error = ec;
                finish_observation(ec);
                co_return ec;
            }
            m_request_remaining -= data.size();
            note_request_bytes(data.size());
            co_return Error{};
        }
        std::string frame;
        frame.reserve(data.size() + 24);
        append_hex(frame, data.size());
        frame.append("\r\n");
        frame.append(data);
        frame.append("\r\n");
        Error ec = co_await write_all(frame);
        if (ec) {
            if (m_cancelled) {
                ec = make_error_code(std::errc::operation_canceled);
            }
            m_request_error = ec;
            finish_observation(ec);
        } else {
            note_request_bytes(data.size());
        }
        co_return ec;
    }

    capy::task<Error> finish() {
        if (m_cancelled) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_transport) {
            Error ec = co_await m_transport->finish();
            if (ec && m_cancelled) {
                ec = make_error_code(std::errc::operation_canceled);
            }
            if (ec) {
                finish_observation(ec);
            }
            co_return ec;
        }
        if (m_request_error) {
            co_return m_request_error;
        }
        if (m_request_refused) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_request_finished) {
            co_return Error{};
        }
        if (!m_request_has_body) {
            m_request_finished = true;
            m_request_complete = true;
            if (m_observation) {
                m_observation->note_wrote_request(Error{});
            }
            maybe_release_lease();
            co_return Error{};
        }
        if (!m_request_chunked) {
            if (m_request_remaining != 0) {
                m_request_error = make_error_code(std::errc::message_size);
                finish_observation(m_request_error);
                co_return m_request_error;
            }
            m_request_finished = true;
            m_request_complete = true;
            if (m_observation) {
                m_observation->note_wrote_request(Error{});
            }
            maybe_release_lease();
            co_return Error{};
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
                co_return ec;
            }
        }
        const Error ec = co_await write_all("0\r\n\r\n");
        if (ec) {
            const Error final_ec = m_cancelled ? make_error_code(std::errc::operation_canceled) : ec;
            m_request_error = final_ec;
            finish_observation(final_ec);
            co_return final_ec;
        }
        m_request_finished = true;
        m_request_complete = true;
        if (m_observation) {
            m_observation->note_wrote_request(Error{});
        }
        maybe_release_lease();
        co_return Error{};
    }

    // Terminates the chunked request with a trailer section:
    //   0\r\n<name>: <value>\r\n...\r\n
    capy::task<Error> finish_trailers(Headers fields) {
        if (m_cancelled) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_transport) {
            Error ec = co_await m_transport->finish_trailers(std::move(fields));
            if (ec && m_cancelled) {
                ec = make_error_code(std::errc::operation_canceled);
            }
            if (ec) {
                finish_observation(ec);
            }
            co_return ec;
        }
        if (m_request_error) {
            co_return m_request_error;
        }
        if (m_request_refused) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_request_finished) {
            co_return Error{};
        }
        if (!m_request_chunked) {
            if (fields.empty()) {
                co_return co_await finish();
            }
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_expect && !m_continue_done) {
            if (auto ec = co_await await_continue()) {
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
                co_return ec;
            }
        }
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
        const Error ec = co_await write_all(frame);
        if (ec) {
            const Error final_ec = m_cancelled ? make_error_code(std::errc::operation_canceled) : ec;
            m_request_error = final_ec;
            finish_observation(final_ec);
            co_return final_ec;
        }
        m_request_finished = true;
        m_request_complete = true;
        if (m_observation) {
            m_observation->note_wrote_request(Error{});
        }
        maybe_release_lease();
        co_return Error{};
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
                                                     .reset_on_read_error = policy == ReadErrorPolicy::reset,
                                                     .observation = m_observation};
        if (const auto head_ec = co_await detail::read_h1_response_head(*m_stream, parser, head_options)) {
            // A head timeout caused by the whole-request budget is a request
            // deadline, not the narrower ResponseHeaderTimeout.
            if (head_ec == make_client_error(ClientErrc::response_head_timeout) &&
                (m_head_timeout_is_request_cap ||
                 (m_request_deadline.has_value() && (request_limited || request_expired())))) {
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
        if (head.status == 101) {
            // A protocol switch cannot be represented by ClientStream; keep
            // the upgraded connection out of the idle pool.
            return make_error_code(std::errc::protocol_error);
        }
        m_head = StreamHead{head.status, head.version, head.headers};
        const bool no_body = m_method == Method::Head || head.status == 204 || head.status == 304 ||
                             (head.status >= 100 && head.status < 200);
        Mode mode = Mode::eof;
        std::uint64_t length = 0;
        if (no_body) {
            mode = Mode::none;
        } else if (head.version == Version::Http11 && head.headers.contains(field::transfer_encoding)) {
            const auto te = head.headers.get(field::transfer_encoding);
            // Two framings or a coding this client cannot decode make the body
            // boundary ambiguous; refuse rather than guess.
            if (head.headers.count(field::transfer_encoding) != 1 || head.headers.contains(field::content_length) ||
                !te.has_value() || !transfer_encoding_is_chunked(*te)) {
                return make_error_code(std::errc::protocol_error);
            }
            mode = Mode::chunked;
        } else if (const auto cl = head.headers.get(field::content_length); cl.has_value()) {
            if (head.headers.count(field::content_length) != 1) {
                return make_error_code(std::errc::protocol_error);
            }
            std::uint64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(cl->data(), cl->data() + cl->size(), parsed);
            if (ec != std::errc{} || ptr != cl->data() + cl->size() ||
                parsed > std::numeric_limits<std::size_t>::max()) {
                return make_error_code(std::errc::protocol_error);
            }
            mode = Mode::length;
            length = parsed;
        }
        m_self_delimited = mode != Mode::eof;
        const bool connection_close = header_has_token(m_head.headers, field::connection, "close");
        const bool connection_keep_alive = header_has_token(m_head.headers, field::connection, "keep-alive");
        m_response_keep_alive = m_head.version == Version::Http11 ? !connection_close : connection_keep_alive;
        m_body.configure(mode, length, std::move(m_raw));
        m_raw.clear();
        m_head_read = true;
        const bool request_body_on_wire =
            m_request_complete || !m_request_has_body || (!m_request_chunked && m_request_remaining == 0);
        if (!request_body_on_wire) {
            // A final response arrived before the request body was finished
            // (early rejection, or the peer answered instead of 100). The
            // request body can no longer be written and the connection is
            // not reusable even if the caller later finishes the stream.
            m_request_finished = true;
            m_request_refused = true;
        }
        return configure_decoder(no_body);
    }

    Error configure_decoder(bool no_body) {
        if (!m_auto_decompress || no_body) {
            return Error{};
        }
        if (m_head.headers.count(field::content_encoding) != 1) {
            // Duplicate Content-Encoding is a stacked/malformed representation;
            // decode nothing rather than decoding one layer and stripping all.
            return Error{};
        }
        if (const auto encoding = m_head.headers.get(field::content_encoding)) {
            const auto coding = parse_content_coding(*encoding);
            if (coding == ContentCoding::Gzip || coding == ContentCoding::Brotli) {
                m_decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli);
                if (m_decoder) {
                    // Mirror Go's Transport: the body is decoded and the wire
                    // framing fields no longer describe it.
                    m_head.headers.erase(field::content_encoding);
                    m_head.headers.erase(field::content_length);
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
        const detail::Deadline deadline = detail::deadline_after(m_expect_continue_timeout);
        for (;;) {
            if (!deadline.has_value() || std::chrono::steady_clock::now() >= *deadline) {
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
                read_one_head(ReadErrorPolicy::preserve, /*apply_response_head_timeout=*/false), *deadline);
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
                    finish_observation(head_ec);
                    co_return head_ec;
                }
                note_head_observation();
                finish_observation(make_client_error(ClientErrc::expectation_failed));
                co_return make_client_error(ClientErrc::expectation_failed);
            }
            // Other 1xx (e.g. 103 Early Hints) are informational; keep reading.
        }
    }

    capy::task<Error> read_head() {
        if (m_cancelled) {
            finish_observation(make_error_code(std::errc::operation_canceled));
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_transport) {
            if (auto ec = co_await m_transport->read_head()) {
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
                co_return ec;
            }
            m_head = m_transport->head();
            m_head_read = true;
            if (const auto ec =
                    configure_decoder(m_method == Method::Head || m_head.status == 204 || m_head.status == 304)) {
                finish_observation(ec);
                co_return ec;
            }
            note_head_observation();
            co_return Error{};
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
                if (m_cancelled) {
                    ec = make_error_code(std::errc::operation_canceled);
                }
                finish_observation(ec);
                co_return ec;
            }
            // 1xx is informational; the final head follows it. A 100 that the
            // caller explicitly waited for is consumed by await_continue().
            if (head.status >= 200 || head.status == 101) {
                if (const auto head_ec = apply_head(head)) {
                    finish_observation(head_ec);
                    co_return head_ec;
                }
                note_head_observation();
                co_return Error{};
            }
            if (m_on_informational) {
                if (const Error cb_ec = co_await m_on_informational(head.status, head.headers)) {
                    finish_observation(cb_ec);
                    co_return cb_ec;
                }
            }
        }
    }

    // An empty chunk with eof=false means no body bytes are available yet.
    capy::task<Result<ReadResult>> read() {
        if (m_cancelled) {
            finish_observation(make_error_code(std::errc::operation_canceled));
            co_return Result<ReadResult>{make_error_code(std::errc::operation_canceled), {}};
        }
        if (!m_head_read) {
            if (auto ec = co_await read_head()) {
                co_return Result<ReadResult>{ec, {}};
            }
        }
        if (m_terminal_error) {
            co_return Result<ReadResult>{m_terminal_error, {}};
        }
        if (m_done) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        auto [ec, chunk] = co_await read_body();
        if (ec) {
            if (m_cancelled) {
                ec = make_error_code(std::errc::operation_canceled);
            }
            m_failed = true;
            m_done = true;
            m_terminal_error = ec;
            finish_observation(ec);
            co_return Result<ReadResult>{ec, {}};
        }
        if (chunk.eof) {
            m_done = true;
        }
        if (m_decoder) {
            std::string decoded;
            if (const auto decode_ec = decode_chunk(chunk.data, chunk.eof, decoded)) {
                m_failed = true;
                m_done = true;
                m_terminal_error = decode_ec;
                finish_observation(decode_ec);
                co_return Result<ReadResult>{decode_ec, {}};
            }
            chunk.data = std::move(decoded);
        } else if (m_max_body_bytes != 0 && !chunk.data.empty()) {
            if (m_decoded_bytes > m_max_body_bytes || chunk.data.size() > m_max_body_bytes - m_decoded_bytes) {
                m_failed = true;
                m_done = true;
                const auto size_ec = make_error_code(std::errc::message_size);
                m_terminal_error = size_ec;
                finish_observation(size_ec);
                co_return Result<ReadResult>{size_ec, {}};
            }
            m_decoded_bytes += chunk.data.size();
        }
        if (!chunk.data.empty()) {
            note_response_bytes(chunk.data.size());
        }
        if (m_done) {
            maybe_release_lease();
            finish_observation(Error{}, true);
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
        if (max_bytes != 0 && (m_max_body_bytes == 0 || max_bytes < m_max_body_bytes)) {
            m_max_body_bytes = max_bytes;
        }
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
                m_failed = true;
                m_done = true;
                const auto size_ec = make_error_code(std::errc::message_size);
                m_terminal_error = size_ec;
                finish_observation(size_ec);
                co_return Result<std::string>{size_ec, {}};
            }
            out.append(result.data);
        }
    }

  private:
    friend class detail::H1BodyReader;

    using BodyChunk = detail::H1BodyReader::Chunk;

    Error decode_chunk(std::string_view input, bool eof, std::string &out) {
        const std::size_t cap = m_max_body_bytes;
        const auto remaining = [&]() noexcept {
            return cap == 0 ? std::numeric_limits<std::size_t>::max() : cap - std::min(cap, m_decoded_bytes);
        };
        auto decoded = m_decoder->write_bounded(input, remaining());
        out = std::move(decoded.data);
        if (decoded.limit_exceeded) {
            return make_error_code(std::errc::message_size);
        }
        m_decoded_bytes += out.size();
        if (m_decoder->failed()) {
            return make_error_code(std::errc::protocol_error);
        }
        if (eof) {
            auto tail = m_decoder->finish_bounded(remaining());
            if (tail.limit_exceeded) {
                return make_error_code(std::errc::message_size);
            }
            m_decoded_bytes += tail.data.size();
            out += tail.data;
            if (m_decoder->failed()) {
                return make_error_code(std::errc::protocol_error);
            }
        }
        return Error{};
    }

    void note_head_observation() {
        if (m_observation) {
            m_observation->note_response_head(m_head.status, m_head.version, m_head.headers);
        }
    }

    void note_request_bytes(std::size_t n) {
        if (m_observation) {
            m_observation->note_request_body_write(n);
        }
    }

    void note_response_bytes(std::size_t n) {
        if (m_observation) {
            m_observation->note_response_body_read(n);
        }
    }

    void cancel_with_reason(CancelReason reason) noexcept {
        if (m_cancelled) {
            return;
        }
        m_cancelled = true;
        m_cancel_reason = reason == CancelReason::None ? CancelReason::CallerCanceled : reason;
        m_failed = true;
        m_done = true;
        finish_observation(make_error_code(std::errc::operation_canceled));
        if (m_transport) {
            m_transport->close();
        } else if (m_stream) {
            m_stream->cancel();
        }
    }

    void finish_observation(Error ec = {}, bool eof = false) {
        if (!m_observation) {
            return;
        }
        if (eof) {
            m_observation->note_eof();
        }
        m_observation->finish(ec, m_cancelled, false, eof, m_cancel_reason);
    }

    [[nodiscard]] bool reusable() const noexcept {
        // A final response read while waiting for 100-continue sets
        // m_request_finished to stop body writes, but the chunked request was
        // never terminated on the wire, so the connection is not reusable.
        return !m_failed && !m_request_refused && m_request_complete && m_done && m_self_delimited &&
               m_response_keep_alive;
    }

    void maybe_release_lease() noexcept {
        if (!m_lease || !m_stream || !m_done || !m_request_complete || m_failed) {
            return;
        }
        const bool reuse = reusable();
        if (m_observation) {
            m_observation->note_put_idle_conn(reuse ? Error{} : make_error_code(std::errc::connection_reset));
        }
        auto lease = std::move(m_lease);
        auto stream = std::move(*m_stream);
        m_stream.reset();
        lease->release(std::move(stream), reuse);
    }

    [[nodiscard]] bool request_expired() const noexcept {
        return m_request_deadline.has_value() && *m_request_deadline <= std::chrono::steady_clock::now();
    }

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer) {
        if (request_expired()) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        detail::Deadline deadline = m_request_deadline;
        bool idle_limited = false;
        if (m_body_idle_timeout.count() > 0 && m_head_read) {
            const auto idle_deadline = detail::deadline_after(m_body_idle_timeout);
            if (idle_deadline.has_value() && (!deadline.has_value() || *idle_deadline <= *deadline)) {
                deadline = idle_deadline;
                idle_limited = true;
            }
        }
        if (!deadline.has_value()) {
            co_return co_await m_stream->read_some(buffer);
        }
        auto [ec, n] = co_await corosio::timeout(m_stream->read_some(buffer), *deadline);
        if (ec == capy::cond::timeout) {
            if (idle_limited) {
                co_return std::tuple<Error, std::size_t>{make_client_error(ClientErrc::body_idle_timeout), 0};
            }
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
            Error ec{};
            ReadResult result;
            if (m_body_idle_timeout.count() > 0 && m_head_read) {
                auto [wait_ec, res] = co_await corosio::timeout(m_transport->read_body(), m_body_idle_timeout);
                if (wait_ec == capy::cond::timeout) {
                    co_return Result<BodyChunk>{make_client_error(ClientErrc::body_idle_timeout), {}};
                }
                ec = wait_ec;
                result = std::move(res);
            } else {
                auto [inner_ec, res] = co_await m_transport->read_body();
                ec = inner_ec;
                result = std::move(res);
            }
            if (ec) {
                co_return Result<BodyChunk>{ec, {}};
            }
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(result.data), result.eof}};
        }
        co_return co_await m_body.read(*this, max_stream_chunk_line_bytes, max_stream_trailer_bytes, &m_trailers);
    }

    std::shared_ptr<void> m_resource_guard;
    std::optional<ClientByteStream> m_stream;
    std::shared_ptr<detail::StreamingTransport> m_transport;
    std::shared_ptr<detail::H1StreamLease> m_lease;
    std::shared_ptr<detail::ClientObservation> m_observation;
    Method m_method = Method::Get;
    StreamHead m_head;
    bool m_request_chunked = true;
    bool m_request_has_body = true;
    std::optional<std::size_t> m_request_length;
    std::size_t m_request_remaining = 0;
    bool m_request_finished = false;
    bool m_request_complete = false;
    bool m_request_refused = false;
    Error m_request_error{};
    bool m_head_read = false;
    bool m_done = false;
    bool m_failed = false;
    Error m_terminal_error{};
    bool m_cancelled = false;
    CancelReason m_cancel_reason{CancelReason::CallerCanceled};
    bool m_self_delimited = false;
    bool m_response_keep_alive = false;
    bool m_expect = false;
    bool m_continue_done = false;
    Headers m_trailers;
    bool m_auto_decompress = false;
    std::size_t m_max_body_bytes = 0;
    std::size_t m_max_header_bytes = 64 * 1024;
    std::chrono::milliseconds m_head_timeout{0};
    bool m_head_timeout_is_request_cap{false};
    std::chrono::milliseconds m_expect_continue_timeout{1000};
    detail::Deadline m_request_deadline;
    std::chrono::milliseconds m_body_idle_timeout{0};
    std::size_t m_decoded_bytes = 0;
    std::unique_ptr<ContentDecoder> m_decoder;
    detail::H1BodyReader m_body;
    std::string m_raw; // bytes left over from the head; moved into m_body
    std::function<capy::task<Error>(int, Headers)> m_on_informational;
    h1::H1ResponseParser m_head_parser{true};
    bool m_head_parser_active = false;
    detail::StreamCancelBinding m_cancel_binding;
};

namespace detail {

template <ByteStream Stream> capy::task<Error> cs_write_all(Stream &stream, std::string_view bytes) {
    co_return co_await stream_write_all(stream, bytes);
}

template <ByteStream Stream>
capy::task<Result<std::unique_ptr<ClientStream>>>
stream_handshake(Stream stream, const ParsedUrl &url, StreamOptions options, std::string_view absolute_target = {},
                 std::string_view proxy_authorization = {}, std::chrono::milliseconds head_timeout = {},
                 std::shared_ptr<H1StreamLease> lease = nullptr,
                 std::shared_ptr<ClientObservation> observation = nullptr, bool head_timeout_is_request_cap = false) {
    std::string request;
    request.reserve(256);
    const std::string method_text =
        options.method_token.empty() ? std::string{to_string(options.method)} : options.method_token;
    if (!is_http_token(method_text)) {
        co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    request += method_text;
    request += ' ';
    request += absolute_target.empty() ? url.path_query : absolute_target;
    request += " HTTP/1.1\r\nhost: ";
    request += options.host_header.empty() ? std::string_view(url.authority) : std::string_view(options.host_header);
    request += "\r\n";
    const auto skip = [](std::string_view name) {
        return (is_hop_by_hop_field(name) && name != field::te && name != field::trailer) || name == field::host ||
               name == field::content_length || name == field::transfer_encoding || name == field::expect;
    };
    if (!detail::append_serialized_headers(request, options.headers, skip)) {
        co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::invalid_argument), nullptr};
    }
    if (!proxy_authorization.empty()) {
        request += "proxy-authorization: ";
        request += proxy_authorization;
        request += "\r\n";
    }
    if (options.auto_expect_continue) {
        request += "expect: 100-continue\r\n";
    }
    if (options.te_trailers) {
        request += "te: trailers\r\n";
    }
    if (!options.request_has_body) {
        // No body framing at all (GET/HEAD); the peer ends at the head.
    } else if (options.request_content_length.has_value()) {
        request += "content-length: ";
        request += std::to_string(*options.request_content_length);
        request += "\r\n";
    } else {
        request += "transfer-encoding: chunked\r\n";
    }
    request += "\r\n";
    // The whole-stream budget starts at the first I/O: bound the request-head
    // write here, then hand the remaining budget to the stream so head/body
    // reads share one absolute deadline.
    const Deadline request_deadline =
        options.deadline.has_value()
            ? options.deadline
            : (options.request_timeout.count() > 0 ? deadline_after(options.request_timeout) : Deadline{});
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
            co_return Result<std::unique_ptr<ClientStream>>{ec, nullptr};
        }
    } else if (const auto write_ec = co_await cs_write_all(stream, request)) {
        co_return Result<std::unique_ptr<ClientStream>>{write_ec, nullptr};
    }
    if (observation) {
        observation->note_wrote_headers();
        if (!options.request_has_body) {
            observation->note_wrote_request(Error{});
        }
    }

    auto body_request_timeout = options.request_timeout;
    if (request_deadline.has_value()) {
        body_request_timeout = remaining_budget(request_deadline);
        if (body_request_timeout.count() <= 0) {
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::timed_out), nullptr};
        }
    }

    auto owned = ClientByteStream(std::move(stream));
    const bool chunked = options.request_has_body && !options.request_content_length.has_value();
    co_return Result<std::unique_ptr<ClientStream>>{
        Error{},
        std::make_unique<ClientStream>(
            std::move(owned), options.method, chunked, options.auto_expect_continue, options.auto_decompress,
            options.max_body_bytes, options.max_header_bytes, head_timeout, options.expect_continue_timeout,
            body_request_timeout, std::move(lease), std::move(observation), options.request_has_body,
            options.request_content_length, options.body_idle_timeout, request_deadline, head_timeout_is_request_cap)};
}

} // namespace detail
} // namespace simple_http
