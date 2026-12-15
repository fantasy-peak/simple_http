#pragma once

// HTTP/1.1 server connection. One coroutine owns the stream, the parse buffer
// and the response framing; a handler runs inline inside that coroutine.
// Templated on the stream so plaintext TCP and TLS share the same framing.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/types.h"
#include "simple_http/core/version.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/deadline_queue.h"
#include "simple_http/detail/h2_session.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/h1_parser.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"
#include "simple_http/websocket.h"
#include "simple_http/websocket_upgrade.h"
#include <boost/capy/cond.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http::h1 {

using simple_http::detail::Deadline;
using simple_http::detail::deadline_after;
using simple_http::detail::earliest;
using simple_http::detail::expired;
using simple_http::detail::operation_deadline;
using simple_http::detail::remaining;

inline constexpr std::size_t body_read_buffer_size = 8192;
inline constexpr std::size_t head_read_buffer_size = 4096;

namespace detail {

// Re-exported so `detail::`-qualified uses inside simple_http::h1 resolve.
using simple_http::detail::Deadline;
using simple_http::detail::deadline_after;
using simple_http::detail::earliest;
using simple_http::detail::expired;
using simple_http::detail::operation_deadline;
using simple_http::detail::remaining;

// One transport read bounded by an absolute deadline. A deadline is reported
// as std::errc::timed_out so the caller can close without answering.
template <ByteStream Stream>
capy::task<Result<std::size_t>> h1_read_some(Stream &stream, capy::mutable_buffer buffer, Deadline deadline) {
    if (!deadline.has_value()) {
        auto [ec, n] = co_await stream.read_some(buffer);
        co_return Result<std::size_t>{ec, n};
    }
    if (expired(deadline)) {
        co_return Result<std::size_t>{make_error_code(std::errc::timed_out), 0};
    }
    auto [ec, n] = co_await corosio::timeout(stream.read_some(buffer), *deadline);
    if (ec == capy::cond::timeout) {
        co_return Result<std::size_t>{make_error_code(std::errc::timed_out), 0};
    }
    co_return Result<std::size_t>{ec, n};
}

} // namespace detail

// Enables RFC 9113 §3.2 h2c Upgrade on a plaintext HTTP/1.1 connection. Only
// the sniffing listener passes it; TLS never allows Upgrade, and a declared
// HTTP/1.x listener must answer 200, not 101.
struct H2cUpgradeConfig {
    H2Limits h2_limits{};
    corosio::io_context *context = nullptr;
};

enum class BodyMode { none, fixed, chunked };

// Mutable read clock. A request read parks on the transport without a baked-in
// timeout; this timer aborts it at the current deadline. Moving the deadline
// while the read is parked only reschedules the timer, which is what makes
// ResponseController.SetReadDeadline work on h1.
struct H1ReadDeadline {
    Deadline value;
    std::uint64_t generation = 0;
    std::uint64_t timer_id = 0;
    bool parked = false;
    std::function<void()> abort;
};

// Non-owning per-request deadline state shared by the body pump and the sink,
// so Response::set_read_deadline()/set_write_deadline() can change the budget
// while the handler runs. Both users live in the session iteration.
struct H1WriteDeadline {
    Deadline value;
    Deadline byte_deadline;
    std::uint64_t generation = 0;
    std::uint64_t timer_id = 0;
    bool parked = false;
    std::function<void()> abort;
};

struct H1DeadlineState {
    Deadline read;
    Deadline write;
    std::shared_ptr<simple_http::detail::DeadlineQueue> timers{};
    std::shared_ptr<H1ReadDeadline> read_clock{};
    std::shared_ptr<H1WriteDeadline> write_clock{};
};

// Replace (or clear) the read timer for the current deadline. The parked read
// itself is unbounded, so this is safe to call while it is in flight.
inline void schedule_read_clock(H1DeadlineState &state) {
    const auto clock = state.read_clock;
    if (!clock || !state.timers) {
        return;
    }
    clock->value = state.read;
    if (clock->timer_id != 0) {
        state.timers->cancel(clock->timer_id);
        clock->timer_id = 0;
    }
    if (!state.read.has_value()) {
        return;
    }
    if (expired(state.read)) {
        if (clock->parked && clock->abort) {
            clock->abort();
        }
        return;
    }
    std::weak_ptr<H1ReadDeadline> weak = clock;
    clock->timer_id = state.timers->schedule(*state.read, [weak] {
        if (const auto current = weak.lock(); current && current->parked && current->abort && expired(current->value)) {
            current->abort();
        }
    });
}

inline void cancel_read_clock(H1DeadlineState &state) {
    if (state.read_clock && state.timers && state.read_clock->timer_id != 0) {
        state.timers->cancel(state.read_clock->timer_id);
        state.read_clock->timer_id = 0;
    }
}

// The write deadline is absolute from the request head, with a per-write
// progress budget layered on top. Replacing the absolute deadline while a
// write is parked only reschedules this timer.
inline void schedule_write_clock(H1DeadlineState &state) {
    const auto clock = state.write_clock;
    if (!clock || !state.timers) {
        return;
    }
    clock->value = earliest(state.write, clock->byte_deadline);
    if (clock->timer_id != 0) {
        state.timers->cancel(clock->timer_id);
        clock->timer_id = 0;
    }
    if (!clock->value.has_value()) {
        return;
    }
    if (expired(clock->value)) {
        if (clock->parked && clock->abort) {
            clock->abort();
        }
        return;
    }
    std::weak_ptr<H1WriteDeadline> weak = clock;
    clock->timer_id = state.timers->schedule(*clock->value, [weak] {
        if (const auto current = weak.lock(); current && current->parked && current->abort && expired(current->value)) {
            current->abort();
        }
    });
}

inline void cancel_write_clock(H1DeadlineState &state) {
    if (state.write_clock && state.timers && state.write_clock->timer_id != 0) {
        state.timers->cancel(state.write_clock->timer_id);
        state.write_clock->timer_id = 0;
    }
}

