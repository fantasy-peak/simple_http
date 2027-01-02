#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/async_mutex.hpp>
#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/client/config.h"
#include "simple_http/client/detail/client_observation.h"
#include "simple_http/client/detail/h2_protocol.h"
#include "simple_http/client/errors.h"
#include "simple_http/client/stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h2/frame.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/proto/headers.h"

namespace simple_http::detail {

class H2SessionStreamTransport;

// Persistent HTTP/2 connection: one socket, many concurrent streams. The read
// loop dispatches frames and owns the connection-scoped HPACK table; writes are
// serialized by an async mutex. Modelled on Go's http2 ClientConn. The read loop
// is parked on the socket; close() cancels it through the session stop token.
// The timer loop (not the read loop) polls idle expiry and GOAWAY reclamation.
class H2ClientSession : public std::enable_shared_from_this<H2ClientSession> {
    friend class H2SessionStreamTransport;

  public:
    H2ClientSession(corosio::io_context &context, std::unique_ptr<ClientByteStream> stream, ClientConfig config,
                    std::string authority, std::string scheme)
        : m_context(context), m_stream(std::move(stream)), m_config(std::move(config)),
          m_authority(std::move(authority)), m_scheme(std::move(scheme)) {
        // 0 means no extra limit, matching the h1 path.
        m_decoder.set_max_list_size(m_config.max_header_bytes != 0 ? m_config.max_header_bytes
                                                                   : std::numeric_limits<std::size_t>::max());
    }
    H2ClientSession(corosio::io_context &context, std::unique_ptr<capy::any_stream> stream, ClientConfig config,
                    std::string authority, std::string scheme)
        : H2ClientSession(context, std::make_unique<ClientByteStream>(std::move(stream)), std::move(config),
                          std::move(authority), std::move(scheme)) {}

