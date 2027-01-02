#pragma once

// HTTP/2 server connection coroutine (h2c prior knowledge). Reuses the frame
// and HPACK codecs; connection state, flow control and stream dispatch live in
// one executor thread.

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/types.h"
#include "simple_http/core/version.h"
#include "simple_http/detail/async_queue.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/deadline_queue.h"
#include "simple_http/engine/h2/frame.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/http/body.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/websocket/upgrade.h"
#include "simple_http/websocket/websocket.h"
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http::h2 {

using simple_http::detail::Deadline;
using simple_http::detail::deadline_after;
using simple_http::detail::DeadlineQueue;
using simple_http::detail::expired;

inline constexpr std::uint32_t h2_max_frame_size_limit = 16777215;
inline constexpr std::uint32_t h2_max_window = 0x7FFFFFFFU;
// Bounds the per-stream queue of frames that arrived while the handler's
// ByteQueue was full; otherwise tiny DATA frames amplify the byte window.
inline constexpr std::size_t h2_max_pending_frames = 1024;
// Cap our DATA chunks even when the peer advertises a huge frame/window.
inline constexpr std::size_t h2_max_data_chunk = std::size_t{64} * 1024;
// Time a closing connection gives its writer to flush a queued GOAWAY before
// the transport is cancelled.
inline constexpr std::chrono::milliseconds h2_writer_drain_grace{500};

// RFC 8441 upstream request replayed as stream 1 after an HTTP/1.1 h2c upgrade
// (RFC 9113 §3.2). The original request is not sent again over HTTP/2.
struct H2UpgradeRequest {
    Method method = Method::Unknown;
    std::string method_token;
    std::string target;
    Headers headers;
    // Decoded HTTP2-Settings payload (RFC 9113 §3.2.1). Applied before stream
    // 1 is created so its initial send window uses the client's declared
    // SETTINGS_INITIAL_WINDOW_SIZE even before the preface SETTINGS arrives.
    H2SettingsValues initial_settings;
    bool has_initial_settings = false;
};

namespace detail {

// Validate the peer-side settings carried by an h2c Upgrade. Both the upgrade
// header and a later SETTINGS frame must reject the same out-of-range values.
inline bool h2_upgrade_settings_valid(const H2SettingsValues &settings) noexcept {
    if (settings.enable_push && *settings.enable_push > 1) {
        return false;
    }
    if (settings.initial_window_size && *settings.initial_window_size > h2_max_window) {
        return false;
    }
    if (settings.max_frame_size &&
        (*settings.max_frame_size < h2_default_max_frame_size || *settings.max_frame_size > h2_max_frame_size_limit)) {
        return false;
    }
    return true;
}

// Go's http2.Server.WriteByteTimeout: the deadline restarts whenever bytes are
// written, so a slow but progressing peer is not cut off. `on_written` is
// invoked after every successful chunk so the caller can track byte-level
// progress (the outbound queue may hold several streams' frames at once).
template <ByteStream Stream, typename OnWritten>
capy::task<Result<>> h2_write_all_progress(Stream &stream, std::string_view bytes, std::chrono::milliseconds progress,
                                           OnWritten on_written) {
    while (!bytes.empty()) {
        std::size_t n = 0;
        if (progress.count() > 0) {
            const auto deadline = deadline_after(progress);
            auto [ec, written] =
                co_await corosio::timeout(stream.write_some(capy::const_buffer(bytes.data(), bytes.size())), *deadline);
            if (ec == capy::cond::timeout) {
                co_return Result<>{make_error_code(std::errc::timed_out)};
            }
            if (ec) {
                co_return Result<>{ec};
            }
            n = written;
        } else {
            auto [ec, written] = co_await stream.write_some(capy::const_buffer(bytes.data(), bytes.size()));
            if (ec) {
                co_return Result<>{ec};
            }
            n = written;
        }
        if (n == 0) {
            co_return Result<>{make_error_code(std::errc::broken_pipe)};
        }
        on_written(n);
        bytes.remove_prefix(n);
    }
    co_return Result<>{};
}

// Read only until the bytes differ from the h2 preface. Waiting for all 24
// bytes deadlocks short HTTP/1.x requests; the partial prefix is returned so
// the caller can hand it to h1. The buffer never exceeds the missing length.
template <ByteStream Stream> capy::task<Result<std::string>> h2_read_preface_prefix(Stream &stream) {
    std::string out;
    out.reserve(kH2ClientPreface.size());
    while (out.size() < kH2ClientPreface.size()) {
        const std::size_t want = kH2ClientPreface.size() - out.size();
        std::string chunk(want, '\0');
        auto [ec, n] = co_await stream.read_some(capy::mutable_buffer(chunk.data(), want));
        if (ec) {
            co_return Result<std::string>{ec, {}};
        }
        if (n == 0) {
            co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
        }
        out.append(chunk.data(), n);
        if (std::string_view{out} != kH2ClientPreface.substr(0, out.size())) {
            co_return Result<std::string>{Error{}, std::move(out)};
        }
    }
    co_return Result<std::string>{Error{}, std::move(out)};
}

// RFC 9113 §8.2.1: a regular field name is a lowercase run of tchars. A
// non-token name or an uppercase one is a stream-level PROTOCOL_ERROR, the same
// rule the HTTP/3 engine applies.
inline bool h2_valid_header_name(std::string_view name) { return is_lowercase_http_token(name); }

// §8.2.1: a field value must be a field-value (no CTL except HTAB) and must not
// start or end with SP/HTAB. Forwarding such a value to HTTP/1.1 would let
// parsers disagree about it.
inline bool h2_valid_header_value(std::string_view value) {
    return !contains_ctl(value) && !contains_invalid_field_value(value) && !has_leading_or_trailing_ws(value);
}

// RFC 9110 §7.2 Host syntax: reg-name/ip-literal plus optional port. Keep the
// same lenient byte set as the HTTP/1 parser (zone ids, sub-delims) but reject
// SP, CTL, slashes and other delimiters.
inline bool h2_valid_host_value(std::string_view value) {
    if (value.empty()) {
        return false;
    }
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
        case '\'':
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

} // namespace detail

struct H2Stream {
    std::uint32_t id = 0;
    Method method = Method::Unknown;
    std::string method_token;
    std::string target;
    Headers headers;
    bool head_request = false;
    bool remote_end = false;
    bool finish_pending = false;
    bool reset = false;
    // Peer RST arrived before the handler was dispatched; dispatch_stream
    // cancels the Request so handlers observe cancellation rather than run as
    // if nothing happened.
    bool cancel_before_dispatch = false;
    CancelReason cancel_reason = CancelReason::PeerReset;
    // A short Content-Length body is reported through body reads. The protocol
    // reset is emitted after the handler returns only if it observed the body
    // error; a handler that never reads its body can still answer normally
    // (Go's http2 server behavior).
    bool short_body_error = false;
    bool body_read = false;
    bool local_end = false;
    bool head_sent = false; // response HEADERS has been queued
    bool websocket = false; // RFC 8441 extended CONNECT with :protocol websocket
    bool has_content_length = false;
    std::uint64_t declared_content_length = 0;
    // Request currently dispatched on this stream (cleared when the handler
    // returns); peer RST_STREAM signals its stop token on the same executor.
    Request *active_request = nullptr;
    std::uint64_t received_body = 0;
    std::int64_t recv_window = 0;
    std::int64_t send_window = 0;
    std::uint64_t recv_unconsumed = 0;
    std::shared_ptr<ByteQueue> body;
    // Trailing HEADERS decoded after END_STREAM of the data; shared with the
    // Body so Request::trailers() sees them once the handler has read the body.
    std::shared_ptr<Headers> trailers = std::make_shared<Headers>();
    std::deque<std::string> pending;
    // Go http.Server.ReadTimeout / WriteTimeout, applied to this stream.
    Deadline read_deadline;
    Deadline write_deadline;
    bool write_timed_out = false;
    std::uint64_t write_timer = 0;

    void drain_pending() {
        while (!pending.empty() && body->has_space()) {
            (void)body->try_push(std::move(pending.front()));
            pending.pop_front();
        }
        if (pending.empty() && finish_pending) {
            body->finish();
        }
    }

    // The peer ended its side. A shorter body than Content-Length is malformed
    // (RFC 9113 §8.1.1): surface protocol_error on body reads and report false
    // so the session resets the stream.
    bool end_remote() {
        remote_end = true;
        if (has_content_length && received_body != declared_content_length) {
            body->fail(make_error_code(std::errc::protocol_error));
            drain_pending();
            return false;
        }
        finish_pending = true;
        drain_pending();
        return true;
    }
};

template <ByteStream Stream> class H2Connection;
template <ByteStream Stream> class H2Sink;

template <ByteStream Stream> class H2Connection : public std::enable_shared_from_this<H2Connection<Stream>> {
  public:
    H2Connection(std::shared_ptr<Stream> stream, Router &router, H2Limits limits, std::string peer,
                 corosio::io_context &context, bool secure = false,
                 std::optional<H2UpgradeRequest> upgrade = std::nullopt,
                 std::shared_ptr<ServerObserver> observer = nullptr)
        : m_stream(std::move(stream)), m_router(router), m_limits(limits), m_peer(std::move(peer)), m_context(context),
          m_upgrade(std::move(upgrade)), m_secure(secure), m_server_observer(std::move(observer)) {
        // The decoder's default list cap is independent of the configured one;
        // make SETTINGS_MAX_HEADER_LIST_SIZE the single source of truth.
        m_decoder.set_max_list_size(m_limits.max_header_list_size);
        m_decoder.set_max_table_size(m_limits.effective_max_decoder_header_table_size());
        // An h2c upgrade's HTTP2-Settings takes effect before stream 1 is
        // dispatched (RFC 9113 §3.2.1). The client's first SETTINGS frame still
        // arrives normally and adjusts existing streams via its delta.
        if (m_upgrade.has_value() && m_upgrade->has_initial_settings) {
            const auto &settings = m_upgrade->initial_settings;
            if (settings.initial_window_size) {
                m_peer_initial_window = *settings.initial_window_size;
            }
            if (settings.max_frame_size) {
                m_peer_max_frame_size = *settings.max_frame_size;
            }
        }
    }

    H2Connection(const H2Connection &) = delete;
    H2Connection &operator=(const H2Connection &) = delete;

    [[nodiscard]] std::uint32_t effective_max_frame_size() const noexcept {
        return std::clamp(m_limits.max_frame_size, h2_default_max_frame_size, h2_max_frame_size_limit);
    }
    [[nodiscard]] bool closing() const noexcept { return m_closing; }

    // The live stream for `id`, or nullptr when the connection is closing, the
    // stream is gone, or it was reset. Callers re-check after every suspension.
    [[nodiscard]] H2Stream *find_live_stream(std::uint32_t id) {
        if (m_closing) {
            return nullptr;
        }
        const auto it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset) {
            return nullptr;
        }
        return it->second.get();
    }

    capy::task<Error> send_response_head(std::uint32_t id, std::string block, bool end_stream,
                                         bool informational = false) {
        if (find_live_stream(id) == nullptr) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (auto ec = co_await wait_for_out_space(id)) {
            co_return ec;
        }
        H2Stream *stream = find_live_stream(id);
        if (stream == nullptr) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (stream->local_end || stream->head_sent) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (!informational) {
            stream->head_sent = true;
        }
        std::uint8_t flags = H2_FLAG_END_HEADERS;
        if (end_stream) {
            flags |= H2_FLAG_END_STREAM;
            stream->local_end = true;
        }
        append_headers(id, block, flags);
        co_return Error{};
    }

    capy::task<Error> send_response_data(std::uint32_t id, std::string_view data, bool end_stream) {
        H2Stream *stream = find_live_stream(id);
        if (stream == nullptr) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (data.empty()) {
            if (end_stream) {
                append_frame(id, H2FrameType::Data, H2_FLAG_END_STREAM, {});
                stream->local_end = true;
            }
            co_return Error{};
        }
        std::size_t offset = 0;
        while (offset < data.size()) {
            stream = find_live_stream(id);
            if (stream == nullptr) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            // The peer's window alone is not a memory bound.
            if (auto ec = co_await wait_for_out_space(id)) {
                co_return ec;
            }
            stream = find_live_stream(id);
            if (stream == nullptr) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            const std::int64_t allowed =
                std::min({m_send_window, stream->send_window, static_cast<std::int64_t>(m_peer_max_frame_size)});
            if (allowed <= 0) {
                m_send_ready.clear();
                auto [ec] = co_await m_send_ready.wait();
                if (ec) {
                    co_return ec;
                }
                continue;
            }
            const std::size_t chunk =
                std::min({static_cast<std::size_t>(allowed), h2_max_data_chunk, data.size() - offset});
            const bool fin = end_stream && offset + chunk == data.size();
            append_frame(id, H2FrameType::Data, fin ? H2_FLAG_END_STREAM : 0, data.substr(offset, chunk));
            m_send_window -= static_cast<std::int64_t>(chunk);
            stream->send_window -= static_cast<std::int64_t>(chunk);
            if (fin) {
                stream->local_end = true;
            }
            offset += chunk;
        }
        co_return Error{};
    }

    // Ends an upgraded stream gracefully unless it was reset or already ended.
    capy::task<Error> finish_ws_stream(std::uint32_t id) {
        if (m_closing) {
            co_return Error{};
        }
        const auto it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset || it->second->local_end) {
            co_return Error{};
        }
        co_return co_await send_response_data(id, {}, true);
    }

    // A trailing HEADERS section terminates the response (RFC 9113 §8.1): the
    // previous DATA frame must not carry END_STREAM.
    capy::task<Error> send_response_trailers(std::uint32_t id, Headers trailers) {
        if (find_live_stream(id) == nullptr) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (auto ec = co_await wait_for_out_space(id)) {
            co_return ec;
        }
        H2Stream *stream = find_live_stream(id);
        if (stream == nullptr) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        std::string block;
        for (const auto &[name, value] : trailers.fields()) {
            if (is_forbidden_trailer_field(name) || !detail::h2_valid_header_name(name) ||
                !detail::h2_valid_header_value(value)) {
                continue;
            }
            h2::hpack_append_literal(block, name, value);
        }
        stream->local_end = true;
        append_headers(id, block, static_cast<std::uint8_t>(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
        co_return Error{};
    }

    capy::task<Error> reset_stream(std::uint32_t id, std::uint32_t code,
                                   CancelReason reason = CancelReason::PeerReset) {
        reset_stream_now(id, code, reason);
        co_return Error{};
    }

    void reset_stream_now(std::uint32_t id, std::uint32_t code, CancelReason reason = CancelReason::PeerReset) {
        m_ws_tombstones.erase(id);
        const auto it = m_streams.find(id);
        if (it != m_streams.end()) {
            const auto stream = it->second;
            // Already reset locally: its RST_STREAM is queued and the id is in
            // the reset tombstone set. Never append a second RST_STREAM for the
            // same stream (RFC 9113 §5.1/§5.4.2).
            if (stream->reset) {
                return;
            }
            stream->reset = true;
            stream->cancel_reason = reason;
            // Stop an active handler (or mark a queued stream so it never runs
            // the handler), matching the peer-RST path.
            if (stream->active_request != nullptr) {
                stream->active_request->clear_cancel_handler();
                stream->active_request->cancel(reason);
            } else {
                stream->cancel_before_dispatch = true;
            }
            // Unblock a handler parked in Body::read().
            if (stream->body) {
                stream->body->fail(make_error_code(std::errc::operation_canceled));
            }
            // RFC 9113 §5.1: a reset stream is closed and frees its wire-table
            // slot immediately. Return any received-but-unconsumed bytes to
            // the shared connection window before dropping the stream.
            if (stream->recv_unconsumed != 0) {
                const auto restore = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(stream->recv_unconsumed, std::numeric_limits<std::uint32_t>::max()));
                stream->recv_unconsumed = 0;
                m_recv_window += static_cast<std::int64_t>(restore);
                append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(restore));
            }
            if (stream->body) {
                stream->body->clear();
            }
            stream->pending.clear();
            m_pending_stream_credit.erase(id);
            cancel_stream_deadlines(stream);
            const auto waiting = std::find_if(m_waiting.begin(), m_waiting.end(),
                                              [id](const std::shared_ptr<H2Stream> &item) { return item->id == id; });
            if (waiting != m_waiting.end()) {
                m_waiting.erase(waiting);
            }
            m_streams.erase(it);
            m_out_drained.set(); // wake an upgrade handshake waiting on this stream
            refresh_idle_deadline();
        } else if (reset_already_sent(id)) {
            return; // already reset and closed; do not append a duplicate RST
        }
        append_frame(id, H2FrameType::RstStream, 0, encode_u32(code));
        remember_reset_stream(id);
        // Wake handlers parked on flow control or the outbound budget.
        m_send_ready.set();
        m_out_space.set();
    }

    // Go's http.Server.ReadTimeout/WriteTimeout are per stream. The read
    // deadline is handed to the body queue; the write deadline resets the
    // stream even when the handler is between writes.
    void arm_stream_deadlines(const std::shared_ptr<H2Stream> &stream) {
        cancel_idle_timer();
        m_idle_blocked_on_output = false;
        m_idle_deadline.reset();
        stream->read_deadline = deadline_after(m_limits.effective_read_timeout());
        if (stream->body) {
            stream->body->set_read_deadline(stream->read_deadline);
        }
        stream->write_deadline = deadline_after(m_limits.effective_write_timeout());
        schedule_stream_write_timer(stream);
    }

    void schedule_stream_write_timer(const std::shared_ptr<H2Stream> &stream) {
        if (!stream->write_deadline || !m_deadlines) {
            return;
        }
        std::weak_ptr<H2Connection> weak = this->weak_from_this();
        const auto id = stream->id;
        stream->write_timer = m_deadlines->schedule(*stream->write_deadline, [weak, id] {
            if (auto self = weak.lock()) {
                self->on_stream_write_timeout(id);
            }
        });
    }

    void cancel_stream_deadlines(const std::shared_ptr<H2Stream> &stream) {
        if (m_deadlines && stream->write_timer != 0) {
            m_deadlines->cancel(stream->write_timer);
            stream->write_timer = 0;
        }
    }

    // The h2 idle clock runs only while no stream is open and every response
    // byte has reached the socket; otherwise a slow-but-progressing client
    // would be cut off while the writer still drains its backlog. Control
    // frames (PING ACK, SETTINGS) must not count as activity, so a transient
    // non-empty outbound queue is only remembered when a stream just closed.
    //
    // Unlike net/http, corosio cannot change the deadline of a parked read, so
    // the idle clock is a one-shot DeadlineQueue timer instead of a read
    // deadline. The steady-state read stays parked; only an actual idle expiry
    // (or connection teardown) cancels it.
    void refresh_idle_deadline() {
        cancel_idle_timer();
        m_idle_deadline.reset();
        if (m_closing || m_peer_goaway || !m_streams.empty()) {
            m_idle_blocked_on_output = false;
            return;
        }
        if (out_buffered() != 0) {
            // The last response is not on the socket yet; the writer calls
            // refresh_idle_deadline() again once it drains.
            m_idle_blocked_on_output = true;
            return;
        }
        m_idle_blocked_on_output = false;
        start_idle_clock();
    }

    void cancel_idle_timer() {
        if (m_deadlines && m_idle_timer != 0) {
            m_deadlines->cancel(m_idle_timer);
            m_idle_timer = 0;
        }
    }

    void start_idle_clock() {
        m_idle_deadline = deadline_after(m_limits.effective_idle_timeout());
        if (!m_idle_deadline || !m_deadlines) {
            return;
        }
        std::weak_ptr<H2Connection> weak = this->weak_from_this();
        m_idle_timer = m_deadlines->schedule(*m_idle_deadline, [weak] {
            if (auto self = weak.lock()) {
                self->on_idle_timeout();
            }
        });
    }

    void on_idle_timeout() {
        m_idle_timer = 0;
        if (m_closing || m_peer_goaway || !m_streams.empty() || m_idle_blocked_on_output) {
            return;
        }
        if (!m_idle_deadline || !expired(m_idle_deadline)) {
            return;
        }
        m_closing = true;
        m_send_ready.set();
        m_out_drained.set();
        m_out_space.set();
        m_out_ready.set(); // wake the writer so it observes closing
        // Idle only starts with no open stream and an empty outbound queue, so
        // no response write can be in flight here.
        if constexpr (requires { m_stream->cancel(); }) {
            m_stream->cancel();
        }
    }

    void on_stream_write_timeout(std::uint32_t id) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset || it->second->local_end) {
            return;
        }
        it->second->write_timer = 0;
        it->second->write_timed_out = true;
        reset_stream_now(id, H2_INTERNAL_ERROR, CancelReason::WriteTimeout);
    }

    // Buffered reads: one syscall can carry a whole burst of frames. Parsing
    // the batch before yielding keeps the concurrency accounting honest (all
    // streams opened by the burst are counted before any handler runs).
    [[nodiscard]] std::string_view in_view(std::size_t offset, std::size_t length) const {
        return std::string_view{m_in}.substr(m_in_off + offset, length);
    }

    void consume(std::size_t length) {
        m_in_off += length;
        // Compact in batches: erasing per frame with a large pipelined buffer
        // was O(batch^2).
        if (m_in_off >= 65536 || (m_in_off >= 4096 && m_in_off * 2 >= m_in.size())) {
            m_in.erase(0, m_in_off);
            m_in_off = 0;
        }
    }

    [[nodiscard]] std::size_t available() const noexcept { return m_in.size() - m_in_off; }

    capy::task<bool> fill_at_least(std::size_t need) {
        while (available() < need) {
            // Persistent per-connection read buffer: a 64 KiB local array would
            // become part of every fill_at_least() coroutine frame.
            auto &buffer = m_read_buffer;
            if (m_awaiting_initial_settings && m_first_settings_deadline.has_value()) {
                // net/http's fixed first-SETTINGS guard is the only bounded
                // read; it is absolute and independent of streams.
                if (expired(m_first_settings_deadline)) {
                    if constexpr (requires { m_stream->cancel(); }) {
                        m_stream->cancel();
                    }
                    co_return false;
                }
                auto [ec, n] =
                    co_await corosio::timeout(m_stream->read_some(capy::mutable_buffer(buffer.data(), buffer.size())),
                                              *m_first_settings_deadline);
                if (ec == capy::cond::timeout) {
                    if constexpr (requires { m_stream->cancel(); }) {
                        m_stream->cancel();
                    }
                    co_return false;
                }
                if (ec || n == 0) {
                    co_return false;
                }
                m_in.append(buffer.data(), n);
                continue;
            }
            // Steady state: one unbounded parked read. Idle expiry, teardown,
            // writer shutdown and the parent stop token are the only sources
            // that cancel it, so there is no periodic wakeup.
            auto [ec, n] = co_await m_stream->read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return false;
            }
            m_in.append(buffer.data(), n);
        }
        co_return true;
    }

    // `initial` is whatever the caller already read past protocol detection:
    // the 24-byte preface (prior knowledge) or, after an h2c Upgrade, the
    // preface plus any frames the client pipelined behind it.
    capy::task<void> run(std::string initial = {}) {
        // Go's firstSettingsTimeout starts before the preface is read: a peer
        // that connects and sends nothing must not hold the connection. An
        // explicitly shorter IdleTimeout also applies, so a server that wants
        // silent-peer handling to match its idle budget gets it.
        auto initial_budget = m_limits.effective_first_settings_timeout();
        if (const auto idle = m_limits.effective_idle_timeout();
            idle.count() > 0 && (initial_budget.count() == 0 || idle < initial_budget)) {
            initial_budget = idle;
        }
        m_first_settings_deadline = deadline_after(initial_budget);
        if (!initial.empty()) {
            m_in.append(initial);
        }
        if (available() < kH2ClientPreface.size() && !co_await fill_at_least(kH2ClientPreface.size())) {
            co_return;
        }
        if (in_view(0, kH2ClientPreface.size()) != kH2ClientPreface) {
            consume(kH2ClientPreface.size());
            // The writer coroutine is not running yet, so emit this terminal
            // GOAWAY directly; queuing it would drop it on co_return.
            std::string payload;
            append_u32(payload, 0);
            append_u32(payload, H2_PROTOCOL_ERROR);
            std::string frame;
            serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()),
                                   static_cast<std::uint8_t>(H2FrameType::Goaway), 0, 0);
            frame.append(payload);
            (void)co_await detail::h2_write_all_progress(*m_stream, frame, m_limits.effective_write_byte_timeout(),
                                                         [](std::size_t) {});
            co_return;
        }
        consume(kH2ClientPreface.size());
        if (auto ec = co_await send_settings()) {
            co_return;
        }
        // The writer and pump must observe the session's cancellation, or a
        // stopped server leaves them parked on the connection.
        const std::stop_token token = co_await capy::this_coro::stop_token;
        m_handler_stop = token;
        m_deadlines = std::make_shared<DeadlineQueue>(m_context);
        m_deadlines->start();
        // DeadlineQueue::run() holds a self-reference, so an abandoned session
        // frame must still stop it before the queue can be released.
        struct DeadlineStopGuard {
            std::shared_ptr<DeadlineQueue> queue;
            ~DeadlineStopGuard() {
                if (queue) {
                    queue->stop();
                }
            }
        } deadline_stop_guard{m_deadlines};
        capy::run_async(m_context.get_executor(), token)(run_writer(this->shared_from_this()));
        capy::run_async(m_context.get_executor(), token)(dispatch_pump(this->shared_from_this()));
        if (m_upgrade.has_value()) {
            start_upgrade_stream(std::move(*m_upgrade));
            m_upgrade.reset();
        }
        // A fully buffered burst must not turn into an unbounded synchronous
        // await chain; yield so the stack is reused and other streams run.
        std::size_t frames_since_yield = 0;
        const std::size_t out_high_water = m_limits.effective_outbound_high_water();
        const std::size_t out_low_water = m_limits.effective_outbound_low_water();
        while (!m_closing) {
            // Control frames (PING/HEADERS/RST/...) are not flow controlled. A
            // peer that stops reading must not make the unsent queue grow
            // without bound; pause the read loop until the writer drains.
            if (out_buffered() >= out_high_water) {
                while (!m_closing && out_buffered() > out_low_water) {
                    m_out_drained.clear();
                    if (out_buffered() <= out_low_water) {
                        break;
                    }
                    auto [ec] = co_await m_out_drained.wait();
                    if (ec) {
                        m_closing = true;
                        break;
                    }
                }
                if (m_closing) {
                    break;
                }
            }
            if (available() < kH2FrameHeaderSize && !co_await fill_at_least(kH2FrameHeaderSize)) {
                break;
            }
            H2FrameHeader frame;
            if (!parse_frame_header(in_view(0, kH2FrameHeaderSize), frame)) {
                break;
            }
            if (frame.length > effective_max_frame_size()) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                break;
            }
            if (available() < kH2FrameHeaderSize + frame.length &&
                !co_await fill_at_least(kH2FrameHeaderSize + frame.length)) {
                break;
            }
            const std::string_view payload = in_view(kH2FrameHeaderSize, frame.length);
            // The first client frame must be SETTINGS (RFC 9113 §3.4). Check it
            // before the inline PING fast path, which would otherwise ACK a PING
            // that arrived before SETTINGS.
            if (m_awaiting_initial_settings && frame.type != static_cast<std::uint8_t>(H2FrameType::Settings)) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                break;
            }
            if (!m_expect_continuation && frame.type == static_cast<std::uint8_t>(H2FrameType::Ping)) {
                // Control frames complete without suspending; handling them
                // inline avoids a coroutine frame per PING.
                if (frame.stream_id != 0) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    break;
                }
                if (frame.length != 8) {
                    co_await send_goaway(H2_FRAME_SIZE_ERROR);
                    break;
                }
                if ((frame.flags & H2_FLAG_ACK) == 0) {
                    append_frame(0, H2FrameType::Ping, H2_FLAG_ACK, payload);
                }
            } else if (!co_await handle_frame(frame, payload)) {
                break;
            }
            consume(kH2FrameHeaderSize + frame.length);
            if (m_streams.empty() && available() == 0 &&
                m_in.capacity() > m_limits.effective_max_retained_write_buffer()) {
                std::string().swap(m_in);
                m_in_off = 0;
            }
            if (++frames_since_yield >= 256) {
                frames_since_yield = 0;
                (void)co_await corosio::delay(std::chrono::milliseconds{0});
            }
        }

        m_closing = true;
        m_send_ready.set();
        m_out_drained.set();
        m_out_space.set();
        if (!m_dispatch.empty()) {
            m_active -= std::min(m_active, m_dispatch.size());
            m_dispatch.clear();
        }
        m_waiting.clear();
        m_dispatch_ready.set();
        m_out_ready.set();
        const CancelReason teardown_reason =
            m_handler_stop.stop_requested() ? CancelReason::ServerShutdown : CancelReason::ClientDisconnected;
        for (auto &[id, stream] : m_streams) {
            if (stream->active_request != nullptr) {
                stream->active_request->clear_cancel_handler();
                stream->active_request->cancel(teardown_reason);
            }
            stream->body->fail(make_error_code(std::errc::operation_canceled));
        }
        if (m_active > 0) {
            m_idle.clear();
            (void)co_await m_idle.wait();
        }
        // Give the writer a chance to flush a queued GOAWAY; a peer that
        // stopped reading would otherwise hang teardown, so cancel after a
        // short grace.
        auto [drain_ec] = co_await corosio::timeout(m_writer_done.wait(), h2_writer_drain_grace);
        if (drain_ec) {
            // Timeout or cancellation: abort a pending write so the stop-aware
            // writer exits. If it has not finished on its next turn, stream
            // ownership keeps the object valid.
            if constexpr (requires { m_stream->cancel(); }) {
                m_stream->cancel();
            }
            (void)co_await m_writer_done.wait();
        }
        if (m_deadlines) {
            m_deadlines->stop();
        }
    }

  private:
    static std::string encode_u32(std::uint32_t value) {
        std::string out;
        out.reserve(4);
        append_u32(out, value);
        return out;
    }

    // Local outbound byte bound; the peer can raise its window to 2^31-1.
    capy::task<Error> wait_for_out_space(std::uint32_t id) {
        for (;;) {
            if (m_closing) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            const auto it = m_streams.find(id);
            if (it == m_streams.end() || it->second->reset) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            if (out_buffered() < m_limits.effective_outbound_high_water()) {
                co_return Error{};
            }
            m_out_space.clear();
            auto [ec] = co_await m_out_space.wait();
            if (ec) {
                co_return ec;
            }
        }
    }

    // RFC 9113 §3.2: after the 101 the client's original HTTP/1.1 request is
    // replayed forever as stream 1. It has no body (an upgrade carrying a body
    // is not accepted), so the stream starts half-closed(remote).
    void start_upgrade_stream(H2UpgradeRequest request) {
        auto stream = std::make_shared<H2Stream>();
        stream->id = 1;
        stream->method = request.method;
        stream->method_token = std::move(request.method_token);
        stream->target = std::move(request.target);
        stream->headers = std::move(request.headers);
        stream->head_request = stream->method == Method::Head;
        stream->recv_window = static_cast<std::int64_t>(effective_initial_window());
        stream->send_window = static_cast<std::int64_t>(m_peer_initial_window);
        stream->body = std::make_shared<ByteQueue>(m_limits.body_queue_frames);
        // Weak callbacks: the queue is owned by the stream (and the handler's
        // Body), so a strong capture would form a connection/stream cycle and
        // leak the whole connection when it is torn down with open streams.
        std::weak_ptr<H2Connection> weak_self = this->weak_from_this();
        stream->body->set_on_consumed([weak_self, id = stream->id](std::size_t n) {
            if (auto self = weak_self.lock())
                self->on_consumed(id, n);
        });
        stream->body->set_on_space([weak_self, id = stream->id] {
            if (auto self = weak_self.lock())
                self->drain_stream(id);
        });
        stream->remote_end = true;
        stream->finish_pending = true;
        stream->drain_pending();

        m_last_stream_id = 1;
        m_streams.emplace(1, stream);
        arm_stream_deadlines(stream);
        m_active++;
        m_dispatch.push_back(std::move(stream));
        m_dispatch_ready.set();
    }

    capy::task<bool> handle_frame(const H2FrameHeader &frame, std::string_view payload) {
        // Go's readPreface requires the client's first frame to be SETTINGS.
        if (m_awaiting_initial_settings) {
            m_awaiting_initial_settings = false;
            // net/http stops its firstSettingsTimeout once any frame has been
            // read; the first one must be SETTINGS (checked below).
            m_first_settings_deadline.reset();
            if (static_cast<H2FrameType>(frame.type) != H2FrameType::Settings) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            refresh_idle_deadline();
        }
        if (m_expect_continuation && frame.type != static_cast<std::uint8_t>(H2FrameType::Continuation)) {
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        }
        // Client-initiated streams MUST use odd identifiers (RFC 9113 §5.1.1);
        // server push is disabled, so an even non-zero id is a connection error.
        if (frame.stream_id != 0 && (frame.stream_id & 1U) == 0) {
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        }

        switch (static_cast<H2FrameType>(frame.type)) {
        case H2FrameType::Data: {
            co_await handle_data(frame, payload);
            co_return true;
        }
        case H2FrameType::Headers: {
            if (!co_await handle_headers(frame, payload)) {
                co_return false;
            }
            co_return true;
        }
        case H2FrameType::Priority: {
            if (frame.stream_id == 0) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if (frame.length != 5) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            const std::uint32_t dependency = read_u32(payload, 0) & 0x7FFFFFFFU;
            if (dependency == frame.stream_id) {
                // RFC 9113 §5.3.1: a stream cannot depend on itself; stream
                // error. Go's processPriority reports this for every stream,
                // including idle ones (its resetStream always writes
                // RST_STREAM), and h2spec requires an observable error here.
                (void)co_await reset_stream(frame.stream_id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            co_return true;
        }
        case H2FrameType::RstStream: {
            if (frame.stream_id == 0) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if (frame.length != 4) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            if (frame.stream_id > m_last_stream_id) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            // Bytes received but never delivered to a handler are discarded with
            // the stream; their connection-level credit must still come back.
            const auto return_unread = [this](const std::shared_ptr<H2Stream> &stream) {
                if (!stream || stream->recv_unconsumed == 0) {
                    return;
                }
                const auto restore = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(stream->recv_unconsumed, std::numeric_limits<std::uint32_t>::max()));
                stream->recv_unconsumed = 0;
                m_recv_window += static_cast<std::int64_t>(restore);
                append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(restore));
            };
            m_pending_stream_credit.erase(frame.stream_id);
            remove_ws_tombstone(frame.stream_id);
            const auto it = m_streams.find(frame.stream_id);
            if (it != m_streams.end()) {
                it->second->reset = true;
                it->second->cancel_reason = CancelReason::PeerReset;
                it->second->body->fail(make_error_code(std::errc::operation_canceled));
                if (it->second->active_request != nullptr) {
                    it->second->active_request->clear_cancel_handler();
                    it->second->active_request->cancel(CancelReason::PeerReset);
                } else {
                    it->second->cancel_before_dispatch = true;
                }
                m_send_ready.set(); // wake a handler parked on flow control
                m_out_space.set();  // or on the local outbound budget
                return_unread(it->second);
                // The credited bytes must not be delivered and credited again.
                it->second->body->clear();
                it->second->pending.clear();
                cancel_stream_deadlines(it->second);
                // RFC 9113 §5.1: a reset stream is closed and frees its
                // SETTINGS_MAX_CONCURRENT_STREAMS slot immediately. The
                // handler that was already running keeps its executing slot;
                // only the wire-table entry goes away.
                m_streams.erase(it);
                m_out_drained.set(); // wake an upgrade handshake waiting on this stream
                refresh_idle_deadline();
            }
            // A reset stream that was still waiting for a handler slot never
            // ran; drop it so it cannot hold a queue entry until the connection
            // ends.
            const auto waiting =
                std::find_if(m_waiting.begin(), m_waiting.end(),
                             [id = frame.stream_id](const std::shared_ptr<H2Stream> &item) { return item->id == id; });
            if (waiting != m_waiting.end()) {
                return_unread(*waiting);
                m_waiting.erase(waiting);
            }
            co_return true;
        }
        case H2FrameType::Settings:
            if (frame.stream_id != 0) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if ((frame.flags & H2_FLAG_ACK) != 0 && frame.length != 0) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            co_return co_await handle_settings(frame, payload);
        case H2FrameType::PushPromise:
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        case H2FrameType::Ping: {
            if (frame.stream_id != 0) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if (frame.length != 8) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            if ((frame.flags & H2_FLAG_ACK) == 0) {
                append_frame(0, H2FrameType::Ping, H2_FLAG_ACK, payload);
            }
            co_return true;
        }
        case H2FrameType::Goaway: {
            if (frame.stream_id != 0) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if (frame.length < 8) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            // RFC 9113 §6.8: a client's last-stream-id describes server-initiated
            // streams (push is disabled), never the client-initiated odd streams
            // in m_streams. Keep in-flight client streams draining; a client
            // GOAWAY only requests connection shutdown once they complete.
            m_peer_goaway = true;
            m_ws_tombstones.clear();
            m_ws_tombstone_order.clear();
            if (m_streams.empty()) {
                // Nothing left to drain; finish as soon as the writer flushes.
                m_closing = true;
                m_send_ready.set();
                m_out_drained.set();
                m_out_space.set();
                m_out_ready.set();
            }
            co_return true;
        }
        case H2FrameType::WindowUpdate: {
            if (frame.length != 4) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            const std::uint32_t increment = read_u32(payload, 0) & 0x7FFFFFFFU;
            if (increment == 0) {
                // RFC 9113 §6.9: a zero increment is a stream error. Go's frame
                // parser applies this before the idle-stream check.
                if (frame.stream_id == 0) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    co_return false;
                }
                (void)co_await reset_stream(frame.stream_id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (frame.stream_id == 0) {
                m_send_window += increment;
                if (m_send_window > h2_max_window) {
                    co_await send_goaway(H2_FLOW_CONTROL_ERROR);
                    co_return false;
                }
            } else {
                if (frame.stream_id > m_last_stream_id) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    co_return false;
                }
                const auto it = m_streams.find(frame.stream_id);
                if (it != m_streams.end()) {
                    it->second->send_window += increment;
                    if (it->second->send_window > h2_max_window) {
                        (void)co_await reset_stream(frame.stream_id, H2_FLOW_CONTROL_ERROR);
                        co_return true;
                    }
                }
            }
            m_send_ready.set();
            co_return true;
        }
        case H2FrameType::Continuation: {
            if (!m_expect_continuation || m_header_stream != frame.stream_id) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            ++m_continuation_frames;
            // Empty CONTINUATION frames do not grow m_header_block, so bound
            // the frame count as well (CONTINUATION flood).
            const std::size_t max_continuations = std::max<std::size_t>(
                16, (header_block_limit() + h2_default_max_frame_size - 1) / h2_default_max_frame_size + 8);
            if (m_continuation_frames > max_continuations) {
                co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                co_return false;
            }
            m_header_block.append(payload);
            // A CONTINUATION run must be bounded just like the initial HEADERS
            // block; otherwise a peer can append forever without END_HEADERS
            // (CONTINUATION flood).
            if (m_header_block.size() > header_block_limit()) {
                co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                co_return false;
            }
            if ((frame.flags & H2_FLAG_END_HEADERS) != 0) {
                m_expect_continuation = false;
                if (m_header_is_trailer) {
                    if (!co_await finish_trailers()) {
                        co_return false;
                    }
                } else if (!co_await finish_headers()) {
                    co_return false;
                }
            }
            co_return true;
        }
        }
        co_return true;
    }

    // Compression means the header block is only loosely related to the decoded
    // list; this keeps the compressed accumulation bounded (and saturates rather
    // than overflowing for an extreme configured limit).
    [[nodiscard]] std::size_t header_block_limit() const noexcept {
        constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
        return m_limits.max_header_list_size > kMax / 2 ? kMax : m_limits.max_header_list_size * 2;
    }

    capy::task<bool> handle_headers(const H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id == 0 || (frame.stream_id & 1U) == 0) {
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        }
        if (m_expect_continuation) {
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        }
        // After a peer GOAWAY no new request stream may be opened; allowing
        // them would prevent the in-flight streams from ever draining.
        if (m_peer_goaway && frame.stream_id > m_last_stream_id) {
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return false;
        }
        m_continuation_frames = 0;
        // A pending priority error belongs to one header block; a new block
        // starts clean (a block that is decoded outside finish_* never clears it).
        m_header_priority_error = false;
        std::string_view block = payload;
        if ((frame.flags & H2_FLAG_PADDED) != 0) {
            if (block.empty()) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            const std::size_t padding = static_cast<unsigned char>(block.front());
            block.remove_prefix(1);
            if (block.size() < padding) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            block.remove_suffix(padding);
        }
        if ((frame.flags & H2_FLAG_PRIORITY) != 0) {
            if (block.size() < 5) {
                co_await send_goaway(H2_FRAME_SIZE_ERROR);
                co_return false;
            }
            const std::uint32_t dependency = read_u32(block, 0) & 0x7FFFFFFFU;
            if (dependency == frame.stream_id) {
                // RFC 9113 §6.3: a stream error. The block is still decoded so
                // HPACK stays in sync, then the stream is reset.
                m_header_priority_error = true;
            }
            block.remove_prefix(5);
        }

        if (frame.stream_id <= m_last_stream_id) {
            const auto it = m_streams.find(frame.stream_id);
            if (it == m_streams.end()) {
                // RFC 9113 §5.1: frames arriving on a locally reset stream are
                // ignored after the header block is decoded (to keep HPACK in
                // sync). Killing the whole connection here would let a peer's
                // trailing HEADERS after our RST abort sibling streams.
                if (reset_already_sent(frame.stream_id)) {
                    co_return co_await begin_trailer_block(frame, block);
                }
                // Go's processHeaders treats a closed stream id as a
                // connection-level protocol error.
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if (it->second->reset) {
                // The RST is already queued; decode the block for HPACK and
                // discard it, as Go does when st.resetQueued is set. Check
                // before END_STREAM so a reset stream never sends a second RST.
                co_return co_await begin_trailer_block(frame, block);
            }
            if ((frame.flags & H2_FLAG_END_STREAM) == 0) {
                // RFC 9113 §8.1: trailing HEADERS must end the stream. Decode
                // the block first so HPACK stays in sync, then reset.
                co_return co_await begin_trailer_block(frame, block, /*malformed=*/true);
            }
            if (it->second->remote_end) {
                // RFC 9113 §8.1: consume the whole header block (including any
                // CONTINUATION frames) so HPACK stays in sync, then reset only
                // this stream as STREAM_CLOSED.
                co_return co_await begin_trailer_block(frame, block);
            }
            co_return co_await begin_trailer_block(frame, block);
        }
        m_last_stream_id = frame.stream_id;
        m_header_is_trailer = false;

        m_header_stream = frame.stream_id;
        m_header_flags = frame.flags;
        m_header_block.assign(block);
        if (m_header_block.size() > header_block_limit()) {
            co_await send_goaway(H2_ENHANCE_YOUR_CALM);
            co_return false;
        }
        if ((frame.flags & H2_FLAG_END_HEADERS) != 0) {
            co_return co_await finish_headers();
        }
        m_expect_continuation = true;
        co_return true;
    }

    // Stores the first block of a trailing HEADERS section and either awaits
    // the matching CONTINUATION frames or finishes the trailer section.
    capy::task<bool> begin_trailer_block(const H2FrameHeader &frame, std::string_view block, bool malformed = false) {
        m_header_stream = frame.stream_id;
        m_header_flags = frame.flags;
        m_header_is_trailer = true;
        m_continuation_frames = 0;
        if (malformed) {
            m_header_malformed_trailer = true;
        }
        m_header_block.assign(block);
        if (m_header_block.size() > header_block_limit()) {
            co_await send_goaway(H2_ENHANCE_YOUR_CALM);
            co_return false;
        }
        if ((frame.flags & H2_FLAG_END_HEADERS) == 0) {
            m_expect_continuation = true;
            co_return true;
        }
        co_return co_await finish_trailers();
    }

    capy::task<bool> finish_trailers() {
        const bool priority_error = m_header_priority_error;
        m_header_priority_error = false;
        std::vector<h2::HpackHeader> trailers;
        const std::uint32_t id = m_header_stream;
        if (!m_decoder.decode(m_header_block, trailers)) {
            m_header_block.clear();
            m_expect_continuation = false;
            m_header_is_trailer = false;
            m_header_malformed_trailer = false;
            if (m_decoder.header_list_too_large()) {
                (void)co_await reset_stream(id, H2_ENHANCE_YOUR_CALM);
                co_return true;
            }
            co_await send_goaway(H2_COMPRESSION_ERROR);
            co_return false;
        }
        const bool malformed = m_header_malformed_trailer;
        m_header_malformed_trailer = false;
        m_header_block.clear();
        m_expect_continuation = false;
        m_header_is_trailer = false;
        const auto it = m_streams.find(id);
        if (it != m_streams.end() && it->second->reset) {
            co_return true; // RST already queued; HPACK is now in sync
        }
        if (malformed || priority_error) {
            (void)co_await reset_stream(id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (it == m_streams.end()) {
            co_return true;
        }
        if (it->second->remote_end) {
            // RFC 9113 §5.1: HEADERS on half-closed(remote) is STREAM_CLOSED.
            (void)co_await reset_stream(id, H2_STREAM_CLOSED);
            co_return true;
        }
        for (const auto &field : trailers) {
            // A trailer section is still a field section: pseudo-header fields
            // and empty/malformed names are malformed (RFC 9113 §8.1/§8.3).
            if (field.name.empty() || field.name.front() == ':' || !detail::h2_valid_header_name(field.name) ||
                !detail::h2_valid_header_value(field.value)) {
                (void)co_await reset_stream(id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            // Forbidden trailer fields are ignored (RFC 9110 §6.5.1).
            if (is_forbidden_trailer_field(field.name)) {
                continue;
            }
            it->second->trailers->add(field.name, field.value);
        }
        if (!it->second->end_remote()) {
            it->second->short_body_error = true;
        }
        co_return true;
    }

    capy::task<bool> finish_headers() {
        const bool priority_error = m_header_priority_error;
        m_header_priority_error = false;
        auto &decoded = m_decoded_headers;
        decoded.clear();
        if (!m_decoder.decode(m_header_block, decoded)) {
            // A syntactically valid block that decodes to too large a list is a
            // stream error, not a compression error: the peer's dynamic table is
            // still in sync, and only this stream has to go.
            if (m_decoder.header_list_too_large()) {
                (void)co_await reset_stream(m_header_stream, H2_ENHANCE_YOUR_CALM);
                co_return true;
            }
            co_await send_goaway(H2_COMPRESSION_ERROR);
            co_return false;
        }

        if (priority_error) {
            (void)co_await reset_stream(m_header_stream, H2_PROTOCOL_ERROR);
            co_return true;
        }

        auto stream = std::make_shared<H2Stream>();
        stream->id = m_header_stream;
        stream->recv_window = static_cast<std::int64_t>(effective_initial_window());
        stream->send_window = static_cast<std::int64_t>(m_peer_initial_window);
        stream->headers.reserve(decoded.size());

        std::string_view scheme;
        std::string_view authority;
        std::string_view protocol;
        bool has_method = false;
        bool has_path = false;
        bool has_scheme = false;
        bool has_authority = false;
        bool has_protocol = false;
        bool regular_seen = false;
        bool pending_payload_too_large = false;
        for (auto &field : decoded) {
            std::string_view name = field.name;
            std::string_view value = field.value;
            if (!name.empty() && name.front() == ':') {
                if (regular_seen) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                bool *seen = nullptr;
                if (name == ":method") {
                    seen = &has_method;
                    stream->method = method_from_string(value);
                    stream->method_token = std::move(field.value);
                } else if (name == ":path") {
                    seen = &has_path;
                    stream->target = std::move(field.value);
                } else if (name == ":scheme") {
                    seen = &has_scheme;
                    scheme = value;
                } else if (name == ":authority") {
                    seen = &has_authority;
                    authority = value;
                } else if (name == ":protocol") {
                    seen = &has_protocol;
                    protocol = value;
                } else {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (seen != nullptr) {
                    if (*seen) {
                        (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                        co_return true;
                    }
                    *seen = true;
                }
                continue;
            }
            regular_seen = true;
            // RFC 9113 §8.2.1: lowercase token names, no CTL in the value and
            // no leading/trailing whitespace.
            if (!detail::h2_valid_header_name(name) || !detail::h2_valid_header_value(value)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (is_connection_specific_field(name)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            // RFC 9113 §8.2.2: TE is the one connection-specific exception, and
            // only the value "trailers" is allowed.
            if (name == field::te && !iequals_ci(trim_ows(value), "trailers")) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (name == field::content_length) {
                if (stream->has_content_length) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                std::uint64_t length = 0;
                const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), length);
                if (ec != std::errc{} || ptr != value.data() + value.size()) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                stream->has_content_length = true;
                stream->declared_content_length = length;
                if (m_limits.max_body_bytes != 0 && length > m_limits.max_body_bytes) {
                    pending_payload_too_large = true;
                }
            }
            stream->headers.add_lower(std::move(field.name), std::move(field.value));
        }
        const bool is_connect = stream->method_token == "CONNECT";
        if (!has_method || stream->method_token.empty() || !is_http_token(stream->method_token)) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (is_connect) {
            if (has_protocol) {
                // RFC 8441 §3: extended CONNECT selects a protocol, and carries
                // :scheme and :path like a normal request.
                if (!m_limits.enable_connect_protocol) {
                    // RFC 8441 §3 / RFC 9113 §8.1.1: an unsupported :protocol is
                    // a malformed request (stream error), not a connection error.
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (!has_scheme || !valid_scheme(scheme) || !has_path || !valid_pseudo_path(stream->target)) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (authority.empty() && !stream->headers.contains(field::host)) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (protocol.empty() || !is_http_token(protocol)) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                stream->websocket = iequals_ci(protocol, "websocket");
                // RFC 8441 §5: a WebSocket extended CONNECT target scheme is
                // http (ws) or https (wss).
                if (stream->websocket && !iequals_ci(scheme, "http") && !iequals_ci(scheme, "https")) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
            } else {
                // Plain CONNECT is authority-form: :scheme/:path are forbidden
                // (§8.3.1) and :authority is required.
                if (has_scheme || has_path || authority.empty()) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                stream->target = std::string{authority};
            }
        } else {
            if (has_protocol) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (!has_path || !valid_pseudo_path(stream->target) || !valid_scheme(scheme)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
        }
        if (stream->headers.count(field::host) > 1) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (const auto host = stream->headers.get(field::host);
            host.has_value() && !detail::h2_valid_host_value(*host)) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (has_authority && !detail::h2_valid_host_value(authority)) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (!authority.empty()) {
            // Go's NewServerRequest rejects userinfo in :authority for
            // http/https targets (RFC 9113 §8.3.1).
            if ((iequals_ci(scheme, "http") || iequals_ci(scheme, "https")) &&
                authority.find('@') != std::string::npos) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (const auto host = stream->headers.get(field::host); host.has_value() && !iequals_ci(*host, authority)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (!stream->headers.contains(field::host)) {
                stream->headers.add_lower(field::host, std::string{authority});
            }
        }
        if (is_connect && stream->has_content_length) {
            // RFC 9113 §8.5 / RFC 8441: CONNECT requests carry no HTTP body and
            // must not declare Content-Length.
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (pending_payload_too_large) {
            // RFC 9113 §8.1 / RFC 9110 §15.5.14: answer 413 with END_STREAM,
            // then ask the client to stop with NO_ERROR. Done only after all
            // pseudo/header validation so malformed requests remain protocol
            // errors.
            std::string block;
            hpack_append_status(block, status::payload_too_large);
            hpack_append_literal(block, field::content_length, "0");
            hpack_append_literal(block, field::date, http_date_now());
            hpack_append_literal(block, field::server, std::string{server_product});
            if (!m_limits.alt_svc.empty()) {
                hpack_append_literal(block, field::alt_svc, m_limits.alt_svc);
            }
            append_headers(stream->id, block, static_cast<std::uint8_t>(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
            (void)co_await reset_stream(stream->id, H2_NO_ERROR);
            co_return true;
        }
        stream->head_request = stream->method == Method::Head;

        stream->body = std::make_shared<ByteQueue>(m_limits.body_queue_frames);
        // Weak callbacks: see start_upgrade_stream. A strong capture here
        // would keep the connection alive through its own stream queue.
        std::weak_ptr<H2Connection> weak_self = this->weak_from_this();
        stream->body->set_on_consumed([weak_self, id = stream->id](std::size_t n) {
            if (auto self = weak_self.lock())
                self->on_consumed(id, n);
        });
        stream->body->set_on_space([weak_self, id = stream->id] {
            if (auto self = weak_self.lock())
                self->drain_stream(id);
        });

        if ((m_header_flags & H2_FLAG_END_STREAM) != 0 && !stream->end_remote()) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            m_header_block.clear();
            m_expect_continuation = false;
            co_return true;
        }

        // RFC 9113 §5.1.2: more concurrently open streams than the advertised
        // SETTINGS_MAX_CONCURRENT_STREAMS is a stream error of type
        // REFUSED_STREAM. This is the wire-level cap; the executing-handler
        // cap below is a separate Rapid Reset defense.
        if (m_streams.size() >= m_limits.max_concurrent_streams) {
            (void)co_await reset_stream(stream->id, H2_REFUSED_STREAM);
            m_header_block.clear();
            m_expect_continuation = false;
            co_return true;
        }

        m_streams.emplace(stream->id, stream);
        arm_stream_deadlines(stream);
        m_header_block.clear();
        m_expect_continuation = false;

        // Rapid Reset defense: a reset stream frees its stream-table entry but
        // its handler keeps an executing slot. Streams beyond the executing cap
        // wait in a bounded queue; overflowing it is ENHANCE_YOUR_CALM (not a
        // per-stream refusal), which is what the h2raw probe asserts.
        if (m_active >= m_limits.max_concurrent_streams) {
            if (m_waiting.size() >= m_limits.effective_max_queued_streams()) {
                co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                co_return false;
            }
            m_waiting.push_back(std::move(stream));
            co_return true;
        }
        m_active++;
        m_dispatch.push_back(std::move(stream));
        m_dispatch_ready.set();
        co_return true;
    }

    capy::task<void> handle_data(const H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id == 0 || frame.stream_id > m_last_stream_id) {
            (void)co_await send_goaway(H2_PROTOCOL_ERROR);
            m_closing = true;
            co_return;
        }
        std::string_view data = payload;
        std::size_t padding_bytes = 0;
        if ((frame.flags & H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                (void)co_await send_goaway(H2_FRAME_SIZE_ERROR);
                m_closing = true;
                co_return;
            }
            const std::size_t padding = static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            if (data.size() < padding) {
                (void)co_await send_goaway(H2_PROTOCOL_ERROR);
                m_closing = true;
                co_return;
            }
            data.remove_suffix(padding);
            padding_bytes = static_cast<std::size_t>(frame.length) - data.size();
        }
        // Every received DATA frame is charged to the connection window, even
        // when the stream is closed and the bytes are discarded (RFC 9113
        // §5.1/§6.9.1). The credit is returned below when they are not consumed.
        const std::int64_t flow = static_cast<std::int64_t>(frame.length);
        m_recv_window -= flow;
        if (m_recv_window < 0) {
            (void)co_await send_goaway(H2_FLOW_CONTROL_ERROR);
            m_closing = true;
            co_return;
        }
        const auto return_connection_credit = [this](std::uint64_t bytes) {
            if (bytes == 0) {
                return;
            }
            const auto credit =
                static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes, std::numeric_limits<std::uint32_t>::max()));
            m_recv_window += static_cast<std::int64_t>(credit);
            append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(credit));
        };

        const auto it = m_streams.find(frame.stream_id);
        if (it == m_streams.end()) {
            // RFC 9113 §5.1: a WebSocket stream that sent END_STREAM is still
            // half-closed(local) until the peer ends it. Discard trailing DATA
            // (the peer's Close frame or empty END_STREAM), return both window
            // credits, and do not answer with RST_STREAM(STREAM_CLOSED).
            if (const auto tomb = m_ws_tombstones.find(frame.stream_id); tomb != m_ws_tombstones.end()) {
                const bool end_stream = (frame.flags & H2_FLAG_END_STREAM) != 0;
                if (tomb->second < flow) {
                    m_ws_tombstones.erase(tomb);
                    return_connection_credit(frame.length);
                    (void)co_await reset_stream(frame.stream_id, H2_FLOW_CONTROL_ERROR);
                    co_return;
                }
                // Trailing DATA is discarded, but still consumes the stream's
                // receive window; do not grant new stream credit (returning
                // connection credit keeps sibling streams moving).
                tomb->second -= flow;
                return_connection_credit(frame.length);
                if (end_stream) {
                    remove_ws_tombstone(frame.stream_id);
                }
                co_return;
            }
            // RFC 9113 §5.1: DATA on a closed stream is a stream error of type
            // STREAM_CLOSED. The connection-level bytes still get their credit.
            return_connection_credit(frame.length);
            (void)co_await reset_stream(frame.stream_id, H2_STREAM_CLOSED);
            co_return;
        }
        auto &stream = *it->second;
        if (stream.reset) {
            // A RST_STREAM is already queued (locally or by the peer); ignore
            // in-flight DATA per RFC 9113 §5.1 rather than sending a second RST.
            return_connection_credit(frame.length);
            co_return;
        }
        if (stream.remote_end) {
            return_connection_credit(frame.length);
            (void)co_await reset_stream(stream.id, H2_STREAM_CLOSED);
            co_return;
        }

        stream.recv_window -= flow;
        if (stream.recv_window < 0) {
            return_connection_credit(frame.length);
            (void)co_await reset_stream(stream.id, H2_FLOW_CONTROL_ERROR);
            co_return;
        }

        // The windows were debited by frame.length, but padding is not body
        // bytes: nothing will ever consume it, so return that credit now or it
        // leaks out of both windows.
        if (padding_bytes != 0) {
            m_recv_window += static_cast<std::int64_t>(padding_bytes);
            stream.recv_window += static_cast<std::int64_t>(padding_bytes);
            append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(static_cast<std::uint32_t>(padding_bytes)));
            append_frame(stream.id, H2FrameType::WindowUpdate, 0,
                         encode_u32(static_cast<std::uint32_t>(padding_bytes)));
        }

        // Refuse the frame before it reaches the handler. Bytes past
        // Content-Length violate RFC 9113 §8.1.1; bytes past max_body_bytes
        // bypass the configured request cap. Comparing this way avoids the
        // `received + size` overflow for a near-SIZE_MAX declaration.
        // Discarded data is never consumed, so its connection-level credit is
        // returned here rather than left to shrink the window.
        const auto return_dropped = [&return_connection_credit](std::size_t bytes) { return_connection_credit(bytes); };
        if (!stream.websocket && stream.has_content_length &&
            (stream.received_body > stream.declared_content_length ||
             data.size() > stream.declared_content_length - stream.received_body)) {
            return_dropped(data.size());
            (void)co_await reset_stream(stream.id, H2_PROTOCOL_ERROR);
            co_return;
        }
        // An upgraded stream carries messages, not a request body; the
        // WebSocket message limit applies instead.
        if (!stream.websocket && m_limits.max_body_bytes != 0 &&
            (stream.received_body > m_limits.max_body_bytes ||
             data.size() > m_limits.max_body_bytes - stream.received_body)) {
            return_dropped(data.size());
            if (!stream.head_sent && !stream.reset && !stream.local_end) {
                std::string block;
                hpack_append_status(block, status::payload_too_large);
                hpack_append_literal(block, field::content_length, "0");
                hpack_append_literal(block, field::date, http_date_now());
                hpack_append_literal(block, field::server, std::string{server_product});
                if (!m_limits.alt_svc.empty()) {
                    hpack_append_literal(block, field::alt_svc, m_limits.alt_svc);
                }
                append_headers(stream.id, block, static_cast<std::uint8_t>(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
                (void)co_await reset_stream(stream.id, H2_NO_ERROR);
            } else {
                (void)co_await reset_stream(stream.id, H2_ENHANCE_YOUR_CALM);
            }
            co_return;
        }
        // Zero-length DATA costs no flow-control credit, so queuing it would
        // let a peer grow `pending` without bound. Empty frames carry no body.
        if (!data.empty()) {
            stream.recv_unconsumed += data.size();
            // Invariant: only consumed bytes return credit, so one stream can
            // never hold more unconsumed body than its receive window.
            assert(stream.recv_unconsumed <= static_cast<std::uint64_t>(effective_initial_window()));
            if (stream.pending.size() >= h2_max_pending_frames) {
                stream.pending.clear();
                (void)co_await reset_stream(stream.id, H2_ENHANCE_YOUR_CALM);
                co_return;
            }
            stream.received_body += data.size();
            if (!stream.body->try_push(std::string(data))) {
                stream.pending.emplace_back(data);
            }
        }
        if ((frame.flags & H2_FLAG_END_STREAM) != 0 && !stream.end_remote()) {
            stream.short_body_error = true;
        }
    }

    capy::task<bool> handle_settings(const H2FrameHeader &frame, std::string_view payload) {
        if ((frame.flags & H2_FLAG_ACK) != 0) {
            co_return true;
        }
        if (payload.size() % 6 != 0) {
            co_await send_goaway(H2_FRAME_SIZE_ERROR);
            co_return false;
        }
        const auto parsed = parse_settings_result(payload);
        if (!parsed.values) {
            co_await send_goaway(parsed.error == H2SettingsError::FlowControl ? H2_FLOW_CONTROL_ERROR
                                                                              : H2_PROTOCOL_ERROR);
            co_return false;
        }
        const auto &settings = *parsed.values;
        const std::int64_t old_initial = static_cast<std::int64_t>(m_peer_initial_window);
        if (settings.initial_window_size) {
            m_peer_initial_window = *settings.initial_window_size;
        }
        if (settings.max_frame_size) {
            m_peer_max_frame_size = *settings.max_frame_size;
        }
        const std::int64_t delta = static_cast<std::int64_t>(m_peer_initial_window) - old_initial;
        if (delta != 0) {
            for (auto &[id, stream] : m_streams) {
                stream->send_window += delta;
                // RFC 9113 §6.9.2: any window above the maximum is a
                // connection-level FLOW_CONTROL_ERROR.
                if (stream->send_window > h2_max_window) {
                    co_await send_goaway(H2_FLOW_CONTROL_ERROR);
                    co_return false;
                }
            }
            m_send_ready.set();
        }
        append_frame(0, H2FrameType::Settings, H2_FLAG_ACK, {});
        co_return true;
    }

    // Local cancellation of one stream: surface operation_canceled to the
    // handler's body reads and reset the stream, without touching the
    // connection or the other streams.
    void cancel_stream(std::uint32_t id) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            return;
        }
        const auto stream = it->second;
        // A response that already ended must not be reset (RFC 9113 §5.1).
        if (stream->reset || stream->local_end) {
            return;
        }
        stream->reset = true;
        stream->cancel_reason = stream->active_request != nullptr && stream->active_request->transport_cancelled()
                                    ? stream->active_request->transport_cancel_reason()
                                    : CancelReason::HandlerAbort;
        return_stream_credit(*stream);
        m_pending_stream_credit.erase(id);
        stream->pending.clear();
        if (stream->body) {
            stream->body->fail(make_error_code(std::errc::operation_canceled));
            stream->body->clear();
        }
        cancel_stream_deadlines(stream);
        const auto waiting = std::find_if(m_waiting.begin(), m_waiting.end(),
                                          [id](const std::shared_ptr<H2Stream> &item) { return item->id == id; });
        if (waiting != m_waiting.end()) {
            m_waiting.erase(waiting);
        }
        // RFC 9113 §5.1: a reset stream is closed and frees its wire-table
        // slot and receive-window credit immediately; the handler keeps its
        // own shared_ptr and executing slot until it returns.
        m_streams.erase(it);
        m_out_drained.set();
        refresh_idle_deadline();
        append_frame(id, H2FrameType::RstStream, 0, encode_u32(H2_CANCEL));
        remember_reset_stream(id);
        m_send_ready.set(); // wake a writer parked on flow control
        m_out_space.set();  // or on the local outbound budget
    }

    void return_stream_credit(H2Stream &stream) {
        if (stream.recv_unconsumed == 0) {
            return;
        }
        const auto restore = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(stream.recv_unconsumed, std::numeric_limits<std::uint32_t>::max()));
        stream.recv_unconsumed = 0;
        m_recv_window += static_cast<std::int64_t>(restore);
        append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(restore));
    }

  public:
    // Go's per-stream WriteTimeout: once the deadline passes, the stream is
    // reset with INTERNAL_ERROR and later writes fail. Called from the sink so
    // a handler that starts writing after the timer still sees timed_out.
    Error check_stream_write_deadline(std::uint32_t id) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::operation_canceled);
        }
        if (it->second->write_timed_out) {
            return make_error_code(std::errc::timed_out);
        }
        if (it->second->reset) {
            return make_error_code(std::errc::operation_canceled);
        }
        if (it->second->local_end) {
            return Error{};
        }
        if (expired(it->second->write_deadline)) {
            it->second->write_timed_out = true;
            reset_stream_now(id, H2_INTERNAL_ERROR, CancelReason::WriteTimeout);
            return make_error_code(std::errc::timed_out);
        }
        return Error{};
    }

    Error set_stream_read_deadline(std::uint32_t id, Deadline deadline) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::operation_canceled);
        }
        it->second->read_deadline = deadline;
        if (it->second->body) {
            it->second->body->set_read_deadline(deadline);
        }
        return Error{};
    }

    Error set_stream_write_deadline(std::uint32_t id, Deadline deadline) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::operation_canceled);
        }
        cancel_stream_deadlines(it->second);
        it->second->write_deadline = deadline;
        if (it->second->reset || it->second->local_end) {
            return Error{};
        }
        if (expired(deadline)) {
            it->second->write_timed_out = true;
            reset_stream_now(id, H2_INTERNAL_ERROR, CancelReason::WriteTimeout);
            return Error{};
        }
        schedule_stream_write_timer(it->second);
        return Error{};
    }

  private:
    // Called when a handler frees space in its stream body queue.
    void drain_stream(std::uint32_t id) {
        const auto it = m_streams.find(id);
        if (it != m_streams.end()) {
            it->second->drain_pending();
        }
    }

    void on_consumed(std::uint32_t id, std::size_t n) {
        m_recv_window += static_cast<std::int64_t>(n);
        // Credit is only returned for consumed bytes, so the connection window
        // never grows past its configured ceiling.
        assert(m_recv_window <= effective_initial_connection_window());
        const auto it = m_streams.find(id);
        if (it != m_streams.end()) {
            it->second->recv_window += static_cast<std::int64_t>(n);
            it->second->recv_unconsumed -= std::min<std::uint64_t>(it->second->recv_unconsumed, n);
        }
        if (m_closing) {
            return;
        }
        m_pending_conn_credit += n;
        if (it != m_streams.end()) {
            m_pending_stream_credit[id] += n;
        }
        // Return credit in batches: one WINDOW_UPDATE per ~16 KiB instead of
        // one per consumed chunk.
        if (m_pending_conn_credit >= kWindowUpdateThreshold) {
            flush_connection_credit();
        }
        if (it != m_streams.end()) {
            // The stream receive window may be configured smaller than the
            // default 16 KiB batching threshold; scale the threshold so a
            // sender cannot stall waiting for credit we never advertise.
            const std::size_t stream_threshold =
                std::min(kWindowUpdateThreshold, std::max<std::size_t>(1, effective_initial_window() / 2));
            const auto sit = m_pending_stream_credit.find(id);
            if (sit != m_pending_stream_credit.end() && sit->second >= stream_threshold) {
                flush_stream_credit(id);
            }
        }
    }

    void send_window_update(std::uint32_t id, std::size_t bytes) {
        constexpr std::size_t kMaxIncrement = 0x7FFFFFFF;
        while (bytes != 0) {
            const auto chunk = static_cast<std::uint32_t>(std::min(bytes, kMaxIncrement));
            append_frame(id, H2FrameType::WindowUpdate, 0, encode_u32(chunk));
            bytes -= chunk;
        }
    }

    void flush_connection_credit() {
        if (m_pending_conn_credit == 0) {
            return;
        }
        const std::size_t credit = m_pending_conn_credit;
        m_pending_conn_credit = 0;
        send_window_update(0, credit);
    }

    void flush_stream_credit(std::uint32_t id) {
        const auto it = m_pending_stream_credit.find(id);
        if (it == m_pending_stream_credit.end()) {
            return;
        }
        const std::size_t credit = it->second;
        m_pending_stream_credit.erase(it);
        if (credit != 0 && m_streams.contains(id)) {
            send_window_update(id, credit);
        }
    }

    capy::task<void> dispatch_stream(std::shared_ptr<H2Stream> stream) {
        auto queue = stream->body;
        Body body(
            [queue, stream]() -> capy::task<Result<ReadResult>> {
                stream->body_read = true;
                co_return co_await queue->pop();
            },
            stream->trailers);
        Request request(stream->method, stream->method_token, Version::Http2, stream->target,
                        std::move(stream->headers), std::move(body), m_peer, true, m_secure, &m_context,
                        m_router.state_ptr());
        if (m_server_observer) {
            request.set_server_observer_override(m_server_observer);
        }
        request.set_websocket(stream->websocket);
        request.set_body_known_empty(stream->remote_end && stream->received_body == 0);
        if (stream->cancel_before_dispatch) {
            request.cancel(stream->cancel_reason);
        }
        const auto self = this->shared_from_this();
        request.set_cancel_handler([self, id = stream->id] { self->cancel_stream(id); });
        H2Sink<Stream> sink(this->shared_from_this(), stream, stream->head_request, request.transport_stop_token(),
                            m_limits.alt_svc);
        H2UpgradeCapability upgrade_capability(self, stream, m_limits);
        sink.set_upgrade_capability(&upgrade_capability);
        Response response(sink, stream->head_request);
        ::simple_http::detail::ServerObservationFinishGuard observation_guard{request, response};
        struct ActiveRequestGuard {
            H2Stream *stream;
            Request *request;
            void clear() noexcept {
                if (stream != nullptr && stream->active_request == request) {
                    stream->active_request = nullptr;
                }
            }
            ~ActiveRequestGuard() { clear(); }
        } active_request_guard{stream.get(), &request};

        stream->active_request = &request;
        bool threw = false;
        try {
            co_await m_router.dispatch(request, response);
        } catch (...) {
            threw = true;
        }
        active_request_guard.clear();
        // Go parity: handler return closes the request body. If the handler
        // moved the Body out, its queued bytes must not stay readable: they are
        // discarded here and the connection window is restored exactly once by
        // the branches below (a later pop would otherwise credit them again).
        if (!stream->websocket && stream->body && (request.body().moved_out() || !request.body().valid())) {
            stream->body->fail(make_error_code(std::errc::operation_canceled));
            stream->body->clear();
            stream->pending.clear();
        }
        // Apply a cancel whose transport action is still queued, so the stream
        // is reset even when the request body had already ended.
        if (request.transport_cancelled() && !stream->reset) {
            cancel_stream(stream->id);
        }
        // RFC 9113 §8.1.1: a Content-Length mismatch is a stream error even if
        // the handler never read the request body; do not condition it on
        // body_read.
        const bool short_body_protocol_error = stream->short_body_error;
        const auto incomplete_reset_code = short_body_protocol_error ? H2_PROTOCOL_ERROR : H2_INTERNAL_ERROR;
        // A cancelled stream was already reset; do not answer it.
        if (!response.started() && !stream->reset) {
            response.clear_bad_status();
            response.status(status::internal_server_error);
            co_await response.send("internal server error\n");
        } else if (threw && !response.finished() && !stream->reset) {
            (void)co_await sink.reset(incomplete_reset_code);
        }
        if (!stream->remote_end && !stream->reset) {
            // RFC 8441 §5: a normally completed WebSocket is closed with
            // DATA(END_STREAM) by the branch below, not RST_STREAM. Abnormal
            // termination (exception / cancellation) resets with CANCEL.
            const bool websocket_normal_close = stream->websocket && !stream->local_end && response.finished() &&
                                                !threw && !request.transport_cancelled();
            // The handler answered without reading the rest of the body. Those
            // bytes are lost with the stream, but the connection window they
            // consumed is shared: return it before resetting the stream.
            if (stream->recv_unconsumed != 0) {
                const auto restore = static_cast<std::size_t>(stream->recv_unconsumed);
                stream->recv_unconsumed = 0;
                m_recv_window += static_cast<std::int64_t>(restore);
                append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(static_cast<std::uint32_t>(restore)));
                if (websocket_normal_close) {
                    // The stream stays half-closed(local) as a tombstone, so its
                    // own receive window also has to be restored.
                    stream->recv_window += static_cast<std::int64_t>(restore);
                    append_frame(stream->id, H2FrameType::WindowUpdate, 0,
                                 encode_u32(static_cast<std::uint32_t>(restore)));
                }
            }
            if (!websocket_normal_close) {
                // RFC 9113 §8.1: a complete response is followed by NO_ERROR.
                bool complete = response.finished() || stream->local_end;
                if (stream->websocket && (threw || request.transport_cancelled())) {
                    complete = false;
                }
                (void)co_await sink.reset(complete ? H2_NO_ERROR : H2_CANCEL);
            }
        } else if (stream->recv_unconsumed != 0) {
            const std::size_t restore = static_cast<std::size_t>(stream->recv_unconsumed);
            stream->recv_unconsumed = 0;
            m_recv_window += static_cast<std::int64_t>(restore);
            append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(static_cast<std::uint32_t>(restore)));
        }
        // A handler that began a response but returned without finishing it
        // must not leave the stream open forever.
        if (!stream->reset && !response.finished() && !stream->local_end) {
            (void)co_await sink.reset(incomplete_reset_code);
        }
        // RFC 8441: a message-level WebSocket never calls finish(); terminate
        // the stream so a half-closed peer is not left waiting.
        if (!stream->reset && stream->websocket && !stream->local_end) {
            (void)co_await send_response_data(stream->id, {}, true);
        }
        // A handler that read the short body has observed the protocol error;
        // reset the stream after its response, matching Go's stream error.
        if (short_body_protocol_error && !stream->reset) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
        }
        // Handler scope is over: cancel background work observing the public
        // request token. Transport writes are already complete and the cancel
        // action is detached so this does not reset the stream.
        request.clear_cancel_handler();
        request.finish_handler_context();
    }

    static capy::task<void> dispatch_pump(std::shared_ptr<H2Connection> self) {
        for (;;) {
            while (!self->m_dispatch.empty()) {
                std::shared_ptr<H2Stream> stream = std::move(self->m_dispatch.front());
                self->m_dispatch.pop_front();
                capy::run_async(self->m_context.get_executor(),
                                self->m_handler_stop)(run_stream(self, std::move(stream)));
            }
            if (self->m_closing) {
                co_return;
            }
            self->m_dispatch_ready.clear();
            auto [ec] = co_await self->m_dispatch_ready.wait();
            if (ec) {
                co_return;
            }
        }
    }

    // One RFC 8441 stream as a byte stream for WebSocket. Reads come from the
    // stream's inbound DATA queue (and return the flow-control credit), writes
    // become outbound DATA frames.
    class WebSocketH2Stream {
      public:
        WebSocketH2Stream(std::weak_ptr<H2Connection> connection, std::uint32_t id, std::shared_ptr<ByteQueue> queue)
            : m_connection(std::move(connection)), m_id(id), m_queue(std::move(queue)) {}

        template <class Buffers> capy::task<capy::results<std::size_t>> read_some(Buffers buffers) {
            capy::mutable_buffer dst{};
            auto it = capy::buffer_sequence_begin(buffers);
            const auto end = capy::buffer_sequence_end(buffers);
            for (; it != end; ++it) {
                capy::mutable_buffer candidate(*it);
                if (candidate.size() != 0) {
                    dst = candidate;
                    break;
                }
            }
            if (dst.size() == 0) {
                co_return capy::results<std::size_t>{Error{}, 0};
            }
            for (;;) {
                if (!m_pending.empty()) {
                    const std::size_t n = std::min(dst.size(), m_pending.size());
                    std::memcpy(dst.data(), m_pending.data(), n);
                    m_pending.erase(0, n);
                    co_return capy::results<std::size_t>{Error{}, n};
                }
                auto [ec, result] = co_await m_queue->pop();
                if (ec) {
                    co_return capy::results<std::size_t>{ec, 0};
                }
                if (result.eof) {
                    co_return capy::results<std::size_t>{make_error_code(capy::error::eof), 0};
                }
                m_pending = std::move(result.data);
            }
        }

        template <class Buffers> capy::task<capy::results<std::size_t>> write_some(Buffers buffers) {
            std::size_t total = 0;
            const auto connection = m_connection.lock();
            if (!connection) {
                co_return capy::results<std::size_t>{make_error_code(std::errc::operation_canceled), 0};
            }
            auto it = capy::buffer_sequence_begin(buffers);
            const auto end = capy::buffer_sequence_end(buffers);
            for (; it != end; ++it) {
                const capy::const_buffer buffer(*it);
                if (buffer.size() == 0) {
                    continue;
                }
                const std::string_view data(static_cast<const char *>(buffer.data()), buffer.size());
                if (const auto ec = co_await connection->send_response_data(m_id, data, false)) {
                    co_return capy::results<std::size_t>{ec, total};
                }
                total += buffer.size();
            }
            co_return capy::results<std::size_t>{Error{}, total};
        }

        capy::task<Error> finish() {
            const auto connection = m_connection.lock();
            if (!connection) {
                co_return make_error_code(std::errc::not_connected);
            }
            co_return co_await connection->finish_ws_stream(m_id);
        }
        void cancel() noexcept {
            if (const auto connection = m_connection.lock()) {
                connection->cancel_stream(m_id);
            }
        }

      private:
        std::weak_ptr<H2Connection> m_connection;
        std::uint32_t m_id;
        std::shared_ptr<ByteQueue> m_queue;
        std::string m_pending;
    };

    // Owns the WebSocketH2Stream so an accepted WebSocket outlives the PreparedUpgrade.
    class SharedWebSocketH2Stream {
      public:
        explicit SharedWebSocketH2Stream(std::shared_ptr<WebSocketH2Stream> stream) noexcept
            : m_stream(std::move(stream)) {}

        template <class Buffers> capy::task<capy::results<std::size_t>> read_some(Buffers buffers) {
            co_return co_await m_stream->read_some(buffers);
        }
        template <class Buffers> capy::task<capy::results<std::size_t>> write_some(Buffers buffers) {
            co_return co_await m_stream->write_some(buffers);
        }

      private:
        std::shared_ptr<WebSocketH2Stream> m_stream;
    };

    class H2TunnelStream final : public TunnelStream {
      public:
        H2TunnelStream(std::shared_ptr<WebSocketH2Stream> stream, std::chrono::milliseconds idle)
            : m_stream(std::move(stream)), m_idle(idle) {}

        capy::task<capy::results<std::size_t>> read_some(capy::mutable_buffer buffer) override {
            if (m_idle.count() <= 0) {
                co_return co_await m_stream->read_some(buffer);
            }
            auto [ec, n] = co_await corosio::timeout(m_stream->read_some(buffer), m_idle);
            co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec,
                                                 n};
        }
        capy::task<capy::results<std::size_t>> write_some(capy::const_buffer buffer) override {
            if (m_idle.count() <= 0) {
                co_return co_await m_stream->write_some(buffer);
            }
            auto [ec, n] = co_await corosio::timeout(m_stream->write_some(buffer), m_idle);
            co_return capy::results<std::size_t>{ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec,
                                                 n};
        }
        capy::task<Error> finish() override { co_return co_await m_stream->finish(); }
        // Cancellation/downstream abort must tear down the RFC 8441 tunnel and
        // reset this stream so splice_websocket_tunnel does not linger until
        // the idle timeout while the upstream stays open.
        void close() noexcept override { m_stream->cancel(); }

      private:
        std::shared_ptr<WebSocketH2Stream> m_stream;
        std::chrono::milliseconds m_idle;
    };

    struct H2UpgradeAccess {
        Response *response = nullptr;
    };

    class H2PreparedUpgrade final : public PreparedUpgrade {
      public:
        H2PreparedUpgrade(std::weak_ptr<H2Connection> connection, std::uint32_t id, std::shared_ptr<ByteQueue> queue,
                          std::weak_ptr<H2UpgradeAccess> access, const H2Limits &limits, std::string protocol,
                          WebSocketDeflateConfig deflate)
            : m_connection(std::move(connection)), m_id(id), m_queue(std::move(queue)), m_access(std::move(access)),
              m_limits(limits), m_protocol(std::move(protocol)), m_deflate(deflate) {}

        capy::task<Result<std::unique_ptr<WebSocket>>> accept() override {
            auto access = m_access.lock();
            Response *response = access ? access->response : nullptr;
            if (m_done || response == nullptr || response->started() || response->finished()) {
                const Error ec = response == nullptr ? make_error_code(std::errc::operation_not_permitted)
                                                     : make_error_code(WebSocketErrc::already_started);
                co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
            }
            const auto connection = m_connection.lock();
            if (!connection) {
                co_return Result<std::unique_ptr<WebSocket>>{make_error_code(std::errc::not_connected), nullptr};
            }
            m_done = true;
            response->status(status::ok);
            response->mark_upgraded();
            const Deadline handshake_deadline = apply_handshake_deadline(*connection);
            if (const auto ec = co_await connection->send_response_head(m_id, status_block(nullptr), false)) {
                co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
            }
            // The head is only queued; bound the wait until the writer actually
            // puts it on the wire (a peer that stops reading must not hold the
            // handshake for write_byte_timeout). Wait for this head's bytes,
            // not the whole connection queue.
            if (const auto ec =
                    co_await connection->wait_out_drained(handshake_deadline, connection->out_queued(), m_id)) {
                connection->abort_upgrade_stream(m_id);
                co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
            }
            clear_handshake_deadline(*connection);
            // The frame stream owns its own read/write deadlines; the HTTP
            // request-level read deadline must not fire during the frame phase.
            (void)connection->set_stream_read_deadline(m_id, std::nullopt);
            auto stream = std::make_shared<WebSocketH2Stream>(m_connection, m_id, m_queue);
            WebSocketOptions options;
            options.max_message_bytes = m_limits.websocket_max_message_bytes;
            options.read_timeout = m_limits.effective_websocket_read_timeout();
            options.write_timeout = m_limits.effective_websocket_write_timeout();
            options.deflate = m_deflate;
            auto cancel_transport = [stream]() noexcept { stream->cancel(); };
            co_return Result<std::unique_ptr<WebSocket>>{
                Error{}, std::make_unique<WebSocket>(capy::any_stream(SharedWebSocketH2Stream{std::move(stream)}),
                                                     std::move(options), std::string{}, std::move(m_protocol),
                                                     std::move(cancel_transport))};
        }

        capy::task<Result<std::unique_ptr<TunnelStream>>> accept_tunnel(Headers response_headers,
                                                                        TunnelOptions options) override {
            auto access = m_access.lock();
            Response *response = access ? access->response : nullptr;
            if (m_done || response == nullptr || response->started() || response->finished()) {
                const Error ec = response == nullptr ? make_error_code(std::errc::operation_not_permitted)
                                                     : make_error_code(WebSocketErrc::already_started);
                co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
            }
            const auto connection = m_connection.lock();
            if (!connection) {
                co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(std::errc::not_connected), nullptr};
            }
            m_done = true;
            response->status(status::ok);
            response->mark_upgraded();
            const Deadline handshake_deadline = apply_handshake_deadline(*connection);
            if (const auto ec = co_await connection->send_response_head(m_id, status_block(&response_headers), false)) {
                co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
            }
            if (const auto ec =
                    co_await connection->wait_out_drained(handshake_deadline, connection->out_queued(), m_id)) {
                connection->abort_upgrade_stream(m_id);
                co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
            }
            clear_handshake_deadline(*connection);
            (void)connection->set_stream_read_deadline(m_id, std::nullopt);
            co_return Result<std::unique_ptr<TunnelStream>>{
                Error{}, std::make_unique<H2TunnelStream>(
                             std::make_shared<WebSocketH2Stream>(m_connection, m_id, m_queue), options.idle_timeout)};
        }

      private:
        // net/http Hijack clears the HTTP deadlines; gorilla then applies a
        // fresh absolute write deadline for the upgrade response only when
        // HandshakeTimeout > 0. The per-stream HTTP write deadline never
        // carries across the switch.
        Deadline apply_handshake_deadline(H2Connection &connection) {
            const auto handshake = m_limits.websocket_handshake_timeout;
            const Deadline deadline = handshake.count() > 0 ? deadline_after(handshake) : Deadline{};
            (void)connection.set_stream_write_deadline(m_id, deadline);
            return deadline;
        }

        void clear_handshake_deadline(H2Connection &connection) {
            // HTTP deadlines do not carry across the protocol switch.
            (void)connection.set_stream_write_deadline(m_id, std::nullopt);
        }

        std::string status_block(const Headers *extra) const {
            std::string block;
            block.reserve(128);
            h2::hpack_append_status(block, status::ok);
            h2::hpack_append_literal(block, field::date, http_date_now());
            h2::hpack_append_literal(block, field::server, server_product);
            if (!m_limits.alt_svc.empty()) {
                h2::hpack_append_literal(block, field::alt_svc, m_limits.alt_svc);
            }
            if (extra == nullptr) {
                if (!m_protocol.empty()) {
                    h2::hpack_append_literal(block, field::sec_websocket_protocol, m_protocol);
                }
                if (const auto extensions = websocket_deflate_response_value(m_deflate); !extensions.empty()) {
                    h2::hpack_append_literal(block, field::sec_websocket_extensions, extensions);
                }
            } else {
                const auto nominated = connection_tokens(*extra);
                for (const auto &[name, value] : extra->fields()) {
                    if (std::find(nominated.begin(), nominated.end(), name) != nominated.end()) {
                        continue;
                    }
                    if (!::simple_http::detail::websocket_tunnel_header_allowed(name, value) ||
                        !is_lowercase_http_token(name)) {
                        continue;
                    }
                    h2::hpack_append_literal(block, name, value);
                }
            }
            return block;
        }

        std::weak_ptr<H2Connection> m_connection;
        std::uint32_t m_id;
        std::shared_ptr<ByteQueue> m_queue;
        std::weak_ptr<H2UpgradeAccess> m_access;
        const H2Limits &m_limits;
        std::string m_protocol;
        WebSocketDeflateConfig m_deflate;
        bool m_done = false;
    };

    class H2UpgradeCapability final : public UpgradeCapability {
      public:
        H2UpgradeCapability(std::weak_ptr<H2Connection> connection, std::shared_ptr<H2Stream> stream,
                            const H2Limits &limits) noexcept
            : m_connection(std::move(connection)), m_stream(std::move(stream)), m_limits(limits) {}

        capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &req, Response &res,
                                                                     const WebSocketUpgradeOptions &options) override {
            if (!req.is_websocket() || req.method() != Method::Connect) {
                co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::not_websocket),
                                                                   nullptr};
            }
            auto negotiation = ::simple_http::detail::websocket_negotiate(
                req, options, options.compression.value_or(m_limits.websocket_compression));
            if (negotiation.error) {
                co_return Result<std::unique_ptr<PreparedUpgrade>>{negotiation.error, nullptr};
            }
            WebSocketDeflateConfig deflate = std::move(negotiation.deflate);
            std::string protocol = std::move(negotiation.protocol);

            m_upgrade_access->response = &res;
            co_return Result<std::unique_ptr<PreparedUpgrade>>{
                Error{}, std::make_unique<H2PreparedUpgrade>(m_connection, m_stream->id, m_stream->body,
                                                             std::weak_ptr<H2UpgradeAccess>{m_upgrade_access}, m_limits,
                                                             std::move(protocol), deflate)};
        }

      private:
        std::weak_ptr<H2Connection> m_connection;
        std::shared_ptr<H2Stream> m_stream;
        std::shared_ptr<H2UpgradeAccess> m_upgrade_access{std::make_shared<H2UpgradeAccess>()};
        const H2Limits &m_limits;
    };

    static capy::task<void> run_stream(std::shared_ptr<H2Connection> self, std::shared_ptr<H2Stream> stream) {
        try {
            co_await self->dispatch_stream(stream);
        } catch (...) {
        }
        co_await self->finish_stream(stream);
    }

    // Bounded tombstones for streams whose RST_STREAM has already been queued.
    // A late frame for a closed stream must not append a second RST_STREAM.
    static constexpr std::size_t kMaxResetTombstones = 1024;
    [[nodiscard]] bool reset_already_sent(std::uint32_t id) const noexcept {
        return m_reset_tombstones.find(id) != m_reset_tombstones.end();
    }
    void remember_reset_stream(std::uint32_t id) {
        if (!m_reset_tombstones.insert(id).second) {
            return;
        }
        m_reset_tombstone_order.push_back(id);
        while (m_reset_tombstones.size() > kMaxResetTombstones && !m_reset_tombstone_order.empty()) {
            const auto victim = m_reset_tombstone_order.front();
            m_reset_tombstone_order.pop_front();
            m_reset_tombstones.erase(victim);
        }
    }

    // Bounded half-closed(local) tombstones for completed WebSocket streams.
    // The peer may legally still send DATA/END_STREAM until it closes its side.
    void add_ws_tombstone(std::uint32_t id, std::int64_t recv_window) {
        constexpr std::size_t kMaxWsTombstones = 128;
        while (m_ws_tombstones.size() >= kMaxWsTombstones && !m_ws_tombstone_order.empty()) {
            const auto victim = m_ws_tombstone_order.front();
            m_ws_tombstone_order.pop_front();
            m_ws_tombstones.erase(victim);
        }
        m_ws_tombstones[id] = recv_window;
        m_ws_tombstone_order.push_back(id);
    }

    void remove_ws_tombstone(std::uint32_t id) {
        m_ws_tombstones.erase(id);
        // Drop stale ids once the FIFO outgrows twice the live bound so
        // sequential WebSocket sessions cannot grow it without bound.
        if (m_ws_tombstone_order.size() > 256) {
            std::deque<std::uint32_t> live;
            for (const auto pending : m_ws_tombstone_order) {
                if (m_ws_tombstones.find(pending) != m_ws_tombstones.end()) {
                    live.push_back(pending);
                }
            }
            m_ws_tombstone_order.swap(live);
        }
    }

    capy::task<void> finish_stream(std::shared_ptr<H2Stream> stream) {
        const std::uint32_t id = stream->id;
        cancel_stream_deadlines(stream);
        if (!m_closing && stream->websocket && stream->local_end && !stream->remote_end && !stream->reset) {
            // The stream stays half-closed(local) for the peer; advertise any
            // consumed-but-unflushed receive credit before dropping the entry.
            flush_stream_credit(id);
            add_ws_tombstone(id, stream->recv_window);
        }
        m_streams.erase(id);
        m_pending_stream_credit.erase(id);
        refresh_idle_deadline();
        // Last stream drained after a peer GOAWAY; let the writer finish.
        if (!m_closing && m_peer_goaway && m_streams.empty()) {
            m_closing = true;
            cancel_idle_timer();
            m_send_ready.set();
            m_out_drained.set();
            m_out_space.set();
            m_out_ready.set(); // writer flushes, then cancels the parked read
            // A peer that stops reading must not pin teardown until
            // write_byte_timeout (default 30s).
            if (m_deadlines) {
                std::weak_ptr<H2Connection> weak = this->weak_from_this();
                (void)m_deadlines->schedule(std::chrono::steady_clock::now() + h2_writer_drain_grace, [weak] {
                    if (auto self = weak.lock(); self && self->m_closing) {
                        if constexpr (requires { self->m_stream->cancel(); }) {
                            self->m_stream->cancel();
                        }
                    }
                });
            }
        }
        if (!m_closing) {
            flush_connection_credit();
        }
        if (m_active > 0) {
            --m_active;
        }
        // Promote a queued stream into the freed executing slot.
        if (!m_closing) {
            while (!m_waiting.empty()) {
                auto next = std::move(m_waiting.front());
                m_waiting.pop_front();
                if (next->reset) {
                    continue;
                }
                ++m_active;
                m_dispatch.push_back(std::move(next));
                m_dispatch_ready.set();
                break;
            }
        }
        if (m_active == 0 && m_waiting.empty()) {
            m_idle.set();
        }
        co_return;
    }

    // Producers append complete frames to one buffer; a single writer coroutine
    // drains it in batches. Model A is single-threaded, so no mutex is needed,
    // and a batch costs one transport write instead of one per frame.
    void append_frame(std::uint32_t id, H2FrameType type, std::uint8_t flags, std::string_view payload) {
        serialize_frame_header(m_out, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                               flags, id);
        m_out.append(payload);
        m_out_queued += kH2FrameHeaderSize + payload.size();
        m_out_ready.set();
    }

    void append_headers(std::uint32_t id, std::string_view block, std::uint8_t flags) {
        const std::size_t max = m_peer_max_frame_size;
        if (block.size() <= max) {
            append_frame(id, H2FrameType::Headers, flags, block);
            return;
        }
        std::size_t offset = 0;
        bool first = true;
        while (offset < block.size()) {
            const std::size_t chunk = std::min(max, block.size() - offset);
            const bool last = offset + chunk == block.size();
            std::uint8_t chunk_flags = 0;
            if (first) {
                chunk_flags = flags & static_cast<std::uint8_t>(~H2_FLAG_END_HEADERS);
            }
            if (last) {
                chunk_flags |= H2_FLAG_END_HEADERS;
            }
            append_frame(id, first ? H2FrameType::Headers : H2FrameType::Continuation, chunk_flags,
                         block.substr(offset, chunk));
            first = false;
            offset += chunk;
        }
    }

    capy::task<void> write_loop() {
        for (;;) {
            if (!m_out.empty()) {
                m_writing.swap(m_out);
                auto [write_ec] = co_await detail::h2_write_all_progress(
                    *m_stream, m_writing, m_limits.effective_write_byte_timeout(), [this](std::size_t written) {
                        m_out_written += written;
                        // Byte-level progress: a waiter whose target is already
                        // on the wire must not wait for the rest of this batch
                        // (which may belong to another stream).
                        m_out_drained.set();
                    });
                const Error ec = write_ec;
                m_writing.clear();
                trim_write_buffers();
                m_out_drained.set();
                if (out_buffered() <= m_limits.effective_outbound_low_water()) {
                    m_out_space.set();
                }
                if (out_buffered() == 0 && m_idle_blocked_on_output) {
                    // The last response byte is on the socket. Start the idle
                    // clock now; control-frame writes never set the flag, so a
                    // PING ACK cannot count as activity.
                    refresh_idle_deadline();
                }
                if (ec) {
                    m_closing = true;
                    m_out_ready.set();
                    // Wake readers and producers parked on the budget or flow control.
                    m_send_ready.set();
                    m_out_drained.set();
                    m_out_space.set();
                    m_writer_done.set();
                    if constexpr (requires { m_stream->cancel(); }) {
                        m_stream->cancel();
                    }
                    co_return;
                }
                continue;
            }
            if (m_closing) {
                m_writer_done.set();
                m_send_ready.set();
                // Wake a read parked after the last stream of a peer GOAWAY
                // drain; the outbound queue is empty, so no write is lost.
                if constexpr (requires { m_stream->cancel(); }) {
                    m_stream->cancel();
                }
                co_return;
            }
            m_out_ready.clear();
            auto [ec] = co_await m_out_ready.wait();
            if (ec) {
                m_writer_done.set();
                co_return;
            }
        }
    }

    // Release write-buffer capacity once a burst is drained so an idle or
    // low-traffic connection does not keep hundreds of KiB warm. Only empty
    // buffers are trimmed; queued frames are never discarded.
    void trim_write_buffers() noexcept {
        const std::size_t retained = m_limits.effective_max_retained_write_buffer();
        if (m_writing.empty() && m_writing.capacity() > retained) {
            std::string().swap(m_writing);
        }
        if (m_out.empty() && m_out.capacity() > retained) {
            std::string().swap(m_out);
        }
        // The retention budget covers both buffers: the swap in write_loop
        // leaves one capacity warm in each string, which would double the
        // configured per-connection cost.
        if (m_writing.capacity() + m_out.capacity() > retained) {
            if (m_writing.empty()) {
                std::string().swap(m_writing);
            } else if (m_out.empty()) {
                std::string().swap(m_out);
            }
        }
    }

    [[nodiscard]] std::size_t out_buffered() const noexcept { return m_out.size() + m_writing.size(); }
    [[nodiscard]] std::size_t out_queued() const noexcept { return m_out_queued; }

    // Blocks until every byte queued at `target` (notably a queued upgrade
    // head) has reached the socket. A byte target, rather than the whole queue
    // draining, keeps another stream's queued bytes from consuming the
    // handshake budget. Used by the handshake, whose budget must cover the wire
    // write, not merely the enqueue.
    capy::task<Error> wait_out_drained(Deadline deadline, std::size_t target, std::uint32_t stream_id = 0) {
        for (;;) {
            if (m_out_written >= target) {
                co_return Error{};
            }
            if (m_closing) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            if (stream_id != 0) {
                const auto it = m_streams.find(stream_id);
                if (it == m_streams.end() || it->second->reset) {
                    co_return make_error_code(std::errc::operation_canceled);
                }
            }
            if (expired(deadline)) {
                co_return make_error_code(std::errc::timed_out);
            }
            m_out_drained.clear();
            if (m_out_written >= target) {
                continue;
            }
            if (deadline.has_value()) {
                auto [ec] = co_await corosio::timeout(m_out_drained.wait(), *deadline);
                if (ec == capy::cond::timeout) {
                    co_return make_error_code(std::errc::timed_out);
                }
                if (ec) {
                    co_return ec;
                }
            } else {
                auto [ec] = co_await m_out_drained.wait();
                if (ec) {
                    co_return ec;
                }
            }
        }
    }

    // A failed upgrade is a stream error (RFC 9113 §5.4.2): reset only this
    // stream so other streams and the connection keep running. The already
    // queued 200 HEADERS may still be written before the RST; the peer must
    // discard the stream. If the peer is not reading at all, the connection
    // writer's write_byte_timeout closes the connection instead.
    void abort_upgrade_stream(std::uint32_t id) {
        if (m_closing) {
            return;
        }
        const auto it = m_streams.find(id);
        // The per-stream write timer may have reset it first; never send a
        // second RST_STREAM for the same stream.
        if (it == m_streams.end() || it->second->reset || it->second->local_end) {
            return;
        }
        reset_stream_now(id, H2_CANCEL);
    }

    static capy::task<void> run_writer(std::shared_ptr<H2Connection> self) { co_await self->write_loop(); }

    // SETTINGS_INITIAL_WINDOW_SIZE must be in [1, 2^31-1]; a bad value falls
    // back to the RFC default instead of overflowing the 32-bit wire field.
    [[nodiscard]] std::uint32_t effective_initial_window() const noexcept {
        if (m_limits.initial_window <= 0 || m_limits.initial_window > static_cast<std::int64_t>(h2_max_window)) {
            return static_cast<std::uint32_t>(h2_default_window);
        }
        return static_cast<std::uint32_t>(m_limits.initial_window);
    }

    // The connection window starts at the RFC default and can only be raised
    // (there is no SETTINGS field for it), so smaller values are clamped. This
    // value bounds the sum of unconsumed bytes across all streams, i.e. the
    // per-connection receive-buffer ceiling.
    [[nodiscard]] std::int64_t effective_initial_connection_window() const noexcept {
        if (m_limits.initial_connection_window < h2_default_window ||
            m_limits.initial_connection_window > static_cast<std::int64_t>(h2_max_window)) {
            return h2_default_window;
        }
        return m_limits.initial_connection_window;
    }

    capy::task<Error> send_settings() {
        std::string payload;
        auto put = [&payload](std::uint16_t id, std::uint32_t value) {
            payload.push_back(static_cast<char>((id >> 8) & 0xFF));
            payload.push_back(static_cast<char>(id & 0xFF));
            append_u32(payload, value);
        };
        put(H2_SETTINGS_MAX_CONCURRENT_STREAMS, m_limits.max_concurrent_streams);
        put(H2_SETTINGS_INITIAL_WINDOW_SIZE, effective_initial_window());
        put(H2_SETTINGS_MAX_FRAME_SIZE, effective_max_frame_size());
        put(H2_SETTINGS_HEADER_TABLE_SIZE, m_limits.effective_max_decoder_header_table_size());
        put(H2_SETTINGS_MAX_HEADER_LIST_SIZE, static_cast<std::uint32_t>(m_limits.max_header_list_size));
        // RFC 8441: advertise that this endpoint accepts extended CONNECT.
        put(H2_SETTINGS_ENABLE_CONNECT_PROTOCOL, m_limits.enable_connect_protocol ? 1U : 0U);
        append_frame(0, H2FrameType::Settings, 0, payload);

        // Raise the connection-level receive window above the RFC default, the
        // way Go's net/http server does. Flow-control credit is only returned
        // as the handler consumes body bytes, so this is also the upper bound on
        // unconsumed data buffered for the whole connection.
        const std::int64_t connection_window = effective_initial_connection_window();
        if (connection_window > h2_default_window) {
            const std::int64_t credit = connection_window - h2_default_window;
            m_recv_window += credit;
            send_window_update(0, static_cast<std::size_t>(credit));
        }
        co_return Error{};
    }

    capy::task<void> send_goaway(std::uint32_t code) {
        if (m_goaway_sent) {
            co_return;
        }
        m_goaway_sent = true;
        std::string payload;
        append_u32(payload, m_last_stream_id);
        append_u32(payload, code);
        append_frame(0, H2FrameType::Goaway, 0, payload);
    }

    std::shared_ptr<Stream> m_stream;
    Router &m_router;
    std::shared_ptr<ServerObserver> m_server_observer;
    H2Limits m_limits;
    std::string m_peer;
    corosio::io_context &m_context;
    h2::HpackDecoder m_decoder;
    std::string m_out;
    std::string m_writing;
    // Cumulative bytes queued and written, so a caller can wait for its own
    // frame to reach the socket without requiring the whole connection queue to
    // drain (another stream may keep it non-empty).
    std::size_t m_out_queued = 0;
    std::size_t m_out_written = 0;
    capy::async_event m_out_ready;
    capy::async_event m_writer_done;
    capy::async_event m_send_ready;
    capy::async_event m_out_drained;
    capy::async_event m_out_space;
    capy::async_event m_idle;
    std::shared_ptr<DeadlineQueue> m_deadlines;
    // Session cancellation reaches dispatched handlers so a stopping server
    // does not leave their coroutine frames and stream state behind.
    std::stop_token m_handler_stop;
    Deadline m_idle_deadline;
    std::uint64_t m_idle_timer = 0; // DeadlineQueue handle
    // net/http's fixed firstSettingsTimeout (2s): the first frame must be
    // SETTINGS, independent of any stream opened by an h2c upgrade.
    Deadline m_first_settings_deadline;
    bool m_idle_blocked_on_output = false;
    std::unordered_map<std::uint32_t, std::shared_ptr<H2Stream>> m_streams;
    std::unordered_set<std::uint32_t> m_reset_tombstones;
    std::deque<std::uint32_t> m_reset_tombstone_order;
    // Half-closed(local) WebSocket streams whose peer has not ended yet.
    std::unordered_map<std::uint32_t, std::int64_t> m_ws_tombstones;
    std::deque<std::uint32_t> m_ws_tombstone_order;
    std::string m_in;
    std::size_t m_in_off = 0;
    std::array<char, 65536> m_read_buffer;
    std::deque<std::shared_ptr<H2Stream>> m_dispatch;
    // Streams past the executing-handler cap wait here (Rapid Reset defense).
    std::deque<std::shared_ptr<H2Stream>> m_waiting;
    std::optional<H2UpgradeRequest> m_upgrade;
    capy::async_event m_dispatch_ready;
    std::string m_header_block;
    std::vector<h2::HpackHeader> m_decoded_headers;
    std::uint32_t m_header_stream = 0;
    std::uint8_t m_header_flags = 0;
    bool m_header_is_trailer = false;
    bool m_header_malformed_trailer = false;
    bool m_header_priority_error = false;
    std::uint32_t m_last_stream_id = 0;
    std::size_t m_active = 0;
    static constexpr std::size_t kWindowUpdateThreshold = 16 * 1024;
    std::int64_t m_send_window = h2_default_window;
    std::int64_t m_recv_window = h2_default_window;
    std::size_t m_pending_conn_credit = 0;
    std::unordered_map<std::uint32_t, std::size_t> m_pending_stream_credit;
    std::uint32_t m_peer_max_frame_size = h2_default_max_frame_size;
    std::uint32_t m_peer_initial_window = static_cast<std::uint32_t>(h2_default_window);
    bool m_secure = false;
    bool m_closing = false;
    bool m_goaway_sent = false;
    bool m_expect_continuation = false;
    std::size_t m_continuation_frames = 0;
    bool m_awaiting_initial_settings = true;
    bool m_peer_goaway = false;
};

