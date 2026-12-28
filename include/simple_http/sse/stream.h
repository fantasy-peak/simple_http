#pragma once

// Server-Sent Events: the parser is reused verbatim; the stream is coroutine
// native and owns its (type-erased) HTTP/1.1 connection.

#include "simple_http/client/byte_stream.h"
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "simple_http/client/detail/h1_body_reader.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/core/http_version.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_cancel.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

struct SseEvent {
    std::string event{"message"};
    std::string data;
    std::string id;
    std::optional<int> retry_ms;
};

struct SseOptions {
    Headers headers;
    std::string last_event_id;
    bool require_event_stream{true};
    // Whole-stream deadline; 0 disables. A long-lived SSE caller should leave
    // this at 0, like Go with http.Client.Timeout.
    std::chrono::milliseconds request_timeout{0};
    // See StreamOptions::version.
    std::optional<HttpVersionPolicy> version{};
    // Explicit request-scoped context for observers.
    std::shared_ptr<void> user_context;
    // Explicit cancellation token bound to the open phase and the returned
    // stream; absolute deadline caps the whole stream lifetime.
    CancelToken cancel_token;
    Deadline deadline;
};

class SseParser {
  public:
    static constexpr std::size_t max_line_bytes = 1u << 20;
    static constexpr std::size_t max_event_bytes = 8u << 20;
    // Chunk framing is not event data: a size/trailer line is short by
    // construction and must not grow the read buffer without bound.
    static constexpr std::size_t max_framing_line_bytes = 8u << 10;

    [[nodiscard]] bool overflowed() const noexcept { return m_overflow; }

    std::vector<SseEvent> feed(std::string_view bytes) {
        if (m_overflow) {
            return {};
        }
        m_buf.append(bytes);
        // WHATWG HTML "Interpreting an event stream": a leading UTF-8 BOM is
        // ignored. Keep up to three bytes until we can decide; a split BOM
        // must not leak into the first field name.
        if (!m_bom_done) {
            static constexpr std::string_view kBom{"\xEF\xBB\xBF", 3};
            if (m_buf.size() < kBom.size() && kBom.starts_with(m_buf)) {
                return {};
            }
            if (m_buf.starts_with(kBom)) {
                m_buf.erase(0, kBom.size());
            }
            m_bom_done = true;
        }
        std::vector<SseEvent> out;
        std::size_t pos = 0;
        for (;;) {
            std::size_t end = std::string::npos;
            std::size_t term = 0;
            std::size_t i = std::max(pos, m_scan_from);
            for (; i < m_buf.size(); ++i) {
                if (m_buf[i] == '\n') {
                    end = i;
                    term = 1;
                    break;
                }
                if (m_buf[i] == '\r') {
                    if (i + 1 >= m_buf.size()) {
                        m_scan_from = i;
                        break;
                    }
                    end = i;
                    term = (m_buf[i + 1] == '\n') ? 2 : 1;
                    break;
                }
            }
            if (end == std::string::npos) {
                if (i >= m_buf.size()) {
                    m_scan_from = m_buf.size();
                }
                break;
            }
            if (end - pos > max_line_bytes) {
                set_overflow();
                return out;
            }
            process_line(std::string_view{m_buf.data() + pos, end - pos}, out);
            pos = end + term;
            m_scan_from = pos;
            if (m_overflow) {
                break;
            }
        }
        m_buf.erase(0, pos);
        m_scan_from = m_scan_from >= pos ? m_scan_from - pos : 0;
        if (m_buf.empty()) {
            m_scan_from = 0;
        }
        if (m_buf.size() > max_line_bytes) {
            // A single trailing CR may be the first half of CRLF; it is not
            // line content and must not trip the bound until the next byte.
            const bool pending_cr = m_buf.size() == max_line_bytes + 1 && m_buf.back() == '\r';
            if (!pending_cr) {
                set_overflow();
            }
        }
        return out;
    }