template <ByteStream Stream> class H1Sink final : public ResponseSink {
  public:
    H1Sink(Stream &stream, Version version, bool head_request, bool keep_alive,
           std::function<bool()> body_keep_alive = {}, std::stop_token cancelled = {}, std::string alt_svc = {},
           H1DeadlineState *deadlines = nullptr, std::chrono::milliseconds write_byte_timeout = {},
           std::function<capy::task<bool>()> pre_drain = {}) noexcept
        : m_stream(stream), m_version(version), m_head_request(head_request), m_keep_alive(keep_alive),
          m_body_keep_alive(std::move(body_keep_alive)), m_cancelled(std::move(cancelled)),
          m_alt_svc(std::move(alt_svc)), m_deadlines(deadlines), m_write_byte_timeout(write_byte_timeout),
          m_pre_drain(std::move(pre_drain)) {}

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        co_return co_await write_all(build_head(status_code, std::move(headers), content_length, bodyless, trailers));
    }

    // One-shot fixed-length responses write the head and body without
    // concatenating them; each write_some re-arms the progress budget.
    // Streaming framing (no content_length) still sends the head before the
    // first body byte.
    capy::task<Error> send_head_and_body(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                         bool bodyless, const Headers &trailers, std::string body) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        // A chunked request body has no declared length: drain it before the
        // head goes out so `Connection: close` can be sent when it exceeds the
        // post-handler tolerance (Go's maxPostHandlerReadBytes). Streaming
        // responses use send_head() directly and keep the old timing.
        if (m_keep_alive && m_pre_drain) {
            m_keep_alive = co_await m_pre_drain();
        }
        if (!content_length.has_value()) {
            if (auto ec = co_await send_head(status_code, std::move(headers), content_length, bodyless, trailers)) {
                co_return ec;
            }
            if (!bodyless && !body.empty()) {
                co_return co_await write_body(body);
            }
            co_return Error{};
        }
        std::string out = build_head(status_code, std::move(headers), content_length, bodyless, trailers);
        if (bodyless || body.empty()) {
            co_return co_await write_all(out);
        }
        co_return co_await write_all(capy::const_buffer(out.data(), out.size()),
                                     capy::const_buffer(body.data(), body.size()));
    }

  private:
    // Builds the response head. Kept separate so the one-shot path can append
    // the body before the single write.
    std::string build_head(int status_code, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                           const Headers &trailers) {
        m_bodyless = bodyless;
        // Decide reuse before the head goes out: an unread fixed body at or over
        // the drain limit is not drained (Go's maxPostHandlerReadBytes), so the
        // connection must already say close.
        if (m_keep_alive && m_body_keep_alive && !m_body_keep_alive()) {
            m_keep_alive = false;
        }
        headers.erase(field::content_length);
        headers.erase(field::transfer_encoding);
        headers.erase(field::connection);

        std::string out;
        out.reserve(160 + headers.size() * 40);
        out += to_string(m_version == Version::Http1 ? Version::Http1 : Version::Http11);
        out += ' ';
        out += std::to_string(status_code);
        out += ' ';
        out += reason_phrase(status_code);
        out += "\r\n";

        if (!headers.contains(field::date)) {
            const std::string_view date = http_date_now();
            out.append("date: ");
            out.append(date.data(), date.size());
            out.append("\r\n");
        }
        if (!headers.contains(field::server)) {
            out.append("server: ");
            out.append(server_product.data(), server_product.size());
            out.append("\r\n");
        }
        if (!m_alt_svc.empty() && !headers.contains(field::alt_svc)) {
            append_header(out, field::alt_svc, m_alt_svc);
        }

        if (bodyless) {
            if (content_length.has_value()) {
                append_header(out, field::content_length, std::to_string(*content_length));
            }
        } else if (content_length.has_value()) {
            append_header(out, field::content_length, std::to_string(*content_length));
        } else if (m_version == Version::Http11) {
            append_header(out, field::transfer_encoding, "chunked");
            m_chunked = true;
        } else {
            m_keep_alive = false;
        }

        if (m_chunked && !trailers.empty()) {
            std::string names;
            for (const auto &[name, value] : trailers.fields()) {
                (void)value;
                if (is_forbidden_trailer_field(name) || !is_http_token(name)) {
                    continue;
                }
                if (!names.empty()) {
                    names.append(", ");
                }
                names.append(name);
            }
            if (!names.empty()) {
                append_header(out, field::trailer, names);
            }
        }

        if (!m_keep_alive) {
            append_header(out, field::connection, "close");
        } else if (m_version == Version::Http1) {
            append_header(out, field::connection, "keep-alive");
        }

        for (const auto &header : headers.fields()) {
            if (is_hop_by_hop_field(header.first) || header.first == field::content_length ||
                header.first == field::transfer_encoding) {
                continue;
            }
            // Reject injection attempts rather than emit a split response.
            if (!is_http_token(header.first) || contains_invalid_field_value(header.second)) {
                continue;
            }
            append_header(out, header.first, header.second);
        }
        out.append("\r\n");
        return out;
    }

  public:
    capy::task<Error> write_body(std::string_view data) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        if (m_bodyless) {
            co_return Error{};
        }
        if (!m_chunked) {
            co_return co_await write_all(data);
        }
        if (data.empty()) {
            co_return Error{};
        }
        std::string frame;
        frame.reserve(data.size() + 24);
        append_chunk_size(frame, data.size());
        frame.append(data);
        frame.append("\r\n");
        co_return co_await write_all(frame);
    }

    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        if (m_chunked) {
            if (!last.empty()) {
                if (auto ec = co_await write_body(last)) {
                    co_return ec;
                }
            }
            std::string end = "0\r\n";
            for (const auto &[name, value] : trailers.fields()) {
                if (is_forbidden_trailer_field(name) || !is_http_token(name) || contains_invalid_field_value(value)) {
                    continue;
                }
                append_header(end, name, value);
            }
            end.append("\r\n");
            co_return co_await write_all(end);
        }
        if (!last.empty()) {
            co_return co_await write_all(last);
        }
        co_return Error{};
    }

    [[nodiscard]] bool supports_trailers() const noexcept override { return m_version != Version::Http1; }
    [[nodiscard]] bool head_request() const noexcept override { return m_head_request; }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_keep_alive; }
    void close_after() noexcept override { m_keep_alive = false; }
    void set_upgrade_capability(UpgradeCapability *capability) noexcept { m_upgrade = capability; }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_upgrade; }

  private:
    static void append_header(std::string &out, std::string_view name, std::string_view value) {
        out.append(name.data(), name.size());
        out.append(": ");
        out.append(value.data(), value.size());
        out.append("\r\n");
    }

    static void append_chunk_size(std::string &out, std::size_t size) {
        append_hex(out, size);
        out.append("\r\n");
    }

  public:
    // Go's ResponseController: the deadline lives on the request, so it can be
    // replaced while the handler runs. A past deadline aborts a parked read or
    // write through the transport's cancel hook.
    Error set_read_deadline(Deadline deadline) override {
        if (m_deadlines == nullptr) {
            return make_error_code(std::errc::operation_not_supported);
        }
        m_deadlines->read = deadline;
        if (m_deadlines->read_clock) {
            ++m_deadlines->read_clock->generation;
            schedule_read_clock(*m_deadlines);
        } else {
            cancel_transport_if_expired(deadline);
        }
        return Error{};
    }
    Error set_write_deadline(Deadline deadline) override {
        if (m_deadlines == nullptr) {
            return make_error_code(std::errc::operation_not_supported);
        }
        m_deadlines->write = deadline;
        if (m_deadlines->write_clock) {
            ++m_deadlines->write_clock->generation;
            schedule_write_clock(*m_deadlines);
        } else {
            cancel_transport_if_expired(deadline);
        }
        return Error{};
    }

  private:
    // A failed write leaves the response framing incomplete (a chunk may be
    // half-written), so the connection cannot be reused and later writes must
    // not paper over the failure with a valid-looking terminator.
    Error note_write_failure(Error ec) noexcept {
        if (ec) {
            if (!m_write_error) {
                m_write_error = ec;
            }
            m_keep_alive = false;
        }
        return ec;
    }

    // Writes two buffers without concatenating them. Each write_some re-arms
    // the progress budget, so a large one-shot response is not bounded by a
    // single write_byte_timeout measurement.
    capy::task<Error> write_all(capy::const_buffer first, capy::const_buffer second) {
        std::array<capy::const_buffer, 2> buffers{first, second};
        for (auto buffer : buffers) {
            while (buffer.size() > 0) {
                auto [ec, written] = co_await write_some(buffer);
                if (ec) {
                    co_return note_write_failure(ec);
                }
                if (written == 0) {
                    co_return note_write_failure(make_error_code(std::errc::broken_pipe));
                }
                buffer += written;
            }
        }
        co_return Error{};
    }

    capy::task<Error> write_all(std::string_view bytes) {
        while (!bytes.empty()) {
            auto [ec, written] = co_await write_some(capy::const_buffer(bytes.data(), bytes.size()));
            if (ec) {
                co_return note_write_failure(ec);
            }
            if (written == 0) {
                co_return note_write_failure(make_error_code(std::errc::broken_pipe));
            }
            bytes.remove_prefix(written);
        }
        co_return Error{};
    }

    capy::task<std::tuple<Error, std::size_t>> write_some(capy::const_buffer buffer) {
        const auto clock = m_deadlines != nullptr ? m_deadlines->write_clock : nullptr;
        if (!clock) {
            const Deadline deadline = write_deadline();
            if (!deadline.has_value()) {
                co_return co_await m_stream.write_some(buffer);
            }
            if (expired(deadline)) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            auto [ec, written] = co_await corosio::timeout(m_stream.write_some(buffer), *deadline);
            if (ec == capy::cond::timeout) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            co_return std::tuple<Error, std::size_t>{ec, written};
        }
        for (;;) {
            const Deadline deadline = write_deadline();
            if (expired(deadline)) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            const std::uint64_t generation = clock->generation;
            clock->byte_deadline = deadline_after(m_write_byte_timeout);
            clock->parked = true;
            schedule_write_clock(*m_deadlines);
            // schedule_write_clock may abort an already-expired budget before
            // this write is pending, and cancel() cannot stop an operation that
            // has not started. Do not begin a write with no armed timer.
            if (expired(clock->value)) {
                clock->parked = false;
                cancel_write_clock(*m_deadlines);
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            auto [ec, written] = co_await m_stream.write_some(buffer);
            clock->parked = false;
            cancel_write_clock(*m_deadlines);
            if (!ec) {
                co_return std::tuple<Error, std::size_t>{ec, written};
            }
            if (expired(m_deadlines->write) || expired(clock->value)) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            if (ec == std::errc::operation_canceled && clock->generation != generation) {
                // The write deadline moved while parked; retry under it.
                continue;
            }
            co_return std::tuple<Error, std::size_t>{ec, written};
        }
    }

  private:
    [[nodiscard]] Deadline write_deadline() const noexcept {
        return operation_deadline(m_deadlines != nullptr ? m_deadlines->write : Deadline{}, m_write_byte_timeout);
    }

    void cancel_transport_if_expired(Deadline deadline) noexcept {
        if (!expired(deadline)) {
            return;
        }
        if constexpr (requires { m_stream.cancel(); }) {
            m_stream.cancel();
        }
    }

    Stream &m_stream;
    Version m_version;
    bool m_head_request;
    bool m_keep_alive;
    std::function<bool()> m_body_keep_alive;
    std::stop_token m_cancelled;
    std::string m_alt_svc;
    H1DeadlineState *m_deadlines;
    std::chrono::milliseconds m_write_byte_timeout;
    std::function<capy::task<bool>()> m_pre_drain;
    UpgradeCapability *m_upgrade = nullptr;
    bool m_bodyless = false;
    bool m_chunked = false;
    Error m_write_error{};
};

