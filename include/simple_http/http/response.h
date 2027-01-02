#pragma once

// Coroutine-native response facade. Protocol framing lives in the concrete
// sink (HTTP/1.x here); the facade only tracks status, headers and state.

#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/mime.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/http/cookie.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

// Go's ResponseController deadline: nullopt disables the deadline. A past
// value fails the corresponding operation immediately. Deadline comes from
// core/deadline.h (included via detail/deadline.h).

class UpgradeCapability;

// `content_length` is set for fixed-length responses. When it is empty and
// `bodyless` is false, the sink chooses its streaming framing.
class ResponseSink {
  public:
    ResponseSink() = default;
    virtual ~ResponseSink() = default;
    ResponseSink(const ResponseSink &) = delete;
    ResponseSink &operator=(const ResponseSink &) = delete;
    ResponseSink(ResponseSink &&) = delete;
    ResponseSink &operator=(ResponseSink &&) = delete;

    // The pre-trailer shape stays available as a virtual seam: a sink that does
    // not care about trailers overrides these, and the trailer-aware overloads
    // below forward to them.
    virtual capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                        bool bodyless) {
        (void)status;
        (void)headers;
        (void)content_length;
        (void)bodyless;
        co_return make_error_code(std::errc::operation_not_supported);
    }
    virtual capy::task<Error> write_body(std::string_view data) = 0;
    virtual capy::task<Error> finish_body(std::string_view last) {
        (void)last;
        co_return make_error_code(std::errc::operation_not_supported);
    }

    // `trailers` is known at head time for HTTP/1.x, which must announce the
    // field names in a Trailer header before the body. The same set is passed
    // to finish_body(); an empty set means no trailer section.
    virtual capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                        bool bodyless, const Headers &trailers) {
        (void)trailers;
        co_return co_await send_head(status, std::move(headers), content_length, bodyless);
    }
    virtual capy::task<Error> finish_body(std::string_view last, Headers trailers) {
        (void)trailers;
        co_return co_await finish_body(last);
    }

    // One-shot response path. A sink whose framing does not require the head to
    // reach the wire before the body may override this to emit both in a single
    // write (HTTP/1.x uses one vectored write). The default keeps the
    // head-then-body sequence needed by streaming framings.
    virtual capy::task<Error> send_head_and_body(int status, Headers headers, std::optional<std::size_t> content_length,
                                                 bool bodyless, const Headers &trailers, std::string body) {
        if (auto ec = co_await send_head(status, std::move(headers), content_length, bodyless, trailers)) {
            co_return ec;
        }
        if (!bodyless && !body.empty()) {
            if (auto ec = co_await write_body(body)) {
                co_return ec;
            }
        }
        co_return Error{};
    }

    // False when the protocol cannot carry a trailer section (HTTP/1.0). The
    // facade then keeps one-shot framing and drops the fields.
    [[nodiscard]] virtual bool supports_trailers() const noexcept { return true; }
    // False when a one-shot send has already emitted the complete message so
    // the trailing finish_body() call can be skipped.
    [[nodiscard]] virtual bool finish_body_needed() const noexcept { return true; }
    [[nodiscard]] virtual bool head_request() const noexcept = 0;
    // How large a known-length HEAD body this decorator must see to compute the
    // same headers GET would produce (for example a buffered compressed length
    // or a body-derived ETag). nullopt means no body is needed. A decorator
    // forwards or widens its inner decorators' requirement.
    [[nodiscard]] virtual std::optional<std::size_t> head_representation_body_limit() const noexcept {
        return std::nullopt;
    }
    [[nodiscard]] virtual bool keep_alive() const noexcept = 0;
    virtual void close_after() noexcept = 0;
    // Push any held response bytes (compression buffers) to the wire without
    // finishing the message. Used by Hijack to match Go's flush-then-hijack.
    virtual capy::task<Error> flush() { co_return Error{}; }
    // Abort a response that has already started: no terminating chunk/trailer
    // is written. HTTP/1 closes the connection; HTTP/2 and HTTP/3 reset the
    // stream. Idempotent.
    virtual capy::task<Error> abort() {
        close_after();
        co_return Error{};
    }
    // Forward an informational response (100/103) before the final head.
    // Protocols that cannot express it report operation_not_supported.
    virtual capy::task<Error> send_informational(int status, Headers headers) {
        (void)status;
        (void)headers;
        co_return make_error_code(std::errc::operation_not_supported);
    }

    // Go's ResponseController.SetReadDeadline/SetWriteDeadline. Returning
    // operation_not_supported lets a protocol that cannot express the deadline
    // fail cleanly instead of silently ignoring it.
    virtual Error set_read_deadline(Deadline) { return make_error_code(std::errc::operation_not_supported); }
    virtual Error set_write_deadline(Deadline) { return make_error_code(std::errc::operation_not_supported); }

    // Non-null when this protocol can switch to a WebSocket or raw tunnel.
    [[nodiscard]] virtual UpgradeCapability *upgrade_capability() noexcept { return nullptr; }

    // Optional actual-wire accounting. Sinks that may rewrite a response before
    // writing (for example HTTP/1 pre-drain replacing a response with 413)
    // override this so observers record the bytes and status that really went
    // out; the default lets decorators keep using the call arguments.
    [[nodiscard]] virtual bool reports_sent_response() const noexcept { return false; }
    [[nodiscard]] virtual int sent_status() const noexcept { return 0; }
    [[nodiscard]] virtual std::size_t sent_body_bytes() const noexcept { return 0; }
};

