#pragma once

// HTTP/1.1 server connection. One coroutine owns the stream, the parse buffer
// and the response framing; a handler runs inline inside that coroutine.
// Templated on the stream so plaintext TCP and TLS share the same framing.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/types.h"
#include "simple_http/core/version.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stop_cancel.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/chunked_line.h"
#include "simple_http/engine/h1/parser.h"
#include "simple_http/engine/h2/session.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/websocket/upgrade.h"
#include "simple_http/websocket/websocket.h"
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/detail/timer.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http::h1 {

using simple_http::detail::Deadline;
using simple_http::detail::deadline_after;
using simple_http::detail::deadline_from;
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
using simple_http::detail::deadline_from;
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

// Awaits one transport operation under the caller-owned stop_source exposed to
// H1Timer. The source lives in the awaiting coroutine's frame, so requesting
// stop aborts only this direction while a concurrent operation keeps running.
template <class Awaiter> class scoped_stop_operation {
  public:
    scoped_stop_operation(Awaiter &&awaiter, std::stop_source &source)
        : m_source(&source), m_inner(std::move(awaiter)) {}
    scoped_stop_operation(const scoped_stop_operation &) = delete;
    scoped_stop_operation &operator=(const scoped_stop_operation &) = delete;
    scoped_stop_operation(scoped_stop_operation &&other) noexcept(std::is_nothrow_move_constructible_v<Awaiter>)
        : m_source(other.m_source), m_inner_env(other.m_inner_env), m_inner(std::move(other.m_inner)) {}
    scoped_stop_operation &operator=(scoped_stop_operation &&) = delete;
    ~scoped_stop_operation() { destroy_parent_callback(); }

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

} // namespace detail

// Enables RFC 9113 §3.2 h2c Upgrade on a plaintext HTTP/1.1 connection. Only
// the sniffing listener passes it; TLS never allows Upgrade, and a declared
// HTTP/1.x listener must answer 200, not 101.
struct H2cUpgradeConfig {
    H2Limits h2_limits{};
    corosio::io_context *context = nullptr;
};

enum class BodyMode { none, fixed, chunked };

// Per-connection deadline timer. H1 has at most one read and one write in
// flight, so two reusable slots replace a per-operation timeout wrapper.
// Operations park unbounded on the transport and register their absolute
// deadline here; the watcher cancels the transport when the earliest parked
// deadline expires. Deadlines that move later do not wake the watcher: it
// re-reads the slots when its current timer fires. Only an earlier deadline
// interrupts the pending timer wait.
template <ByteStream Stream> class H1Timer {
  public:
    // Each operation direction owns one reusable stop_source. Normal
    // completions hand the same state to the next operation; only a timeout
    // (which leaves the token permanently stopped) allocates a fresh one.
    struct Slot {
        Deadline deadline;
        std::uint64_t generation = 0;
        std::stop_source source;
        bool parked = false;
        bool aborted = false;
    };

    H1Timer(corosio::io_context &context, Stream &stream) : m_state(std::make_shared<State>(context, stream)) {}

    void start() {
        if (m_started) {
            return;
        }
        m_started = true;
        auto state = m_state;
        capy::run_async(state->context->get_executor())(run(std::move(state)));
    }

    void stop() noexcept { m_state->stop(); }

    std::uint64_t park_read(Deadline deadline) { return m_state->park(m_state->read, deadline); }
    void unpark_read() noexcept { m_state->unpark(m_state->read); }
    std::stop_source &read_source() noexcept { return m_state->read.source; }
    std::uint64_t park_write(Deadline deadline) { return m_state->park(m_state->write, deadline); }
    void unpark_write() noexcept { m_state->unpark(m_state->write); }
    std::stop_source &write_source() noexcept { return m_state->write.source; }

    void update_read_deadline(Deadline deadline) { m_state->update(m_state->read, deadline); }
    void update_write_deadline(Deadline deadline) { m_state->update(m_state->write, deadline); }

    [[nodiscard]] bool read_parked() const noexcept { return m_state->read.parked; }
    [[nodiscard]] bool write_parked() const noexcept { return m_state->write.parked; }
    [[nodiscard]] std::uint64_t read_generation() const noexcept { return m_state->read.generation; }
    [[nodiscard]] std::uint64_t write_generation() const noexcept { return m_state->write.generation; }
    [[nodiscard]] bool read_aborted(std::uint64_t generation) const noexcept {
        return m_state->read.aborted && m_state->read.generation == generation;
    }
    [[nodiscard]] bool write_aborted(std::uint64_t generation) const noexcept {
        return m_state->write.aborted && m_state->write.generation == generation;
    }

  private:
    struct State {
        State(corosio::io_context &ctx, Stream &stream_ref) : context(&ctx), stream(&stream_ref) {}

        [[nodiscard]] Deadline next_deadline() const noexcept {
            Deadline best;
            if (read.parked && read.deadline.has_value() && !read.aborted) {
                best = earliest(best, read.deadline);
            }
            if (write.parked && write.deadline.has_value() && !write.aborted) {
                best = earliest(best, write.deadline);
            }
            return best;
        }

        void abort_due(std::chrono::steady_clock::time_point now) noexcept {
            for (Slot *slot : {&read, &write}) {
                if (slot->parked && slot->deadline.has_value() && !slot->aborted && *slot->deadline <= now) {
                    slot->aborted = true;
                    slot->source.request_stop();
                }
            }
        }

        // Re-arm only when the new earliest deadline is earlier than the one
        // the watcher is sleeping on. A later deadline is picked up when the
        // current timer fires.
        void request_update() {
            const Deadline next = next_deadline();
            if (!next.has_value()) {
                return;
            }
            if (timer.has_value()) {
                if (*next < scheduled) {
                    // Cancels the pending wait; the watcher recomputes on resume.
                    timer.reset();
                }
            } else {
                wake.set();
            }
        }

        std::uint64_t park(Slot &slot, Deadline deadline) {
            if (slot.source.stop_requested()) {
                slot.source = std::stop_source{};
            }
            slot.deadline = deadline;
            slot.parked = true;
            slot.aborted = false;
            const std::uint64_t generation = ++slot.generation;
            request_update();
            return generation;
        }

        void unpark(Slot &slot) noexcept {
            slot.parked = false;
            // Leave `aborted` readable by the caller's generation check; the
            // next park resets it.
        }

        void update(Slot &slot, Deadline deadline) {
            if (slot.deadline == deadline) {
                // The effective deadline did not move (for example the request
                // still has the same per-progress write_byte_timeout). Do not
                // advance the generation: a progress timeout that fired must
                // not be mistaken for a deadline replacement and retried.
                return;
            }
            slot.deadline = deadline;
            ++slot.generation;
            slot.aborted = false;
            if (!slot.parked || !deadline.has_value()) {
                return;
            }
            if (expired(deadline)) {
                slot.aborted = true;
                slot.source.request_stop();
                return;
            }
            request_update();
        }

        void stop() noexcept {
            if (stopped) {
                return;
            }
            stopped = true;
            if (timer.has_value()) {
                timer.reset();
            }
            wake.set();
        }

        corosio::io_context *context;
        Stream *stream;
        Slot read;
        Slot write;
        std::optional<corosio::detail::timer> timer;
        std::chrono::steady_clock::time_point scheduled{};
        capy::async_event wake;
        bool stopped = false;
    };

    static capy::task<void> run(std::shared_ptr<State> state) {
        while (!state->stopped) {
            const Deadline next = state->next_deadline();
            if (!next.has_value()) {
                state->wake.clear();
                auto [ec] = co_await state->wake.wait();
                (void)ec;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (*next <= now) {
                state->abort_due(now);
                continue;
            }
            state->timer.emplace(*state->context);
            state->scheduled = *next;
            state->timer->expires_at(*next);
            auto [ec] = co_await state->timer->wait();
            (void)ec;
            if (state->timer.has_value()) {
                state->timer.reset();
            }
        }
    }

    std::shared_ptr<State> m_state;
    bool m_started = false;
};

template <ByteStream Stream> struct H1DeadlineState {
    Deadline read;
    Deadline write;
    Deadline write_byte_deadline;
    std::shared_ptr<H1Timer<Stream>> timer;
    // Used only in the no-timer fallback so a past deadline cancels a parked
    // operation of the matching direction, not an unrelated transfer.
    bool read_parked = false;
    bool write_parked = false;
};

enum class H1PreDrainOutcome { KeepAlive, Close, TooLarge };

// Transport outcomes that mean the peer is gone (as opposed to a timeout or a
// request-level protocol/size rejection).
inline bool is_peer_disconnect_error(const Error &ec) noexcept {
    return ec == std::errc::connection_reset || ec == std::errc::broken_pipe || ec == std::errc::connection_aborted ||
           ec == std::errc::not_connected || ec == capy::cond::eof || ec == capy::cond::stream_truncated;
}

template <ByteStream Stream> class H1Sink final : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    H1Sink(Stream &stream, Version version, bool head_request, bool keep_alive,
           std::function<bool()> body_keep_alive = {}, std::stop_token cancelled = {}, std::string alt_svc = {},
           H1DeadlineState<Stream> *deadlines = nullptr, std::chrono::milliseconds write_byte_timeout = {},
           std::function<capy::task<H1PreDrainOutcome>()> pre_drain = {}, std::string *head_buffer = nullptr,
           Request *request = nullptr) noexcept
        : m_stream(stream), m_version(version), m_head_request(head_request), m_keep_alive(keep_alive),
          m_body_keep_alive(std::move(body_keep_alive)), m_cancelled(std::move(cancelled)),
          m_alt_svc(std::move(alt_svc)), m_deadlines(deadlines), m_write_byte_timeout(write_byte_timeout),
          m_pre_drain(std::move(pre_drain)), m_head_buffer(head_buffer), m_request(request) {}

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        const bool close_requested = !m_keep_alive || headers.any_value(field::connection, [](std::string_view value) {
            return value_has_token(value, "close");
        });
        const H1PreDrainOutcome pre = co_await maybe_pre_drain(close_requested);
        if (pre == H1PreDrainOutcome::TooLarge) {
            co_return co_await send_too_large();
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
        const bool close_requested = !m_keep_alive || headers.any_value(field::connection, [](std::string_view value) {
            return value_has_token(value, "close");
        });
        const H1PreDrainOutcome pre = co_await maybe_pre_drain(close_requested);
        if (pre == H1PreDrainOutcome::TooLarge) {
            co_return co_await send_too_large();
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
        std::string &out = build_head(status_code, std::move(headers), content_length, bodyless, trailers);
        if (bodyless || body.empty()) {
            co_return co_await write_all(out);
        }
        const Error ec = co_await write_all(capy::const_buffer(out.data(), out.size()),
                                            capy::const_buffer(body.data(), body.size()));
        if (!ec && !bodyless) {
            m_actual_body_bytes += body.size();
        }
        co_return ec;
    }

  private:
    // Drain the unread request body before the response head goes out so the
    // head can advertise `Connection: close`, matching Go's WriteHeader
    // maxPostHandlerReadBytes behavior for fixed and chunked bodies, streaming
    // and one-shot responses alike.
    capy::task<H1PreDrainOutcome> maybe_pre_drain(bool close_requested = false) {
        if (m_pre_drained) {
            co_return m_pre_drain_outcome;
        }
        m_pre_drained = true;
        if (m_request != nullptr && (m_request->body().moved_out() || !m_request->body().valid())) {
            // The handler moved the Body out (it may be read by another task).
            // The connection owns the only input/pump and must not be reused or
            // drained concurrently. The sticky moved_out flag keeps this true
            // even if a replacement Body was installed afterwards.
            m_keep_alive = false;
            m_pre_drain_outcome = H1PreDrainOutcome::Close;
            co_return m_pre_drain_outcome;
        }
        if (close_requested) {
            // The response is already closing the connection; do not block the
            // head waiting for a request body the peer may never finish sending.
            m_keep_alive = false;
            m_pre_drain_outcome = H1PreDrainOutcome::Close;
            co_return m_pre_drain_outcome;
        }
        if (m_keep_alive && m_pre_drain) {
            m_pre_drain_outcome = co_await m_pre_drain();
            if (m_pre_drain_outcome != H1PreDrainOutcome::KeepAlive) {
                m_keep_alive = false;
            }
        }
        co_return m_pre_drain_outcome;
    }

    // Replaces a response with a complete 413 message when draining the
    // request body proved it exceeded max_body_bytes before the head went out.
    capy::task<Error> send_too_large() {
        static constexpr std::string_view body = "payload too large\n";
        Headers headers;
        headers.add_lower(field::content_type, "text/plain; charset=utf-8");
        m_keep_alive = false;
        std::string &out =
            build_head(status::payload_too_large, std::move(headers), body.size(), m_head_request, Headers{});
        m_bodyless = true; // ignore any later handler writes after the 413
        if (m_head_request) {
            co_return co_await write_all(out);
        }
        const Error ec = co_await write_all(capy::const_buffer(out.data(), out.size()),
                                            capy::const_buffer(body.data(), body.size()));
        if (!ec) {
            m_actual_body_bytes += body.size();
        }
        co_return ec;
    }

    // Builds the response head. Kept separate so the one-shot path can append
    // the body before the single write.
    std::string &build_head(int status_code, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                            const Headers &trailers) {
        m_bodyless = bodyless;
        m_chunked = false;
        m_declared_length.reset();
        m_body_written = 0;
        m_actual_status = status_code;
        m_actual_body_bytes = 0;
        // Decide reuse before the head goes out: an unread fixed body at or over
        // the drain limit is not drained (Go's maxPostHandlerReadBytes), so the
        // connection must already say close.
        if (m_keep_alive && m_body_keep_alive && !m_body_keep_alive()) {
            m_keep_alive = false;
        }
        headers.erase(field::content_length);
        headers.erase(field::transfer_encoding);
        // A handler may explicitly ask for the connection to close; honour it
        // before the hop-by-hop Connection field is stripped.
        if (headers.any_value(field::connection,
                              [](std::string_view value) { return value_has_token(value, "close"); })) {
            m_keep_alive = false;
        }
        headers.erase(field::connection);

        std::string &out = m_head_buffer != nullptr ? *m_head_buffer : m_local_head;
        out.clear();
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
            m_declared_length = content_length;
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

        const bool wants_upgrade = status_code == status::upgrade_required && headers.contains(field::upgrade);
        if (!m_keep_alive) {
            append_header(out, field::connection, wants_upgrade ? "close, upgrade" : "close");
        } else if (wants_upgrade) {
            append_header(out, field::connection, field::upgrade);
        } else if (m_version == Version::Http1) {
            append_header(out, field::connection, "keep-alive");
        }

        for (const auto &header : headers.fields()) {
            const bool allow_upgrade_426 = wants_upgrade && header.first == field::upgrade;
            // Proxy-Authenticate is a hop-by-hop field in forwarding, but a
            // server answering 407 (Gin BasicAuthForProxy / proxy middleware)
            // must be able to send the challenge to its own client.
            const bool allow_proxy_challenge = header.first == field::proxy_authenticate;
            if ((is_hop_by_hop_field(header.first) && !allow_upgrade_426 && !allow_proxy_challenge) ||
                header.first == field::content_length || header.first == field::transfer_encoding) {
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
            if (m_declared_length.has_value()) {
                if (m_body_written > *m_declared_length || data.size() > *m_declared_length - m_body_written) {
                    co_return note_write_failure(make_error_code(std::errc::message_size));
                }
                m_body_written += data.size();
            }
            const Error ec = co_await write_all(data);
            if (!ec) {
                m_actual_body_bytes += data.size();
            }
            co_return ec;
        }
        if (data.empty()) {
            co_return Error{};
        }
        std::string frame;
        frame.reserve(data.size() + 24);
        append_chunk_size(frame, data.size());
        frame.append(data);
        frame.append("\r\n");
        const Error ec = co_await write_all(frame);
        if (!ec) {
            m_actual_body_bytes += data.size();
        }
        co_return ec;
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
            if (const auto ec = co_await write_body(last)) {
                co_return ec;
            }
        }
        if (!m_bodyless && m_declared_length.has_value() && m_body_written < *m_declared_length) {
            // Sending fewer bytes than advertised would desynchronise the next
            // response on a keep-alive connection.
            m_keep_alive = false;
            co_return make_error_code(std::errc::message_size);
        }
        co_return Error{};
    }

    [[nodiscard]] bool supports_trailers() const noexcept override { return m_version != Version::Http1; }
    [[nodiscard]] bool finish_body_needed() const noexcept override { return m_chunked; }
    [[nodiscard]] bool head_request() const noexcept override { return m_head_request; }
    [[nodiscard]] bool keep_alive() const noexcept override { return m_keep_alive; }
    void close_after() noexcept override { m_keep_alive = false; }
    capy::task<Error> abort() override {
        if (!m_write_error) {
            m_write_error = make_error_code(std::errc::operation_canceled);
        }
        m_keep_alive = false;
        if constexpr (requires { m_stream.cancel(); }) {
            m_stream.cancel();
        }
        co_return Error{};
    }
    capy::task<Error> send_informational(int status_code, Headers headers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_write_error) {
            co_return m_write_error;
        }
        if (m_version == Version::Http1) {
            co_return make_error_code(std::errc::operation_not_supported);
        }
        std::string out;
        out.reserve(96 + headers.size() * 40);
        out += "HTTP/1.1 ";
        out += std::to_string(status_code);
        out += ' ';
        out += reason_phrase(status_code);
        out += "\r\n";
        for (const auto &[name, value] : headers.fields()) {
            // RFC 9110 §8.6: 1xx responses must not carry Content-Length.
            if (is_hop_by_hop_field(name) || name == field::content_length || !is_http_token(name) ||
                contains_invalid_field_value(value)) {
                continue;
            }
            append_header(out, name, value);
        }
        out += "\r\n";
        co_return co_await write_all(out);
    }
    [[nodiscard]] bool reports_sent_response() const noexcept override { return true; }
    [[nodiscard]] int sent_status() const noexcept override { return m_actual_status.value_or(0); }
    [[nodiscard]] std::size_t sent_body_bytes() const noexcept override { return m_actual_body_bytes; }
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
        if (m_deadlines->timer != nullptr) {
            if (m_deadlines->timer->read_parked()) {
                m_deadlines->timer->update_read_deadline(deadline);
            }
        } else if (m_deadlines->read_parked) {
            cancel_transport_if_expired(deadline);
        }
        return Error{};
    }
    Error set_write_deadline(Deadline deadline) override {
        if (m_deadlines == nullptr) {
            return make_error_code(std::errc::operation_not_supported);
        }
        m_deadlines->write = deadline;
        if (m_deadlines->timer != nullptr) {
            if (m_deadlines->timer->write_parked()) {
                m_deadlines->timer->update_write_deadline(earliest(deadline, m_deadlines->write_byte_deadline));
            }
        } else if (m_deadlines->write_parked) {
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
            if (m_request != nullptr && !m_request->transport_cancelled() && is_peer_disconnect_error(ec)) {
                m_request->cancel(CancelReason::ClientDisconnected);
            }
        }
        return ec;
    }

    // Writes two buffers as one vectored operation when possible (corosio
    // unrolls the sequence into iovecs) so a one-shot response needs a single
    // sendmsg; each write_some call re-arms the progress budget.
    capy::task<Error> write_all(capy::const_buffer first, capy::const_buffer second) {
        for (;;) {
            if (first.size() == 0) {
                co_return co_await write_all(std::string_view{static_cast<const char *>(second.data()), second.size()});
            }
            if (second.size() == 0) {
                co_return co_await write_all(std::string_view{static_cast<const char *>(first.data()), first.size()});
            }
            std::array<capy::const_buffer, 2> buffers{first, second};
            auto [ec, written] = co_await write_some(buffers);
            if (ec) {
                co_return note_write_failure(ec);
            }
            if (written == 0) {
                co_return note_write_failure(make_error_code(std::errc::broken_pipe));
            }
            if (written < first.size()) {
                first += written;
            } else {
                second += written - first.size();
                first = capy::const_buffer{};
            }
        }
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

    template <typename Buffers> capy::task<std::tuple<Error, std::size_t>> write_some(const Buffers &buffers) {
        auto timer = m_deadlines != nullptr ? m_deadlines->timer.get() : nullptr;
        if (timer == nullptr) {
            const Deadline deadline = write_deadline();
            if (!deadline.has_value()) {
                if (m_deadlines != nullptr)
                    m_deadlines->write_parked = true;
                auto [ec, written] = co_await m_stream.write_some(buffers);
                if (m_deadlines != nullptr)
                    m_deadlines->write_parked = false;
                co_return std::tuple<Error, std::size_t>{ec, written};
            }
            if (expired(deadline)) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            if (m_deadlines != nullptr)
                m_deadlines->write_parked = true;
            auto [ec, written] = co_await corosio::timeout(m_stream.write_some(buffers), *deadline);
            if (m_deadlines != nullptr)
                m_deadlines->write_parked = false;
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
            m_deadlines->write_byte_deadline = deadline_after(m_write_byte_timeout);
            const Deadline parked_deadline = earliest(m_deadlines->write, m_deadlines->write_byte_deadline);
            const std::uint64_t generation = timer->park_write(parked_deadline);
            if (expired(parked_deadline)) {
                timer->unpark_write();
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
            }
            auto [ec, written] =
                co_await detail::scoped_stop_operation{m_stream.write_some(buffers), timer->write_source()};
            timer->unpark_write();
            if (!ec) {
                co_return std::tuple<Error, std::size_t>{ec, written};
            }
            if (ec == std::errc::operation_canceled && timer->write_generation() != generation && written == 0) {
                // The effective write deadline moved while parked; retry under
                // it only when no byte was written (retrying after a partial
                // write would duplicate the prefix on the wire).
                continue;
            }
            if (expired(m_deadlines->write) || timer->write_aborted(generation)) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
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
    H1DeadlineState<Stream> *m_deadlines;
    std::chrono::milliseconds m_write_byte_timeout;
    std::function<capy::task<H1PreDrainOutcome>()> m_pre_drain;
    H1PreDrainOutcome m_pre_drain_outcome = H1PreDrainOutcome::KeepAlive;
    bool m_pre_drained = false;
    std::optional<std::size_t> m_declared_length;
    std::size_t m_body_written = 0;
    std::optional<int> m_actual_status;
    std::size_t m_actual_body_bytes = 0;
    UpgradeCapability *m_upgrade = nullptr;
    std::string *m_head_buffer = nullptr;
    Request *m_request = nullptr;
    bool m_bodyless = false;
    bool m_chunked = false;
    Error m_write_error{};
    std::string m_local_head;
};

// Pull-mode body framing for one request.
template <ByteStream Stream> class H1BodyPump {
  public:
    H1BodyPump(std::string &input, Stream &stream, BodyMode mode, std::uint64_t length, H1Limits limits,
               std::shared_ptr<Headers> trailers, H1DeadlineState<Stream> *deadlines, char *scratch,
               std::size_t scratch_size)
        : m_input(input), m_stream(stream), m_mode(mode), m_remaining(length), m_limits(limits),
          m_trailers(std::move(trailers)), m_deadlines(deadlines), m_scratch(scratch), m_scratch_size(scratch_size) {}

    [[nodiscard]] bool done() const noexcept { return m_done; }
    [[nodiscard]] bool continue_sent() const noexcept { return m_continue_sent; }
    [[nodiscard]] bool timed_out() const noexcept { return m_timed_out; }
    [[nodiscard]] bool limit_exceeded() const noexcept { return m_limit_exceeded; }

    // Reads then report operation_canceled instead of a clean EOF once the
    // request's stop token is signalled.
    void set_cancelled(std::stop_token token) noexcept { m_cancelled = std::move(token); }

    // Sent lazily on the first body read (Go's expectContinueReader). The
    // callback must not emit 100 after a final response has started.
    void set_continue_handler(std::function<capy::task<Error>()> handler) { m_continue_handler = std::move(handler); }
    void clear_continue_handler() noexcept { m_continue_handler = {}; }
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
                    if (m_remaining == 0) {
                        // The wire body is fully consumed even before the
                        // caller's next read observes EOF; handler return can
                        // treat it as drained for Connection: close.
                        m_done = true;
                    }
                    co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(chunk))};
                }

            case BodyMode::chunked:
                if (m_phase == Phase::size) {
                    auto [ec, line] = co_await read_line();
                    if (ec) {
                        co_return failed(ec);
                    }
                    if (!simple_http::detail::parse_chunk_size_line(line, m_remaining)) {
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
                        m_limit_exceeded = true;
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
        for (;;) {
            const Deadline deadline = m_deadlines != nullptr ? m_deadlines->read : Deadline{};
            if (expired(deadline)) {
                m_timed_out = true;
                m_error = make_error_code(std::errc::timed_out);
                co_return false;
            }
            auto timer = m_deadlines != nullptr ? m_deadlines->timer.get() : nullptr;
            std::error_code ec;
            std::size_t n = 0;
            if (timer == nullptr) {
                if (m_deadlines != nullptr)
                    m_deadlines->read_parked = true;
                auto [read_ec, read_n] =
                    co_await detail::h1_read_some(m_stream, capy::mutable_buffer(m_scratch, m_scratch_size), deadline);
                if (m_deadlines != nullptr)
                    m_deadlines->read_parked = false;
                ec = read_ec;
                n = read_n;
            } else {
                const std::uint64_t generation = timer->park_read(deadline);
                auto [read_ec, read_n] = co_await detail::scoped_stop_operation{
                    m_stream.read_some(capy::mutable_buffer(m_scratch, m_scratch_size)), timer->read_source()};
                timer->unpark_read();
                if (read_ec) {
                    if (expired(m_deadlines->read) || timer->read_aborted(generation)) {
                        m_timed_out = true;
                        m_error = make_error_code(std::errc::timed_out);
                        co_return false;
                    }
                    if (read_ec == std::errc::operation_canceled && timer->read_generation() != generation) {
                        // The deadline moved while the read was parked; retry
                        // under the replacement budget.
                        continue;
                    }
                }
                ec = read_ec;
                n = read_n;
            }
            if (ec) {
                if (ec == std::errc::timed_out || (m_deadlines != nullptr && expired(m_deadlines->read))) {
                    m_timed_out = true;
                    m_error = make_error_code(std::errc::timed_out);
                } else {
                    m_error = ec;
                }
                co_return false;
            }
            if (n == 0) {
                m_error = make_error_code(std::errc::connection_reset);
                co_return false;
            }
            m_input.append(m_scratch, n);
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
                if (pos - m_pos > body_read_buffer_size) {
                    co_return Result<std::string>{make_error_code(std::errc::message_size), {}};
                }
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
        if (contains_invalid_field_value(value)) {
            return false;
        }
        if (m_trailers && !is_forbidden_trailer_field(name)) {
            m_trailers->add(std::string{name}, std::string{value});
        }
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
    std::shared_ptr<Headers> m_trailers;
    H1DeadlineState<Stream> *m_deadlines = nullptr;
    char *m_scratch = nullptr;
    std::size_t m_scratch_size = 0;
    std::size_t m_trailer_bytes = 0;
    std::stop_token m_cancelled;
    std::function<capy::task<Error>()> m_continue_handler;
    bool m_continue_sent = false;
    bool m_continue_allowed = true;
    Error m_error;
    Error m_sticky_error;
    bool m_done = false;
    bool m_timed_out = false;
    bool m_limit_exceeded = false;
};

namespace detail {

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
    if (head.method != Method::Get || head.version != Version::Http11) {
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
                            std::chrono::milliseconds write_byte_timeout = {}, bool head_request = false,
                            Version version = Version::Http11) {
    H1DeadlineState<Stream> deadlines{Deadline{}, write_deadline};
    H1Sink<Stream> sink(stream, version, head_request, false, {}, {}, {}, &deadlines, write_byte_timeout);
    Response response(sink, head_request);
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

    capy::task<H1PreDrainOutcome> operator()() const {
        if (m_pump->done()) {
            co_return H1PreDrainOutcome::KeepAlive;
        }
        if (m_expect_continue && !m_pump->continue_sent()) {
            // The client is waiting for 100 Continue and will not send the body.
            co_return H1PreDrainOutcome::Close;
        }
        if (!m_pump->body_allows_keep_alive(m_limit)) {
            // Fixed-length body at or above the tolerance: Go closes instead of
            // reading it (body.Close early close).
            co_return H1PreDrainOutcome::Close;
        }
        if (const auto ec = co_await drain(*m_pump, m_limit)) {
            co_return m_pump->limit_exceeded() ? H1PreDrainOutcome::TooLarge : H1PreDrainOutcome::Close;
        }
        co_return H1PreDrainOutcome::KeepAlive;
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

// Lazy 100-continue writer. Takes all state it touches by value/shared
// ownership so a continuation started by an escaped Body stays valid even
// after the handler scope and the pump's std::function handler are destroyed.
template <ByteStream Stream>
capy::task<Error> send_continue_response(Stream &stream, H1DeadlineState<Stream> &deadlines,
                                         std::shared_ptr<bool> response_started) {
    if (response_started && *response_started) {
        co_return Error{};
    }
    constexpr std::string_view continue_head = "HTTP/1.1 100 Continue\r\n\r\n";
    // net/http writes 100-continue under the request's absolute WriteTimeout;
    // there is no per-byte budget on HTTP/1.
    const Deadline deadline = deadlines.write;
    if (!deadline.has_value()) {
        co_return co_await detail::write_all_raw(stream, continue_head);
    }
    if (expired(deadline)) {
        co_return make_error_code(std::errc::timed_out);
    }
    auto [ec, written] = co_await corosio::timeout(
        capy::write(stream, capy::const_buffer(continue_head.data(), continue_head.size())), *deadline);
    (void)written;
    co_return ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
}

// Byte stream over the upgraded h1 connection, replaying bytes the head reader
// already consumed before the handler subscribed.
template <ByteStream Stream> class H1TunnelStream final : public TunnelStream {
  public:
    H1TunnelStream(Stream &stream, std::string pending, std::chrono::milliseconds idle)
        : m_stream(stream), m_pending(std::move(pending)), m_idle(idle) {}
    H1TunnelStream(std::shared_ptr<Stream> owner, std::string pending, std::chrono::milliseconds idle)
        : m_stream(*owner), m_owner(std::move(owner)), m_pending(std::move(pending)), m_idle(idle) {}

    capy::task<capy::results<std::size_t>> read_some(capy::mutable_buffer buffer) override {
        if (m_closed) {
            co_return capy::results<std::size_t>{make_error_code(std::errc::bad_file_descriptor), 0};
        }
        if (!m_pending.empty()) {
            const std::size_t n = std::min(buffer.size(), m_pending.size());
            std::memcpy(buffer.data(), m_pending.data(), n);
            m_pending.erase(0, n);
            co_return capy::results<std::size_t>{Error{}, n};
        }
        const Deadline deadline = effective_deadline(m_read_deadline);
        if (const auto ec = check_deadline(deadline)) {
            co_return capy::results<std::size_t>{ec, 0};
        }
        if (!deadline.has_value()) {
            auto [ec, n] = co_await m_stream.read_some(buffer);
            co_return capy::results<std::size_t>{ec, n};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.read_some(buffer), *deadline);
        co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec, n};
    }

    capy::task<capy::results<std::size_t>> write_some(capy::const_buffer buffer) override {
        if (m_closed) {
            co_return capy::results<std::size_t>{make_error_code(std::errc::bad_file_descriptor), 0};
        }
        const Deadline deadline = effective_deadline(m_write_deadline);
        if (const auto ec = check_deadline(deadline)) {
            co_return capy::results<std::size_t>{ec, 0};
        }
        if (!deadline.has_value()) {
            auto [ec, n] = co_await m_stream.write_some(buffer);
            co_return capy::results<std::size_t>{ec, n};
        }
        auto [ec, n] = co_await corosio::timeout(m_stream.write_some(buffer), *deadline);
        co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec, n};
    }

    void close() noexcept override {
        if (m_closed) {
            return;
        }
        m_closed = true;
        m_pending.clear();
        if constexpr (requires { m_stream.close(); }) {
            m_stream.close();
        } else if constexpr (requires { m_stream.cancel(); }) {
            m_stream.cancel();
        }
    }

    capy::task<Error> shutdown(bool send, bool receive) override {
        if (!send && !receive) {
            co_return Error{};
        }
        if constexpr (requires { m_stream.shutdown(corosio::shutdown_both); }) {
            const auto what = send && receive ? corosio::shutdown_both
                              : send          ? corosio::shutdown_send
                                              : corosio::shutdown_receive;
            co_return m_stream.shutdown(what);
        } else if constexpr (requires { corosio::timeout(m_stream.shutdown(), tls_shutdown_timeout); }) {
            // TLS streams only expose an all-or-nothing close_notify shutdown.
            if (!(send && receive)) {
                co_return make_error_code(std::errc::operation_not_supported);
            }
            auto [ec] = co_await corosio::timeout(m_stream.shutdown(), tls_shutdown_timeout);
            co_return ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
        } else {
            co_return make_error_code(std::errc::operation_not_supported);
        }
    }

    Error set_read_deadline(Deadline deadline) override {
        m_read_deadline = deadline;
        return Error{};
    }

    Error set_write_deadline(Deadline deadline) override {
        m_write_deadline = deadline;
        return Error{};
    }

  private:
    [[nodiscard]] Deadline effective_deadline(Deadline explicit_deadline) const noexcept {
        if (m_idle.count() <= 0) {
            return explicit_deadline;
        }
        const Deadline idle_deadline = deadline_after(m_idle);
        if (!explicit_deadline.has_value() || idle_deadline < *explicit_deadline) {
            return idle_deadline;
        }
        return explicit_deadline;
    }

    [[nodiscard]] static Error check_deadline(const Deadline &deadline) noexcept {
        if (deadline.has_value() && expired(deadline)) {
            return make_error_code(std::errc::timed_out);
        }
        return Error{};
    }

    Stream &m_stream;
    std::shared_ptr<Stream> m_owner;
    std::string m_pending;
    std::chrono::milliseconds m_idle;
    Deadline m_read_deadline;
    Deadline m_write_deadline;
    bool m_closed = false;
};

// Non-owning reference wrapper that keeps the h1 session's shared Stream alive
// when passed by value into WebSocket's any_stream (which owns its wrapper).
template <ByteStream Stream> class SharedH1Stream {
  public:
    explicit SharedH1Stream(std::shared_ptr<Stream> stream) : m_stream(std::move(stream)) {}

    template <typename Buffers>
    auto read_some(Buffers buffers) -> decltype(std::declval<Stream &>().read_some(std::move(buffers))) {
        return m_stream->read_some(std::move(buffers));
    }
    template <typename Buffers>
    auto write_some(Buffers buffers) -> decltype(std::declval<Stream &>().write_some(std::move(buffers))) {
        return m_stream->write_some(std::move(buffers));
    }

  private:
    std::shared_ptr<Stream> m_stream;
};

struct H1UpgradeAccess {
    Response *response = nullptr;
    bool handler_open = true;
    std::size_t in_flight = 0;
    capy::async_event idle;

    // Keeps the upgrade access and its Response alive while a hijack/accept
    // operation is suspended. The session waits for all in-flight operations
    // after the handler returns before destroying the Response.
    struct Use {
        std::shared_ptr<H1UpgradeAccess> access;
        explicit Use(std::shared_ptr<H1UpgradeAccess> a) noexcept : access(std::move(a)) {
            ++access->in_flight;
            access->idle.clear();
        }
        Use(const Use &) = delete;
        Use &operator=(const Use &) = delete;
        ~Use() {
            if (access && --access->in_flight == 0) {
                access->idle.set();
            }
        }
    };
};

template <ByteStream Stream> class H1PreparedUpgrade final : public PreparedUpgrade {
  public:
    H1PreparedUpgrade(Stream &stream, std::shared_ptr<Stream> stream_owner, std::shared_ptr<std::string> input,
                      std::weak_ptr<H1UpgradeAccess> access, WebSocketOptions options, std::string accept_key,
                      std::string protocol, std::string extensions, const H1Limits *limits = nullptr)
        : m_stream(stream), m_stream_owner(std::move(stream_owner)), m_input(std::move(input)),
          m_access(std::move(access)), m_options(std::move(options)), m_accept_key(std::move(accept_key)),
          m_protocol(std::move(protocol)), m_extensions(std::move(extensions)), m_limits(limits) {}

    capy::task<Result<std::unique_ptr<WebSocket>>> accept() override {
        auto access = m_access.lock();
        Response *response = access && access->handler_open ? access->response : nullptr;
        if (m_done || response == nullptr || response->started()) {
            const Error ec = response == nullptr ? make_error_code(std::errc::operation_not_permitted)
                                                 : make_error_code(WebSocketErrc::already_started);
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
        H1UpgradeAccess::Use use{access};
        m_done = true;
        const std::string head = response_head(nullptr);
        if (auto ec = co_await detail::write_all_raw_deadline(m_stream, head, upgrade_deadline())) {
            (void)co_await response->sink().abort();
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
        response->status(status::switching_protocols);
        response->mark_upgraded();
        auto owner = m_stream_owner;
        std::function<void()> cancel_transport;
        if constexpr (requires(Stream &stream_ref) { stream_ref.cancel(); }) {
            cancel_transport = [owner] {
                if (owner) {
                    owner->cancel();
                }
            };
        }
        co_return Result<std::unique_ptr<WebSocket>>{
            Error{}, std::make_unique<WebSocket>(capy::any_stream(SharedH1Stream<Stream>{std::move(owner)}),
                                                 std::move(m_options), std::move(*m_input), std::move(m_protocol),
                                                 std::move(cancel_transport))};
    }

    capy::task<Result<std::unique_ptr<TunnelStream>>> accept_tunnel(Headers response_headers,
                                                                    TunnelOptions options) override {
        auto access = m_access.lock();
        Response *response = access && access->handler_open ? access->response : nullptr;
        if (m_done || response == nullptr || response->started()) {
            const Error ec = response == nullptr ? make_error_code(std::errc::operation_not_permitted)
                                                 : make_error_code(WebSocketErrc::already_started);
            co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
        }
        H1UpgradeAccess::Use use{access};
        m_done = true;
        const std::string head = response_head(&response_headers);
        if (auto ec = co_await detail::write_all_raw_deadline(m_stream, head, upgrade_deadline())) {
            (void)co_await response->sink().abort();
            co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
        }
        response->status(status::switching_protocols);
        response->mark_upgraded();
        co_return Result<std::unique_ptr<TunnelStream>>{
            Error{},
            std::make_unique<H1TunnelStream<Stream>>(m_stream_owner, std::move(*m_input), options.idle_timeout)};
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
            const auto nominated = connection_tokens(*extra);
            for (const auto &[name, value] : extra->fields()) {
                if (std::find(nominated.begin(), nominated.end(), name) != nominated.end()) {
                    continue;
                }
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
    std::shared_ptr<Stream> m_stream_owner;
    std::shared_ptr<std::string> m_input;
    std::weak_ptr<H1UpgradeAccess> m_access;
    WebSocketOptions m_options;
    std::string m_accept_key;
    std::string m_protocol;
    std::string m_extensions;
    const H1Limits *m_limits = nullptr;
    bool m_done = false;
};

template <ByteStream Stream> class H1UpgradeCapability final : public UpgradeCapability {
  public:
    H1UpgradeCapability(Stream &stream, std::shared_ptr<Stream> stream_owner, std::shared_ptr<std::string> input,
                        const H1Limits &limits, std::function<void()> compact_input = {}) noexcept
        : m_stream(stream), m_stream_owner(std::move(stream_owner)), m_input(std::move(input)), m_limits(limits),
          m_compact_input(std::move(compact_input)) {}

    capy::task<Result<std::unique_ptr<TunnelStream>>> hijack(Request &req, Response &res) override {
        if (req.version() != Version::Http11 && req.version() != Version::Http1) {
            co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(std::errc::operation_not_supported),
                                                            nullptr};
        }
        if (!m_upgrade_access->handler_open) {
            co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(std::errc::operation_not_permitted),
                                                            nullptr};
        }
        H1UpgradeAccess::Use use{m_upgrade_access};
        if (res.upgraded()) {
            co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(std::errc::operation_not_permitted),
                                                            nullptr};
        }
        // Go's Hijack flushes any buffered response (including a started or
        // finished one) before handing over the raw connection.
        if (auto ec = co_await res.sink().flush()) {
            co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
        }
        res.mark_upgraded();
        req.body().invalidate();
        if (m_compact_input) {
            m_compact_input();
        }
        co_return Result<std::unique_ptr<TunnelStream>>{
            Error{}, std::make_unique<H1TunnelStream<Stream>>(m_stream_owner, std::move(*m_input),
                                                              std::chrono::milliseconds{0})};
    }

    // Handler scope ends when Router::dispatch returns. New upgrade operations
    // are rejected, while any already-started accept/hijack keeps the Response
    // alive until it finishes (wait_operations).
    void close_handler_scope() noexcept { m_upgrade_access->handler_open = false; }

    capy::task<void> wait_operations() const {
        while (m_upgrade_access->in_flight != 0) {
            m_upgrade_access->idle.clear();
            if (m_upgrade_access->in_flight == 0) {
                break;
            }
            (void)co_await m_upgrade_access->idle.wait();
        }
    }

    capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &req, Response &res,
                                                                 const WebSocketUpgradeOptions &options) override {
        if (!req.is_websocket() || req.method() != Method::Get || req.version() != Version::Http11) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::not_websocket), nullptr};
        }
        const auto key = req.header(field::sec_websocket_key);
        if (!key.has_value() || req.headers().count(field::sec_websocket_key) != 1 || key->size() != 24) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::missing_key), nullptr};
        }
        const auto decoded_key = base64_decode_strict(*key);
        if (!decoded_key.has_value() || decoded_key->size() != 16) {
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

        m_upgrade_access->response = &res;
        co_return Result<std::unique_ptr<PreparedUpgrade>>{
            Error{}, std::make_unique<H1PreparedUpgrade<Stream>>(m_stream, m_stream_owner, m_input,
                                                                 std::weak_ptr<H1UpgradeAccess>{m_upgrade_access},
                                                                 std::move(ws_options), *accept, std::move(protocol),
                                                                 websocket_deflate_response_value(deflate), &m_limits)};
    }

  private:
    Stream &m_stream;
    std::shared_ptr<Stream> m_stream_owner;
    std::shared_ptr<std::string> m_input;
    std::shared_ptr<H1UpgradeAccess> m_upgrade_access{std::make_shared<H1UpgradeAccess>()};
    const H1Limits &m_limits;
    std::function<void()> m_compact_input;
};