// Pull-mode body framing for one request.
template <ByteStream Stream> class H1BodyPump {
  public:
    H1BodyPump(std::string &input, Stream &stream, BodyMode mode, std::uint64_t length, H1Limits limits,
               Headers *trailers = nullptr, H1DeadlineState *deadlines = nullptr)
        : m_input(input), m_stream(stream), m_mode(mode), m_remaining(length), m_limits(limits), m_trailers(trailers),
          m_deadlines(deadlines) {}

    [[nodiscard]] bool done() const noexcept { return m_done; }
    [[nodiscard]] bool continue_sent() const noexcept { return m_continue_sent; }
    [[nodiscard]] bool timed_out() const noexcept { return m_timed_out; }

    // Reads then report operation_canceled instead of a clean EOF once the
    // request's stop token is signalled.
    void set_cancelled(std::stop_token token) noexcept { m_cancelled = std::move(token); }

    // Sent lazily on the first body read (Go's expectContinueReader). The
    // callback must not emit 100 after a final response has started.
    void set_continue_handler(std::function<capy::task<Error>()> handler) { m_continue_handler = std::move(handler); }
    void disable_continue() noexcept { m_continue_allowed = false; }

    // Whether a response head can promise keep-alive right now. Go's rule
    // (net/http maxPostHandlerReadBytes): a fixed body with at least the drain
    // limit still unread is not drained, so the connection must close. Chunked
    // length is unknown at head time; the post-handler drain decides.
    [[nodiscard]] bool body_allows_keep_alive(std::size_t drain_limit) const noexcept {
        if (m_timed_out) {
            return false;
        }
        return m_mode != BodyMode::fixed || m_done || m_remaining < drain_limit;
    }

    // Drops the consumed prefix before the next keep-alive request.
    void compact() {
        if (m_pos != 0) {
            m_input.erase(0, m_pos);
            m_pos = 0;
        }
    }

    capy::task<Result<ReadResult>> read() {
        if (m_cancelled.stop_requested()) {
            co_return Result<ReadResult>{make_error_code(std::errc::operation_canceled), {}};
        }
        if (m_done) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        if (m_sticky_error) {
            co_return Result<ReadResult>{m_sticky_error, {}};
        }
        if (m_continue_handler && m_continue_allowed && !m_continue_sent) {
            m_continue_sent = true;
            if (auto ec = co_await m_continue_handler()) {
                co_return failed(ec);
            }
        }
        for (;;) {
            switch (m_mode) {
            case BodyMode::none:
                m_done = true;
                co_return Result<ReadResult>{Error{}, ReadResult::end()};

            case BodyMode::fixed:
                if (m_remaining == 0) {
                    m_done = true;
                    co_return Result<ReadResult>{Error{}, ReadResult::end()};
                }
                if (available() == 0 && !co_await fill()) {
                    co_return failed(m_error);
                }
                {
                    const std::size_t take = static_cast<std::size_t>(
                        std::min<std::uint64_t>(m_remaining, static_cast<std::uint64_t>(available())));
                    std::string chunk = m_input.substr(m_pos, take);
                    drop_consumed(take);
                    m_remaining -= take;
                    co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(chunk))};
                }

            case BodyMode::chunked:
                if (m_phase == Phase::size) {
                    auto [ec, line] = co_await read_line();
                    if (ec) {
                        co_return failed(ec);
                    }
                    if (!parse_chunk_size(line, m_remaining)) {
                        co_return failed(make_error_code(std::errc::protocol_error));
                    }
                    m_phase = m_remaining == 0 ? Phase::trailers : Phase::data;
                    continue;
                }
                if (m_phase == Phase::data) {
                    if (m_remaining == 0) {
                        m_phase = Phase::data_crlf;
                        continue;
                    }
                    if (available() == 0 && !co_await fill()) {
                        co_return failed(m_error);
                    }
                    const std::size_t take = static_cast<std::size_t>(
                        std::min<std::uint64_t>(m_remaining, static_cast<std::uint64_t>(available())));
                    if (m_limits.max_body_bytes != 0 && m_delivered + take > m_limits.max_body_bytes) {
                        co_return failed(make_error_code(std::errc::message_size));
                    }
                    std::string chunk = m_input.substr(m_pos, take);
                    drop_consumed(take);
                    m_remaining -= take;
                    m_delivered += take;
                    co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(chunk))};
                }
                if (m_phase == Phase::data_crlf) {
                    while (available() < 2) {
                        if (!co_await fill()) {
                            co_return failed(m_error);
                        }
                    }
                    if (m_input[m_pos] != '\r' || m_input[m_pos + 1] != '\n') {
                        co_return failed(make_error_code(std::errc::protocol_error));
                    }
                    drop_consumed(2);
                    m_phase = Phase::size;
                    continue;
                }
                for (;;) {
                    auto [ec, line] = co_await read_line();
                    if (ec) {
                        co_return failed(ec);
                    }
                    if (line.empty()) {
                        m_done = true;
                        co_return Result<ReadResult>{Error{}, ReadResult::end()};
                    }
                    m_trailer_bytes += line.size();
                    if (m_trailer_bytes > m_limits.max_header_bytes) {
                        co_return failed(make_error_code(std::errc::message_size));
                    }
                    if (!store_trailer(line)) {
                        co_return failed(make_error_code(std::errc::protocol_error));
                    }
                }
            }
        }
    }

  private:
    enum class Phase { size, data, data_crlf, trailers };

    // A completed body or a protocol error is terminal: later reads must see the
    // same end/error instead of parsing the next request's bytes.
    Result<ReadResult> failed(Error error) {
        m_sticky_error = error;
        return Result<ReadResult>{error, {}};
    }

    capy::task<bool> fill() {
        std::array<char, body_read_buffer_size> buffer{};
        for (;;) {
            const Deadline deadline = m_deadlines != nullptr ? m_deadlines->read : Deadline{};
            if (expired(deadline)) {
                m_timed_out = true;
                m_error = make_error_code(std::errc::timed_out);
                co_return false;
            }
            const auto clock = m_deadlines != nullptr ? m_deadlines->read_clock : nullptr;
            const std::uint64_t generation = clock ? clock->generation : 0;
            if (clock) {
                clock->parked = true;
                schedule_read_clock(*m_deadlines);
                // The budget may have expired inside schedule_read_clock: it
                // aborts a parked operation, but this read has not started yet.
                if (expired(clock->value)) {
                    clock->parked = false;
                    cancel_read_clock(*m_deadlines);
                    m_timed_out = true;
                    m_error = make_error_code(std::errc::timed_out);
                    co_return false;
                }
            }
            // With a parked clock the transport read is unbounded and the timer
            // aborts it; otherwise bake the deadline into the read.
            const Deadline read_deadline = clock ? Deadline{} : deadline;
            auto [ec, n] = co_await detail::h1_read_some(m_stream, capy::mutable_buffer(buffer.data(), buffer.size()),
                                                         read_deadline);
            if (clock) {
                clock->parked = false;
                cancel_read_clock(*m_deadlines);
            }
            if (ec) {
                if (m_deadlines != nullptr && expired(m_deadlines->read)) {
                    m_timed_out = true;
                    m_error = make_error_code(std::errc::timed_out);
                } else if (clock && ec == std::errc::operation_canceled && clock->generation != generation) {
                    // The deadline moved while the read was parked; retry under
                    // the replacement budget instead of surfacing a cancel.
                    continue;
                } else {
                    m_error = ec;
                }
                co_return false;
            }
            if (n == 0) {
                m_error = make_error_code(std::errc::connection_reset);
                co_return false;
            }
            m_input.append(buffer.data(), n);
            co_return true;
        }
    }

    [[nodiscard]] std::size_t available() const noexcept { return m_input.size() - m_pos; }

    // A cursor keeps tiny chunks linear; compact only when the consumed prefix
    // is large enough for the memmove to be amortised.
    void drop_consumed(std::size_t n) noexcept {
        m_pos += n;
        if (m_pos >= 65536 || (m_pos >= 4096 && m_pos * 2 >= m_input.size())) {
            m_input.erase(0, m_pos);
            m_pos = 0;
        }
    }

    capy::task<Result<std::string>> read_line() {
        for (;;) {
            const std::size_t pos = m_input.find("\r\n", m_pos);
            if (pos != std::string::npos) {
                std::string line = m_input.substr(m_pos, pos - m_pos);
                drop_consumed(pos - m_pos + 2);
                co_return Result<std::string>{Error{}, std::move(line)};
            }
            if (available() > body_read_buffer_size) {
                co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
            }
            if (!co_await fill()) {
                co_return Result<std::string>{m_error, {}};
            }
        }
    }

    // A trailer field shares the header grammar. Refuse malformed lines rather
    // than silently dropping them: a framing-adjacent field the peer believes
    // was forwarded must not vanish.
    bool store_trailer(std::string_view line) {
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return false;
        }
        std::string_view name = line.substr(0, colon);
        std::string_view value = trim_ows(line.substr(colon + 1));
        if (name.empty() || !is_http_token(name)) {
            return false;
        }
        for (const unsigned char c : value) {
            if (c == '\r' || c == '\n' || c == 0) {
                return false;
            }
        }
        if (m_trailers != nullptr && !is_forbidden_trailer_field(name)) {
            m_trailers->add(std::string{name}, std::string{value});
        }
        return true;
    }

    static bool parse_chunk_size(std::string_view line, std::uint64_t &size) {
        std::uint64_t value = 0;
        bool any = false;
        for (const char c : line) {
            if (c == ';' || c == ' ' || c == '\t') {
                break;
            }
            unsigned digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<unsigned>(c - 'a') + 10;
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<unsigned>(c - 'A') + 10;
            } else {
                return false;
            }
            if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 16) {
                return false;
            }
            value = value * 16 + digit;
            any = true;
        }
        if (!any) {
            return false;
        }
        size = value;
        return true;
    }

    std::string &m_input;
    std::size_t m_pos = 0;
    Stream &m_stream;
    BodyMode m_mode;
    Phase m_phase = Phase::size;
    std::uint64_t m_remaining = 0;
    std::size_t m_delivered = 0;
    H1Limits m_limits;
    Headers *m_trailers = nullptr;
    H1DeadlineState *m_deadlines = nullptr;
    std::size_t m_trailer_bytes = 0;
    std::stop_token m_cancelled;
    std::function<capy::task<Error>()> m_continue_handler;
    bool m_continue_sent = false;
    bool m_continue_allowed = true;
    Error m_error;
    Error m_sticky_error;
    bool m_done = false;
    bool m_timed_out = false;
};