// Base for a sink that decorates another sink: every method forwards. A
// decorator overrides only the operations it needs to change.
//
// Head rewrites belong in the 5-argument send_head: Response::send(),
// send_head_only(), begin() and the inherited send_head_and_body all dispatch
// that overload (trailers travel with it). A decorator that overrides only the
// 4-argument form would not see those paths.
//
// `send_head_and_body` is deliberately not forwarded, so the inherited default
// routes the one-shot path through this sink's virtual send_head.
class ForwardingSink : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    explicit ForwardingSink(ResponseSink &inner) noexcept : m_inner(inner) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless);
    }
    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override {
        co_return co_await m_inner.send_head(status, std::move(headers), content_length, bodyless, trailers);
    }
    capy::task<Error> write_body(std::string_view data) override { co_return co_await m_inner.write_body(data); }
    capy::task<Error> finish_body(std::string_view last) override { co_return co_await m_inner.finish_body(last); }
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        co_return co_await m_inner.finish_body(last, std::move(trailers));
    }
    [[nodiscard]] bool supports_trailers() const noexcept override { return m_inner.supports_trailers(); }
    [[nodiscard]] bool finish_body_needed() const noexcept override { return m_inner.finish_body_needed(); }
    [[nodiscard]] bool head_request() const noexcept override { return m_inner.head_request(); }
    [[nodiscard]] std::optional<std::size_t> head_representation_body_limit() const noexcept override {
        return m_inner.head_representation_body_limit();
    }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_inner.keep_alive(); }
    void close_after() noexcept override { m_inner.close_after(); }
    capy::task<Error> flush() override { co_return co_await m_inner.flush(); }
    capy::task<Error> abort() override { co_return co_await m_inner.abort(); }
    capy::task<Error> send_informational(int status, Headers headers) override {
        co_return co_await m_inner.send_informational(status, std::move(headers));
    }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_inner.upgrade_capability(); }
    Error set_read_deadline(Deadline deadline) override { return m_inner.set_read_deadline(deadline); }
    Error set_write_deadline(Deadline deadline) override { return m_inner.set_write_deadline(deadline); }
    [[nodiscard]] bool reports_sent_response() const noexcept override { return m_inner.reports_sent_response(); }
    [[nodiscard]] int sent_status() const noexcept override { return m_inner.sent_status(); }
    [[nodiscard]] std::size_t sent_body_bytes() const noexcept override { return m_inner.sent_body_bytes(); }

  protected:
    ResponseSink &m_inner;
};

class Response {
  public:
    Response(ResponseSink &sink, bool head_request) : m_sink(sink), m_head_request(head_request) {}

    Response(const Response &) = delete;
    Response &operator=(const Response &) = delete;
    Response(Response &&) = delete;
    Response &operator=(Response &&) = delete;

