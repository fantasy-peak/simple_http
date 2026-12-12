#pragma once

// HTTP/2 server connection coroutine (h2c prior knowledge). Reuses the frame
// and HPACK codecs; connection state, flow control and stream dispatch live in
// one executor thread.

#include <algorithm>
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
#include <utility>
#include <vector>

#include "simple_http/body.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/types.h"
#include "simple_http/core/version.h"
#include "simple_http/detail/async_queue.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h2/h2_frame.h"
#include "simple_http/engine/h2/hpack_decode.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"
#include "simple_http/websocket.h"
#include "simple_http/websocket_upgrade.h"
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

inline constexpr std::uint32_t h2_max_frame_size_limit = 16777215;
inline constexpr std::uint32_t h2_max_window = 0x7FFFFFFFU;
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
};

namespace detail {

template <ByteStream Stream> capy::task<Result<>> h2_write_all(Stream &stream, std::string_view bytes) {
    if (const auto ec = co_await ::simple_http::detail::stream_write_all(stream, bytes)) {
        co_return Result<>{ec};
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
inline bool h2_valid_header_name(std::string_view name) {
    if (!is_http_token(name)) {
        return false;
    }
    for (const char c : name) {
        if (c >= 'A' && c <= 'Z') {
            return false;
        }
    }
    return true;
}

// §8.2.1: a field value must be a field-value (no CTL except HTAB) and must not
// start or end with SP/HTAB. Forwarding such a value to HTTP/1.1 would let
// parsers disagree about it.
inline bool h2_valid_header_value(std::string_view value) {
    return !contains_ctl(value) && !contains_invalid_field_value(value) && !has_leading_or_trailing_ws(value);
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
    bool local_end = false;
    bool head_sent = false; // response HEADERS has been queued
    bool websocket = false; // RFC 8441 extended CONNECT with :protocol websocket
    bool has_content_length = false;
    std::uint64_t declared_content_length = 0;
    std::uint64_t received_body = 0;
    std::int64_t recv_window = 0;
    std::int64_t send_window = 0;
    std::uint64_t recv_unconsumed = 0;
    std::shared_ptr<ByteQueue> body;
    // Trailing HEADERS decoded after END_STREAM of the data; shared with the
    // Body so Request::trailers() sees them once the handler has read the body.
    std::shared_ptr<Headers> trailers = std::make_shared<Headers>();
    std::deque<std::string> pending;

    void drain_pending() {
        while (!pending.empty() && body->has_space()) {
            (void)body->try_push(std::move(pending.front()));
            pending.pop_front();
        }
        if (pending.empty() && finish_pending) {
            body->finish();
        }
    }

    // The peer ended its side. A body shorter than Content-Length is surfaced
    // as a read error, matching Go's endStream(), rather than resetting.
    void end_remote() {
        remote_end = true;
        if (has_content_length && received_body != declared_content_length) {
            body->fail(make_error_code(std::errc::protocol_error));
        } else {
            finish_pending = true;
        }
        drain_pending();
    }
};

template <ByteStream Stream> class H2Connection;
template <ByteStream Stream> class H2Sink;

template <ByteStream Stream> class H2Connection : public std::enable_shared_from_this<H2Connection<Stream>> {
  public:
    H2Connection(std::shared_ptr<Stream> stream, Router &router, H2Limits limits, std::string peer,
                 corosio::io_context &context, bool secure = false,
                 std::optional<H2UpgradeRequest> upgrade = std::nullopt)
        : m_stream(std::move(stream)), m_router(router), m_limits(limits), m_peer(std::move(peer)), m_context(context),
          m_upgrade(std::move(upgrade)), m_secure(secure) {
        // The decoder's default list cap is independent of the configured one;
        // make SETTINGS_MAX_HEADER_LIST_SIZE the single source of truth.
        m_decoder.set_max_list_size(m_limits.max_header_list_size);
    }

    H2Connection(const H2Connection &) = delete;
    H2Connection &operator=(const H2Connection &) = delete;

    [[nodiscard]] std::uint32_t effective_max_frame_size() const noexcept {
        return std::clamp(m_limits.max_frame_size, h2_default_max_frame_size, h2_max_frame_size_limit);
    }
    [[nodiscard]] bool closing() const noexcept { return m_closing; }

    capy::task<Error> send_response_head(std::uint32_t id, std::string block, bool end_stream) {
        if (m_closing) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        auto it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (auto ec = co_await wait_for_out_space(id)) {
            co_return ec;
        }
        it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        it->second->head_sent = true;
        std::uint8_t flags = H2_FLAG_END_HEADERS;
        if (end_stream) {
            flags |= H2_FLAG_END_STREAM;
            it->second->local_end = true;
        }
        append_headers(id, block, flags);
        co_return Error{};
    }

    capy::task<Error> send_response_data(std::uint32_t id, std::string_view data, bool end_stream) {
        if (m_closing) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        auto stream_it = m_streams.find(id);
        if (stream_it == m_streams.end() || stream_it->second->reset) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (data.empty()) {
            if (end_stream) {
                append_frame(id, H2FrameType::Data, H2_FLAG_END_STREAM, {});
                stream_it->second->local_end = true;
            }
            co_return Error{};
        }
        std::size_t offset = 0;
        while (offset < data.size()) {
            if (m_closing) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            auto it = m_streams.find(id);
            if (it == m_streams.end() || it->second->reset) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            // The peer's window alone is not a memory bound.
            if (auto ec = co_await wait_for_out_space(id)) {
                co_return ec;
            }
            it = m_streams.find(id);
            if (it == m_streams.end() || it->second->reset) {
                co_return make_error_code(std::errc::operation_canceled);
            }
            const std::int64_t allowed =
                std::min({m_send_window, it->second->send_window, static_cast<std::int64_t>(m_peer_max_frame_size)});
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
            it->second->send_window -= static_cast<std::int64_t>(chunk);
            if (fin) {
                it->second->local_end = true;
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
        if (m_closing) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        auto it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (auto ec = co_await wait_for_out_space(id)) {
            co_return ec;
        }
        it = m_streams.find(id);
        if (it == m_streams.end() || it->second->reset) {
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
        it->second->local_end = true;
        append_headers(id, block, static_cast<std::uint8_t>(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
        co_return Error{};
    }

    capy::task<Error> reset_stream(std::uint32_t id, std::uint32_t code) {
        const auto it = m_streams.find(id);
        if (it != m_streams.end()) {
            const auto stream = it->second;
            stream->reset = true;
            // Unblock a handler parked in Body::read(); otherwise the stream
            // slot never unwinds.
            if (stream->body) {
                stream->body->fail(make_error_code(std::errc::operation_canceled));
            }
            // A stream still waiting for a handler slot will never consume its
            // buffered bytes; release the slot and return their credit now.
            const auto waiting = std::find_if(m_waiting.begin(), m_waiting.end(),
                                              [id](const std::shared_ptr<H2Stream> &item) { return item->id == id; });
            if (waiting != m_waiting.end()) {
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
                m_waiting.erase(waiting);
                m_streams.erase(it);
            }
        }
        append_frame(id, H2FrameType::RstStream, 0, encode_u32(code));
        // Wake handlers parked on flow control or the outbound budget.
        m_send_ready.set();
        m_out_space.set();
        co_return Error{};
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
            // read_some fills only the first n bytes; avoid zeroing 64 KiB.
            std::array<char, 65536> buffer;
            auto timeout = m_limits.idle_timeout;
            if (m_closing || m_peer_goaway) {
                // Poll while draining to notice stream completion.
                constexpr auto kDrainPoll = std::chrono::milliseconds{1000};
                if (timeout.count() <= 0 || timeout > kDrainPoll) {
                    timeout = kDrainPoll;
                }
            }
            if (timeout.count() > 0) {
                const auto before = m_last_activity;
                auto [ec, n] = co_await corosio::timeout(
                    m_stream->read_some(capy::mutable_buffer(buffer.data(), buffer.size())), timeout);
                if (ec == capy::cond::timeout) {
                    // A write landing during this wait means the connection was
                    // not idle; re-arm the read instead of closing.
                    if (m_last_activity != before) {
                        continue;
                    }
                    if (m_closing) {
                        co_return false;
                    }
                    if (m_peer_goaway) {
                        if (m_streams.empty()) {
                            co_return false;
                        }
                        continue;
                    }
                    // A completed request with a quiet handler is working, not
                    // idle. A stream awaiting request-body bytes is stalled.
                    if (!m_streams.empty() && !stalled_on_request_body()) {
                        continue;
                    }
                    if constexpr (requires { m_stream->cancel(); }) {
                        m_stream->cancel();
                    }
                    co_return false;
                }
                if (ec || n == 0) {
                    co_return false;
                }
                touch_activity();
                m_in.append(buffer.data(), n);
                continue;
            }
            auto [ec, n] = co_await m_stream->read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec) {
                co_return false;
            }
            if (n == 0) {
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
        if (!initial.empty()) {
            m_in.append(initial);
        }
        if (available() < kH2ClientPreface.size() && !co_await fill_at_least(kH2ClientPreface.size())) {
            co_return;
        }
        if (in_view(0, kH2ClientPreface.size()) != kH2ClientPreface) {
            consume(kH2ClientPreface.size());
            co_await send_goaway(H2_PROTOCOL_ERROR);
            co_return;
        }
        consume(kH2ClientPreface.size());
        if (auto ec = co_await send_settings()) {
            co_return;
        }
        // The writer and pump must observe the session's cancellation, or a
        // stopped server leaves them parked on the connection.
        const std::stop_token token = co_await capy::this_coro::stop_token;
        capy::run_async(m_context.get_executor(), token)(run_writer(this->shared_from_this()));
        capy::run_async(m_context.get_executor(), token)(dispatch_pump(this->shared_from_this()));
        if (m_upgrade.has_value()) {
            start_upgrade_stream(std::move(*m_upgrade));
            m_upgrade.reset();
        }
        // A fully buffered burst must not turn into an unbounded synchronous
        // await chain; yield so the stack is reused and other streams run.
        std::size_t frames_since_yield = 0;
        while (!m_closing) {
            // Control frames (PING/HEADERS/RST/...) are not flow controlled. A
            // peer that stops reading must not make the unsent queue grow
            // without bound; pause the read loop until the writer drains.
            if (out_buffered() >= h2_outbound_high_water) {
                while (!m_closing && out_buffered() > h2_outbound_low_water) {
                    m_out_drained.clear();
                    if (out_buffered() <= h2_outbound_low_water) {
                        break;
                    }
                    (void)co_await m_out_drained.wait();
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
        for (auto &[id, stream] : m_streams) {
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
    }

  private:
    static std::string encode_u32(std::uint32_t value) {
        std::string out;
        out.reserve(4);
        append_u32(out, value);
        return out;
    }

    // A stream still waiting for request-body bytes is a stalled peer.
    [[nodiscard]] bool stalled_on_request_body() const noexcept {
        for (const auto &entry : m_streams) {
            const auto &stream = entry.second;
            if (!stream->remote_end && !stream->reset) {
                return true;
            }
        }
        return false;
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
            if (out_buffered() < h2_outbound_high_water) {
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
        m_active++;
        m_dispatch.push_back(std::move(stream));
        m_dispatch_ready.set();
    }

    capy::task<bool> handle_frame(const H2FrameHeader &frame, std::string_view payload) {
        if (m_expect_continuation && frame.type != static_cast<std::uint8_t>(H2FrameType::Continuation)) {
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
            const auto it = m_streams.find(frame.stream_id);
            if (it != m_streams.end()) {
                it->second->reset = true;
                it->second->body->fail(make_error_code(std::errc::operation_canceled));
                m_send_ready.set(); // wake a handler parked on flow control
                m_out_space.set();  // or on the local outbound budget
                return_unread(it->second);
                // The credited bytes must not be delivered and credited again.
                it->second->body->clear();
                // RFC 9113 §5.1: a reset stream is closed and frees its
                // SETTINGS_MAX_CONCURRENT_STREAMS slot immediately. The
                // handler that was already running keeps its executing slot;
                // only the wire-table entry goes away.
                m_streams.erase(it);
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
            if (frame.length < 8) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            // RFC 9113 §6.8: drain streams <= last-stream-id; higher ones are dead.
            m_peer_goaway = true;
            m_peer_goaway_last = read_u32(payload, 0) & 0x7FFFFFFFU;
            std::vector<std::uint32_t> refused;
            refused.reserve(m_streams.size());
            for (const auto &entry : m_streams) {
                if (entry.first > m_peer_goaway_last) {
                    refused.push_back(entry.first);
                }
            }
            for (const std::uint32_t id : refused) {
                (void)co_await reset_stream(id, H2_REFUSED_STREAM);
            }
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
        // A pending priority error belongs to one header block; a new block
        // starts clean (a block that is decoded outside finish_* never clears it).
        m_header_priority_error = false;
        std::string_view block = payload;
        if ((frame.flags & H2_FLAG_PADDED) != 0) {
            if (block.empty()) {
                co_await send_goaway(H2_PROTOCOL_ERROR);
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
                co_await send_goaway(H2_PROTOCOL_ERROR);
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
                // Go's processHeaders treats a closed stream id as a
                // connection-level protocol error.
                co_await send_goaway(H2_PROTOCOL_ERROR);
                co_return false;
            }
            if ((frame.flags & H2_FLAG_END_STREAM) == 0) {
                // RFC 9113 §8.1: trailing HEADERS must end the stream. Decode
                // the block first so HPACK stays in sync, then reset.
                m_header_stream = frame.stream_id;
                m_header_flags = frame.flags;
                m_header_is_trailer = true;
                m_header_malformed_trailer = true;
                m_header_block.assign(block);
                if ((frame.flags & H2_FLAG_END_HEADERS) == 0) {
                    if (m_header_block.size() > header_block_limit()) {
                        co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                        co_return false;
                    }
                    m_expect_continuation = true;
                    co_return true;
                }
                co_return co_await finish_trailers();
            }
            if (it->second->reset) {
                // The RST is already queued; decode the block for HPACK and
                // discard it, as Go does when st.resetQueued is set.
                m_header_stream = frame.stream_id;
                m_header_flags = frame.flags;
                m_header_is_trailer = true;
                m_header_block.assign(block);
                if ((frame.flags & H2_FLAG_END_HEADERS) == 0) {
                    if (m_header_block.size() > header_block_limit()) {
                        co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                        co_return false;
                    }
                    m_expect_continuation = true;
                    co_return true;
                }
                co_return co_await finish_trailers();
            }
            if (it->second->remote_end) {
                // HPACK state is connection-wide: decode a block even when its
                // stream is closed, or later indexes decode against a stale table.
                std::vector<h2::HpackHeader> discarded;
                if (!m_decoder.decode(block, discarded)) {
                    if (m_decoder.header_list_too_large()) {
                        (void)co_await reset_stream(frame.stream_id, H2_ENHANCE_YOUR_CALM);
                        co_return true;
                    }
                    co_await send_goaway(H2_COMPRESSION_ERROR);
                    co_return false;
                }
                (void)co_await reset_stream(frame.stream_id, H2_STREAM_CLOSED);
                co_return true;
            }
            m_header_stream = frame.stream_id;
            m_header_flags = frame.flags;
            m_header_is_trailer = true;
            m_header_block.assign(block);
            if ((frame.flags & H2_FLAG_END_HEADERS) == 0) {
                if (m_header_block.size() > header_block_limit()) {
                    co_await send_goaway(H2_ENHANCE_YOUR_CALM);
                    co_return false;
                }
                m_expect_continuation = true;
                co_return true;
            }
            co_return co_await finish_trailers();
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
        if (malformed || priority_error) {
            (void)co_await reset_stream(id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            co_return true;
        }
        if (it->second->reset) {
            co_return true; // RST already queued; HPACK is now in sync
        }
        if (it->second->remote_end) {
            // RFC 9113 §5.1: HEADERS on half-closed(remote) is STREAM_CLOSED.
            (void)co_await reset_stream(id, H2_STREAM_CLOSED);
            co_return true;
        }
        for (const auto &field : trailers) {
            // Forbidden trailer fields are ignored (RFC 9110 §6.5.1), but a
            // trailer section is still a field section (RFC 9113 §8.2.1).
            if (field.name.empty() || field.name.front() == ':' || is_forbidden_trailer_field(field.name)) {
                continue;
            }
            if (!detail::h2_valid_header_name(field.name) || !detail::h2_valid_header_value(field.value)) {
                (void)co_await reset_stream(id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            it->second->trailers->add(field.name, field.value);
        }
        it->second->end_remote();
        co_return true;
    }

    capy::task<bool> finish_headers() {
        const bool priority_error = m_header_priority_error;
        m_header_priority_error = false;
        std::vector<h2::HpackHeader> decoded;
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

        std::string scheme;
        std::string authority;
        std::string protocol;
        bool has_method = false;
        bool has_path = false;
        bool has_scheme = false;
        bool has_authority = false;
        bool has_protocol = false;
        bool regular_seen = false;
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
                    stream->method_token = value;
                    stream->method = method_from_string(value);
                } else if (name == ":path") {
                    seen = &has_path;
                    stream->target = value;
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
            if (name == "te" && !iequals_ci(trim_ows(value), "trailers")) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (name == "content-length") {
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
                    // RFC 9113 §8.1 / RFC 9110 §15.5.14: answer 413 with
                    // END_STREAM, then ask the client to stop with NO_ERROR.
                    std::string block;
                    hpack_append_status(block, status::payload_too_large);
                    hpack_append_literal(block, "content-length", "0");
                    hpack_append_literal(block, "date", http_date_now());
                    hpack_append_literal(block, "server", std::string{server_product});
                    if (!m_limits.alt_svc.empty()) {
                        hpack_append_literal(block, "alt-svc", m_limits.alt_svc);
                    }
                    append_headers(stream->id, block,
                                   static_cast<std::uint8_t>(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
                    (void)co_await reset_stream(stream->id, H2_NO_ERROR);
                    co_return true;
                }
            }
            stream->headers.add(std::string(name), std::string(value));
        }
        const bool is_connect = iequals_ci(stream->method_token, "CONNECT");
        if (!has_method || stream->method_token.empty() || !is_http_token(stream->method_token)) {
            (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
            co_return true;
        }
        if (is_connect) {
            if (has_protocol) {
                // RFC 8441 §3: extended CONNECT selects a protocol, and carries
                // :scheme and :path like a normal request.
                if (!m_limits.enable_connect_protocol) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    co_return false;
                }
                if (!has_scheme || !valid_scheme(scheme) || !has_path || !valid_pseudo_path(stream->target)) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (authority.empty() && !stream->headers.contains("host")) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                if (protocol.empty() || !is_http_token(protocol)) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                stream->websocket = iequals_ci(protocol, "websocket");
            } else {
                // Plain CONNECT is authority-form: :scheme/:path are forbidden
                // (§8.3.1) and :authority is required.
                if (has_scheme || has_path || authority.empty()) {
                    (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                    co_return true;
                }
                stream->target = authority;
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
        if (!authority.empty()) {
            if (has_authority && contains_invalid_url_byte(authority)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (const auto host = stream->headers.get("host"); host.has_value() && !iequals_ci(*host, authority)) {
                (void)co_await reset_stream(stream->id, H2_PROTOCOL_ERROR);
                co_return true;
            }
            if (!stream->headers.contains("host")) {
                stream->headers.add("host", authority);
            }
        }
        stream->head_request = stream->method == Method::Head;
        if (m_peer_goaway && stream->id > m_peer_goaway_last) {
            (void)co_await reset_stream(stream->id, H2_REFUSED_STREAM);
            m_header_block.clear();
            m_expect_continuation = false;
            co_return true;
        }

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

        if ((m_header_flags & H2_FLAG_END_STREAM) != 0) {
            stream->end_remote();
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
            // RFC 9113 §5.1: DATA on a closed stream is a stream error of type
            // STREAM_CLOSED. The connection-level bytes still get their credit.
            return_connection_credit(frame.length);
            (void)co_await reset_stream(frame.stream_id, H2_STREAM_CLOSED);
            co_return;
        }
        auto &stream = *it->second;
        if (stream.reset || stream.remote_end) {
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

        std::string_view data = payload;
        if ((frame.flags & H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                (void)co_await send_goaway(H2_PROTOCOL_ERROR);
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
        }

        // The windows were debited by frame.length, but padding is not body
        // bytes: nothing will ever consume it, so return that credit now or it
        // leaks out of both windows.
        const std::size_t padding_bytes = static_cast<std::size_t>(flow) - data.size();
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
        if (stream.has_content_length && (stream.received_body > stream.declared_content_length ||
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
                hpack_append_literal(block, "content-length", "0");
                hpack_append_literal(block, "date", http_date_now());
                hpack_append_literal(block, "server", std::string{server_product});
                if (!m_limits.alt_svc.empty()) {
                    hpack_append_literal(block, "alt-svc", m_limits.alt_svc);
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
            stream.received_body += data.size();
            if (!stream.body->try_push(std::string(data))) {
                stream.pending.emplace_back(data);
            }
        }
        if ((frame.flags & H2_FLAG_END_STREAM) != 0) {
            stream.end_remote();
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
        const std::int64_t old_initial = static_cast<std::int64_t>(m_peer_initial_window);
        for (std::size_t pos = 0; pos < payload.size(); pos += 6) {
            const std::uint16_t id = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[pos]) << 8) |
                                                                static_cast<unsigned char>(payload[pos + 1]));
            const std::uint32_t value = read_u32(payload, pos + 2);
            switch (id) {
            case H2_SETTINGS_INITIAL_WINDOW_SIZE:
                if (value > h2_max_window) {
                    co_await send_goaway(H2_FLOW_CONTROL_ERROR);
                    co_return false;
                }
                m_peer_initial_window = value;
                break;
            case H2_SETTINGS_MAX_FRAME_SIZE:
                if (value < h2_default_max_frame_size || value > h2_max_frame_size_limit) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    co_return false;
                }
                m_peer_max_frame_size = value;
                break;
            case H2_SETTINGS_MAX_CONCURRENT_STREAMS:
                break;
            case H2_SETTINGS_ENABLE_PUSH:
                // A server may receive the client's 0/1; other values are errors.
                if (value > 1) {
                    co_await send_goaway(H2_PROTOCOL_ERROR);
                    co_return false;
                }
                break;
            default:
                break;
            }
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

    void touch_activity() noexcept { m_last_activity = std::chrono::steady_clock::now(); }

    // Local cancellation of one stream: surface operation_canceled to the
    // handler's body reads and reset the stream, without touching the
    // connection or the other streams.
    void cancel_stream(std::uint32_t id) {
        const auto it = m_streams.find(id);
        if (it == m_streams.end()) {
            return;
        }
        H2Stream &stream = *it->second;
        // A response that already ended must not be reset (RFC 9113 §5.1).
        if (stream.reset || stream.local_end) {
            return;
        }
        stream.reset = true;
        m_pending_stream_credit.erase(id);
        if (stream.body) {
            stream.body->fail(make_error_code(std::errc::operation_canceled));
        }
        m_send_ready.set(); // wake a writer parked on flow control
        m_out_space.set();  // or on the local outbound budget
        append_frame(id, H2FrameType::RstStream, 0, encode_u32(H2_CANCEL));
    }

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
            const auto sit = m_pending_stream_credit.find(id);
            if (sit != m_pending_stream_credit.end() && sit->second >= kWindowUpdateThreshold) {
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
        Body body([queue]() -> capy::task<Result<ReadResult>> { co_return co_await queue->pop(); }, stream->trailers);
        Request request(stream->method, stream->method_token, Version::Http2, stream->target,
                        std::move(stream->headers), std::move(body), m_peer, true, m_secure, &m_context,
                        m_router.state_ptr());
        request.set_websocket(stream->websocket);
        const auto self = this->shared_from_this();
        request.set_cancel_handler([self, id = stream->id] { self->cancel_stream(id); });
        H2Sink<Stream> sink(this->shared_from_this(), stream, stream->head_request, request.stop_token(),
                            m_limits.alt_svc);
        H2UpgradeCapability upgrade_capability(*this, stream, m_limits);
        sink.set_upgrade_capability(&upgrade_capability);
        Response response(sink, stream->head_request);

        bool threw = false;
        try {
            co_await m_router.dispatch(request, response);
        } catch (...) {
            threw = true;
        }
        // Apply a cancel whose transport action is still queued, so the stream
        // is reset even when the request body had already ended.
        if (request.cancelled() && !stream->reset) {
            cancel_stream(stream->id);
        }
        // A cancelled stream was already reset; do not answer it.
        if (!response.started() && !stream->reset) {
            response.clear_bad_status();
            response.status(status::internal_server_error);
            co_await response.send("internal server error\n");
        } else if (threw && !response.finished() && !stream->reset) {
            (void)co_await sink.reset(H2_INTERNAL_ERROR);
        }
        if (!stream->remote_end && !stream->reset) {
            // The handler answered without reading the rest of the body. Those
            // bytes are lost with the stream, but the connection window they
            // consumed is shared: return it before resetting the stream.
            if (stream->recv_unconsumed != 0) {
                const auto restore = static_cast<std::size_t>(stream->recv_unconsumed);
                stream->recv_unconsumed = 0;
                m_recv_window += static_cast<std::int64_t>(restore);
                append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(static_cast<std::uint32_t>(restore)));
            }
            // RFC 9113 §8.1: a complete response is followed by NO_ERROR.
            const bool complete = response.finished() || stream->local_end;
            (void)co_await sink.reset(complete ? H2_NO_ERROR : H2_CANCEL);
        } else if (stream->recv_unconsumed != 0) {
            const std::size_t restore = static_cast<std::size_t>(stream->recv_unconsumed);
            stream->recv_unconsumed = 0;
            m_recv_window += static_cast<std::int64_t>(restore);
            append_frame(0, H2FrameType::WindowUpdate, 0, encode_u32(static_cast<std::uint32_t>(restore)));
        }
        // A handler that began a response but returned without finishing it
        // must not leave the stream open forever.
        if (!stream->reset && !response.finished() && !stream->local_end) {
            (void)co_await sink.reset(H2_INTERNAL_ERROR);
        }
        // RFC 8441: a message-level WebSocket never calls finish(); terminate
        // the stream so a half-closed peer is not left waiting.
        if (!stream->reset && stream->websocket && !stream->local_end) {
            (void)co_await send_response_data(stream->id, {}, true);
        }
    }

    static capy::task<void> dispatch_pump(std::shared_ptr<H2Connection> self) {
        for (;;) {
            while (!self->m_dispatch.empty()) {
                std::shared_ptr<H2Stream> stream = std::move(self->m_dispatch.front());
                self->m_dispatch.pop_front();
                capy::run_async(self->m_context.get_executor())(run_stream(self, std::move(stream)));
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
        WebSocketH2Stream(H2Connection &connection, std::uint32_t id, std::shared_ptr<ByteQueue> queue)
            : m_connection(connection), m_id(id), m_queue(std::move(queue)) {}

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
            auto it = capy::buffer_sequence_begin(buffers);
            const auto end = capy::buffer_sequence_end(buffers);
            for (; it != end; ++it) {
                const capy::const_buffer buffer(*it);
                if (buffer.size() == 0) {
                    continue;
                }
                const std::string_view data(static_cast<const char *>(buffer.data()), buffer.size());
                if (const auto ec = co_await m_connection.send_response_data(m_id, data, false)) {
                    co_return capy::results<std::size_t>{ec, total};
                }
                total += buffer.size();
            }
            co_return capy::results<std::size_t>{Error{}, total};
        }

        capy::task<Error> finish() { co_return co_await m_connection.finish_ws_stream(m_id); }

      private:
        H2Connection &m_connection;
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

      private:
        std::shared_ptr<WebSocketH2Stream> m_stream;
        std::chrono::milliseconds m_idle;
    };

    class H2PreparedUpgrade final : public PreparedUpgrade {
      public:
        H2PreparedUpgrade(H2Connection &connection, std::uint32_t id, std::shared_ptr<ByteQueue> queue,
                          Response &response, const H2Limits &limits, std::string protocol,
                          WebSocketDeflateConfig deflate)
            : m_connection(connection), m_id(id), m_queue(std::move(queue)), m_response(response), m_limits(limits),
              m_protocol(std::move(protocol)), m_deflate(deflate) {}

        capy::task<Result<std::unique_ptr<WebSocket>>> accept() override {
            if (m_done) {
                co_return Result<std::unique_ptr<WebSocket>>{make_error_code(WebSocketErrc::already_started), nullptr};
            }
            m_done = true;
            m_response.status(status::ok);
            m_response.mark_upgraded();
            if (const auto ec = co_await m_connection.send_response_head(m_id, status_block(nullptr), false)) {
                co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
            }
            auto stream = std::make_shared<WebSocketH2Stream>(m_connection, m_id, m_queue);
            WebSocketOptions options;
            options.max_message_bytes = m_limits.websocket_max_message_bytes;
            options.read_timeout = m_limits.read_timeout;
            options.write_timeout = m_limits.write_timeout;
            options.deflate = m_deflate;
            co_return Result<std::unique_ptr<WebSocket>>{
                Error{}, std::make_unique<WebSocket>(capy::any_stream(SharedWebSocketH2Stream{std::move(stream)}),
                                                     std::move(options))};
        }

        capy::task<Result<std::unique_ptr<TunnelStream>>> accept_tunnel(Headers response_headers,
                                                                        TunnelOptions options) override {
            if (m_done) {
                co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(WebSocketErrc::already_started),
                                                                nullptr};
            }
            m_done = true;
            m_response.status(status::ok);
            m_response.mark_upgraded();
            if (const auto ec =
                    co_await m_connection.send_response_head(m_id, status_block(&response_headers), false)) {
                co_return Result<std::unique_ptr<TunnelStream>>{ec, nullptr};
            }
            co_return Result<std::unique_ptr<TunnelStream>>{
                Error{}, std::make_unique<H2TunnelStream>(
                             std::make_shared<WebSocketH2Stream>(m_connection, m_id, m_queue), options.idle_timeout)};
        }

      private:
        std::string status_block(const Headers *extra) const {
            std::string block;
            block.reserve(128);
            h2::hpack_append_status(block, status::ok);
            h2::hpack_append_literal(block, "date", http_date_now());
            h2::hpack_append_literal(block, "server", server_product);
            if (!m_limits.alt_svc.empty()) {
                h2::hpack_append_literal(block, "alt-svc", m_limits.alt_svc);
            }
            if (extra == nullptr) {
                if (!m_protocol.empty()) {
                    h2::hpack_append_literal(block, "sec-websocket-protocol", m_protocol);
                }
                if (const auto extensions = websocket_deflate_response_value(m_deflate); !extensions.empty()) {
                    h2::hpack_append_literal(block, "sec-websocket-extensions", extensions);
                }
            } else {
                for (const auto &[name, value] : extra->fields()) {
                    if (!::simple_http::detail::websocket_tunnel_header_allowed(name, value)) {
                        continue;
                    }
                    h2::hpack_append_literal(block, name, value);
                }
            }
            return block;
        }

        H2Connection &m_connection;
        std::uint32_t m_id;
        std::shared_ptr<ByteQueue> m_queue;
        Response &m_response;
        const H2Limits &m_limits;
        std::string m_protocol;
        WebSocketDeflateConfig m_deflate;
        bool m_done = false;
    };

    class H2UpgradeCapability final : public UpgradeCapability {
      public:
        H2UpgradeCapability(H2Connection &connection, std::shared_ptr<H2Stream> stream, const H2Limits &limits) noexcept
            : m_connection(connection), m_stream(std::move(stream)), m_limits(limits) {}

        capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &req, Response &res,
                                                                     const WebSocketUpgradeOptions &options) override {
            if (!req.is_websocket() || req.method() != Method::Connect) {
                co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::not_websocket),
                                                                   nullptr};
            }
            const auto version = req.header("sec-websocket-version");
            if (!version.has_value() || trim_ows(*version) != "13") {
                co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::unsupported_version),
                                                                   nullptr};
            }
            if (options.check_origin && !options.check_origin(req)) {
                co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::origin_denied),
                                                                   nullptr};
            }

            WebSocketDeflateConfig deflate;
            if (const auto negotiated = ::simple_http::detail::websocket_negotiate_deflate(
                    req, options.compression.value_or(m_limits.websocket_compression))) {
                deflate = *negotiated;
            }

            std::string protocol;
            if (options.select_protocol) {
                const auto offered = ::simple_http::detail::websocket_offered_protocols(req);
                protocol = options.select_protocol(req, offered);
                if (!::simple_http::detail::websocket_protocol_offered(offered, protocol) || !is_http_token(protocol)) {
                    protocol.clear();
                }
            }

            co_return Result<std::unique_ptr<PreparedUpgrade>>{
                Error{}, std::make_unique<H2PreparedUpgrade>(m_connection, m_stream->id, m_stream->body, res, m_limits,
                                                             std::move(protocol), deflate)};
        }

      private:
        H2Connection<Stream> &m_connection;
        std::shared_ptr<H2Stream> m_stream;
        const H2Limits &m_limits;
    };

    static capy::task<void> run_stream(std::shared_ptr<H2Connection> self, std::shared_ptr<H2Stream> stream) {
        co_await self->dispatch_stream(stream);
        co_await self->finish_stream(stream);
    }

    capy::task<void> finish_stream(std::shared_ptr<H2Stream> stream) {
        const std::uint32_t id = stream->id;
        m_streams.erase(id);
        m_pending_stream_credit.erase(id);
        // Last stream drained after a peer GOAWAY; let the writer finish.
        if (!m_closing && m_peer_goaway && m_streams.empty()) {
            m_closing = true;
            m_send_ready.set();
            m_out_drained.set();
            m_out_space.set();
            m_out_ready.set();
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
                Error ec{};
                if (m_limits.write_timeout.count() > 0) {
                    auto [write_ec] =
                        co_await corosio::timeout(detail::h2_write_all(*m_stream, m_writing), m_limits.write_timeout);
                    ec = write_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : write_ec;
                } else {
                    auto [write_ec] = co_await detail::h2_write_all(*m_stream, m_writing);
                    ec = write_ec;
                }
                std::string().swap(m_writing);
                if (out_buffered() <= h2_outbound_low_water) {
                    m_out_drained.set();
                    m_out_space.set();
                }
                if (!ec) {
                    touch_activity();
                }
                if (ec) {
                    m_closing = true;
                    m_out_ready.set();
                    // Wake readers and producers parked on the budget.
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

    [[nodiscard]] std::size_t out_buffered() const noexcept { return m_out.size() + m_writing.size(); }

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
    H2Limits m_limits;
    std::string m_peer;
    corosio::io_context &m_context;
    h2::HpackDecoder m_decoder;
    std::string m_out;
    std::string m_writing;
    capy::async_event m_out_ready;
    capy::async_event m_writer_done;
    capy::async_event m_send_ready;
    capy::async_event m_out_drained;
    capy::async_event m_out_space;
    capy::async_event m_idle;
    std::unordered_map<std::uint32_t, std::shared_ptr<H2Stream>> m_streams;
    std::string m_in;
    std::size_t m_in_off = 0;
    std::deque<std::shared_ptr<H2Stream>> m_dispatch;
    // Streams past the executing-handler cap wait here (Rapid Reset defense).
    std::deque<std::shared_ptr<H2Stream>> m_waiting;
    std::optional<H2UpgradeRequest> m_upgrade;
    capy::async_event m_dispatch_ready;
    std::string m_header_block;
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
    std::chrono::steady_clock::time_point m_last_activity = std::chrono::steady_clock::now();
    bool m_secure = false;
    bool m_closing = false;
    bool m_goaway_sent = false;
    bool m_expect_continuation = false;
    bool m_peer_goaway = false;
    std::uint32_t m_peer_goaway_last = 0;
};

template <ByteStream Stream> class H2Sink final : public ResponseSink {
  public:
    H2Sink(std::shared_ptr<H2Connection<Stream>> connection, std::shared_ptr<H2Stream> stream, bool head_request,
           std::stop_token cancelled = {}, std::string alt_svc = {})
        : m_connection(std::move(connection)), m_stream(std::move(stream)), m_head_request(head_request),
          m_cancelled(std::move(cancelled)), m_alt_svc(std::move(alt_svc)) {}

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless, const Headers &trailers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        (void)trailers; // h2 trailers follow the body; nothing to announce
        headers.erase("connection");
        headers.erase("transfer-encoding");
        headers.erase("content-length");

        std::string block;
        block.reserve(64 + headers.size() * 24);
        h2::hpack_append_status(block, status_code);
        if (!headers.contains("date")) {
            h2::hpack_append_literal(block, "date", http_date_now());
        }
        if (!headers.contains("server")) {
            h2::hpack_append_literal(block, "server", server_product);
        }
        if (!m_alt_svc.empty() && !headers.contains("alt-svc")) {
            h2::hpack_append_literal(block, "alt-svc", m_alt_svc);
        }
        if (content_length.has_value()) {
            h2::hpack_append_literal(block, "content-length", std::to_string(*content_length));
        }
        for (const auto &header : headers.fields()) {
            if (is_hop_by_hop_field(header.first)) {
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
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_finished) {
            co_return Error{};
        }
        co_return co_await m_connection->send_response_data(m_stream->id, data, false);
    }

    capy::task<Error> finish_body(std::string_view last, Headers trailers) override {
        if (m_cancelled.stop_requested()) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        if (m_finished) {
            co_return Error{};
        }
        m_finished = true;
        if (trailers.empty()) {
            co_return co_await m_connection->send_response_data(m_stream->id, last, true);
        }
        if (!last.empty()) {
            if (auto ec = co_await m_connection->send_response_data(m_stream->id, last, false)) {
                co_return ec;
            }
        }
        co_return co_await m_connection->send_response_trailers(m_stream->id, std::move(trailers));
    }

    [[nodiscard]] bool head_request() const noexcept override { return m_head_request; }
    [[nodiscard]] bool keep_alive() const noexcept override { return !m_connection->closing(); }
    void close_after() noexcept override {}
    void set_upgrade_capability(UpgradeCapability *capability) noexcept { m_upgrade = capability; }
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return m_upgrade; }

    capy::task<Error> reset(std::uint32_t code) { return m_connection->reset_stream(m_stream->id, code); }

  private:
    std::shared_ptr<H2Connection<Stream>> m_connection;
    std::shared_ptr<H2Stream> m_stream;
    bool m_head_request;
    std::stop_token m_cancelled;
    std::string m_alt_svc;
    UpgradeCapability *m_upgrade = nullptr;
    bool m_finished = false;
};

template <ByteStream Stream>
capy::task<void> session(Stream stream, Router &router, H2Limits limits, std::string peer, corosio::io_context &context,
                         std::string initial = {}, bool secure = false,
                         std::optional<H2UpgradeRequest> upgrade = std::nullopt) {
    // The connection owns the stream: the detached writer/pump may outlive this
    // coroutine frame on cancellation, so a reference would dangle.
    auto owned = std::make_shared<Stream>(std::move(stream));
    auto connection = std::make_shared<H2Connection<Stream>>(owned, router, limits, std::move(peer), context, secure,
                                                             std::move(upgrade));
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