    // WHATWG HTML, "Interpreting an event stream": at end of file any pending
    // data is discarded. An event only exists once its terminating blank line
    // arrived, so flushing the buffer here would turn a truncated stream into
    // a valid event. A final bare CR is a line terminator on its own, though:
    // "data: x\r\r" leaves the last CR pending until EOF, and it terminates
    // the blank line that dispatches the already-complete event.
    std::vector<SseEvent> finish() {
        std::vector<SseEvent> out;
        if (!m_overflow && !m_buf.empty() && m_buf.back() == '\r') {
            const std::string_view line{m_buf.data(), m_buf.size() - 1};
            if (line.size() > max_line_bytes) {
                set_overflow();
            } else {
                process_line(line, out);
            }
        }
        m_buf.clear();
        m_scan_from = 0;
        m_data.clear();
        m_event.clear();
        m_retry.reset();
        m_has_data = false;
        return out;
    }

    // Latest valid retry field seen on the stream (WHATWG reconnection time).
    // Unlike SseEvent::retry_ms this outlives a retry-only block and finish().
    [[nodiscard]] std::optional<int> retry_ms() const noexcept { return m_reconnection_retry; }

  private:
    void reset_event_state() {
        m_buf.clear();
        m_scan_from = 0;
        m_data.clear();
        m_event.clear();
        m_retry.reset();
        m_reconnection_retry.reset();
        m_has_data = false;
    }

    void set_overflow() noexcept {
        m_overflow = true;
        reset_event_state();
    }

    void process_line(std::string_view line, std::vector<SseEvent> &out) {
        if (m_overflow) {
            return;
        }
        if (line.empty()) {
            dispatch(out);
            return;
        }
        if (line.front() == ':') {
            return;
        }
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        std::string_view value;
        if (colon != std::string_view::npos) {
            value = line.substr(colon + 1);
            if (!value.empty() && value.front() == ' ') {
                value.remove_prefix(1);
            }
        }
        if (field == "data") {
            if (m_data.size() + value.size() + 1 > max_event_bytes) {
                set_overflow();
                return;
            }
            m_data.append(value);
            m_data.push_back('\n');
            m_has_data = true;
        } else if (field == "event") {
            m_event.assign(value);
        } else if (field == "id") {
            if (value.find('\0') == std::string_view::npos) {
                m_id.assign(value);
            }
        } else if (field == "retry") {
            const bool digits =
                !value.empty() && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (digits) {
                int parsed = 0;
                const auto *first = value.data();
                const auto *last = value.data() + value.size();
                const auto [ptr, ec] = std::from_chars(first, last, parsed);
                if (ec == std::errc{} && ptr == last) {
                    m_retry = parsed;
                    m_reconnection_retry = parsed;
                }
            }
        }
    }

    void dispatch(std::vector<SseEvent> &out) {
        if (!m_has_data) {
            // retry is stream-level state, not an event field; a retry-only
            // block must not leak into the next unrelated event.
            m_event.clear();
            m_retry.reset();
            return;
        }
        SseEvent event;
        event.event = m_event.empty() ? "message" : m_event;
        event.data = std::move(m_data);
        if (!event.data.empty() && event.data.back() == '\n') {
            event.data.pop_back();
        }
        event.id = m_id;
        event.retry_ms = m_retry;
        out.push_back(std::move(event));
        m_data.clear();
        m_has_data = false;
        m_event.clear();
        m_retry.reset();
    }

    std::string m_buf;
    std::size_t m_scan_from{0};
    bool m_bom_done{false};
    bool m_overflow{false};
    std::string m_data;
    std::string m_event;
    std::string m_id;
    std::optional<int> m_retry;
    std::optional<int> m_reconnection_retry;
    bool m_has_data{false};
};

class SseStream {
  public:
    using Mode = detail::H1BodyReader::Mode;

    SseStream(ClientByteStream stream, Mode mode, std::uint64_t length, int status, Headers headers,
              std::string initial, std::chrono::milliseconds request_timeout = {},
              std::shared_ptr<detail::H1StreamLease> lease = nullptr, bool response_keep_alive = true,
              std::shared_ptr<detail::ClientObservation> observation = nullptr, Deadline request_deadline = {})
        : m_stream(std::move(stream)), m_lease(std::move(lease)), m_observation(std::move(observation)),
          m_status(status), m_headers(std::move(headers)),
          m_request_deadline(request_deadline.has_value() ? request_deadline : detail::deadline_after(request_timeout)),
          m_self_delimited(mode != Mode::eof), m_response_keep_alive(response_keep_alive) {
        m_body.configure(mode, length, std::move(initial));
    }