namespace detail {

// RFC 9112 §3.2.2 / Go's httpguts.ValidHostHeader: a lenient byte set, because
// the Host field historically carries zone ids and sub-delims.
inline bool valid_host_bytes(std::string_view value) {
    for (const unsigned char c : value) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum) {
            continue;
        }
        switch (c) {
        case '!':
        case '$':
        case '%':
        case '&':
        case '(':
        case ')':
        case '*':
        case '+':
        case ',':
        case '-':
        case '.':
        case ':':
        case ';':
        case '=':
        case '[':
        case ']':
        case '_':
        case '~':
            break;
        default:
            return false;
        }
    }
    return true;
}

inline bool request_keep_alive(const ParsedHead &head) {
    bool close = false;
    bool keep = false;
    head.headers.for_each(field::connection, [&](std::string_view value) {
        close = close || value_has_token(value, "close");
        keep = keep || value_has_token(value, "keep-alive");
    });
    if (head.version == Version::Http1) {
        return keep && !close;
    }
    return !close;
}

inline std::string peer_string(const corosio::tcp_socket &socket) {
    const corosio::endpoint peer = socket.remote_endpoint();
    const std::string address = peer.address().to_string();
    const bool v6 = address.find(':') != std::string::npos;
    return (v6 ? "[" + address + "]" : address) + ":" + std::to_string(peer.port());
}

// RFC 9113 §3.2: h2c Upgrade requires HTTP/1.1, `Connection: Upgrade,
// HTTP2-Settings`, an `Upgrade: h2c` token and the HTTP2-Settings field.
inline bool is_h2c_upgrade(const ParsedHead &head) {
    if (head.version != Version::Http11 || !head.headers.contains(field::http2_settings)) {
        return false;
    }
    bool connection_upgrade = false;
    bool connection_settings = false;
    head.headers.for_each(field::connection, [&](std::string_view value) {
        connection_upgrade = connection_upgrade || value_has_token(value, "upgrade");
        connection_settings = connection_settings || value_has_token(value, "http2-settings");
    });
    bool upgrade_h2c = false;
    head.headers.for_each(field::upgrade,
                          [&](std::string_view value) { upgrade_h2c = upgrade_h2c || value_has_token(value, "h2c"); });
    return connection_upgrade && connection_settings && upgrade_h2c;
}

// Candidate upgrade only: key/version are validated by WebSocketUpgrade, so a
// route can answer a malformed handshake itself.
inline bool is_websocket_upgrade(const ParsedHead &head) {
    if (head.method != Method::Get) {
        return false;
    }
    bool connection_upgrade = false;
    bool websocket = false;
    head.headers.for_each(field::connection, [&connection_upgrade](std::string_view value) {
        connection_upgrade = connection_upgrade || value_has_token(value, "upgrade");
    });
    head.headers.for_each(field::upgrade, [&websocket](std::string_view value) {
        websocket = websocket || value_has_token(value, "websocket");
    });
    return connection_upgrade && websocket;
}

template <ByteStream Stream> capy::task<Error> write_all_raw(Stream &stream, std::string_view bytes) {
    co_return co_await ::simple_http::detail::stream_write_all(stream, bytes);
}

// The upgrade response must not be able to park forever when the client stops
// reading; it uses the request's write deadline (or an explicit handshake cap).
template <ByteStream Stream>
capy::task<Error> write_all_raw_deadline(Stream &stream, std::string_view bytes, Deadline deadline) {
    if (!deadline.has_value()) {
        co_return co_await write_all_raw(stream, bytes);
    }
    if (expired(deadline)) {
        co_return make_error_code(std::errc::timed_out);
    }
    auto [ec, written] =
        co_await corosio::timeout(capy::write(stream, capy::const_buffer(bytes.data(), bytes.size())), *deadline);
    (void)written;
    co_return ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
}