template <ByteStream Stream>
capy::task<void>
session(Stream stream_arg, Router &router, H1Limits limits, std::string peer, std::string initial_arg = {},
        bool secure = false, std::optional<H2cUpgradeConfig> h2c = std::nullopt, corosio::io_context *context = nullptr,
        std::optional<std::chrono::steady_clock::time_point> first_request_epoch = std::nullopt,
        std::shared_ptr<ServerObserver> observer = nullptr, const std::atomic<bool> *draining = nullptr) {
    const std::stop_token session_stop = co_await capy::this_coro::stop_token;
    const auto no_new_request = [&]() noexcept {
        return session_stop.stop_requested() || (draining != nullptr && draining->load(std::memory_order_relaxed));
    };
    // The stream, input buffer and scratch buffer are shared so a Body moved
    // out of the handler remains valid even if the connection session exits.
    auto stream_owner = std::make_shared<Stream>(std::move(stream_arg));
    Stream &stream = *stream_owner;
    auto input_owner = std::make_shared<std::string>(std::move(initial_arg));
    std::string &input = *input_owner;
    auto scratch_owner = std::make_shared<std::array<char, body_read_buffer_size>>();
    auto &read_scratch = *scratch_owner;
    std::string response_head_buffer;
    bool lingering_close = false;
    bool upgraded_close = false;
    bool first_request = true;
    // One reusable deadline timer per connection, used only when the caller
    // supplied the worker context (the Server always does) and the stream can
    // be cancelled to abort a parked operation. Without it, deadlines are
    // baked into each read/write.
    std::shared_ptr<H1Timer<Stream>> timer_owner;
    if (context != nullptr) {
        if constexpr (requires { stream.cancel(); }) {
            timer_owner = std::make_shared<H1Timer<Stream>>(*context, stream);
            timer_owner->start();
        }
    }
    H1Timer<Stream> *deadline_timer = timer_owner.get();
    struct TimerStopGuard {
        H1Timer<Stream> *timer = nullptr;
        ~TimerStopGuard() {
            if (timer != nullptr) {
                timer->stop();
            }
        }
    } timer_stop_guard{deadline_timer};
    // Go net/http limits a request head to MaxHeaderBytes plus one bufio read
    // buffer (4096 bytes) of slop (initialReadLimitSize). Mirror that limit so
    // acceptance does not depend on how the head was split across reads.
    const std::size_t head_limit =
        limits.max_header_bytes > std::numeric_limits<std::size_t>::max() - head_read_buffer_size
            ? std::numeric_limits<std::size_t>::max()
            : limits.max_header_bytes + head_read_buffer_size;
    const std::size_t head_want = std::min(read_scratch.size(), head_read_buffer_size);
    for (;;) {
        if (no_new_request()) {
            break;
        }
        lingering_close = false;
        H1Parser parser;
        std::chrono::steady_clock::time_point request_start{};
        bool header_started = false;
        Deadline header_deadline;
        const auto start_header = [&] {
            if (!header_started) {
                header_started = true;
                request_start = first_request && first_request_epoch.has_value() ? *first_request_epoch
                                                                                 : std::chrono::steady_clock::now();
                header_deadline = detail::deadline_from(request_start, limits.effective_read_header_timeout());
            }
        };
        // A fresh connection, or a pipelined request already buffered, has no
        // idle phase; Go starts ReadHeaderTimeout immediately.
        if (first_request || input.size() >= 4) {
            start_header();
        }
        const Deadline idle_deadline =
            detail::deadline_after(first_request ? std::chrono::milliseconds{0} : limits.effective_idle_timeout());
        Result<ParsedHead> head_result;
        for (;;) {
            if (!header_started && input.size() >= 4) {
                start_header();
            }
            const H1Parser::State state = parser.parse_head(input);
            if (state == H1Parser::State::Done) {
                if (parser.consumed() > head_limit) {
                    head_result = Result<ParsedHead>{make_error_code(std::errc::message_size), {}};
                } else {
                    ParsedHead parsed = std::move(parser.head());
                    input.erase(0, parser.consumed());
                    head_result = Result<ParsedHead>{Error{}, std::move(parsed)};
                }
                break;
            }
            if (state == H1Parser::State::Error) {
                head_result = Result<ParsedHead>{make_error_code(std::errc::protocol_error), {}};
                break;
            }
            if (input.size() >= head_limit) {
                head_result = Result<ParsedHead>{make_error_code(std::errc::message_size), {}};
                break;
            }
            const Deadline deadline = header_started ? header_deadline : idle_deadline;
            std::error_code ec;
            std::size_t n = 0;
            if (deadline_timer == nullptr || !deadline.has_value()) {
                auto [read_ec, read_n] = co_await detail::h1_read_some(
                    stream, capy::mutable_buffer(read_scratch.data(), head_want), deadline);
                ec = read_ec;
                n = read_n;
            } else if (detail::expired(deadline)) {
                ec = make_error_code(std::errc::timed_out);
            } else {
                const std::uint64_t generation = deadline_timer->park_read(deadline);
                auto [read_ec, read_n] = co_await detail::scoped_stop_operation{
                    stream.read_some(capy::mutable_buffer(read_scratch.data(), head_want)),
                    deadline_timer->read_source()};
                deadline_timer->unpark_read();
                if (read_ec && !detail::expired(deadline) && !deadline_timer->read_aborted(generation)) {
                    if (read_ec == std::errc::operation_canceled && deadline_timer->read_generation() != generation) {
                        continue;
                    }
                    ec = read_ec;
                } else if (read_ec) {
                    ec = make_error_code(std::errc::timed_out);
                }
                n = read_n;
            }
            if (ec) {
                head_result = Result<ParsedHead>{ec, {}};
                break;
            }
            if (n == 0) {
                head_result = Result<ParsedHead>{make_error_code(std::errc::connection_reset), {}};
                break;
            }
            input.append(read_scratch.data(), n);
        }
        auto [head_ec, head] = std::move(head_result);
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

        // RFC 9112 §3.2: HTTP/1.1 requires exactly one Host; duplicates are a
        // smuggling vector on every version. Validate the original Host field
        // before an absolute-form target overrides it (Go does the same).
        const std::size_t hosts = head.headers.count(field::host);
        if (hosts > 1 || (version == Version::Http11 && hosts == 0)) {
            co_await detail::send_plain(stream, status::bad_request, "bad host\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0}, head_request, version);
            lingering_close =
                head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
            break;
        }
        if (const auto host = head.headers.get(field::host); host.has_value() && !detail::valid_host_bytes(*host)) {
            co_await detail::send_plain(stream, status::bad_request, "bad host\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0}, head_request, version);
            lingering_close =
                head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
            break;
        }

        // RFC 9112 §3.2.2/§3.2.3: absolute-form and CONNECT authority-form
        // override the Host field with the request-target authority.
        if (head.absolute_form || head.method == Method::Connect) {
            if (!detail::valid_host_bytes(head.authority)) {
                co_await detail::send_plain(stream, status::bad_request, "bad host\n",
                                            detail::deadline_after(limits.effective_write_timeout()),
                                            std::chrono::milliseconds{0}, head_request, version);
                lingering_close =
                    head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
                break;
            }
            head.headers.erase(field::host);
            head.headers.add_lower(field::host, head.authority);
        }

        std::uint64_t body_length = 0;
        auto [mode_ec, mode] = detail::request_mode(head, limits, body_length);
        if (mode_ec) {
            const int code = mode_ec == std::errc::message_size    ? status::payload_too_large
                             : mode_ec == std::errc::not_supported ? status::not_implemented
                                                                   : status::bad_request;
            co_await detail::send_plain(stream, code, "bad request\n",
                                        detail::deadline_after(limits.effective_write_timeout()),
                                        std::chrono::milliseconds{0}, head_request, version);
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

        // Go net/http parity: a non-empty Expect that does not include
        // 100-continue is answered with 417 before the handler runs.
        if (version == Version::Http11 || version == Version::Http1) {
            bool has_expect = false;
            bool expects_continue = false;
            head.headers.for_each(field::expect, [&](std::string_view value) {
                if (!value.empty()) {
                    has_expect = true;
                }
                expects_continue = expects_continue || value_has_token(value, "100-continue");
            });
            if (has_expect && !expects_continue) {
                co_await detail::send_plain(stream, status::expectation_failed, "expectation failed\n",
                                            detail::deadline_after(limits.effective_write_timeout()),
                                            std::chrono::milliseconds{0}, head_request, version);
                lingering_close =
                    head.headers.contains(field::content_length) || head.headers.contains(field::transfer_encoding);
                break;
            }
        }

        // A `Content-Length: 0` request has no body to replay; treat it like
        // bodyless for upgrade purposes.
        const bool no_request_body = mode == BodyMode::none || (mode == BodyMode::fixed && body_length == 0);

        // RFC 9113 §3.2 h2c Upgrade: answer 101 and replay this request as
        // stream 1. Only bodyless requests are upgraded; a request with a body
        // must have been sent before the 101, and this server does not replay
        // bodies across the switch.
        if (h2c.has_value() && h2c->context != nullptr && no_request_body && detail::is_h2c_upgrade(head)) {
            // RFC 9113 §3.2.1: HTTP2-Settings is the base64url encoding of the
            // SETTINGS payload; decode and validate it before switching.
            std::optional<h2::H2SettingsValues> upgrade_settings;
            if (head.headers.count(field::http2_settings) == 1) {
                if (const auto raw_settings = head.headers.get(field::http2_settings); raw_settings.has_value()) {
                    if (const auto decoded = base64_url_decode_strict(*raw_settings); decoded.has_value()) {
                        if (auto parsed = h2::parse_settings(*decoded);
                            parsed.has_value() && h2::detail::h2_upgrade_settings_valid(*parsed)) {
                            upgrade_settings = std::move(*parsed);
                        }
                    }
                }
            }
            if (!upgrade_settings.has_value()) {
                co_await detail::send_plain(stream, status::bad_request, "invalid http2-settings\n",
                                            detail::deadline_after(limits.effective_write_timeout()),
                                            std::chrono::milliseconds{0}, head_request, version);
                break;
            }
            h2::H2UpgradeRequest replay;
            replay.method = method;
            replay.method_token = head.method_token;
            replay.target = head.target;
            replay.headers = head.headers;
            replay.initial_settings = std::move(*upgrade_settings);
            replay.has_initial_settings = true;
            // RFC 9110 §7.6.1 / RFC 9113 §8.2.2: remove fields nominated by
            // Connection and connection-specific fields before replaying the
            // HTTP/1.1 request as HTTP/2 stream 1.
            for (const auto &token : ::simple_http::connection_tokens(head.headers)) {
                replay.headers.erase(token);
            }
            std::vector<std::string> connection_fields;
            for (const auto &header : replay.headers.fields()) {
                if (is_connection_specific_field(header.first)) {
                    connection_fields.push_back(header.first);
                }
            }
            for (const auto &name : connection_fields) {
                replay.headers.erase(name);
            }
            replay.headers.erase(field::connection);
            replay.headers.erase(field::upgrade);
            replay.headers.erase(field::http2_settings);
            bool invalid_te = false;
            replay.headers.for_each(field::te, [&invalid_te](std::string_view value) {
                if (!iequals_ci(trim_ows(value), "trailers")) {
                    invalid_te = true;
                }
            });
            if (invalid_te) {
                co_await detail::send_plain(stream, status::bad_request, "invalid te\n",
                                            detail::deadline_after(limits.effective_write_timeout()),
                                            std::chrono::milliseconds{0}, head_request, version);
                lingering_close =
                    replay.headers.contains(field::content_length) || replay.headers.contains(field::transfer_encoding);
                break;
            }
            if (auto ec = co_await detail::write_all_raw_progress(
                    stream, "HTTP/1.1 101 Switching Protocols\r\nconnection: Upgrade\r\nupgrade: h2c\r\n\r\n",
                    detail::deadline_after(limits.effective_write_timeout()), limits.effective_write_byte_timeout())) {
                break;
            }
            co_await h2::session(std::move(stream), router, h2c->h2_limits, std::move(peer), *h2c->context,
                                 std::move(input), secure, std::move(replay), std::move(observer));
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

        std::shared_ptr<Headers> trailers;
        if (mode == BodyMode::chunked) {
            trailers = std::make_shared<Headers>();
        }
        // Go's ReadTimeout is absolute from the start of the request; the
        // header phase consumes the same budget.
        const auto read_budget = limits.effective_read_timeout();
        const Deadline body_deadline = detail::deadline_from(request_start, read_budget);
        auto deadlines_ptr = std::make_shared<H1DeadlineState<Stream>>(
            H1DeadlineState<Stream>{body_deadline, Deadline{}, Deadline{}, timer_owner});
        auto pump_ptr =
            std::make_shared<H1BodyPump<Stream>>(input, stream, mode, body_length, limits, trailers,
                                                 deadlines_ptr.get(), read_scratch.data(), read_scratch.size());
        auto &deadlines = *deadlines_ptr;
        auto &pump = *pump_ptr;
        // Body may be moved into a task that outlives this handler-visible
        // scope; the pump and its deadline slot must therefore live on the
        // heap with the Body, and the request pointer must be guarded so a
        // stale cancellation hint never dereferences a destroyed Request.
        struct ActiveRequestSlot {
            Request *ptr = nullptr;
            bool alive = false;
        };
        auto active_slot = std::make_shared<ActiveRequestSlot>();
        Body body(
            [pump_ptr, active_slot, deadlines_ptr, stream_owner, input_owner,
             scratch_owner]() -> capy::task<Result<ReadResult>> {
                (void)deadlines_ptr;
                (void)stream_owner;
                (void)input_owner;
                (void)scratch_owner;
                auto [ec, read_result] = co_await pump_ptr->read();
                if (ec && active_slot->alive && active_slot->ptr != nullptr &&
                    !active_slot->ptr->transport_cancelled() && is_peer_disconnect_error(ec)) {
                    active_slot->ptr->cancel(CancelReason::ClientDisconnected);
                }
                co_return Result<ReadResult>{ec, std::move(read_result)};
            },
            std::move(trailers));
        const bool websocket_candidate = no_request_body && detail::is_websocket_upgrade(head);
        Request request(method, std::move(head.method_token), version, std::move(head.target), std::move(head.headers),
                        std::move(body), peer, keep_alive, secure, context, router.state_ptr());
        if (observer) {
            request.set_server_observer_override(observer);
        }
        request.set_websocket(websocket_candidate);
        struct ActiveRequestGuard {
            std::shared_ptr<ActiveRequestSlot> slot;
            ~ActiveRequestGuard() {
                slot->alive = false;
                slot->ptr = nullptr;
            }
        };
        Request *active_request = &request;
        ActiveRequestGuard active_request_guard{active_slot};
        active_slot->ptr = active_request;
        active_slot->alive = true;
        pump.set_cancelled(request.transport_stop_token());
        // h1 has one operation in flight at a time, so cancelling the transport
        // aborts a parked body read or response write. The stop token is what
        // body reads and the sink observe; the connection closes when the
        // handler returns.
        request.set_cancel_handler(
            [](void *ctx) {
                if constexpr (requires { static_cast<Stream *>(ctx)->cancel(); }) {
                    static_cast<Stream *>(ctx)->cancel();
                }
            },
            &stream);
        struct SessionStopScope {
            std::shared_ptr<simple_http::detail::StopCancelState> state;
            std::shared_ptr<simple_http::detail::StopTokenBinding> binding;
            ~SessionStopScope() {
                if (state) {
                    state->clear();
                }
                binding.reset();
            }
        } session_stop_scope;
        if (context != nullptr && session_stop.stop_possible()) {
            session_stop_scope.state = std::make_shared<simple_http::detail::StopCancelState>();
            session_stop_scope.state->set([&request] { request.cancel(CancelReason::ServerShutdown); });
            session_stop_scope.binding = std::make_shared<simple_http::detail::StopTokenBinding>(
                session_stop, *context, session_stop_scope.state);
        }
        // The response head is written only after unread request body bytes are
        // drained (or the connection is declared closing), for fixed and
        // chunked bodies and for one-shot and streaming responses alike.
        std::function<capy::task<H1PreDrainOutcome>()> pre_drain;
        if (mode != BodyMode::none) {
            pre_drain = detail::H1PreDrain<Stream>{pump, limits.drain_limit_bytes, expect_continue};
        }
        deadlines.write = detail::deadline_after(limits.effective_write_timeout());
        const auto write_byte_timeout = limits.effective_write_byte_timeout();
        struct BodyKeepAliveCheck {
            H1BodyPump<Stream> *pump;
            std::size_t limit;
            bool expect_continue;
            bool operator()() const {
                if (expect_continue && !pump->continue_sent() && !pump->done()) {
                    return false;
                }
                return pump->body_allows_keep_alive(limit);
            }
        };
        BodyKeepAliveCheck keep_alive_check{&pump, limits.drain_limit_bytes, expect_continue};
        H1Sink<Stream> sink(
            stream, version, head_request, keep_alive, [&keep_alive_check] { return keep_alive_check(); },
            request.transport_stop_token(), limits.alt_svc, &deadlines, write_byte_timeout, std::move(pre_drain),
            &response_head_buffer, &request);
        H1UpgradeCapability<Stream> upgrade_capability(stream, stream_owner, input_owner, limits,
                                                       [&pump] { pump.compact(); });
        sink.set_upgrade_capability(&upgrade_capability);
        auto response_started = std::make_shared<bool>(false);
        Response response(sink, head_request);
        response.set_started_flag(response_started);
        ::simple_http::detail::ServerObservationFinishGuard observation_guard{request, response};
        if (expect_continue) {
            // Non-coroutine wrapper: the task owns copies/shared references to
            // everything it needs, not references into this handler frame.
            pump.set_continue_handler([stream_owner, deadlines_ptr, response_started]() -> capy::task<Error> {
                return send_continue_response<Stream>(*stream_owner, *deadlines_ptr, response_started);
            });
        }

        if (no_new_request()) {
            request.clear_cancel_handler();
            request.finish_handler_context();
            break;
        }
        bool threw = false;
        try {
            co_await router.dispatch(request, response);
        } catch (...) {
            // A handler may throw anything; h2/h3 already use catch-all, and an
            // exception escaping here would skip finish_stream and terminate.
            threw = true;
        }
        request.clear_cancel_handler();
        upgrade_capability.close_handler_scope();
        co_await upgrade_capability.wait_operations();
        const bool body_detached =
            mode != BodyMode::none && (request.body().moved_out() || !request.body().valid()) && !pump.done();
        if (body_detached) {
            // The escaped Body may still call read(); it must never invoke the
            // handler-scope continue callback whose Response is about to die.
            pump.clear_continue_handler();
        } else {
            pump.disable_continue();
        }
        if (response.upgraded()) {
            // The upgraded protocol (WebSocket) owns its own close handshake
            // and the peer may still be sending frames when the handler
            // returns. Half-close and drain so the final Write/Close frames
            // survive instead of being discarded by an RST.
            upgraded_close = true;
            request.finish_handler_context();
            break;
        }
        if (request.transport_cancelled()) {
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
        // End the exchange observation at handler-completion time; the
        // post-handler body drain below can wait up to read_timeout.
        ::simple_http::detail::finish_server_observation(request, response);

        // Handler scope is over. Detach the body pump from the public request
        // token first so the post-handler drain still has its normal timeout
        // semantics, then cancel background work observing Request::stop_token().
        if (!body_detached) {
            pump.set_cancelled(std::stop_token{});
        }
        request.finish_handler_context();
        if (body_detached) {
            sink.close_after();
        }

        // Only a request that actually declared a body can leave bytes in
        // flight; a bodyless request must not pay the RST-avoidance delay.
        if (!body_detached && !no_request_body && !pump.done()) {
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
        if (!body_detached) {
            pump.compact();
            // An escaped Body keeps deadlines_ptr alive; detach it from the
            // connection timer before the next keep-alive request reuses it.
            deadlines.timer.reset();
        }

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