    // HTTP/2: a dedicated stream whose DATA frames supply the body. The head
    // must already be read; status/headers come from it.
    SseStream(std::shared_ptr<detail::StreamingTransport> transport, int status, Headers headers,
              std::shared_ptr<detail::ClientObservation> observation = nullptr)
        : m_transport(std::move(transport)), m_observation(std::move(observation)), m_status(status),
          m_headers(std::move(headers)) {
        m_body.configure(Mode::eof, 0);
    }

    ~SseStream() {
        m_cancel_binding.clear();
        finish_observation();
        if (m_transport) {
            m_transport->close();
        } else if (m_lease && m_stream) {
            auto stream = std::move(*m_stream);
            m_stream.reset();
            m_lease->release(std::move(stream), m_completed && m_self_delimited && m_response_keep_alive);
        }
    }

    // Bind a CancelToken to cancel() for the lifetime of this stream.
    void bind_cancel_token(const CancelToken &token, corosio::io_context &io) {
        m_cancel_binding.bind(token, io, [this, token] {
            cancel_with_reason(token.cause() == CancelReason::None ? CancelReason::CallerCanceled : token.cause());
        });
    }

    // Keeps a shared lifetime guard (e.g. connection-budget permit) until the
    // underlying stream is closed by destruction.
    void hold_resource(std::shared_ptr<void> resource) noexcept { m_resource_guard = std::move(resource); }

    // Abort the stream, waking a parked read() and releasing the connection
    // without returning it to the pool. Idempotent.
    void cancel() noexcept { cancel_with_reason(CancelReason::CallerCanceled); }

    SseStream(const SseStream &) = delete;
    SseStream &operator=(const SseStream &) = delete;
    SseStream(SseStream &&) = delete;
    SseStream &operator=(SseStream &&) = delete;

    [[nodiscard]] int status() const noexcept { return m_status; }
    [[nodiscard]] const Headers &headers() const noexcept { return m_headers; }
    [[nodiscard]] bool overflowed() const noexcept { return m_parser.overflowed(); }
    // Latest valid retry field seen while reading (WHATWG reconnection time).
    [[nodiscard]] std::optional<int> retry_ms() const noexcept { return m_parser.retry_ms(); }

    // nullopt means the stream ended.
    [[nodiscard]] capy::task<Result<std::optional<SseEvent>>> read() {
        const Error cancelled_error = make_error_code(std::errc::operation_canceled);
        for (;;) {
            if (m_done && m_error == cancelled_error) {
                co_return Result<std::optional<SseEvent>>{m_error, std::nullopt};
            }
            if (!m_queue.empty()) {
                SseEvent event = std::move(m_queue.front());
                m_queue.pop_front();
                co_return Result<std::optional<SseEvent>>{Error{}, std::move(event)};
            }
            if (m_done) {
                co_return Result<std::optional<SseEvent>>{m_error, std::nullopt};
            }
            auto [ec, chunk] = co_await read_body();
            if (ec) {
                co_return Result<std::optional<SseEvent>>{ec, std::nullopt};
            }
            if (m_done && m_error == cancelled_error) {
                // cancel() raced a read that was already completing; the queued
                // chunk must not turn into events after cancellation.
                co_return Result<std::optional<SseEvent>>{m_error, std::nullopt};
            }
            if (!chunk.data.empty()) {
                auto events = m_parser.feed(chunk.data);
                if (m_parser.overflowed()) {
                    const Error overflow = make_error_code(std::errc::message_size);
                    m_error = overflow;
                    m_done = true;
                    m_completed = false;
                    finish_observation(overflow);
                    co_return Result<std::optional<SseEvent>>{overflow, std::nullopt};
                }
                for (auto &event : events) {
                    m_queue.push_back(std::move(event));
                }
            }
            if (chunk.eof) {
                if (m_parser.overflowed()) {
                    const Error overflow = make_error_code(std::errc::message_size);
                    m_error = overflow;
                    m_done = true;
                    m_completed = false;
                    finish_observation(overflow);
                    co_return Result<std::optional<SseEvent>>{overflow, std::nullopt};
                }
                auto events = m_parser.finish();
                if (m_parser.overflowed()) {
                    const Error overflow = make_error_code(std::errc::message_size);
                    m_error = overflow;
                    m_done = true;
                    m_completed = false;
                    finish_observation(overflow);
                    co_return Result<std::optional<SseEvent>>{overflow, std::nullopt};
                }
                m_done = true;
                m_completed = true;
                maybe_release_lease();
                for (auto &event : events) {
                    m_queue.push_back(std::move(event));
                }
                finish_observation(Error{}, true);
            }
        }
    }