// Raw short-write loop with the same absolute deadline + per-write progress
// budget used by the response sink. Used before a per-request deadline state
// exists (the h2c 101) so a peer that stops reading cannot pin the session.
template <ByteStream Stream>
capy::task<Error> write_all_raw_progress(Stream &stream, std::string_view bytes, Deadline absolute,
                                         std::chrono::milliseconds byte_budget) {
    while (!bytes.empty()) {
        const Deadline deadline = operation_deadline(absolute, byte_budget);
        if (expired(deadline)) {
            co_return make_error_code(std::errc::timed_out);
        }
        auto [ec, written] = deadline.has_value()
                                 ? co_await corosio::timeout(
                                       stream.write_some(capy::const_buffer(bytes.data(), bytes.size())), *deadline)
                                 : co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
        if (ec == capy::cond::timeout) {
            co_return make_error_code(std::errc::timed_out);
        }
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

// Go's HTTP/1 serve loop splits the wait for a reused connection's next
// request: Peek(4) runs under IdleTimeout, then the header runs under
// ReadHeaderTimeout. A fresh connection starts directly with the header
// budget. `request_start` is the t0 that ReadTimeout counts from: the moment
// the header phase begins.
struct HeadReadPlan {
    std::chrono::milliseconds idle_budget{0};
    std::chrono::milliseconds header_budget{0};
    bool wait_for_first_four{false};
};

// The parsed head plus the t0 that ReadTimeout counts from. Returned together
// so callers do not need an output parameter (F.20).
struct HeadReadResult {
    Result<ParsedHead> head;
    std::chrono::steady_clock::time_point request_start;
};

template <ByteStream Stream>
capy::task<HeadReadResult> read_head(Stream &stream, std::string &input, const H1Limits &limits, HeadReadPlan plan) {
    H1Parser parser;
    std::chrono::steady_clock::time_point request_start{};
    bool header_started = false;
    Deadline header_deadline;
    const auto start_header = [&] {
        if (!header_started) {
            header_started = true;
            request_start = std::chrono::steady_clock::now();
            header_deadline = deadline_after(plan.header_budget);
        }
    };
    // A fresh connection, or a pipelined request already buffered, has no
    // idle phase; Go starts ReadHeaderTimeout immediately.
    if (!plan.wait_for_first_four || input.size() >= 4) {
        start_header();
    }
    const Deadline idle_deadline = deadline_after(plan.idle_budget);
    // Go net/http limits a request head to MaxHeaderBytes plus one bufio read
    // buffer (4096 bytes) of slop (initialReadLimitSize). Mirror that limit so
    // acceptance does not depend on how the head was split across reads.
    const std::size_t head_limit =
        limits.max_header_bytes > std::numeric_limits<std::size_t>::max() - head_read_buffer_size
            ? std::numeric_limits<std::size_t>::max()
            : limits.max_header_bytes + head_read_buffer_size;

    for (;;) {
        if (!header_started && input.size() >= 4) {
            start_header();
        }
        const H1Parser::State state = parser.parse_head(input);
        if (state == H1Parser::State::Done) {
            if (parser.consumed() > head_limit) {
                co_return HeadReadResult{Result<ParsedHead>{make_error_code(std::errc::message_size), {}},
                                         request_start};
            }
            ParsedHead head = std::move(parser.head());
            input.erase(0, parser.consumed());
            co_return HeadReadResult{Result<ParsedHead>{Error{}, std::move(head)}, request_start};
        }
        if (state == H1Parser::State::Error) {
            co_return HeadReadResult{Result<ParsedHead>{make_error_code(std::errc::protocol_error), {}}, request_start};
        }
        if (input.size() >= head_limit) {
            co_return HeadReadResult{Result<ParsedHead>{make_error_code(std::errc::message_size), {}}, request_start};
        }
        std::array<char, head_read_buffer_size> buffer{};
        auto [ec, n] = co_await h1_read_some(stream, capy::mutable_buffer(buffer.data(), buffer.size()),
                                             header_started ? header_deadline : idle_deadline);
        if (ec) {
            co_return HeadReadResult{Result<ParsedHead>{ec, {}}, request_start};
        }
        if (n == 0) {
            co_return HeadReadResult{Result<ParsedHead>{make_error_code(std::errc::connection_reset), {}},
                                     request_start};
        }
        input.append(buffer.data(), n);
    }
}

inline Result<BodyMode> request_mode(const ParsedHead &head, const H1Limits &limits, std::uint64_t &length) {
    const bool has_te = head.headers.contains(field::transfer_encoding);
    const bool has_cl = head.headers.contains(field::content_length);
    if (has_te && has_cl) {
        return {make_error_code(std::errc::protocol_error), BodyMode::none};
    }
    if (has_te) {
        if (head.version == Version::Http1) {
            return {make_error_code(std::errc::protocol_error), BodyMode::none};
        }
        std::string_view value;
        std::size_t count = 0;
        head.headers.for_each(field::transfer_encoding, [&](std::string_view item) {
            ++count;
            value = item;
        });
        if (count != 1) {
            return {make_error_code(std::errc::protocol_error), BodyMode::none};
        }
        const std::string_view trimmed = trim_ows(value);
        if (!iequals_ci(trimmed, "chunked")) {
            return {make_error_code(std::errc::not_supported), BodyMode::none};
        }
        return {Error{}, BodyMode::chunked};
    }
    if (has_cl) {
        if (head.headers.count(field::content_length) != 1) {
            return {make_error_code(std::errc::protocol_error), BodyMode::none};
        }
        const std::string_view value = trim_ows(*head.headers.get(field::content_length));
        if (value.empty()) {
            return {make_error_code(std::errc::protocol_error), BodyMode::none};
        }
        std::uint64_t parsed = 0;
        for (const char c : value) {
            if (c < '0' || c > '9') {
                return {make_error_code(std::errc::protocol_error), BodyMode::none};
            }
            const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
            if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
                return {make_error_code(std::errc::protocol_error), BodyMode::none};
            }
            parsed = parsed * 10 + digit;
        }
        if (limits.max_body_bytes != 0 && parsed > limits.max_body_bytes) {
            // Report the declared length so the caller can decide whether it
            // is cheap to drain before closing (Go's body.Close early-close).
            length = parsed;
            return {make_error_code(std::errc::message_size), BodyMode::none};
        }
        length = parsed;
        return {Error{}, BodyMode::fixed};
    }
    return {Error{}, BodyMode::none};
}

template <ByteStream Stream>
capy::task<void> send_plain(Stream &stream, int status_code, std::string_view body, Deadline write_deadline = {},
                            std::chrono::milliseconds write_byte_timeout = {}) {
    H1DeadlineState deadlines{Deadline{}, write_deadline};
    H1Sink<Stream> sink(stream, Version::Http11, false, false, {}, {}, {}, &deadlines, write_byte_timeout);
    Response response(sink, false);
    response.status(status_code).content_type("text/plain; charset=utf-8");
    co_await response.send(std::string(body));
}

template <ByteStream Stream> capy::task<Error> drain(H1BodyPump<Stream> &pump, std::size_t limit) {
    std::size_t total = 0;
    for (;;) {
        auto [ec, result] = co_await pump.read();
        if (ec) {
            co_return ec;
        }
        if (result.eof) {
            co_return Error{};
        }
        total += result.data.size();
        if (total > limit) {
            co_return make_error_code(std::errc::message_size);
        }
    }
}

// One-shot responses drain an unread chunked body before the head so the head
// can advertise `Connection: close` when the body exceeds the tolerance. The
// pump outlives this callable (both live in the same session iteration).
template <ByteStream Stream> class H1PreDrain {
  public:
    H1PreDrain(H1BodyPump<Stream> &pump, std::size_t limit, bool expect_continue) noexcept
        : m_pump(&pump), m_limit(limit), m_expect_continue(expect_continue) {}

    capy::task<bool> operator()() const {
        if (m_pump->done()) {
            co_return true;
        }
        if (m_expect_continue && !m_pump->continue_sent()) {
            // The client is waiting for 100 Continue and will not send the body.
            co_return false;
        }
        if (const auto ec = co_await drain(*m_pump, m_limit)) {
            co_return false;
        }
        co_return true;
    }

  private:
    // Non-owning; the constructor guarantees a valid pump for this callable.
    H1BodyPump<Stream> *m_pump;
    std::size_t m_limit;
    bool m_expect_continue;
};

// Best-effort drain of a declared request body before closing, bounded by the
// same 256 KiB tolerance as Go's body.Close early-close. Only called when the
// declared remainder is at most drain_limit_bytes. Returns true when the whole
// body was consumed (the close can then be an ordinary FIN); false means the
// caller should fall back to a lingering close.
template <ByteStream Stream>
capy::task<bool> drain_declared(Stream &stream, std::string &input, std::uint64_t remaining,
                                std::chrono::milliseconds budget) {
    if (remaining <= input.size()) {
        input.erase(0, static_cast<std::size_t>(remaining));
        co_return true;
    }
    remaining -= input.size();
    input.clear();
    const auto deadline = std::chrono::steady_clock::now() + budget;
    std::array<char, body_read_buffer_size> buffer{};
    while (remaining > 0) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            co_return false;
        }
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        auto [ec, n] = co_await h1_read_some(stream, capy::mutable_buffer(buffer.data(), want), Deadline{deadline});
        if (ec || n == 0) {
            co_return false;
        }
        remaining -= n;
    }
    co_return true;
}