    Response &status(int code) noexcept {
        if (code < 100 || code > 599) {
            m_bad_status = true;
            return *this;
        }
        m_status = code;
        return *this;
    }
    // The session's error fallback is allowed to override a handler that left
    // an invalid status; ordinary code cannot unpoison by setting a valid one.
    void clear_bad_status() noexcept { m_bad_status = false; }
    Response &header(std::string name, std::string value) {
        m_headers.add(std::move(name), std::move(value));
        return *this;
    }
    // Accepts a `field::` constant (string_view) as the name.
    template <typename Name>
        requires std::same_as<Name, std::string_view>
    Response &header(Name name, std::string value) {
        return header(std::string{name}, std::move(value));
    }
    Response &content_type(std::string_view type) { return header(field::content_type, std::string(type)); }
    // Appends a Set-Cookie field. Returns invalid_argument (and adds nothing)
    // when the cookie name, value or an attribute would let the field inject a
    // second attribute.
    Error set_cookie(const ResponseCookie &cookie) {
        auto field_value = format_set_cookie(cookie);
        if (!field_value) {
            return make_error_code(std::errc::invalid_argument);
        }
        header(field::set_cookie, std::move(*field_value));
        return Error{};
    }
    // Expires a cookie immediately: empty value, Max-Age=0 and epoch Expires.
    // A __Host-/__Secure- cookie may need its Secure/Path flags echoed; use
    // set_cookie() directly for that.
    Error clear_cookie(std::string_view name, std::string_view path = {}, std::string_view domain = {}) {
        ResponseCookie cookie;
        cookie.name = std::string{name};
        cookie.path = std::string{path};
        cookie.domain = std::string{domain};
        cookie.max_age = std::chrono::seconds{-1};
        return set_cookie(cookie);
    }
    // Adds a response trailer field. Must be called before the response head is
    // sent (HTTP/1.x needs the names in a Trailer header). Ignored for bodyless
    // responses.
    Response &trailer(std::string name, std::string value) {
        m_trailers.add(std::move(name), std::move(value));
        return *this;
    }
    // Drops any trailer fields a handler queued before a middleware replaces
    // the response (e.g. a timeout 504).
    void clear_trailers() noexcept { m_trailers.clear(); }
    // Replaces every existing occurrence, so the wire sees one field.
    Response &replace_header(std::string name, std::string value) {
        m_headers.erase(name);
        return header(std::move(name), std::move(value));
    }
    template <typename Name>
        requires std::same_as<Name, std::string_view>
    Response &replace_header(Name name, std::string value) {
        return replace_header(std::string{name}, std::move(value));
    }
    Response &remove_header(std::string_view name) {
        m_headers.erase(name);
        return *this;
    }
    Response &remove_header(std::string_view name, std::string_view value) {
        m_headers.erase_value(name, value);
        return *this;
    }

    [[nodiscard]] int status_code() const noexcept { return m_status; }
    [[nodiscard]] bool started() const noexcept { return m_started; }
    [[nodiscard]] bool finished() const noexcept { return m_finished; }
    [[nodiscard]] bool upgraded() const noexcept { return m_upgraded; }
    [[nodiscard]] const Headers &headers() const noexcept { return m_headers; }

    // Internal: share the "response head has started" state with protocol code
    // that may outlive the Response object on an escaped Body read.
    void set_started_flag(std::shared_ptr<bool> flag) noexcept { m_started_flag = std::move(flag); }

    // Protocol switched; later HTTP writes are rejected.
    void mark_upgraded() noexcept {
        note_started();
        m_finished = true;
        m_upgraded = true;
    }

    // The sink all writes go through. A middleware may temporarily install a
    // decorator (compression) and must restore the original before returning.
    [[nodiscard]] ResponseSink &sink() noexcept { return m_sink_override != nullptr ? *m_sink_override : m_sink; }
    [[nodiscard]] const ResponseSink &sink() const noexcept {
        return m_sink_override != nullptr ? *m_sink_override : m_sink;
    }
    void set_sink(ResponseSink &sink) noexcept { m_sink_override = &sink; }
    void reset_sink() noexcept { m_sink_override = nullptr; }

    // Go's ResponseController. The deadline belongs to the current request or
    // stream and can be changed while the handler runs; nullopt clears it.
    Error set_read_deadline(Deadline deadline) { return sink().set_read_deadline(deadline); }
    Error set_write_deadline(Deadline deadline) { return sink().set_write_deadline(deadline); }
    Error set_deadline(Deadline deadline) {
        // Apply both halves even if one fails: a sink may support only one
        // direction, and a partial update must not hide the other side.
        const Error read_ec = set_read_deadline(deadline);
        const Error write_ec = set_write_deadline(deadline);
        return read_ec ? read_ec : write_ec;
    }