    void start() {
        m_started = true;
        m_loops_running += 4;
        const auto token = m_stop.get_token();
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), write_preface(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), control_writer(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), read_loop(shared_from_this())));
        capy::run_async(m_context.get_executor(),
                        token)(tracked_task(shared_from_this(), timer_loop(shared_from_this())));
    }

    [[nodiscard]] bool usable() const noexcept { return m_started && !m_closed && !m_goaway; }
    [[nodiscard]] bool idle() const noexcept { return m_streams.empty() && m_active == 0; }
    [[nodiscard]] bool peer_enable_connect_protocol() const noexcept { return m_peer_enable_connect_protocol; }

    [[nodiscard]] bool idle_expired(std::chrono::milliseconds timeout) const noexcept {
        return m_active == 0 && timeout.count() > 0 && std::chrono::steady_clock::now() - m_last_used >= timeout;
    }

    void close(Error reason = make_error_code(std::errc::connection_reset)) noexcept {
        if (!m_closed) {
            m_closed = true;
            m_stop.request_stop();
            m_control_ready.set();
            m_control_space.set();
            // Wake a pending extended-CONNECT wait for peer SETTINGS too.
            m_peer_settings.set();
            // Wake every stream waiter (slot, flow-control, head, done).
            fail_all(reason);
            maybe_release_transport();
        }
    }

    capy::task<Result<ClientResponse>> request(Method method, std::string path_query, Headers headers, std::string body,
                                               RequestOptions options,
                                               std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        // Keep the session alive for the whole exchange even if the pool drops
        // its reference while the request is in flight.
        [[maybe_unused]] auto keep = shared_from_this();
        if (const auto ready_ec = co_await wait_ready()) {
            co_return Result<ClientResponse>{ready_ec, {}};
        }
        if (!usable()) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        const auto authority = h2_request_authority(headers, m_authority);
        if (!authority.has_value()) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }

        // Wait for a stream slot under the peer's SETTINGS_MAX_CONCURRENT_STREAMS.
        for (;;) {
            m_slot_event.clear();
            if (!usable()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
            }
            if (m_peer_max_concurrent == kUnlimitedStreams || m_active < m_peer_max_concurrent) {
                break;
            }
            auto [ec] = co_await m_slot_event.wait();
            if (ec) {
                co_return Result<ClientResponse>{ec, {}};
            }
        }
        if (m_next_stream_id == 0 || m_next_stream_id > 0x7fffffffu - 2) {
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }
        m_last_used = std::chrono::steady_clock::now();
        auto state = std::make_shared<StreamState>();
        state->id = m_next_stream_id;
        state->method = method;
        m_next_stream_id += 2;
        state->send_window = m_peer_initial_window;
        state->max_body = options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
        state->observation = observation;
        m_streams[state->id] = state;
        ++m_active;
        struct Cleanup {
            H2ClientSession *session;
            std::uint32_t id;
            ~Cleanup() { session->finish_stream(id); }
        } cleanup{this, state->id};

        std::string block;
        h2::hpack_append_literal(block, ":method",
                                 options.method_token.empty() ? std::string{to_string(method)} : options.method_token);
        h2::hpack_append_literal(block, ":path", path_query);
        h2::hpack_append_literal(block, ":scheme", m_scheme);
        h2::hpack_append_literal(block, ":authority", *authority);
        for (const auto &field : headers.fields()) {
            if (is_hop_by_hop_field(field.first) || field.first == field::host ||
                field.first == field::content_length || field.first == field::connection) {
                continue;
            }
            if (!is_http_token(field.first) || contains_invalid_field_value(field.second)) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }
        if (!body.empty()) {
            h2::hpack_append_literal(block, field::content_length, std::to_string(body.size()));
        }
        if (const auto ec = co_await send_header_block(state->id, block, body.empty(), {}, state.get())) {
            co_return Result<ClientResponse>{ec, {}};
        }
        state->headers_sent = true;
        if (observation) {
            observation->note_wrote_headers();
        }
        struct WroteRequestGuard {
            std::shared_ptr<detail::ClientObservation> observation;
            bool done = false;
            ~WroteRequestGuard() {
                if (observation && !done) {
                    observation->note_wrote_request(make_error_code(std::errc::operation_canceled));
                }
            }
            void finish(Error ec = {}) {
                if (observation && !done) {
                    done = true;
                    observation->note_wrote_request(ec);
                }
            }
        } wrote_guard{observation};
        const auto partial_response = [&state]() noexcept -> ClientResponse {
            return state->headers_done ? std::move(state->response) : ClientResponse{};
        };
        if (body.empty()) {
            wrote_guard.finish();
        }

        std::size_t offset = 0;
        bool upload_aborted = false;
        while (offset < body.size() && !upload_aborted) {
            for (;;) {
                // The peer may have answered (and reset or ended the stream)
                // while we were uploading. `finish_state` wakes the window
                // waiter, so re-check it here instead of parking forever.
                if (state->finished) {
                    if (state->error) {
                        co_return Result<ClientResponse>{state->error, std::move(state->response)};
                    }
                    // Go stops uploading on a non-2xx early response and
                    // resets with NO_ERROR; a 2xx early end keeps the upload.
                    if (state->response.status >= 300 || state->reset_after_finish) {
                        if (!state->reset_after_finish) {
                            schedule_reset(state->id, kRstNoError);
                        }
                        co_return Result<ClientResponse>{Error{}, std::move(state->response)};
                    }
                }
                // A non-2xx final response head stops the upload even while
                // the response body is still in flight (no END_STREAM yet).
                if (state->headers_done && state->response.status >= 300) {
                    upload_aborted = true;
                    break;
                }
                if (m_closed) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), partial_response()};
                }
                // GOAWAY covers streams up to last-stream-id; keep uploading those.
                if (m_goaway && state->id > m_goaway_last) {
                    (void)co_await send_rst_stream(state->id);
                    co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), partial_response()};
                }
                const auto allowed =
                    std::min({m_conn_send_window, state->send_window, static_cast<std::int64_t>(m_peer_max_frame)});
                if (allowed > 0) {
                    break;
                }
                state->window.clear();
                if (m_conn_send_window > 0 && state->send_window > 0) {
                    continue; // the frame size, not the window, was the limit
                }
                // An upload parked on flow control is bounded by the body idle
                // budget, not by ResponseHeaderTimeout (which starts only once
                // the request body is fully written). `finish_state` wakes this
                // wait, so an early response or reset is observed as well.
                if (options.idle_timeout.count() > 0) {
                    auto [wait_ec] = co_await corosio::timeout(state->window.wait(), options.idle_timeout);
                    if (wait_ec == capy::cond::timeout) {
                        const auto idle_error = make_client_error(ClientErrc::body_idle_timeout);
                        finish_state(*state, idle_error);
                        (void)co_await send_rst_stream(state->id);
                        co_return Result<ClientResponse>{idle_error, partial_response()};
                    }
                    if (wait_ec) {
                        schedule_cancel_reset(*state);
                        co_return Result<ClientResponse>{wait_ec, partial_response()};
                    }
                } else {
                    auto [ec] = co_await state->window.wait();
                    if (ec) {
                        schedule_cancel_reset(*state);
                        co_return Result<ClientResponse>{ec, partial_response()};
                    }
                }
            }
            if (upload_aborted) {
                break;
            }
            const auto allowed =
                std::min({m_conn_send_window, state->send_window, static_cast<std::int64_t>(m_peer_max_frame)});
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), body.size() - offset);
            const bool last = offset + chunk == body.size();
            // Reserve the credit before awaiting the write mutex. Decrementing
            // after the write lets concurrent streams compute `allowed` from
            // the same stale window and over-commit the connection.
            m_conn_send_window -= static_cast<std::int64_t>(chunk);
            state->send_window -= static_cast<std::int64_t>(chunk);
            // Bound the write like the one-shot path.
            auto [write_ec, wrote] = co_await send_data(state->id, last, std::string_view{body}.substr(offset, chunk),
                                                        options.idle_timeout, *state);
            if (write_ec || !wrote) {
                m_conn_send_window += static_cast<std::int64_t>(chunk);
                state->send_window += static_cast<std::int64_t>(chunk);
                if (write_ec == capy::cond::canceled) {
                    schedule_cancel_reset(*state);
                }
                co_return Result<ClientResponse>{write_ec ? write_ec : make_error_code(std::errc::broken_pipe),
                                                 partial_response()};
            }
            offset += chunk;
        }

        wrote_guard.finish(upload_aborted ? make_error_code(std::errc::operation_canceled) : Error{});
        // The request body is fully written; the response-header budget starts
        // now, matching Go's Transport.ResponseHeaderTimeout and the one-shot
        // h2_exchange path.
        const bool head_budget = options.head_timeout.count() > 0;
        const auto head_deadline_opt = detail::deadline_after(options.head_timeout);
        const auto head_deadline = head_deadline_opt.value_or(std::chrono::steady_clock::time_point::max());

        // The final HEADERS are still outstanding; bound them with the same
        // head budget the one-shot path honors.
        while (head_budget && !state->headers_done && !state->finished) {
            const auto now = std::chrono::steady_clock::now();
            const auto timeout_error = make_client_error(ClientErrc::response_head_timeout);
            if (now >= head_deadline) {
                finish_state(*state, timeout_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{timeout_error, {}};
            }
            auto [ec] = co_await corosio::timeout(state->head_ready.wait(), head_deadline - now);
            if (ec == capy::cond::timeout) {
                finish_state(*state, timeout_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{timeout_error, {}};
            }
            if (ec) {
                schedule_cancel_reset(*state);
                co_return Result<ClientResponse>{ec, {}};
            }
        }
        if (state->finished) {
            if (state->error) {
                co_return Result<ClientResponse>{state->error, std::move(state->response)};
            }
            co_return Result<ClientResponse>{Error{}, std::move(state->response)};
        }

        // Body idle budget: measured per gap, not as a total, so a healthy slow
        // download is not capped by `idle_timeout`. Start the first gap now so a
        // long upload is not mistaken for response silence.
        if (options.idle_timeout.count() > 0) {
            state->last_activity = std::chrono::steady_clock::now();
            for (;;) {
                auto [ec] = co_await corosio::timeout(state->done.wait(), options.idle_timeout);
                if (!ec) {
                    break;
                }
                if (ec != capy::cond::timeout) {
                    schedule_cancel_reset(*state);
                    co_return Result<ClientResponse>{ec, partial_response()};
                }
                if (std::chrono::steady_clock::now() - state->last_activity < options.idle_timeout) {
                    continue;
                }
                const auto idle_error = make_client_error(ClientErrc::body_idle_timeout);
                finish_state(*state, idle_error);
                (void)co_await send_rst_stream(state->id);
                co_return Result<ClientResponse>{idle_error, partial_response()};
            }
        } else {
            auto [done_ec] = co_await state->done.wait();
            if (done_ec) {
                // The RESET is written by a session-owned task, so it does not
                // inherit the cancelled request's stop token.
                schedule_cancel_reset(*state);
                co_return Result<ClientResponse>{done_ec, partial_response()};
            }
        }
        if (upload_aborted && !state->reset_after_finish) {
            // The request body was left incomplete; once the full response is
            // in hand, tell the peer to close the stream cleanly.
            schedule_reset(state->id, kRstNoError);
        }
        if (state->error) {
            co_return Result<ClientResponse>{state->error, std::move(state->response)};
        }
        co_return Result<ClientResponse>{Error{}, std::move(state->response)};
    }

  private:
    static constexpr std::uint32_t kUnlimitedStreams = 0xffffffffu;
    static constexpr std::uint32_t kRstNoError = 0x0;
    static constexpr std::uint32_t kRstCancel = 0x8;
    static constexpr std::int64_t kDefaultWindow = 65535;
    static constexpr std::int64_t kMaxWindow = 0x7fffffff;
    static constexpr std::chrono::milliseconds kIdlePoll{1000};

    struct StreamState {
        std::uint32_t id = 0;
        Method method = Method::Get;
        capy::async_event done;
        capy::async_event window;
        capy::async_event head_ready;
        capy::async_event body_ready;
        bool streaming = false;
        bool extended_connect = false;
        bool finished = false;
        bool headers_done = false;
        bool error_before_headers = false;
        bool headers_sent = false;
        bool reset_after_finish = false;
        bool request_ended = false;
        std::stop_source abort_stop;
        bool reset_queued = false;
        std::shared_ptr<detail::ClientObservation> observation;
        std::function<capy::task<Error>(int, Headers)> on_informational;
        std::optional<std::size_t> content_length;
        Error error;
        ClientResponse response;
        Headers trailers;
        std::deque<std::string> body_queue;
        std::size_t body_bytes = 0;
        std::size_t trailer_bytes = 0;
        std::size_t header_list_bytes = 0;
        std::int64_t recv_window = kDefaultWindow;
        std::int64_t send_window = kDefaultWindow;
        std::size_t max_body = 0;
        std::chrono::steady_clock::time_point last_activity{std::chrono::steady_clock::now()};
    };

    // Runs one session-owned loop and accounts for its exit so a closed
    // session can drop the underlying stream once every loop has stopped.
    static capy::task<void> tracked_task(std::shared_ptr<H2ClientSession> self, capy::task<void> work) {
        struct ExitGuard {
            H2ClientSession *session;
            ~ExitGuard() { session->loop_exited(); }
        } guard{self.get()};
        try {
            co_await std::move(work);
        } catch (...) {
            self->close(make_error_code(std::errc::io_error));
        }
    }

    void loop_exited() noexcept {
        if (m_loops_running > 0) {
            --m_loops_running;
        }
        maybe_release_transport();
    }

    void note_io_started() noexcept { ++m_io_inflight; }

    void note_io_finished() noexcept {
        if (m_io_inflight > 0) {
            --m_io_inflight;
        }
        maybe_release_transport();
    }

    struct IoInflightGuard {
        H2ClientSession *session;
        explicit IoInflightGuard(H2ClientSession *self) noexcept : session(self) { session->note_io_started(); }
        IoInflightGuard(const IoInflightGuard &) = delete;
        IoInflightGuard &operator=(const IoInflightGuard &) = delete;
        ~IoInflightGuard() { session->note_io_finished(); }
    };

    // close() only flips flags and stops the session loops; the socket is
    // released once no loop or external write can still touch it.
    void maybe_release_transport() noexcept {
        if (m_closed && m_loops_running == 0 && m_io_inflight == 0 && m_stream) {
            m_stream.reset();
        }
    }

    [[nodiscard]] Error write_abort_error(const StreamState *state) const noexcept {
        if (m_closed) {
            return make_error_code(std::errc::connection_reset);
        }
        if (state != nullptr && state->reset_after_finish) {
            return make_error_code(std::errc::connection_reset);
        }
        if (state != nullptr && state->error) {
            return state->error;
        }
        return Error{};
    }

    capy::task<Error> wait_ready() {
        auto [ec] = co_await m_ready.wait();
        if (ec) {
            co_return ec;
        }
        if (m_start_error) {
            co_return m_start_error;
        }
        if (!m_started || m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return Error{};
    }

    struct ControlFrame {
        h2::H2FrameType type;
        std::uint8_t flags;
        std::uint32_t id;
        std::string payload;
    };

    // Upper bound on queued control frames (ACKs, resets, window updates). A
    // peer flooding PING/SETTINGS cannot grow this deque without bound: the
    // read loop pauses once the high-water mark is reached until the writer
    // drains it below that mark (TCP backpressure bounds the peer).
    static constexpr std::size_t kMaxQueuedControlFrames = 64;

    void enqueue_control(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id, std::string_view payload) {
        if (m_closed) {
            return;
        }
        m_control_frames.push_back(ControlFrame{type, flags, id, std::string(payload)});
        m_control_ready.set();
    }

    capy::task<void> control_writer(std::shared_ptr<H2ClientSession> self) {
        for (;;) {
            if (m_control_frames.empty()) {
                if (m_closed) {
                    co_return;
                }
                m_control_ready.clear();
                if (!m_control_frames.empty()) {
                    continue;
                }
                if (m_closed) {
                    co_return;
                }
                auto [ec] = co_await m_control_ready.wait();
                if (ec) {
                    co_return;
                }
                continue;
            }
            ControlFrame frame = std::move(m_control_frames.front());
            m_control_frames.pop_front();
            if (m_control_frames.size() < kMaxQueuedControlFrames) {
                m_control_space.set();
            }
            Error lock_ec;
            Error write_ec;
            {
                auto [ec, guard] = co_await acquire_write_lock(Deadline{}, nullptr);
                lock_ec = ec;
                if (!ec) {
                    write_ec = co_await write_frame_progress_error(*m_stream, frame.type, frame.flags, frame.id,
                                                                   frame.payload, m_config.write_byte_timeout);
                }
            }
            if (lock_ec) {
                if (m_closed || lock_ec == make_error_code(std::errc::operation_canceled)) {
                    co_return;
                }
                continue;
            }
            if (write_ec) {
                close(write_ec);
                co_return;
            }
        }
        (void)self;
    }

    capy::task<void> write_preface(std::shared_ptr<H2ClientSession> self) {
        Error lock_ec;
        Error write_ec;
        {
            auto [ec, guard] = co_await acquire_write_lock(Deadline{}, nullptr);
            lock_ec = ec;
            if (!ec) {
                write_ec =
                    co_await write_all_progress_error(*m_stream, h2::kH2ClientPreface, m_config.write_byte_timeout);
                if (!write_ec) {
                    write_ec = co_await write_frame_progress_error(*m_stream, h2::H2FrameType::Settings, 0, 0,
                                                                   h2_client_settings(), m_config.write_byte_timeout);
                }
            }
        }
        if (lock_ec || write_ec) {
            m_start_error = lock_ec ? lock_ec : write_ec;
            m_closed = true;
            // The read loop may already be parked on the socket; stop it too.
            m_stop.request_stop();
        }
        m_ready.set();
        (void)self;
    }

    // Blocks until `size` bytes are buffered. close() cancels the read through
    // the session stop token; a healthy session never has its read cancelled.
    capy::task<Result<std::string>> read_exact(std::size_t size) {
        while (m_read_buffer.size() - m_read_offset < size) {
            // Drop consumed bytes in one move per 4 KiB instead of on every frame.
            if (m_read_offset >= 4096) {
                m_read_buffer.erase(0, m_read_offset);
                m_read_offset = 0;
            }
            std::array<char, io_buffer_size> chunk{};
            auto [ec, n] = co_await m_stream->read_some(capy::mutable_buffer(chunk.data(), chunk.size()));
            if (ec) {
                co_return Result<std::string>{ec, {}};
            }
            if (n == 0) {
                co_return Result<std::string>{make_error_code(std::errc::connection_reset), {}};
            }
            m_read_buffer.append(chunk.data(), n);
        }
        std::string out{m_read_buffer.data() + m_read_offset, size};
        m_read_offset += size;
        if (m_read_offset == m_read_buffer.size()) {
            m_read_buffer.clear();
            m_read_offset = 0;
        }
        co_return Result<std::string>{Error{}, std::move(out)};
    }

    capy::task<void> read_loop(std::shared_ptr<H2ClientSession> self) {
        // Do not consume server frames before the client preface and SETTINGS
        // are on the wire (a request may also be waiting on m_ready before it
        // registers its stream). wait_ready() observes start failures too.
        if (const auto ready_ec = co_await wait_ready()) {
            close();
            co_return;
        }
        for (;;) {
            if (m_closed) {
                break;
            }
            auto [head_ec, head] = co_await read_exact(h2::kH2FrameHeaderSize);
            if (head_ec) {
                if (head_ec != make_error_code(std::errc::operation_canceled)) {
                    fail_all(head_ec);
                }
                break;
            }
            h2::H2FrameHeader frame;
            if (!h2::parse_frame_header(head, frame) || frame.length > max_h2_recv_frame_size) {
                fail_all(make_error_code(std::errc::protocol_error));
                break;
            }
            auto [payload_ec, payload] = co_await read_exact(frame.length);
            if (payload_ec) {
                if (payload_ec != make_error_code(std::errc::operation_canceled)) {
                    fail_all(payload_ec);
                }
                break;
            }
            if (const auto ec = co_await dispatch(frame, payload)) {
                fail_all(ec);
                break;
            }
            while (!m_closed && m_control_frames.size() >= kMaxQueuedControlFrames) {
                m_control_space.clear();
                if (m_closed || m_control_frames.size() < kMaxQueuedControlFrames) {
                    break;
                }
                auto [space_ec] = co_await m_control_space.wait();
                if (space_ec) {
                    break;
                }
            }
        }
        // Wake every session-owned task (including control_writer parked on
        // m_control_ready) before the read loop returns.
        close();
        (void)self;
    }

    // Idle/GOAWAY reclamation and the read-idle PING health check. Kept out of
    // the read loop so a healthy read is never cancelled.
    capy::task<void> timer_loop(std::shared_ptr<H2ClientSession> self) {
        const auto ping_budget = m_config.ping_timeout.count() > 0 ? m_config.ping_timeout : h2_default_ping_timeout;
        while (!m_closed) {
            auto poll = kIdlePoll;
            if (const auto read_idle = m_config.read_idle_timeout; read_idle.count() > 0 && read_idle < poll) {
                poll = read_idle;
            }
            if (m_ping_sent.has_value() && ping_budget < poll) {
                poll = ping_budget;
            }
            if (poll.count() <= 0) {
                poll = std::chrono::milliseconds{1};
            }
            auto [ec] = co_await corosio::delay(poll);
            if (ec || m_closed) {
                break;
            }

            const auto now = std::chrono::steady_clock::now();
            if (m_config.read_idle_timeout.count() > 0) {
                if (m_ping_sent.has_value()) {
                    if (now - *m_ping_sent >= ping_budget) {
                        close();
                        break;
                    }
                } else if (now - m_last_frame_received >= m_config.read_idle_timeout) {
                    // Unique per ping so a stale or unrelated ACK cannot satisfy
                    // the health check (Go uses a random 8-byte payload).
                    std::string payload(8, '\0');
                    ++m_ping_nonce;
                    for (int shift = 0; shift < 8; ++shift) {
                        payload[7 - shift] = static_cast<char>((m_ping_nonce >> (8 * shift)) & 0xFF);
                    }
                    // Record the payload before the write: the read loop may
                    // dispatch the ACK while send_control is still suspended
                    // (Go arms the ACK match together with the PING write).
                    m_ping_payload = payload;
                    m_ping_sent = std::chrono::steady_clock::now();
                    if (const auto ping_ec = co_await send_control(h2::H2FrameType::Ping, 0, 0, payload)) {
                        m_ping_sent.reset();
                        close();
                        break;
                    }
                }
            }

            if (m_streams.empty() && m_active == 0 && (m_goaway || idle_expired(m_config.idle_connection_timeout))) {
                close();
                break;
            }
        }
        (void)self;
    }

    capy::task<Error> dispatch(const h2::H2FrameHeader &frame, std::string_view payload) {
        const auto type = static_cast<h2::H2FrameType>(frame.type);
        m_last_frame_received = std::chrono::steady_clock::now();
        if (!m_first_frame_checked) {
            m_first_frame_checked = true;
            // RFC 9113 §3.4: the server connection preface must begin with
            // SETTINGS.
            if (type != h2::H2FrameType::Settings) {
                co_return make_error_code(std::errc::protocol_error);
            }
        }
        if (type == h2::H2FrameType::Ping && (frame.flags & h2::H2_FLAG_ACK) != 0) {
            if (payload == std::string_view(m_ping_payload)) {
                m_ping_sent.reset();
            }
        }
        // Only CONTINUATION may follow a HEADERS frame without END_HEADERS.
        if (m_header_in_progress && type != h2::H2FrameType::Continuation) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if ((type == h2::H2FrameType::Ping || type == h2::H2FrameType::Settings) && frame.stream_id != 0) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if ((type == h2::H2FrameType::Data || type == h2::H2FrameType::Headers || type == h2::H2FrameType::RstStream ||
             type == h2::H2FrameType::Priority || type == h2::H2FrameType::PushPromise) &&
            frame.stream_id == 0) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if (frame.stream_id != 0 && (type == h2::H2FrameType::Headers || type == h2::H2FrameType::Data)) {
            const auto stream_it = m_streams.find(frame.stream_id);
            if (stream_it != m_streams.end() && stream_it->second->observation) {
                stream_it->second->observation->note_got_first_response_byte();
            }
        }
        switch (type) {
        case h2::H2FrameType::Settings:
            co_return co_await on_settings(frame, payload);
        case h2::H2FrameType::Ping:
            if (frame.length != 8) {
                co_return make_error_code(std::errc::protocol_error);
            }
            if ((frame.flags & h2::H2_FLAG_ACK) == 0) {
                enqueue_control(h2::H2FrameType::Ping, h2::H2_FLAG_ACK, 0, payload);
            }
            co_return Error{};
        case h2::H2FrameType::WindowUpdate:
            co_return on_window_update(frame, payload);
        case h2::H2FrameType::Headers:
        case h2::H2FrameType::Continuation:
            co_return co_await on_headers(frame, payload);
        case h2::H2FrameType::Data:
            co_return co_await on_data(frame, payload);
        case h2::H2FrameType::RstStream:
            co_return on_rst_stream(frame, payload);
        case h2::H2FrameType::Goaway:
            co_return on_goaway(frame, payload);
        case h2::H2FrameType::PushPromise:
            // Push is disabled in our SETTINGS, so a promised stream is a
            // protocol error.
            co_return make_error_code(std::errc::protocol_error);
        case h2::H2FrameType::Priority:
            if (frame.length != 5) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        default:
            co_return Error{};
        }
    }

    capy::task<Error> on_settings(const h2::H2FrameHeader &frame, std::string_view payload) {
        if ((frame.flags & h2::H2_FLAG_ACK) != 0) {
            if (frame.length != 0) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        }
        const auto settings = h2::parse_settings(payload);
        if (!settings) {
            co_return make_error_code(std::errc::protocol_error);
        }
        if (settings->enable_push.has_value() && *settings->enable_push != 0) {
            // RFC 9113 §6.5.2: a server MUST NOT set ENABLE_PUSH to 1.
            co_return make_error_code(std::errc::protocol_error);
        }
        if (settings->initial_window_size) {
            const std::uint32_t value = *settings->initial_window_size;
            if (value > static_cast<std::uint32_t>(kMaxWindow)) {
                co_return make_error_code(std::errc::protocol_error);
            }
            const auto delta = static_cast<std::int64_t>(value) - m_peer_initial_window;
            for (auto &entry : m_streams) {
                auto &state = entry.second;
                state->send_window += delta;
                if (state->send_window > kMaxWindow) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                state->window.set();
            }
            m_peer_initial_window = value;
        }
        if (settings->max_frame_size) {
            const std::uint32_t value = *settings->max_frame_size;
            if (value < h2_default_max_frame_payload || value > h2_max_frame_size_setting) {
                co_return make_error_code(std::errc::protocol_error);
            }
            m_peer_max_frame = value;
        }
        if (settings->max_concurrent_streams) {
            m_peer_max_concurrent = *settings->max_concurrent_streams;
            m_slot_event.set();
        }
        if (settings->enable_connect_protocol) {
            m_peer_enable_connect_protocol = *settings->enable_connect_protocol != 0;
        }
        m_peer_settings_received = true;
        m_peer_settings.set();
        enqueue_control(h2::H2FrameType::Settings, h2::H2_FLAG_ACK, 0, {});
        co_return Error{};
    }

    Error on_window_update(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.length != 4) {
            return make_error_code(std::errc::protocol_error);
        }
        const std::uint32_t increment = h2::read_u32(payload, 0) & 0x7fffffffu;
        if (frame.stream_id == 0) {
            if (increment == 0 || m_conn_send_window > kMaxWindow - static_cast<std::int64_t>(increment)) {
                return make_error_code(std::errc::protocol_error);
            }
            m_conn_send_window += increment;
            for (auto &entry : m_streams) {
                entry.second->window.set();
            }
            return Error{};
        }
        const auto it = m_streams.find(frame.stream_id);
        if (it == m_streams.end()) {
            if ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id) {
                return make_error_code(std::errc::protocol_error); // idle/server-initiated stream
            }
            if (increment == 0) {
                // Closed client stream: a stream error, not a connection error.
                std::string reset;
                h2::append_u32(reset, h2::H2_PROTOCOL_ERROR);
                enqueue_control(h2::H2FrameType::RstStream, 0, frame.stream_id, reset);
            }
            return Error{}; // a closed stream: the credit is irrelevant
        }
        if (increment == 0) {
            // RFC 9113 §6.9: zero increment is a stream error.
            fail_stream(*it->second, make_error_code(std::errc::protocol_error), h2::H2_PROTOCOL_ERROR);
            return Error{};
        }
        if (it->second->send_window > kMaxWindow - static_cast<std::int64_t>(increment)) {
            // RFC 9113 §6.9.2: window overflow is a stream error.
            fail_stream(*it->second, make_error_code(std::errc::protocol_error), h2::H2_FLOW_CONTROL_ERROR);
            return Error{};
        }
        it->second->send_window += increment;
        it->second->window.set();
        return Error{};
    }

    capy::task<Error> on_headers(const h2::H2FrameHeader &frame, std::string_view payload) {
        std::string_view block = payload;
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            // PADDED/PRIORITY are undefined on CONTINUATION and must be ignored.
            if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
                if (block.empty()) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                const std::size_t padding = static_cast<unsigned char>(block.front());
                block.remove_prefix(1);
                if (block.size() < padding) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                block.remove_suffix(padding);
            }
            if ((frame.flags & h2::H2_FLAG_PRIORITY) != 0) {
                if (block.size() < 5) {
                    co_return make_error_code(std::errc::protocol_error);
                }
                block.remove_prefix(5);
            }
            if (m_header_in_progress) {
                co_return make_error_code(std::errc::protocol_error);
            }
            m_header_in_progress = true;
            m_continuation_frames = 0;
            m_pending_stream = frame.stream_id;
            m_pending_end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
            m_pending_block.assign(block);
            if (m_config.max_header_bytes != 0 && m_pending_block.size() > m_config.max_header_bytes) {
                co_return make_error_code(std::errc::message_size);
            }
        } else {
            if (!m_header_in_progress || m_pending_stream != frame.stream_id) {
                co_return make_error_code(std::errc::protocol_error);
            }
            ++m_continuation_frames;
            // CONTINUATION flood (including empty frames that add no bytes).
            const std::size_t limit_bytes = m_config.max_header_bytes != 0 ? m_config.max_header_bytes : 64 * 1024;
            const std::size_t max_continuations = std::max<std::size_t>(16, (limit_bytes + 16384 - 1) / 16384 + 8);
            if (m_continuation_frames > max_continuations) {
                co_return make_error_code(std::errc::resource_unavailable_try_again);
            }
            m_pending_block.append(block);
            if (m_config.max_header_bytes != 0 && m_pending_block.size() > m_config.max_header_bytes) {
                co_return make_error_code(std::errc::message_size);
            }
        }
        if ((frame.flags & h2::H2_FLAG_END_HEADERS) == 0) {
            co_return Error{};
        }
        m_header_in_progress = false;
        const std::uint32_t stream_id = m_pending_stream;
        // RFC 9113 §6.10: END_STREAM is only defined on the HEADERS frame and
        // must be ignored on CONTINUATION.
        const bool header_end_stream = m_pending_end_stream;
        m_pending_end_stream = false;
        std::string block_bytes = std::move(m_pending_block);
        m_pending_block.clear();

        // Decode even for a stream the caller cancelled: the dynamic table is
        // connection-scoped, so skipping a block would desynchronise HPACK.
        std::vector<h2::HpackHeader> fields;
        if (!m_decoder.decode(block_bytes, fields)) {
            if (m_decoder.header_list_too_large()) {
                // The block was fully consumed, so the HPACK table stays in
                // sync; fail only this stream (RFC 9113 §6.5.2).
                const auto failed = m_streams.find(stream_id);
                if (failed != m_streams.end() && !failed->second->finished) {
                    fail_stream(*failed->second, make_error_code(std::errc::message_size), 0xb /* ENHANCE_YOUR_CALM */);
                }
                co_return Error{};
            }
            co_return make_error_code(std::errc::protocol_error);
        }
        const auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            // Server-initiated streams are even (push is disabled); a frame on
            // an idle stream is a connection error. Frames for already-closed
            // client streams are ignored.
            if ((stream_id & 1u) == 0 || stream_id >= m_next_stream_id) {
                co_return make_error_code(std::errc::protocol_error);
            }
            co_return Error{};
        }
        // Keep the stream state alive across the informational callback: the
        // callback may suspend while a sibling or the caller releases/erases
        // this stream from m_streams.
        std::shared_ptr<StreamState> state_holder = it->second;
        auto &state = *state_holder;
        const auto reject = [&](Error ec, std::uint32_t code = h2::H2_PROTOCOL_ERROR) {
            fail_stream(state, ec, code);
            return Error{};
        };
        // Share one max_header_bytes budget across 1xx, final and trailing
        // blocks: HPACK per-block caps alone let a peer drip unbounded 1xx
        // blocks (each field carries Go's 32-byte accounting overhead).
        if (m_config.max_header_bytes != 0) {
            std::size_t block_bytes = 0;
            for (const auto &field : fields) {
                block_bytes += field.name.size() + field.value.size() + 32;
            }
            if (state.header_list_bytes >= m_config.max_header_bytes ||
                block_bytes > m_config.max_header_bytes - state.header_list_bytes) {
                co_return reject(make_error_code(std::errc::message_size), h2::H2_ENHANCE_YOUR_CALM);
            }
            state.header_list_bytes += block_bytes;
        }
        if (!state.headers_done) {
            int status = -1;
            bool status_seen = false;
            bool regular_seen = false;
            for (const auto &field : fields) {
                if (field.name.empty()) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (field.name.front() == ':') {
                    if (regular_seen || field.name != ":status" || status_seen) {
                        co_return reject(make_error_code(std::errc::protocol_error));
                    }
                    // Like the h1 parser, accept any three-digit status: Go's net/http
                    // and the reference server surface codes outside 100..599 (600).
                    const auto parsed = parse_int(field.value);
                    if (!parsed.has_value() || *parsed < 100 || *parsed > 999) {
                        co_return reject(make_error_code(std::errc::protocol_error));
                    }
                    status = *parsed;
                    status_seen = true;
                    continue;
                }
                regular_seen = true;
                // RFC 9113 §8.2.1, the same rules the one-shot reader and the
                // h2/h3 engines apply. Storing a CR/LF value here would let an
                // application forward it into its own HTTP/1.1 response.
                if (!is_http_token(field.name) || contains_invalid_field_value(field.value) ||
                    is_connection_specific_field(field.name) || field.name == field::te ||
                    std::any_of(field.name.begin(), field.name.end(),
                                [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
            }
            if (!status_seen) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            if (status == 101) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            if (status < 200) {
                if (header_end_stream) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (state.on_informational) {
                    Headers info;
                    for (const auto &field : fields) {
                        if (!field.name.empty() && field.name.front() != ':') {
                            info.add(field.name, field.value);
                        }
                    }
                    auto handler = state.on_informational;
                    Error cb_ec{};
                    try {
                        cb_ec = co_await handler(status, std::move(info));
                    } catch (...) {
                        cb_ec = make_error_code(std::errc::io_error);
                    }
                    if (cb_ec) {
                        fail_stream(state, cb_ec, h2::H2_CANCEL);
                    }
                }
                co_return Error{}; // 1xx informational; the final head follows
            }
            state.response.status = status;
            state.response.version = Version::Http2;
            for (const auto &field : fields) {
                if (!field.name.empty() && field.name.front() == ':') {
                    continue;
                }
                state.response.headers.add(field.name, field.value);
            }
            state.last_activity = std::chrono::steady_clock::now();
            state.content_length = h2_response_content_length(state.response.headers);
            if (state.streaming && state.response.headers.contains(field::content_length) &&
                !state.content_length.has_value()) {
                // A malformed Content-Length is a stream error; keep sibling
                // streams on the shared session alive.
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            state.headers_done = true;
            state.head_ready.set();
            if (state.response.status >= 300) {
                // An early non-2xx response aborts an upload parked on flow
                // control even before the response END_STREAM arrives.
                state.window.set();
            }
        } else {
            // Trailing HEADERS: must end the stream and carry regular fields only.
            if (!header_end_stream) {
                co_return reject(make_error_code(std::errc::protocol_error));
            }
            for (const auto &field : fields) {
                if (field.name.empty() || field.name.front() == ':' || !is_http_token(field.name) ||
                    contains_invalid_field_value(field.value) || is_connection_specific_field(field.name) ||
                    field.name == field::te || is_forbidden_trailer_field(field.name) ||
                    std::any_of(field.name.begin(), field.name.end(),
                                [](unsigned char c) { return c >= 'A' && c <= 'Z'; })) {
                    co_return reject(make_error_code(std::errc::protocol_error));
                }
                if (state.streaming) {
                    state.trailer_bytes += field.name.size() + field.value.size();
                    if (m_config.max_header_bytes != 0 && state.trailer_bytes > m_config.max_header_bytes) {
                        co_return reject(make_error_code(std::errc::message_size));
                    }
                    state.trailers.add(field.name, field.value);
                }
            }
        }
        if (header_end_stream) {
            if (const auto err = h2_body_length_error(state.body_bytes, state.content_length, true, state.method,
                                                      state.response.status)) {
                fail_stream(state, *err);
            } else {
                finish_state(state, Error{});
            }
        }
        co_return Error{};
    }

    capy::task<Error> on_data(const h2::H2FrameHeader &frame, std::string_view payload) {
        const std::size_t flow_frame = payload.size();
        m_conn_recv_window -= static_cast<std::int64_t>(flow_frame);
        if (m_conn_recv_window < 0) {
            co_return make_error_code(std::errc::protocol_error); // connection FLOW_CONTROL_ERROR
        }
        std::string_view data = payload;
        if ((frame.flags & h2::H2_FLAG_PADDED) != 0) {
            if (data.empty()) {
                co_return make_error_code(std::errc::protocol_error);
            }
            const std::size_t padding = static_cast<unsigned char>(data.front());
            data.remove_prefix(1);
            if (data.size() < padding) {
                co_return make_error_code(std::errc::protocol_error);
            }
            data.remove_suffix(padding);
        }
        const auto it = m_streams.find(frame.stream_id);
        if (it == m_streams.end() && ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id)) {
            co_return make_error_code(std::errc::protocol_error);
        }
        const bool end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        if (it != m_streams.end() && !it->second->finished) {
            auto &state = *it->second;
            // RFC 9113 §8.1: a response starts with HEADERS. Accepting DATA
            // first would surface as a successful status-0 response.
            if (!state.headers_done) {
                fail_stream(state, make_error_code(std::errc::protocol_error));
            } else if (!state.extended_connect && !h2_response_has_body(state.method, state.response.status)) {
                fail_stream(state, make_error_code(std::errc::protocol_error));
            } else if (state.streaming) {
                // Per-stream flow control bounds the queue: credit for data
                // is returned only when the caller consumes it. Connection
                // credit is returned below on arrival so one slow stream
                // cannot stall its siblings.
                state.recv_window -= static_cast<std::int64_t>(payload.size());
                if (state.recv_window < 0) {
                    fail_stream(state, make_error_code(std::errc::protocol_error), h2::H2_FLOW_CONTROL_ERROR);
                } else {
                    const std::size_t padding = payload.size() - data.size();
                    if (padding != 0) {
                        state.recv_window += static_cast<std::int64_t>(padding);
                        enqueue_control(h2::H2FrameType::WindowUpdate, 0, state.id, make_window_increment(padding));
                    }
                    state.last_activity = std::chrono::steady_clock::now();
                    if (!data.empty()) {
                        if (const auto err = h2_body_length_error(state.body_bytes + data.size(), state.content_length,
                                                                  false, state.method, state.response.status)) {
                            fail_stream(state, *err);
                        } else {
                            state.body_bytes += data.size();
                            state.body_queue.emplace_back(data);
                            state.body_ready.set();
                            if (end_stream) {
                                if (const auto tail_err =
                                        h2_body_length_error(state.body_bytes, state.content_length, true, state.method,
                                                             state.response.status)) {
                                    fail_stream(state, *tail_err);
                                } else {
                                    finish_state(state, Error{});
                                }
                            }
                        }
                    } else if (end_stream) {
                        if (const auto err = h2_body_length_error(state.body_bytes, state.content_length, true,
                                                                  state.method, state.response.status)) {
                            fail_stream(state, *err);
                        } else {
                            finish_state(state, Error{});
                        }
                    }
                }
            } else {
                // Buffered responses consume DATA into memory; validate the
                // receive window before returning equivalent credit below.
                state.recv_window -= static_cast<std::int64_t>(payload.size());
                if (state.recv_window < 0) {
                    fail_stream(state, make_error_code(std::errc::protocol_error), h2::H2_FLOW_CONTROL_ERROR);
                } else if (!data.empty()) {
                    state.last_activity = std::chrono::steady_clock::now();
                    if (state.max_body != 0 && state.response.body.size() + data.size() > state.max_body) {
                        fail_stream(state, make_error_code(std::errc::message_size));
                    } else if (const auto err =
                                   h2_body_length_error(state.response.body.size() + data.size(), state.content_length,
                                                        false, state.method, state.response.status)) {
                        fail_stream(state, *err);
                    } else {
                        state.response.body.append(data);
                        state.body_bytes += data.size();
                        if (end_stream) {
                            if (const auto tail_err =
                                    h2_body_length_error(state.response.body.size(), state.content_length, true,
                                                         state.method, state.response.status)) {
                                fail_stream(state, *tail_err);
                            } else {
                                finish_state(state, Error{});
                            }
                        }
                    }
                } else if (end_stream) {
                    if (const auto err = h2_body_length_error(state.response.body.size(), state.content_length, true,
                                                              state.method, state.response.status)) {
                        fail_stream(state, *err);
                    } else {
                        finish_state(state, Error{});
                    }
                }
                if (!state.error) {
                    state.recv_window += static_cast<std::int64_t>(payload.size());
                }
            }
        }
        // Flow control counts the whole DATA payload, padding included. Credit
        // the connection even for a stream we no longer track. Queueing keeps
        // the read loop free while a DATA upload holds the write lock.
        if (!payload.empty()) {
            m_conn_recv_window += static_cast<std::int64_t>(flow_frame);
            enqueue_control(h2::H2FrameType::WindowUpdate, 0, 0, make_window_increment(payload.size()));
            const auto stream_it = m_streams.find(frame.stream_id);
            // A stream failed on this DATA frame is about to be reset; only the
            // connection-level credit is needed (RFC 9113 §6.9). Streaming
            // streams already returned padding credit and return DATA credit
            // when read_body() pops the chunk.
            if (stream_it != m_streams.end() && !stream_it->second->error && !stream_it->second->streaming) {
                enqueue_control(h2::H2FrameType::WindowUpdate, 0, frame.stream_id,
                                make_window_increment(payload.size()));
            }
        }
        co_return Error{};
    }

    Error on_rst_stream(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.length != 4) {
            return make_error_code(std::errc::protocol_error);
        }
        (void)payload;
        const auto it = m_streams.find(frame.stream_id);
        if (it != m_streams.end()) {
            auto &state = *it->second;
            if (state.finished) {
                // RESET after END_STREAM: stop a still-running upload but keep
                // the already-complete response.
                state.reset_after_finish = true;
                state.abort_stop.request_stop();
                state.window.set();
                state.head_ready.set();
            } else {
                finish_state(state, h2_rst_stream_error(payload));
            }
        } else if ((frame.stream_id & 1u) == 0 || frame.stream_id >= m_next_stream_id) {
            return make_error_code(std::errc::protocol_error);
        }
        return Error{};
    }

    Error on_goaway(const h2::H2FrameHeader &frame, std::string_view payload) {
        if (frame.stream_id != 0 || frame.length < 8) {
            return make_error_code(std::errc::protocol_error);
        }
        const std::uint32_t last_stream = h2::read_u32(payload, 0) & 0x7fffffffu;
        m_goaway = true;
        m_goaway_last = last_stream;
        for (auto &[stream_id, state] : m_streams) {
            if (stream_id > last_stream) {
                finish_state(*state, make_error_code(std::errc::connection_reset));
            } else {
                state->window.set(); // wake uploads to re-check eligibility
            }
        }
        m_slot_event.set();
        return Error{};
    }

    static void finish_state(StreamState &state, Error ec) {
        if (state.finished) {
            // A clean END_STREAM may be followed by a local failure (deadline,
            // write error). Record it so the transport can release the stream.
            if (ec && !state.error) {
                state.error = ec;
                if (!state.headers_done) {
                    state.error_before_headers = true;
                }
                state.body_queue.clear();
                state.done.set();
                state.window.set();
                state.head_ready.set();
                state.body_ready.set();
                state.abort_stop.request_stop();
            }
            return;
        }
        state.finished = true;
        state.error = ec;
        if (ec) {
            if (!state.headers_done) {
                state.error_before_headers = true;
            }
            // Deadline/reset errors take precedence over buffered stream data.
            state.body_queue.clear();
        }
        state.done.set();
        // Wake an upload parked on flow control: the stream will never accept
        // more DATA now, so the waiter must observe `finished` instead of
        // sleeping until a WINDOW_UPDATE that will not come.
        state.window.set();
        state.head_ready.set();
        state.body_ready.set();
        // A 2xx early response keeps the upload alive (Go semantics); only an
        // error or a non-2xx early response aborts a waiter on the write lock.
        if (ec || (state.headers_done && state.response.status >= 300)) {
            state.abort_stop.request_stop();
        }
    }

    void fail_all(Error ec) {
        for (auto &entry : m_streams) {
            finish_state(*entry.second, ec);
        }
        m_slot_event.set();    // no stream may remain to wake a parked slot waiter
        m_peer_settings.set(); // extended CONNECT waits observe the failed session too
    }

    void finish_stream(std::uint32_t id) {
        if (m_streams.erase(id) > 0) {
            if (m_active > 0) {
                --m_active;
            }
            m_last_used = std::chrono::steady_clock::now();
            m_slot_event.set();
        }
    }

    static std::string make_window_increment(std::size_t n) {
        std::string payload;
        h2::append_u32(payload, static_cast<std::uint32_t>(n));
        return payload;
    }

    // Acquires the shared write mutex under the operation's absolute deadline
    // and observes session close / stream reset cancellation while waiting.
    using WriteLockGuard = capy::async_mutex::lock_guard;
    capy::task<capy::results<WriteLockGuard>> acquire_write_lock(Deadline absolute, const StreamState *state) {
        const auto parent_stop = co_await capy::this_coro::stop_token;
        std::stop_source combined;
        std::stop_callback cb_parent(parent_stop, [&combined]() noexcept { combined.request_stop(); });
        std::stop_callback cb_session(m_stop.get_token(), [&combined]() noexcept { combined.request_stop(); });
        const std::stop_token state_token = state != nullptr ? state->abort_stop.get_token() : std::stop_token{};
        std::stop_callback cb_state(state_token, [&combined]() noexcept { combined.request_stop(); });
        const auto map_cancel = [this, state]() -> Error {
            if (m_closed) {
                return make_error_code(std::errc::connection_reset);
            }
            if (state != nullptr && state->reset_after_finish) {
                return make_error_code(std::errc::connection_reset);
            }
            if (state != nullptr && state->error) {
                return state->error;
            }
            return make_error_code(std::errc::operation_canceled);
        };
        auto lock_inner = [&]() -> capy::task<capy::results<WriteLockGuard>> {
            if (absolute.has_value()) {
                if (*absolute <= std::chrono::steady_clock::now()) {
                    co_return capy::results<WriteLockGuard>{make_error_code(std::errc::timed_out), WriteLockGuard{}};
                }
                auto [ec, guard] = co_await corosio::timeout(m_write.scoped_lock(), *absolute);
                if (ec == capy::cond::timeout) {
                    co_return capy::results<WriteLockGuard>{make_error_code(std::errc::timed_out), WriteLockGuard{}};
                }
                if (ec) {
                    co_return capy::results<WriteLockGuard>{map_cancel(), WriteLockGuard{}};
                }
                co_return capy::results<WriteLockGuard>{Error{}, std::move(guard)};
            }
            auto [ec, guard] = co_await m_write.scoped_lock();
            if (ec) {
                co_return capy::results<WriteLockGuard>{map_cancel(), WriteLockGuard{}};
            }
            co_return capy::results<WriteLockGuard>{Error{}, std::move(guard)};
        };
        co_return co_await capy::run(combined.get_token())(lock_inner());
    }

    // A co_return does not run the destructors of frame locals; only leaving an
    // inner scope does. The lock guard therefore lives in a nested block, so it
    // unlocks before the coroutine suspends at co_return.
    // A failed or cancelled frame write may have left the frame only partly on
    // the wire. HTTP/2 has no way to resynchronise, so the session dies; it is
    // never handed out again.
    capy::task<Error> send_control(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id, std::string_view payload,
                                   Deadline absolute = {}, const StreamState *state = nullptr) {
        Error ec{};
        {
            IoInflightGuard inflight{this};
            ec = co_await send_control_impl(type, flags, id, payload, absolute, state);
        }
        co_return ec;
    }

    capy::task<Error> send_control_impl(h2::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                        std::string_view payload, Deadline absolute, const StreamState *state) {
        Error lock_ec;
        Error abort_ec;
        Error write_ec;
        bool written = false;
        bool timed_out = false;
        bool started = false;
        {
            auto [ec, guard] = co_await acquire_write_lock(absolute, state);
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(state);
                if (abort_ec) {
                    // The stream was reset or the session closed while this
                    // write waited for the shared mutex; write nothing.
                } else if (expired(absolute)) {
                    timed_out = true;
                } else {
                    started = true;
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    write_ec = co_await write_frame_progress_error(*m_stream, type, flags, id, payload,
                                                                   m_config.write_byte_timeout, absolute, &write_stop);
                    written = !write_ec;
                    if (write_ec == std::errc::timed_out || (!written && expired(absolute))) {
                        timed_out = true;
                    }
                }
            }
        }
        if (lock_ec) {
            // Cancelled while waiting for the write mutex: nothing was written,
            // so the shared session is still healthy. Closing it here would
            // abort every concurrent stream for one request's timeout.
            co_return lock_ec;
        }
        if (abort_ec) {
            co_return abort_ec;
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(state)) {
                co_return post_abort;
            }
        }
        if (timed_out) {
            if (started) {
                close(make_error_code(std::errc::timed_out)); // a half-written frame leaves the session unusable
            }
            co_return make_error_code(std::errc::timed_out);
        }
        if (!written) {
            const Error final_ec = write_ec ? write_ec : make_error_code(std::errc::broken_pipe);
            close(final_ec);
            co_return final_ec;
        }
        co_return Error{};
    }

    // Upload DATA under the request's idle budget, like the one-shot path.
    capy::task<Result<bool>> send_data(std::uint32_t id, bool end_stream, std::string_view payload,
                                       std::chrono::milliseconds idle_timeout, const StreamState &state) {
        Result<bool> result{Error{}, false};
        {
            IoInflightGuard inflight{this};
            result = co_await send_data_impl(id, end_stream, payload, idle_timeout, state);
        }
        co_return result;
    }

    capy::task<Result<bool>> send_data_impl(std::uint32_t id, bool end_stream, std::string_view payload,
                                            std::chrono::milliseconds idle_timeout, const StreamState &state) {
        const std::uint8_t flags = end_stream ? h2::H2_FLAG_END_STREAM : 0;
        if (idle_timeout.count() <= 0) {
            const auto ec = co_await send_control(h2::H2FrameType::Data, flags, id, payload, {}, &state);
            co_return Result<bool>{ec, !ec};
        }
        // Waiting for the shared write mutex is not part of this stream's
        // idle budget: only the actual frame write may time out. Closing on a
        // lock wait would abort every concurrent stream.
        Error lock_ec;
        Error abort_ec;
        Error write_ec;
        bool written = false;
        bool timed_out = false;
        {
            auto [ec, guard] = co_await acquire_write_lock(Deadline{}, &state);
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(&state);
                if (!abort_ec) {
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    auto [tec, wrote] = co_await corosio::timeout(
                        write_frame_result(*m_stream, h2::H2FrameType::Data, flags, id, payload, &write_stop),
                        idle_timeout);
                    if (tec == capy::cond::timeout) {
                        timed_out = true;
                    } else {
                        write_ec = tec;
                        written = wrote;
                    }
                }
            }
        }
        if (lock_ec) {
            co_return Result<bool>{lock_ec, false}; // nothing was written
        }
        if (abort_ec) {
            co_return Result<bool>{abort_ec, false};
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(&state)) {
                co_return Result<bool>{post_abort, false};
            }
        }
        if (timed_out) {
            close(); // a half-written frame leaves the session unusable
            co_return Result<bool>{make_client_error(ClientErrc::body_idle_timeout), false};
        }
        if (write_ec || !written) {
            close();
            co_return Result<bool>{write_ec ? write_ec : make_error_code(std::errc::broken_pipe), false};
        }
        co_return Result<bool>{Error{}, true};
    }

    capy::task<Error> send_header_block(std::uint32_t id, std::string_view block, bool end_stream,
                                        Deadline absolute = {}, const StreamState *state = nullptr) {
        Error ec{};
        {
            IoInflightGuard inflight{this};
            ec = co_await send_header_block_impl(id, block, end_stream, absolute, state);
        }
        co_return ec;
    }

    capy::task<Error> send_header_block_impl(std::uint32_t id, std::string_view block, bool end_stream,
                                             Deadline absolute, const StreamState *state) {
        Error lock_ec;
        Error abort_ec;
        Error write_ec;
        bool written = false;
        bool timed_out = false;
        bool started = false;
        {
            auto [ec, guard] = co_await acquire_write_lock(absolute, state);
            lock_ec = ec;
            if (!ec) {
                abort_ec = write_abort_error(state);
                if (abort_ec) {
                    // Stream reset or session closed while waiting for the
                    // shared mutex; write nothing.
                } else if (expired(absolute)) {
                    timed_out = true;
                } else {
                    started = true;
                    std::stop_source write_stop;
                    std::stop_callback on_close(m_stop.get_token(),
                                                [&write_stop]() noexcept { write_stop.request_stop(); });
                    write_ec = co_await write_header_block_progress_error(
                        *m_stream, block, id, end_stream, m_config.write_byte_timeout, absolute, &write_stop);
                    written = !write_ec;
                    if (write_ec == std::errc::timed_out || (!written && expired(absolute))) {
                        timed_out = true;
                    }
                }
            }
        }
        if (lock_ec) {
            // Same as send_control: no frame bytes reached the wire.
            co_return lock_ec;
        }
        if (abort_ec) {
            co_return abort_ec;
        }
        if (!written) {
            if (const auto post_abort = write_abort_error(state)) {
                co_return post_abort;
            }
        }
        if (timed_out) {
            if (started) {
                close(make_error_code(std::errc::timed_out));
            }
            co_return make_error_code(std::errc::timed_out);
        }
        if (!written) {
            const Error final_ec = write_ec ? write_ec : make_error_code(std::errc::broken_pipe);
            close(final_ec);
            co_return final_ec;
        }
        co_return Error{};
    }

    // Streaming exchanges share this session with buffered requests. The slot
    // wait and request-head write are the only setup work; the stream stays in
    // `m_streams` until the transport releases it so incoming frames can be
    // dispatched to its queue.
    capy::task<Result<std::shared_ptr<StreamState>>>
    open_stream_exchange(Method method, std::string path_query, const Headers &headers, Deadline open_deadline,
                         bool end_stream, std::shared_ptr<detail::ClientObservation> observation = nullptr,
                         std::string_view method_token = {}, std::optional<std::size_t> content_length = std::nullopt,
                         std::string_view connect_protocol = {}, bool te_trailers = false,
                         std::function<capy::task<Error>(int, Headers)> on_informational = {}) {
        auto keep = shared_from_this();
        if (const auto ready_ec = co_await wait_ready()) {
            co_return Result<std::shared_ptr<StreamState>>{ready_ec, {}};
        }
        if (!connect_protocol.empty()) {
            if (!m_peer_settings_received) {
                if (open_deadline.has_value()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= *open_deadline) {
                        co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                    }
                    auto [wait_ec] = co_await corosio::timeout(m_peer_settings.wait(), *open_deadline - now);
                    if (wait_ec == capy::cond::timeout) {
                        co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                    }
                    if (wait_ec) {
                        co_return Result<std::shared_ptr<StreamState>>{wait_ec, {}};
                    }
                } else {
                    auto [wait_ec] = co_await m_peer_settings.wait();
                    if (wait_ec) {
                        co_return Result<std::shared_ptr<StreamState>>{wait_ec, {}};
                    }
                }
            }
            if (m_closed) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
            }
            if (!m_peer_settings_received || !peer_enable_connect_protocol()) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::operation_not_supported), {}};
            }
        }
        if (!usable()) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
        }
        if (open_deadline.has_value() && std::chrono::steady_clock::now() >= *open_deadline) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
        }
        const auto authority = h2_request_authority(headers, m_authority);
        if (!authority.has_value()) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
        }
        if (!connect_protocol.empty() && !is_http_token(connect_protocol)) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
        }
        std::string block;
        h2::hpack_append_literal(block, ":method",
                                 method_token.empty() ? std::string{to_string(method)} : std::string{method_token});
        h2::hpack_append_literal(block, ":path", path_query);
        h2::hpack_append_literal(block, ":scheme", m_scheme);
        h2::hpack_append_literal(block, ":authority", *authority);
        if (!connect_protocol.empty()) {
            h2::hpack_append_literal(block, ":protocol", connect_protocol);
        }
        if (content_length.has_value()) {
            h2::hpack_append_literal(block, field::content_length, std::to_string(*content_length));
        }
        if (te_trailers) {
            h2::hpack_append_literal(block, field::te, "trailers");
        }
        for (const auto &field : headers.fields()) {
            if (is_hop_by_hop_field(field.first) || field.first == field::host ||
                field.first == field::content_length || field.first == field::connection) {
                continue;
            }
            if (!is_http_token(field.first) || contains_invalid_field_value(field.second)) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::invalid_argument), {}};
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }

        for (;;) {
            m_slot_event.clear();
            if (!usable()) {
                co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
            }
            if (m_peer_max_concurrent == kUnlimitedStreams || m_active < m_peer_max_concurrent) {
                break;
            }
            if (open_deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= *open_deadline) {
                    co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                }
                auto [ec] = co_await corosio::timeout(m_slot_event.wait(), *open_deadline - now);
                if (ec == capy::cond::timeout) {
                    co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
                }
                if (ec) {
                    co_return Result<std::shared_ptr<StreamState>>{ec, {}};
                }
            } else {
                auto [ec] = co_await m_slot_event.wait();
                if (ec) {
                    co_return Result<std::shared_ptr<StreamState>>{ec, {}};
                }
            }
        }
        if (m_next_stream_id == 0 || m_next_stream_id > 0x7fffffffu - 2) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::connection_reset), {}};
        }
        if (open_deadline.has_value() && std::chrono::steady_clock::now() >= *open_deadline) {
            co_return Result<std::shared_ptr<StreamState>>{make_error_code(std::errc::timed_out), {}};
        }
        auto state = std::make_shared<StreamState>();
        state->id = m_next_stream_id;
        state->method = method;
        state->extended_connect = !connect_protocol.empty();
        state->streaming = true;
        state->send_window = m_peer_initial_window;
        state->max_body = 0; // streams have no wire cap; ClientStream bounds decoded bytes
        state->response.version = Version::Http2;
        state->observation = observation;
        state->on_informational = std::move(on_informational);
        m_next_stream_id += 2;
        m_streams[state->id] = state;
        ++m_active;
        m_last_used = std::chrono::steady_clock::now();
        // A suspended stream-opening task can be destroyed (dropped task,
        // abandoned chain, exception). Clean the stream slot even then.
        struct Cleanup {
            H2ClientSession *session;
            std::shared_ptr<StreamState> state;
            Error error{make_error_code(std::errc::operation_canceled)};
            bool active = true;
            ~Cleanup() { finish(); }
            void finish() noexcept {
                if (!active) {
                    return;
                }
                active = false;
                session->finish_state(*state, error);
                session->release_stream_state(*state);
            }
        } cleanup{this, state};
        if (const auto ec = co_await send_header_block(state->id, block, end_stream, open_deadline, state.get())) {
            cleanup.error = ec;
            cleanup.finish();
            co_return Result<std::shared_ptr<StreamState>>{ec, {}};
        }
        if (state->error) {
            // A reset/GOAWAY/close raced the HEADERS write.
            const auto ec = state->error;
            cleanup.error = ec;
            cleanup.finish();
            co_return Result<std::shared_ptr<StreamState>>{ec, {}};
        }
        state->headers_sent = true;
        state->request_ended = end_stream;
        cleanup.active = false;
        if (observation) {
            observation->note_wrote_headers();
            if (end_stream) {
                observation->note_wrote_request(Error{});
            }
        }
        co_return Result<std::shared_ptr<StreamState>>{Error{}, std::move(state)};
    }

    void fail_stream(StreamState &state, Error ec, std::uint32_t code = h2::H2_PROTOCOL_ERROR) {
        finish_state(state, ec);
        if (state.headers_sent && !state.reset_queued) {
            queue_stream_reset(state, code);
        }
    }

    void queue_stream_reset(StreamState &state, std::uint32_t code) {
        if (state.reset_queued) {
            return;
        }
        state.reset_queued = true;
        std::string payload;
        h2::append_u32(payload, code);
        enqueue_control(h2::H2FrameType::RstStream, 0, state.id, payload);
    }

    void release_stream_state(StreamState &state) noexcept {
        const auto it = m_streams.find(state.id);
        if (it == m_streams.end() || it->second.get() != &state) {
            return;
        }
        m_streams.erase(it);
        if (m_active > 0) {
            --m_active;
        }
        m_last_used = std::chrono::steady_clock::now();
        m_slot_event.set();
    }

    void stream_consume_credit(StreamState &state, std::size_t n) {
        if (n == 0) {
            return;
        }
        state.recv_window += static_cast<std::int64_t>(n);
        const auto it = m_streams.find(state.id);
        if (!m_closed && it != m_streams.end() && it->second.get() == &state && !state.finished) {
            enqueue_control(h2::H2FrameType::WindowUpdate, 0, state.id, make_window_increment(n));
        }
    }

    capy::task<Error> send_stream_data(StreamState &state, bool end_stream, std::string_view payload,
                                       Deadline absolute = {}) {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (m_goaway && state.id > m_goaway_last) {
            co_return make_error_code(std::errc::connection_reset);
        }
        const std::uint8_t flags = end_stream ? h2::H2_FLAG_END_STREAM : 0;
        co_return co_await send_control(h2::H2FrameType::Data, flags, state.id, payload, absolute, &state);
    }

    capy::task<Error> send_stream_headers(StreamState &state, std::string_view block, Deadline absolute = {}) {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (m_goaway && state.id > m_goaway_last) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await send_header_block(state.id, block, true, absolute, &state);
    }

    // The RESET is written by a session-owned task so it does not inherit a
    // cancelled request's stop token.
    void schedule_reset(std::uint32_t id, std::uint32_t code) {
        auto keep = shared_from_this();
        capy::run_async(m_context.get_executor(), m_stop.get_token())(reset_task(std::move(keep), id, code));
    }

    static capy::task<> reset_task(std::shared_ptr<H2ClientSession> self, std::uint32_t id, std::uint32_t code) {
        (void)co_await self->send_rst_stream(id, code);
    }

    void schedule_cancel_reset(StreamState &state) {
        // A cancelled request must close its stream even when the body was
        // already sent; otherwise the server keeps the stream open (Go's
        // writeRequest sends RST_STREAM(CANCEL) whenever headers went out).
        if (state.headers_sent && !state.finished && !state.reset_after_finish) {
            schedule_reset(state.id, kRstCancel);
        }
    }

    capy::task<Error> send_rst_stream(std::uint32_t id, std::uint32_t code = kRstCancel) {
        std::string payload;
        h2::append_u32(payload, code);
        enqueue_control(h2::H2FrameType::RstStream, 0, id, payload);
        co_return Error{};
    }

    corosio::io_context &m_context;
    std::unique_ptr<ClientByteStream> m_stream;
    ClientConfig m_config;
    std::string m_authority;
    std::string m_scheme;

    h2::HpackDecoder m_decoder;
    capy::async_mutex m_write;
    std::deque<ControlFrame> m_control_frames;
    capy::async_event m_control_ready;
    capy::async_event m_control_space;
    capy::async_event m_ready;
    capy::async_event m_slot_event;

    std::unordered_map<std::uint32_t, std::shared_ptr<StreamState>> m_streams;
    std::string m_read_buffer;
    std::size_t m_read_offset{0};
    std::string m_pending_block;
    std::uint32_t m_pending_stream = 0;
    bool m_header_in_progress = false;
    bool m_pending_end_stream = false;
    std::size_t m_continuation_frames = 0;
    bool m_first_frame_checked = false;

    std::uint32_t m_next_stream_id = 1;
    std::uint32_t m_active = 0;
    // Go uses 100 until the peer's SETTINGS_MAX_CONCURRENT_STREAMS arrives.
    static constexpr std::uint32_t kInitialPeerMaxConcurrent = 100;
    std::uint32_t m_peer_max_concurrent = kInitialPeerMaxConcurrent;
    bool m_peer_enable_connect_protocol = false;
    bool m_peer_settings_received = false;
    capy::async_event m_peer_settings;
    std::int64_t m_peer_initial_window = kDefaultWindow;
    std::uint32_t m_peer_max_frame = h2_default_max_frame_payload;
    std::int64_t m_conn_send_window = kDefaultWindow;
    std::int64_t m_conn_recv_window = kDefaultWindow;

    std::stop_source m_stop;
    std::uint32_t m_loops_running = 0;
    std::uint32_t m_io_inflight = 0;
    bool m_started = false;
    bool m_closed = false;
    bool m_goaway = false;
    std::uint32_t m_goaway_last = 0;
    Error m_start_error;
    std::chrono::steady_clock::time_point m_last_used{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point m_last_frame_received{std::chrono::steady_clock::now()};
    std::optional<std::chrono::steady_clock::time_point> m_ping_sent;
    std::string m_ping_payload;
    std::uint64_t m_ping_nonce = 0;
};