enum class CloseMode { normal, lingering, draining };

// Drain incoming bytes until EOF or the budget expires. Used after a
// server-initiated WebSocket close so unread octets left in flight do not turn
// the final close into an RST that discards the already-written Close frame.
template <ByteStream Stream> capy::task<void> drain_until_close(Stream &stream, std::chrono::milliseconds budget) {
    if (budget.count() <= 0) {
        co_return;
    }
    const auto deadline = std::chrono::steady_clock::now() + budget;
    std::array<char, 1024> buffer{};
    for (;;) {
        const auto left = remaining(deadline);
        if (left.count() <= 0) {
            co_return;
        }
        auto [ec, n] =
            co_await corosio::timeout(stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size())), left);
        if (ec || n == 0) {
            co_return;
        }
    }
}

// Go's closeWriteAndWait: half-close the send side (FIN for TCP, close_notify
// for TLS), optionally wait rst_avoidance_delay, then close. The wait gives
// the peer time to read the already-flushed response before the final close can
// turn the exchange into an RST. `draining` additionally consumes the peer's
// in-flight bytes (WebSocket upgrade teardown) until EOF or the same budget.
template <ByteStream Stream>
capy::task<void> finish_stream(Stream &stream, CloseMode mode, std::chrono::milliseconds delay) {
    if constexpr (requires { stream.shutdown(corosio::shutdown_send); }) {
        if (mode != CloseMode::normal) {
            // Go's CloseWrite: send FIN but keep receiving, so the peer's
            // in-flight body is accepted while it reads the response.
            (void)stream.shutdown(corosio::shutdown_send);
            if (mode == CloseMode::draining) {
                co_await drain_until_close(stream, delay);
            } else if (delay.count() > 0) {
                (void)co_await corosio::delay(delay);
            }
        } else {
            (void)stream.shutdown(corosio::shutdown_both);
        }
        stream.close();
    } else {
        // A TLS peer may never answer close_notify; bound the wait when the
        // shutdown operation supports the timeout combinator.
        if constexpr (requires { corosio::timeout(stream.shutdown(), tls_shutdown_timeout); }) {
            (void)co_await corosio::timeout(stream.shutdown(), tls_shutdown_timeout);
        } else {
            (void)co_await stream.shutdown();
        }
        if (mode == CloseMode::draining) {
            co_await drain_until_close(stream, delay);
        } else if (mode == CloseMode::lingering && delay.count() > 0) {
            (void)co_await corosio::delay(delay);
        }
    }
}

} // namespace detail

// Per-exchange cancellation state. The transport action only touches `stream`
// on the connection executor; `active` gates a cancel that outlived its
// exchange. Shared because the std::stop_callback action may be posted.
template <ByteStream Stream> struct H1CancelState {
    Stream *stream = nullptr;
    bool active = true;
};

// Byte stream over the upgraded h1 connection, replaying bytes the head reader
// already consumed before the handler subscribed.
template <ByteStream Stream> class H1TunnelStream final : public TunnelStream {
  public:
    H1TunnelStream(Stream &stream, std::string pending, std::chrono::milliseconds idle)
        : m_stream(stream), m_pending(std::move(pending)), m_idle(idle) {}

    capy::task<capy::results<std::size_t>> read_some(capy::mutable_buffer buffer) override {
        if (!m_pending.empty()) {
            const std::size_t n = std::min(buffer.size(), m_pending.size());
            std::memcpy(buffer.data(), m_pending.data(), n);
            m_pending.erase(0, n);
            co_return capy::results<std::size_t>{Error{}, n};
        }
        if (m_idle.count() <= 0) {
            auto [ec, n] = co_await m_stream.read_some(buffer);
            co_return capy::results<std::size_t>{ec, n};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.read_some(buffer), m_idle);
        co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec, n};
    }

    capy::task<capy::results<std::size_t>> write_some(capy::const_buffer buffer) override {
        if (m_idle.count() <= 0) {
            auto [ec, n] = co_await m_stream.write_some(buffer);
            co_return capy::results<std::size_t>{ec, n};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.write_some(buffer), m_idle);
        co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec, n};
    }

  private:
    Stream &m_stream;
    std::string m_pending;
    std::chrono::milliseconds m_idle;
};

template <ByteStream Stream> class H1PreparedUpgrade final : public PreparedUpgrade {
  public:
    H1PreparedUpgrade(Stream &stream, std::string &input, Response &response, WebSocketOptions options,
                      std::string accept_key, std::string protocol, std::string extensions,
                      const H1Limits *limits = nullptr)
        : m_stream(stream), m_input(input), m_response(response), m_options(std::move(options)),
          m_accept_key(std::move(accept_key)), m_protocol(std::move(protocol)), m_extensions(std::move(extensions)),
          m_limits(limits) {}

    capy::task<Result<std::unique_ptr<WebSocket>>> accept() override {
        if (m_done) {
            co_return Result<std::unique_ptr<WebSocket>>{make_error_code(WebSocketErrc::already_started), nullptr};
        }
        m_done = true;
        m_response.status(status::switching_protocols);
        m_response.mark_upgraded();
        const std::string head = response_head(nullptr);
        if (auto ec = co_await detail::write_all_raw_deadline(m_stream, head, upgrade_deadline())) {
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
        co_return Result<std::unique_ptr<WebSocket>>{
            Error{},
            std::make_unique<WebSocket>(capy::any_stream(&m_stream), std::move(m_options), std::move(m_input))};
    }

    capy::task<Result<std::unique_ptr<TunnelStream>>> accept_tunnel(Headers response_headers,
                                                                    TunnelOptions options) override {
        if (m_done) {
            co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(WebSocketErrc::already_started), nullptr};
        }
        m_done = true;
        m_response.status(status::switching_protocols);
        m_response.mark_upgraded();
        const std::string head = response_head(&response_headers);
        if (auto ec = co_await detail::write_all_raw_deadline(m_stream, head, upgrade_deadline())) {
            co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
        }
        co_return Result<std::unique_ptr<TunnelStream>>{
            Error{}, std::make_unique<H1TunnelStream<Stream>>(m_stream, std::move(m_input), options.idle_timeout)};
    }

  private:
    // net/http's Hijack clears the HTTP read/write deadlines; gorilla then
    // applies a fresh absolute write deadline for the 101 only when
    // HandshakeTimeout > 0 (its default is no deadline). Neither the request's
    // WriteTimeout nor WriteByteTimeout carries across the upgrade.
    [[nodiscard]] Deadline upgrade_deadline() const noexcept {
        if (m_limits == nullptr || m_limits->websocket_handshake_timeout.count() <= 0) {
            return Deadline{};
        }
        return deadline_after(m_limits->websocket_handshake_timeout);
    }

    std::string response_head(const Headers *extra) const {
        std::string head;
        head.reserve(240);
        head += "HTTP/1.1 101 Switching Protocols\r\n";
        head += "upgrade: websocket\r\n";
        head += "connection: Upgrade\r\n";
        head += "sec-websocket-accept: ";
        head += m_accept_key;
        head += "\r\n";
        if (extra == nullptr) {
            if (!m_protocol.empty()) {
                head += "sec-websocket-protocol: ";
                head += m_protocol;
                head += "\r\n";
            }
            if (!m_extensions.empty()) {
                head += "sec-websocket-extensions: ";
                head += m_extensions;
                head += "\r\n";
            }
        } else {
            for (const auto &[name, value] : extra->fields()) {
                if (!::simple_http::detail::websocket_tunnel_header_allowed(name, value)) {
                    continue;
                }
                head += name;
                head += ": ";
                head += value;
                head += "\r\n";
            }
        }
        head += "\r\n";
        return head;
    }

    Stream &m_stream;
    std::string &m_input;
    Response &m_response;
    WebSocketOptions m_options;
    std::string m_accept_key;
    std::string m_protocol;
    std::string m_extensions;
    const H1Limits *m_limits = nullptr;
    bool m_done = false;
};