    capy::task<Error> send(std::string body) {
        if (m_started || m_bad_status || (m_status >= 100 && m_status < 200))
            co_return make_error_code(std::errc::invalid_argument);
        note_started();
        const bool bodyless = m_head_request || m_status == 204 || m_status == 304;
        // Go's Response.Write sniffs the first 512 bytes when Content-Type was
        // not supplied and no Content-Encoding/Transfer-Encoding fixes the
        // representation. HEAD still reports the type a GET would.
        if (m_status != 204 && m_status != 304 && !body.empty() && !m_headers.contains(field::content_type) &&
            !m_headers.contains(field::content_encoding) && !m_headers.contains(field::transfer_encoding)) {
            m_headers.add_lower(field::content_type,
                                std::string(mime::detect_content_type(std::string_view{body}.substr(0, 512))));
        }
        // A bodyless message cannot carry trailers; drop them instead of
        // handing sinks a section they cannot frame.
        Headers trailers = bodyless ? Headers{} : m_trailers;
        const bool framed_trailers = !bodyless && !trailers.empty() && sink().supports_trailers();
        std::optional<std::size_t> length;
        if (!bodyless && !framed_trailers)
            length = body.size(); // trailers require streaming framing
        else if (m_head_request && m_status != 204 && m_status != 304)
            length = body.size(); // HEAD reports the length a GET would produce

        if (auto ec = co_await sink().send_head_and_body(m_status, std::move(m_headers), length, bodyless, trailers,
                                                         std::move(body)))
            co_return ec;
        m_finished = true;
        if (!sink().finish_body_needed()) {
            co_return Error{};
        }
        if (auto ec = co_await sink().finish_body({}, std::move(trailers))) {
            sink().close_after();
            co_return ec;
        }
        co_return Error{};
    }

    // Sends a HEAD response head with an explicit Content-Length.
    capy::task<Error> send_head_only(std::optional<std::size_t> content_length = std::nullopt) {
        if (m_started || m_bad_status || !m_head_request || (m_status >= 100 && m_status < 200)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        note_started();
        if (m_status == 204 || (m_status >= 100 && m_status < 200)) {
            content_length.reset();
        }
        if (auto ec = co_await sink().send_head(m_status, std::move(m_headers), content_length, true, Headers{})) {
            co_return ec;
        }
        m_finished = true;
        co_return Error{};
    }

    capy::task<Error> begin() { co_return co_await begin(std::nullopt); }

    capy::task<Error> begin(std::optional<std::size_t> content_length) {
        if (m_started || m_bad_status)
            co_return make_error_code(std::errc::invalid_argument);
        if (m_status == 204 || m_status == 304 || (m_status >= 100 && m_status < 200))
            co_return make_error_code(std::errc::invalid_argument);
        note_started();
        const bool bodyless = m_head_request;
        if (auto ec = co_await sink().send_head(m_status, std::move(m_headers), content_length, bodyless,
                                                bodyless ? Headers{} : m_trailers))
            co_return ec;
        if (bodyless)
            m_finished = true;
        co_return Error{};
    }

    // Push held response bytes (compression buffers) to the wire.
    capy::task<Error> flush() {
        if (!m_started || m_finished)
            co_return Error{};
        co_return co_await sink().flush();
    }

    // Abort a started response without a terminating frame. Never sends a
    // valid chunked terminator; the protocol closes or resets.
    capy::task<Error> abort() {
        if (m_finished)
            co_return Error{};
        m_finished = true;
        m_aborted = true;
        co_return co_await sink().abort();
    }

    // Forward 100/103 before the final response head.
    capy::task<Error> send_informational(int status, Headers headers) {
        if (m_started || m_bad_status || status < 100 || status >= 200 || status == 101)
            co_return make_error_code(std::errc::invalid_argument);
        co_return co_await sink().send_informational(status, std::move(headers));
    }

    // Replace trailers after begin(); values sent by finish() on protocols
    // that support trailing fields.
    void replace_trailers(Headers trailers) { m_trailers = std::move(trailers); }

    // Explicit failure flag; keeps a started response from being finished
    // normally after a mid-stream error.
    [[nodiscard]] bool aborted() const noexcept { return m_aborted; }

    capy::task<Error> write(std::string_view chunk) {
        if (!m_started || m_finished)
            co_return make_error_code(std::errc::invalid_argument);
        co_return co_await sink().write_body(chunk);
    }

    capy::task<Error> finish(std::string_view last = {}) {
        if (!m_started)
            co_return make_error_code(std::errc::invalid_argument);
        if (m_finished)
            co_return Error{};
        m_finished = true;
        const bool bodyless = m_head_request || m_status == 204 || m_status == 304;
        if (auto ec = co_await sink().finish_body(last, bodyless ? Headers{} : std::move(m_trailers))) {
            sink().close_after();
            co_return ec;
        }
        co_return Error{};
    }

  private:
    void note_started() noexcept {
        m_started = true;
        if (m_started_flag) {
            *m_started_flag = true;
        }
    }

    ResponseSink &m_sink;
    ResponseSink *m_sink_override{nullptr};
    bool m_head_request;
    int m_status = 200;
    Headers m_headers;
    Headers m_trailers;
    bool m_started = false;
    bool m_finished = false;
    std::shared_ptr<bool> m_started_flag;
    bool m_upgraded = false;
    bool m_bad_status = false;
    bool m_aborted = false;
};

} // namespace simple_http