// Streaming transport backed by a shared H2ClientSession. Unlike
// H2StreamTransport (which owns a dedicated connection), this opens one stream
// on the pooled session so open_stream()/open_sse() multiplex with concurrent
// streams to the same origin, mirroring Go's http2 transport.
class H2SessionStreamTransport final : public StreamingTransport,
                                       public std::enable_shared_from_this<H2SessionStreamTransport> {
  public:
    H2SessionStreamTransport(std::shared_ptr<H2ClientSession> session, Method method, std::string path_query,
                             StreamOptions options, ClientConfig config, bool end_stream,
                             std::shared_ptr<ClientObservation> observation = nullptr)
        : m_session(std::move(session)), m_method(method), m_path_query(std::move(path_query)),
          m_options(std::move(options)), m_config(std::move(config)), m_end_stream(end_stream),
          m_observation(std::move(observation)) {}

    ~H2SessionStreamTransport() override { close(); }

    capy::task<Error> start(corosio::io_context &context) {
        auto self = shared_from_this();
        m_request_deadline =
            m_options.deadline.has_value()
                ? m_options.deadline
                : (m_options.request_timeout.count() > 0 ? deadline_after(m_options.request_timeout) : Deadline{});
        auto [ec, state] = co_await m_session->open_stream_exchange(
            m_method, std::move(m_path_query), m_options.headers, m_request_deadline, m_end_stream, m_observation,
            m_options.method_token, m_options.request_has_body ? m_options.request_content_length : std::nullopt,
            m_options.connect_protocol, m_options.te_trailers, m_on_informational);
        if (ec) {
            co_return ec;
        }
        m_state = std::move(state);
        if (m_options.request_has_body && m_options.request_content_length.has_value()) {
            m_request_content_length = m_options.request_content_length;
        }
        if (m_on_informational) {
            m_state->on_informational = m_on_informational;
        }
        m_request_ended = m_end_stream || !m_options.connect_protocol.empty();
        if (m_request_ended) {
            arm_head_deadline();
        }
        if (m_request_deadline.has_value()) {
            const auto left = remaining_budget(m_request_deadline);
            if (left.count() <= 0) {
                const auto err = make_error_code(std::errc::timed_out);
                fail_state(err);
                maybe_release();
                co_return err;
            }
            capy::run_async(context.get_executor(), m_deadline_stop.get_token())(deadline_watch(std::move(self), left));
        }
        co_return Error{};
    }

    void set_informational_handler(InformationalHandler handler) override {
        m_on_informational = std::move(handler);
        if (m_state) {
            m_state->on_informational = m_on_informational;
        }
    }

    void close() noexcept override {
        if (m_closed) {
            return;
        }
        m_closed = true;
        m_deadline_stop.request_stop();
        if (m_session && m_state) {
            const bool prior_error = static_cast<bool>(m_state->error);
            const bool complete = m_state->finished && m_state->request_ended && !m_state->error;
            if (!m_state->finished) {
                m_session->finish_state(*m_state, make_error_code(std::errc::connection_reset));
            }
            if (!complete && !prior_error && !m_state->reset_queued && m_state->headers_sent) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->release_stream_state(*m_state);
        }
    }

    capy::task<Error> write(std::string_view data) override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_state->request_ended) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (m_error) {
            co_return m_error;
        }
        if (m_request_content_length.has_value() && (m_request_written > *m_request_content_length ||
                                                     data.size() > *m_request_content_length - m_request_written)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        std::size_t offset = 0;
        while (offset < data.size()) {
            for (;;) {
                if (m_error) {
                    co_return m_error;
                }
                if (m_state->error) {
                    note_request_write(m_state->error);
                    maybe_release();
                    co_return m_state->error;
                }
                if (m_state->finished) {
                    maybe_release();
                    co_return make_error_code(std::errc::broken_pipe);
                }
                if (m_state->headers_done && m_state->response.status >= 300) {
                    co_return make_error_code(std::errc::broken_pipe);
                }
                if (expired(m_request_deadline)) {
                    const auto err = make_error_code(std::errc::timed_out);
                    fail_state(err);
                    note_request_write(err);
                    maybe_release();
                    co_return err;
                }
                const auto allowed = std::min({m_session->m_conn_send_window, m_state->send_window,
                                               static_cast<std::int64_t>(m_session->m_peer_max_frame)});
                if (allowed > 0) {
                    break;
                }
                m_state->window.clear();
                if (m_state->error) {
                    continue;
                }
                if (m_state->finished) {
                    continue;
                }
                if (m_state->headers_done && m_state->response.status >= 300) {
                    continue;
                }
                auto [ec] = co_await m_state->window.wait();
                if (ec) {
                    fail_state(ec);
                    note_request_write(ec);
                    maybe_release();
                    co_return ec;
                }
            }
            const auto allowed = std::min({m_session->m_conn_send_window, m_state->send_window,
                                           static_cast<std::int64_t>(m_session->m_peer_max_frame)});
            const std::size_t chunk = std::min<std::size_t>(static_cast<std::size_t>(allowed), data.size() - offset);
            m_session->m_conn_send_window -= static_cast<std::int64_t>(chunk);
            m_state->send_window -= static_cast<std::int64_t>(chunk);
            const auto ec =
                co_await m_session->send_stream_data(*m_state, false, data.substr(offset, chunk), m_request_deadline);
            if (ec) {
                m_session->m_conn_send_window += static_cast<std::int64_t>(chunk);
                m_state->send_window += static_cast<std::int64_t>(chunk);
                if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                    m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
                }
                m_session->finish_state(*m_state, ec);
                m_error = ec;
                m_deadline_stop.request_stop();
                note_request_write(ec);
                maybe_release();
                co_return ec;
            }
            if (const auto post = post_write_error()) {
                m_error = post;
                m_deadline_stop.request_stop();
                note_request_write(post);
                maybe_release();
                co_return post;
            }
            offset += chunk;
            m_request_written += chunk;
        }
        co_return Error{};
    }

    capy::task<Error> finish() override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        if (m_state->request_ended) {
            co_return Error{};
        }
        if (m_error) {
            co_return m_error;
        }
        if (m_state->error) {
            note_request_write(m_state->error);
            maybe_release();
            co_return m_state->error;
        }
        if (expired(m_request_deadline)) {
            const auto err = make_error_code(std::errc::timed_out);
            fail_state(err);
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        if (m_request_content_length.has_value() && m_request_written != *m_request_content_length) {
            const auto err = make_error_code(std::errc::message_size);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, err);
            m_error = err;
            m_deadline_stop.request_stop();
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        const auto ec = co_await m_session->send_stream_data(*m_state, true, {}, m_request_deadline);
        if (ec) {
            note_request_write(ec);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, ec);
            m_error = ec;
            m_deadline_stop.request_stop();
            maybe_release();
            co_return ec;
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            m_deadline_stop.request_stop();
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        m_state->request_ended = true;
        m_request_ended = true;
        note_request_write(Error{});
        arm_head_deadline();
        maybe_release();
        co_return Error{};
    }

    capy::task<Error> finish_trailers(Headers fields) override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        if (m_state->request_ended) {
            co_return Error{};
        }
        if (m_error) {
            co_return m_error;
        }
        if (m_state->error) {
            maybe_release();
            co_return m_state->error;
        }
        if (m_request_content_length.has_value() && m_request_written != *m_request_content_length) {
            const auto err = make_error_code(std::errc::message_size);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, err);
            m_error = err;
            m_deadline_stop.request_stop();
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        std::string block;
        for (const auto &field : fields.fields()) {
            if (field.first.empty() || field.first.front() == ':' || !is_http_token(field.first) ||
                is_forbidden_trailer_field(field.first) || contains_invalid_field_value(field.second)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            h2::hpack_append_literal(block, field.first, field.second);
        }
        if (expired(m_request_deadline)) {
            const auto err = make_error_code(std::errc::timed_out);
            fail_state(err);
            note_request_write(err);
            maybe_release();
            co_return err;
        }
        const auto ec = co_await m_session->send_stream_headers(*m_state, block, m_request_deadline);
        if (ec) {
            note_request_write(ec);
            if (m_state->headers_sent && !m_state->reset_queued && !m_state->error) {
                m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
            }
            m_session->finish_state(*m_state, ec);
            m_error = ec;
            m_deadline_stop.request_stop();
            maybe_release();
            co_return ec;
        }
        if (const auto post = post_write_error()) {
            m_error = post;
            m_deadline_stop.request_stop();
            note_request_write(post);
            maybe_release();
            co_return post;
        }
        m_state->request_ended = true;
        m_request_ended = true;
        note_request_write(Error{});
        arm_head_deadline();
        maybe_release();
        co_return Error{};
    }

    capy::task<Error> read_head() override {
        if (m_closed) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (!m_state) {
            co_return make_error_code(std::errc::operation_not_permitted);
        }
        for (;;) {
            // A response head already parsed is delivered even if the body
            // framing fails before the caller reaches read_head(); Go and H1
            // streaming keep the head and report the body error on read.
            if (m_state->headers_done && !m_state->error_before_headers) {
                m_head.status = m_state->response.status;
                m_head.version = Version::Http2;
                m_head.headers = m_state->response.headers;
                co_return Error{};
            }
            // A deadline/reset error wins even if body data were buffered;
            // only a clean finish drains the EOF path.
            if (m_error) {
                maybe_release();
                co_return m_error;
            }
            if (m_state->finished && m_state->error) {
                maybe_release();
                co_return m_state->error;
            }
            if (m_state->finished) {
                maybe_release();
                co_return m_state->error ? m_state->error : make_error_code(std::errc::connection_reset);
            }
            if (m_request_ended && m_head_deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= *m_head_deadline) {
                    const auto err = head_timeout_error();
                    fail_state(err);
                    maybe_release();
                    co_return err;
                }
                m_state->head_ready.clear();
                if (m_state->headers_done || m_state->finished || m_error) {
                    continue;
                }
                auto [ec] = co_await corosio::timeout(m_state->head_ready.wait(), *m_head_deadline - now);
                if (ec == capy::cond::timeout) {
                    const auto err = head_timeout_error();
                    fail_state(err);
                    maybe_release();
                    co_return err;
                }
                if (ec) {
                    fail_state(ec);
                    maybe_release();
                    co_return ec;
                }
            } else {
                m_state->head_ready.clear();
                if (m_state->headers_done || m_state->finished || m_error) {
                    continue;
                }
                auto [ec] = co_await m_state->head_ready.wait();
                if (ec) {
                    fail_state(ec);
                    maybe_release();
                    co_return ec;
                }
            }
        }
    }

    capy::task<Result<ReadResult>> read_body() override {
        if (m_closed) {
            co_return Result<ReadResult>{make_error_code(std::errc::connection_reset), {}};
        }
        if (!m_state) {
            co_return Result<ReadResult>{make_error_code(std::errc::operation_not_permitted), {}};
        }
        for (;;) {
            // A deadline/reset error fails the read before delivering any
            // already-buffered chunks; a clean finish still drains the queue.
            if (m_error) {
                maybe_release();
                co_return Result<ReadResult>{m_error, {}};
            }
            if (m_state->finished && m_state->error) {
                maybe_release();
                co_return Result<ReadResult>{m_state->error, {}};
            }
            if (!m_state->body_queue.empty()) {
                std::string data = std::move(m_state->body_queue.front());
                m_state->body_queue.pop_front();
                m_session->stream_consume_credit(*m_state, data.size());
                maybe_release();
                co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(data))};
            }
            if (m_state->finished) {
                maybe_release();
                co_return Result<ReadResult>{Error{}, ReadResult::end()};
            }
            m_state->body_ready.clear();
            if (!m_state->body_queue.empty() || m_state->finished || m_error) {
                continue;
            }
            auto [ec] = co_await m_state->body_ready.wait();
            if (ec) {
                fail_state(ec);
                maybe_release();
                co_return Result<ReadResult>{ec, {}};
            }
        }
    }

    [[nodiscard]] const StreamHead &head() const override { return m_head; }
    [[nodiscard]] const Headers &trailers() const override { return m_state ? m_state->trailers : m_empty_trailers; }
    [[nodiscard]] bool finished() const override { return m_state && m_state->finished && !m_state->error && !m_error; }

  private:
    static capy::task<void> deadline_watch(std::shared_ptr<H2SessionStreamTransport> self,
                                           std::chrono::milliseconds budget) {
        auto [ec] = co_await corosio::delay(budget);
        if (ec || self->m_closed || !self->m_state || self->m_state->finished) {
            co_return;
        }
        self->fail_state(make_error_code(std::errc::timed_out));
        self->maybe_release();
    }

    void fail_state(Error ec) {
        if (!m_error) {
            m_error = ec;
        }
        m_deadline_stop.request_stop();
        if (m_state && m_session) {
            if (!(m_state->finished && m_state->error)) {
                m_session->finish_state(*m_state, m_error);
                if (m_state->headers_sent && !m_state->reset_queued) {
                    m_session->queue_stream_reset(*m_state, H2ClientSession::kRstCancel);
                }
            }
            m_state->body_queue.clear();
        }
    }

    void note_request_write(Error ec = {}) noexcept {
        if (m_observation && !m_request_noted) {
            m_request_noted = true;
            m_observation->note_wrote_request(ec);
        }
    }

    void maybe_release() noexcept {
        if (!m_session || !m_state || !m_state->finished) {
            return;
        }
        m_deadline_stop.request_stop();
        if (m_state->request_ended || m_state->error) {
            m_session->release_stream_state(*m_state);
        }
    }

    [[nodiscard]] Error post_write_error() const noexcept {
        if (m_closed) {
            return make_error_code(std::errc::connection_reset);
        }
        if (m_state && m_state->reset_after_finish) {
            return make_error_code(std::errc::connection_reset);
        }
        if (m_state && m_state->error) {
            return m_state->error;
        }
        return m_error;
    }

    Error head_timeout_error() const {
        return m_head_deadline_is_response_header_timeout ? make_client_error(ClientErrc::response_head_timeout)
                                                          : make_error_code(std::errc::timed_out);
    }

    void arm_head_deadline() {
        if (!m_state) {
            return;
        }
        const auto budget = stream_head_budget(m_config);
        m_head_deadline = budget.budget.count() > 0 ? deadline_after(budget.budget) : Deadline{};
        m_head_deadline_is_response_header_timeout = budget.budget.count() > 0 && !budget.request_timeout_is_cap;
        m_state->head_ready.set();
    }

    std::shared_ptr<H2ClientSession> m_session;
    std::shared_ptr<H2ClientSession::StreamState> m_state;
    Method m_method = Method::Get;
    std::string m_path_query;
    StreamOptions m_options;
    InformationalHandler m_on_informational;
    ClientConfig m_config;
    bool m_end_stream = false;
    bool m_request_ended = false;
    bool m_request_noted = false;
    std::optional<std::size_t> m_request_content_length;
    std::size_t m_request_written = 0;
    std::shared_ptr<ClientObservation> m_observation;
    bool m_closed = false;
    Error m_error{};
    std::stop_source m_deadline_stop;
    Deadline m_request_deadline;
    Deadline m_head_deadline;
    bool m_head_deadline_is_response_header_timeout = false;
    StreamHead m_head;
    Headers m_empty_trailers;
};