template <ByteStream Stream> class H2Sink final : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    H2Sink(std::shared_ptr<H2Connection<Stream>> connection, std::shared_ptr<H2Stream> stream, bool head_request,
           std::stop_token cancelled = {}, std::string_view alt_svc = {})
        : m_connection(std::move(connection)), m_stream(std::move(stream)), m_head_request(head_request),
          m_cancelled(std::move(cancelled)), m_alt_svc(alt_svc) {}

    Error check_write_error() const {
        if (m_write_error) {
            return m_write_error;
        }
        if (m_stream->write_timed_out) {
            return make_error_code(std::errc::timed_out);
        }
        if (m_stream->reset) {
            return make_error_code(std::errc::operation_canceled);
        }
        return m_connection->check_stream_write_deadline(m_stream->id);
    }

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        if (auto ec = check_write_error()) {
            co_return ec;
        }
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        (void)trailers; // h2 trailers follow the body; nothing to announce
        m_write_error.clear();
        m_declared_length.reset();
        m_body_written = 0;
        if (!bodyless && content_length.has_value()) {
            m_declared_length = content_length;
        }
        headers.erase(field::connection);
        headers.erase(field::transfer_encoding);
        headers.erase(field::content_length);

        std::string block;
        block.reserve(64 + headers.size() * 24);
        h2::hpack_append_status(block, status_code);
        if (!headers.contains(field::date)) {
            h2::hpack_append_literal(block, field::date, http_date_now());
        }
        if (!headers.contains(field::server)) {
            h2::hpack_append_literal(block, field::server, server_product);
        }
        if (!m_alt_svc.empty() && !headers.contains(field::alt_svc)) {
            h2::hpack_append_literal(block, field::alt_svc, m_alt_svc);
        }
        if (content_length.has_value()) {
            h2::hpack_append_literal(block, field::content_length, std::to_string(*content_length));
        }
        for (const auto &header : headers.fields()) {
            if (is_hop_by_hop_field(header.first) && header.first != field::proxy_authenticate) {
                continue;
            }
            if (!detail::h2_valid_header_name(header.first) || !detail::h2_valid_header_value(header.second)) {
                continue;
            }
            h2::hpack_append_literal(block, header.first, header.second);
        }

        // Non-bodyless empty responses still send an empty DATA frame so a
        // peer that keys framing on DATA sees one; bodyless responses end at
        // HEADERS.
        const bool end_stream = bodyless;
        if (end_stream) {
            m_finished = true;
        }
        co_return co_await m_connection->send_response_head(m_stream->id, std::move(block), end_stream);
    }

    capy::task<Error> write_body(std::string_view data) override {
        if (m_finished) {
            co_return Error{};
        }
        if (auto ec = check_write_error()) {
            co_return ec;
        }
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_declared_length.has_value() &&
            (m_body_written > *m_declared_length || data.size() > *m_declared_length - m_body_written)) {
            m_write_error = make_error_code(std::errc::message_size);
            (void)co_await m_connection->reset_stream(m_stream->id, h2::H2_INTERNAL_ERROR, CancelReason::HandlerAbort);
            co_return m_write_error;
        }
        const Error ec = co_await m_connection->send_response_data(m_stream->id, data, false);
        if (!ec) {
            m_body_written += data.size();
        }
        co_return ec;
    }

    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        if (m_finished) {
            co_return Error{};
        }
        if (auto ec = check_write_error()) {
            co_return ec;
        }
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_declared_length.has_value() &&
            (m_body_written > *m_declared_length || last.size() > *m_declared_length - m_body_written ||
             m_body_written + last.size() != *m_declared_length)) {
            m_finished = true;
            m_write_error = make_error_code(std::errc::message_size);
            (void)co_await m_connection->reset_stream(m_stream->id, h2::H2_INTERNAL_ERROR, CancelReason::HandlerAbort);
            co_return m_write_error;
        }
        m_finished = true;
        if (trailers.empty()) {
            const Error ec = co_await m_connection->send_response_data(m_stream->id, last, true);
            if (!ec) {
                m_body_written += last.size();
            }
            co_return ec;
        }
        if (!last.empty()) {
            if (auto ec = co_await m_connection->send_response_data(m_stream->id, last, false)) {
                co_return ec;
            }
            m_body_written += last.size();
        }
        co_return co_await m_connection->send_response_trailers(m_stream->id, std::move(trailers));
    }

    [[nodiscard]] bool head_request() const noexcept override { return m_head_request; }
    [[nodiscard]] bool keep_alive() const noexcept override { return !m_connection->closing(); }
    void close_after() noexcept override {}
    capy::task<Error> abort() override {
        if (m_finished) {
            co_return Error{};
        }
        m_finished = true;
        if (m_stream->reset || m_stream->local_end) {
            co_return Error{}; // stream already reset/closed; never send a second RST_STREAM
        }
        co_return co_await m_connection->reset_stream(m_stream->id, h2::H2_CANCEL, CancelReason::HandlerAbort);
    }
    capy::task<Error> send_informational(int status_code, Headers headers) override {
        if (m_finished) {
            co_return Error{};
        }
        if (auto ec = check_write_error()) {
            co_return ec;
        }
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        std::string block;
        block.reserve(32 + headers.size() * 24);
        h2::hpack_append_status(block, status_code);
        for (const auto &header : headers.fields()) {
            if (is_hop_by_hop_field(header.first)) {
                continue;
            }
            if (!detail::h2_valid_header_name(header.first) || !detail::h2_valid_header_value(header.second)) {
                continue;
            }
            h2::hpack_append_literal(block, header.first, header.second);
        }
        co_return co_await m_connection->send_response_head(m_stream->id, std::move(block), false,
                                                            /*informational=*/true);
    }
    void set_upgrade_capability(UpgradeCapability *capability) noexcept { m_upgrade = capability; }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_upgrade; }

    capy::task<Error> reset(std::uint32_t code) { return m_connection->reset_stream(m_stream->id, code); }

    Error set_read_deadline(Deadline deadline) override {
        return m_connection->set_stream_read_deadline(m_stream->id, deadline);
    }
    Error set_write_deadline(Deadline deadline) override {
        return m_connection->set_stream_write_deadline(m_stream->id, deadline);
    }

  private:
    std::shared_ptr<H2Connection<Stream>> m_connection;
    std::shared_ptr<H2Stream> m_stream;
    bool m_head_request;
    std::stop_token m_cancelled;
    std::string_view m_alt_svc;
    UpgradeCapability *m_upgrade = nullptr;
    Error m_write_error{};
    std::optional<std::size_t> m_declared_length;
    std::size_t m_body_written = 0;
    bool m_finished = false;
};