template <ByteStream Stream> class H1UpgradeCapability final : public UpgradeCapability {
  public:
    H1UpgradeCapability(Stream &stream, std::string &input, const H1Limits &limits) noexcept
        : m_stream(stream), m_input(input), m_limits(limits) {}

    capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &req, Response &res,
                                                                 const WebSocketUpgradeOptions &options) override {
        if (!req.is_websocket() || req.method() != Method::Get || req.version() != Version::Http11) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::not_websocket), nullptr};
        }
        const auto key = req.header(field::sec_websocket_key);
        if (!key.has_value() || key->size() != 24) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::missing_key), nullptr};
        }
        auto negotiation = ::simple_http::detail::websocket_negotiate(
            req, options, options.compression.value_or(m_limits.websocket_compression));
        if (negotiation.error) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{negotiation.error, nullptr};
        }
        WebSocketDeflateConfig deflate = std::move(negotiation.deflate);
        std::string protocol = std::move(negotiation.protocol);

        const auto accept = websocket_accept_key(*key);
        if (!accept.has_value()) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(std::errc::protocol_error), nullptr};
        }

        WebSocketOptions ws_options;
        ws_options.max_message_bytes = m_limits.websocket_max_message_bytes;
        ws_options.read_timeout = m_limits.effective_websocket_read_timeout();
        ws_options.write_timeout = m_limits.effective_websocket_write_timeout();
        ws_options.deflate = deflate;

        co_return Result<std::unique_ptr<PreparedUpgrade>>{
            Error{}, std::make_unique<H1PreparedUpgrade<Stream>>(m_stream, m_input, res, std::move(ws_options), *accept,
                                                                 std::move(protocol),
                                                                 websocket_deflate_response_value(deflate), &m_limits)};
    }

  private:
    Stream &m_stream;
    std::string &m_input;
    const H1Limits &m_limits;
};