// Dedicated-connection flavour of the streaming transport. It owns one private
// H2ClientSession (never pooled) and delegates the single stream to the same
// H2SessionStreamTransport state machine used by pooled multiplexed streams.
class H2StreamTransport final : public StreamingTransport, public std::enable_shared_from_this<H2StreamTransport> {
  public:
    H2StreamTransport(std::unique_ptr<ClientByteStream> stream, ParsedUrl url, StreamOptions options,
                      ClientConfig config, bool end_stream, std::shared_ptr<ClientObservation> observation = nullptr)
        : m_dedicated_stream(std::move(stream)), m_url(std::move(url)), m_options(std::move(options)),
          m_config(std::move(config)), m_end_stream(end_stream), m_observation(std::move(observation)) {}
    H2StreamTransport(std::unique_ptr<capy::any_stream> stream, ParsedUrl url, StreamOptions options,
                      ClientConfig config, bool end_stream, std::shared_ptr<ClientObservation> observation = nullptr)
        : H2StreamTransport(std::make_unique<ClientByteStream>(std::move(stream)), std::move(url), std::move(options),
                            std::move(config), end_stream, std::move(observation)) {}

    ~H2StreamTransport() override { close(); }

    capy::task<Error> start(corosio::io_context &context) {
        if (!m_dedicated_stream) {
            co_return make_error_code(std::errc::invalid_argument);
        }
        auto session = std::make_shared<H2ClientSession>(context, std::move(m_dedicated_stream), m_config,
                                                         m_url.authority, m_url.scheme);
        m_session = session;
        session->start();
        m_inner = std::make_shared<H2SessionStreamTransport>(session, m_options.method, m_url.path_query, m_options,
                                                             m_config, m_end_stream, m_observation);
        if (m_on_informational) {
            m_inner->set_informational_handler(m_on_informational);
        }
        const auto ec = co_await m_inner->start(context);
        if (ec) {
            close();
        }
        co_return ec;
    }