template <ByteStream Stream>
capy::task<void> session(Stream stream, Router &router, H2Limits limits, std::string peer, corosio::io_context &context,
                         std::string initial = {}, bool secure = false,
                         std::optional<H2UpgradeRequest> upgrade = std::nullopt,
                         std::shared_ptr<ServerObserver> observer = nullptr) {
    // The connection owns the stream: the detached writer/pump may outlive this
    // coroutine frame on cancellation, so a reference would dangle.
    auto owned = std::make_shared<Stream>(std::move(stream));
    auto connection = std::make_shared<H2Connection<Stream>>(owned, router, limits, std::move(peer), context, secure,
                                                             std::move(upgrade), std::move(observer));
    co_await connection->run(std::move(initial));
    if constexpr (requires { owned->shutdown(corosio::shutdown_both); }) {
        (void)owned->shutdown(corosio::shutdown_both);
        owned->close();
    } else {
        // A TLS peer may never answer close_notify; bound the wait like h1's
        // finish_stream does, or the session coroutine (and its connection
        // accounting) would be pinned by a silent peer.
        if constexpr (requires { corosio::timeout(owned->shutdown(), tls_shutdown_timeout); }) {
            (void)co_await corosio::timeout(owned->shutdown(), tls_shutdown_timeout);
        } else {
            (void)co_await owned->shutdown();
        }
    }
}

} // namespace simple_http::h2