template <ByteStream Stream>
capy::task<void> session(Stream stream, Router &router, H1Limits limits, std::string peer, std::string initial = {},
                         bool secure = false, std::optional<H2cUpgradeConfig> h2c = std::nullopt,
                         corosio::io_context *context = nullptr) {
    std::string input = std::move(initial);
    bool lingering_close = false;
    bool upgraded_close = false;
    bool first_request = true;
    // One timer queue per connection, used only when the caller supplied the
    // worker context (the Server always does). Without it, reads fall back to
    // a deadline baked into each read.
    std::shared_ptr<simple_http::detail::DeadlineQueue> deadline_timers;
    if (context != nullptr) {
        deadline_timers = std::make_shared<simple_http::detail::DeadlineQueue>(*context);
        deadline_timers->start();
    }
    struct TimerStopGuard {
        std::shared_ptr<simple_http::detail::DeadlineQueue> queue;
        ~TimerStopGuard() {
            if (queue) {
                queue->stop();
            }
        }
    } timer_stop_guard{deadline_timers};
    for (;;) {
        lingering_close = false;
        const detail::HeadReadPlan plan{
            .idle_budget = first_request ? std::chrono::milliseconds{0} : limits.effective_idle_timeout(),
            .header_budget = limits.effective_read_header_timeout(),
            .wait_for_first_four = !first_request,
        };
        auto head_read = co_await detail::read_head(stream, input, limits, plan);
        const std::chrono::steady_clock::time_point request_start = head_read.request_start;
        auto [head_ec, head] = std::move(head_read.head);
        first_request = false;
        if (head_ec == capy::cond::timeout) {
            head_ec = make_error_code(std::errc::timed_out);
        }
        if (head_ec) {
            if (head_ec != std::errc::connection_reset && head_ec != std::errc::operation_canceled &&
                head_ec != std::errc::timed_out && head_ec != capy::cond::eof &&
                head_ec != capy::cond::stream_truncated) {
                const int code =
                    head_ec == std::errc::message_size ? status::request_header_fields_too_large : status::bad_request;
                co_await detail::send_plain(stream, code, "bad request\n",
                                            detail::deadline_after(limits.effective_write_timeout()),
                                            std::chrono::milliseconds{0});
                // The peer may still be writing head bytes; give it time to
                // read the error before the final close (Go errTooLarge).
                lingering_close = true;
            }
            break;
        }

        const Method method = head.method;
        const Version version = head.version;
        const bool head_request = method == Method::Head;
        const bool keep_alive = detail::request_keep_alive(head);

        // RFC 9112 §3.2.2: absolute-form overrides the Host field.
        if (head.absolute_form) {
            head.headers.erase(field::host);
            head.headers.add_lower(field::host, head.authority);
        }

        // RFC 9112 §3.2: HTTP/1.1 requires exactly one Host; duplicates are a
        // smuggling vector on every version.
        const std::size_t hosts = head.headers.count(field::host);
        if (hosts > 1 || (version == Version::Http11 && hosts == 0)) {
            co_await detail::send_plain(stream, status::bad_request, "bad host\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0});
            lingering_close =
                head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
            break;
        }
        if (const auto host = head.headers.get(field::host); host.has_value() && !detail::valid_host_bytes(*host)) {
            co_await detail::send_plain(stream, status::bad_request, "bad host\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0});
            lingering_close =
                head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
            break;
        }

        std::uint64_t body_length = 0;
        auto [mode_ec, mode] = detail::request_mode(head, limits, body_length);
        if (mode_ec) {
            const int code = mode_ec == std::errc::message_size    ? status::payload_too_large
                             : mode_ec == std::errc::not_supported ? status::not_implemented
                                                                   : status::bad_request;
            co_await detail::send_plain(stream, code, "bad request\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0});
            bool expects_continue = false;
            if (version == Version::Http11) {
                head.headers.for_each(field::expect, [&expects_continue](std::string_view value) {
                    expects_continue = expects_continue || value_has_token(value, "100-continue");
                });
            }
            const bool body_may_follow =
                head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
            lingering_close = body_may_follow;
            if (expects_continue) {
                // The peer is waiting for 100 and will not send the body.
                lingering_close = false;
            } else if (mode_ec == std::errc::message_size && body_length <= limits.drain_limit_bytes) {
                // Go body.Close early-close: a small declared body is drained
                // so the peer's write completes and the close is a plain FIN.
                lingering_close =
                    !co_await detail::drain_declared(stream, input, body_length, limits.rst_avoidance_delay);
            }
            break;
        }

        // A `Content-Length: 0` request has no body to replay; treat it like
        // bodyless for upgrade purposes.
        const bool no_request_body = mode == BodyMode::none || (mode == BodyMode::fixed && body_length == 0);

        // RFC 9113 §3.2 h2c Upgrade: answer 101 and replay this request as
        // stream 1. Only bodyless requests are upgraded; a request with a body
        // must have been sent before the 101, and this server does not replay
        // bodies across the switch.
        if (h2c.has_value() && h2c->context != nullptr && no_request_body && detail::is_h2c_upgrade(head)) {
            h2::H2UpgradeRequest replay;
            replay.method = method;
            replay.method_token = head.method_token;
            replay.target = head.target;
            replay.headers = head.headers;
            replay.headers.erase(field::connection);
            replay.headers.erase(field::upgrade);
            replay.headers.erase(field::http2_settings);
            if (auto ec = co_await detail::write_all_raw_progress(
                    stream, "HTTP/1.1 101 Switching Protocols\r\nconnection: Upgrade\r\nupgrade: h2c\r\n\r\n",
                    detail::deadline_after(limits.effective_write_timeout()), limits.effective_write_byte_timeout())) {
                break;
            }
            co_await h2::session(std::move(stream), router, h2c->h2_limits, std::move(peer), *h2c->context,
                                 std::move(input), secure, std::move(replay));
            co_return;
        }

        // 100-continue is sent when the handler first reads the body, so a
        // rejection can be answered without inviting the upload.
        bool expect_continue = false;
        if (version == Version::Http11 && mode != BodyMode::none && !(mode == BodyMode::fixed && body_length == 0)) {
            head.headers.for_each(field::expect, [&expect_continue](std::string_view value) {
                expect_continue = expect_continue || value_has_token(value, "100-continue");
            });
        }

        auto trailers = std::make_shared<Headers>();
        // Go's ReadTimeout is absolute from the start of the request; the
        // header phase consumes the same budget.
        const auto read_budget = limits.effective_read_timeout();
        const Deadline body_deadline = read_budget.count() > 0 ? Deadline{request_start + read_budget} : Deadline{};
        H1DeadlineState deadlines{body_deadline, Deadline{}};
        deadlines.timers = deadline_timers;
        // The parked-clock design aborts a blocked read/write through
        // transport cancel(). Without it the timer has no way to interrupt the
        // operation, so keep the baked-deadline path instead of silently
        // disabling the timeout.
        if (deadline_timers) {
            if constexpr (requires { stream.cancel(); }) {
                deadlines.read_clock = std::make_shared<H1ReadDeadline>();
                deadlines.read_clock->value = body_deadline;
                deadlines.write_clock = std::make_shared<H1WriteDeadline>();
                deadlines.read_clock->abort = [&stream] { stream.cancel(); };
                deadlines.write_clock->abort = [&stream] { stream.cancel(); };
            }
        }
        H1BodyPump<Stream> pump(input, stream, mode, body_length, limits, trailers.get(), &deadlines);
        auto cancel_state = std::make_shared<H1CancelState<Stream>>();
        cancel_state->stream = &stream;
        Body body([&pump]() -> capy::task<Result<ReadResult>> { co_return co_await pump.read(); }, std::move(trailers));
        const bool websocket_candidate = no_request_body && detail::is_websocket_upgrade(head);
        Request request(method, std::move(head.method_token), version, std::move(head.target), std::move(head.headers),
                        std::move(body), peer, keep_alive, secure, context, router.state_ptr());
        request.set_websocket(websocket_candidate);
        pump.set_cancelled(request.stop_token());
        // h1 has one operation in flight at a time, so cancelling the transport
        // aborts a parked body read or response write. The stop token is what
        // body reads and the sink observe; the connection closes when the
        // handler returns.
        request.set_cancel_handler([cancel_state] {
            if (!cancel_state->active) {
                return;
            }
            if constexpr (requires { cancel_state->stream->cancel(); }) {
                cancel_state->stream->cancel();
            }
        });
        // Chunked bodies have no declared length, so the one-shot response path
        // drains them before writing the head. This lets the head carry
        // `Connection: close` when the body exceeds the tolerance, matching Go.
        std::function<capy::task<bool>()> pre_drain;
        if (mode == BodyMode::chunked) {
            pre_drain = detail::H1PreDrain<Stream>{pump, limits.drain_limit_bytes, expect_continue};
        }
        deadlines.write = detail::deadline_after(limits.effective_write_timeout());
        const auto write_byte_timeout = limits.effective_write_byte_timeout();
        H1Sink<Stream> sink(
            stream, version, head_request, keep_alive,
            [&pump, limit = limits.drain_limit_bytes, expect_continue] {
                if (expect_continue && !pump.continue_sent() && !pump.done()) {
                    return false;
                }
                return pump.body_allows_keep_alive(limit);
            },
            request.stop_token(), limits.alt_svc, &deadlines, write_byte_timeout, std::move(pre_drain));
        H1UpgradeCapability<Stream> upgrade_capability(stream, input, limits);
        sink.set_upgrade_capability(&upgrade_capability);
        Response response(sink, head_request);
        if (expect_continue) {
            pump.set_continue_handler([&stream, &response, &deadlines]() -> capy::task<Error> {
                if (response.started()) {
                    co_return Error{};
                }
                constexpr std::string_view continue_head = "HTTP/1.1 100 Continue\r\n\r\n";
                // net/http writes 100-continue under the request's absolute
                // WriteTimeout; there is no per-byte budget on HTTP/1.
                const Deadline deadline = deadlines.write;
                if (!deadline.has_value()) {
                    co_return co_await detail::write_all_raw(stream, continue_head);
                }
                if (detail::expired(deadline)) {
                    co_return make_error_code(std::errc::timed_out);
                }
                auto [ec, written] = co_await corosio::timeout(
                    capy::write(stream, capy::const_buffer(continue_head.data(), continue_head.size())), *deadline);
                (void)written;
                co_return ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            });
        }

        bool threw = false;
        try {
            co_await router.dispatch(request, response);
        } catch (...) {
            // A handler may throw anything; h2/h3 already use catch-all, and an
            // exception escaping here would skip finish_stream and terminate.
            threw = true;
        }
        pump.disable_continue();
        // The token is signalled synchronously even when the transport action
        // is still queued on this executor.
        cancel_state->active = false;
        if (response.upgraded()) {
            // The upgraded protocol (WebSocket) owns its own close handshake
            // and the peer may still be sending frames when the handler
            // returns. Half-close and drain so the final Write/Close frames
            // survive instead of being discarded by an RST.
            upgraded_close = true;
            break;
        }
        if (request.cancelled()) {
            break;
        }
        if (threw) {
            if (!response.started()) {
                response.clear_bad_status();
                response.status(status::internal_server_error);
                co_await response.send("internal server error\n");
            } else {
                sink.close_after();
            }
        }

        if (!response.started()) {
            response.clear_bad_status();
            response.status(status::internal_server_error);
            co_await response.send("internal server error\n");
        }

        if (!response.finished()) {
            // A started response without its terminator cannot be reused.
            sink.close_after();
        }

        // Only a request that actually declared a body can leave bytes in
        // flight; a bodyless request must not pay the RST-avoidance delay.
        if (!no_request_body && !pump.done()) {
            if (sink.keep_alive()) {
                if (expect_continue && !pump.continue_sent()) {
                    // The client is waiting for 100 and will not send the body.
                    sink.close_after();
                } else {
                    const auto drain_ec = co_await detail::drain(pump, limits.drain_limit_bytes);
                    if (drain_ec) {
                        sink.close_after();
                        lingering_close = true;
                    }
                }
            } else {
                // The response closes the connection while request bytes may
                // still be in flight: mirror Go's closeWriteAndWait.
                lingering_close = true;
            }
        }
        if (pump.timed_out()) {
            // A request whose body read missed its absolute deadline cannot
            // leave the connection in a reusable state.
            sink.close_after();
        }
        pump.compact();

        if (!sink.keep_alive()) {
            break;
        }
    }

    const auto close_mode = upgraded_close    ? detail::CloseMode::draining
                            : lingering_close ? detail::CloseMode::lingering
                                              : detail::CloseMode::normal;
    co_await detail::finish_stream(stream, close_mode, limits.rst_avoidance_delay);
}

} // namespace simple_http::h1