    void set_informational_handler(InformationalHandler handler) override {
        m_on_informational = std::move(handler);
        if (m_inner) {
            m_inner->set_informational_handler(m_on_informational);
        }
    }

    void close() noexcept override {
        if (m_closed) {
            return;
        }
        m_closed = true;
        if (m_inner) {
            m_inner->close();
        }
        if (m_session) {
            m_session->close();
        }
    }

    capy::task<Error> write(std::string_view data) override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->write(data);
    }

    capy::task<Error> finish() override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->finish();
    }

    capy::task<Error> finish_trailers(Headers fields) override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->finish_trailers(std::move(fields));
    }

    capy::task<Error> read_head() override {
        if (!m_inner) {
            co_return make_error_code(std::errc::connection_reset);
        }
        co_return co_await m_inner->read_head();
    }

    capy::task<Result<ReadResult>> read_body() override {
        if (!m_inner) {
            co_return Result<ReadResult>{make_error_code(std::errc::connection_reset), {}};
        }
        co_return co_await m_inner->read_body();
    }

    [[nodiscard]] const StreamHead &head() const override { return m_inner ? m_inner->head() : m_empty_head; }
    [[nodiscard]] const Headers &trailers() const override { return m_inner ? m_inner->trailers() : m_empty_trailers; }
    [[nodiscard]] bool finished() const override { return m_inner ? m_inner->finished() : false; }

  private:
    std::unique_ptr<ClientByteStream> m_dedicated_stream;
    ParsedUrl m_url;
    StreamOptions m_options;
    InformationalHandler m_on_informational;
    ClientConfig m_config;
    bool m_end_stream = false;
    std::shared_ptr<ClientObservation> m_observation;
    std::shared_ptr<H2ClientSession> m_session;
    std::shared_ptr<H2SessionStreamTransport> m_inner;
    bool m_closed = false;
    StreamHead m_empty_head;
    Headers m_empty_trailers;
};

} // namespace simple_http::detail