  private:
    friend class detail::H1BodyReader;

    using BodyChunk = detail::H1BodyReader::Chunk;

    void cancel_with_reason(CancelReason reason) noexcept {
        if (m_done) {
            return; // already ended (clean EOF or an earlier failure/cancel)
        }
        m_cancel_reason = reason == CancelReason::None ? CancelReason::CallerCanceled : reason;
        m_error = make_error_code(std::errc::operation_canceled);
        m_done = true;
        m_completed = false;
        m_queue.clear();
        finish_observation(m_error, false, true, m_cancel_reason);
        if (m_transport) {
            m_transport->close();
        } else if (m_stream) {
            m_stream->cancel();
        }
    }

    [[nodiscard]] bool request_expired() const noexcept {
        return m_request_deadline.has_value() && *m_request_deadline <= std::chrono::steady_clock::now();
    }

    void maybe_release_lease() noexcept {
        if (!m_lease || !m_stream || !m_completed) {
            return;
        }
        auto lease = std::move(m_lease);
        auto stream = std::move(*m_stream);
        m_stream.reset();
        lease->release(std::move(stream), m_self_delimited && m_response_keep_alive);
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

    capy::task<Result<BodyChunk>> read_body() {
        if (m_transport) {
            auto [ec, result] = co_await m_transport->read_body();
            if (ec) {
                if (m_done && m_error == make_error_code(std::errc::operation_canceled)) {
                    co_return Result<BodyChunk>{m_error, {}};
                }
                m_error = ec;
                m_done = true;
                finish_observation(ec);
                co_return Result<BodyChunk>{ec, {}};
            }
            if (!result.data.empty()) {
                note_response_bytes(result.data.size());
            }
            if (result.eof) {
                m_done = true;
            }
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(result.data), result.eof}};
        }
        auto [ec, chunk] = co_await m_body.read(*this, SseParser::max_framing_line_bytes);
        if (ec || chunk.eof) {
            // m_done also covers read errors so later read() calls report the
            // saved error instead of a clean end; only a clean EOF leaves the
            // connection reusable. Observation/release is deferred until the
            // final chunk has passed through the SSE parser in read().
            m_done = true;
            if (ec) {
                if (m_error == make_error_code(std::errc::operation_canceled)) {
                    // cancel() already recorded the public error and canceled
                    // the underlying stream; keep it instead of surfacing
                    // capy::cond::canceled from the transport.
                    co_return Result<BodyChunk>{m_error, {}};
                }
                m_error = ec;
                finish_observation(ec);
            } else {
                if (!chunk.data.empty()) {
                    note_response_bytes(chunk.data.size());
                }
            }
        } else if (!chunk.data.empty()) {
            note_response_bytes(chunk.data.size());
        }
        co_return Result<BodyChunk>{ec, std::move(chunk)};
    }

    void note_response_bytes(std::size_t n) {
        if (m_observation) {
            m_observation->note_response_body_read(n);
        }
    }

    void finish_observation(Error ec = {}, bool eof = false, bool cancelled = false,
                            CancelReason reason = CancelReason::CallerCanceled) {
        if (!m_observation) {
            return;
        }
        if (eof) {
            m_observation->note_eof();
        }
        m_observation->finish(ec, cancelled, false, eof, reason);
    }

    std::shared_ptr<void> m_resource_guard;
    std::optional<ClientByteStream> m_stream;
    std::shared_ptr<detail::StreamingTransport> m_transport;
    std::shared_ptr<detail::H1StreamLease> m_lease;
    std::shared_ptr<detail::ClientObservation> m_observation;
    detail::H1BodyReader m_body;
    int m_status = 0;
    Headers m_headers;
    detail::Deadline m_request_deadline;
    SseParser m_parser;
    std::deque<SseEvent> m_queue;
    bool m_self_delimited = false;
    bool m_response_keep_alive = false;
    Error m_error{};
    CancelReason m_cancel_reason{CancelReason::CallerCanceled};
    bool m_completed = false;
    bool m_done = false;
    detail::StreamCancelBinding m_cancel_binding;
};

} // namespace simple_http
