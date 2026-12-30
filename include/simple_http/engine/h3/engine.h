#pragma once

// HTTP/3 server engine (RFC 9114) on nghttp3 over the corosio QUIC transport.
//
// The adapter between three things that do not know about each other:
//
//   * nghttp3 owns the protocol: framing, SETTINGS, GOAWAY, QPACK encode/decode,
//     blocked field sections and request validation. The engine only enforces
//     the rules nghttp3 leaves to the application (decoded field-size bound,
//     CR/LF/NUL in fields, :authority/Host agreement).
//
//   * The engine implements `quic::Protocol`, so the QUIC connection pulls
//     response bytes out of it. There is no write loop here.
//
//   * nghttp3 callbacks arrive synchronously from inside an nghttp3 call, so
//     they record state and post wake-ups; handlers are started from a separate
//     pump coroutine, never from inside a parse.
//
// Per request stream there is one handler coroutine, spawned at END_HEADERS
// (not END_STREAM) so a full-duplex client is not deadlocked. A slow handler
// holds up only its own stream.

#ifdef SIMPLE_HTTP_ENABLE_HTTP3

#include <nghttp3/nghttp3.h>

#include <boost/capy/ex/run_async.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/limits.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/core/version.h"
#include "simple_http/detail/async_queue.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/deadline_queue.h"
#include "simple_http/engine/h3/callbacks.h"
#include "simple_http/engine/h3/settings.h"
#include "simple_http/engine/h3/stream.h"
#include "simple_http/http/body.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/proto/headers.h"
#include "simple_http/quic/connection.h"
#include "simple_http/quic/protocol.h"
#include <boost/capy/ex/async_event.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http::h3 {

using simple_http::detail::Deadline;
using simple_http::detail::deadline_after;
using simple_http::detail::DeadlineQueue;
using simple_http::detail::expired;
using simple_http::detail::operation_deadline;

// HTTP/3 error codes, spelled as nghttp3 spells them.
inline constexpr std::uint64_t kH3InternalError = NGHTTP3_H3_INTERNAL_ERROR;
inline constexpr std::uint64_t kH3ExcessiveLoad = NGHTTP3_H3_EXCESSIVE_LOAD;
inline constexpr std::uint64_t kH3RequestCancelled = NGHTTP3_H3_REQUEST_CANCELLED;
inline constexpr std::uint64_t kH3MessageError = NGHTTP3_H3_MESSAGE_ERROR;
inline constexpr int kStatusTooEarly = 425;

inline bool h3_valid_authority_value(std::string_view value) noexcept {
    return !value.empty() && !contains_invalid_url_byte(value) && !has_leading_or_trailing_ws(value) &&
           value.find_first_of("/@?#") == std::string_view::npos;
}

// Upper bound on stream data held while nghttp3 does not exist yet (0-RTT keys
// installed but the peer's stream credit not applied, or a late registration).
inline constexpr std::size_t kMaxPendingReadBytes = 64 * 1024;

class H3Engine;

// ResponseSink for one HTTP/3 request stream. Holds a weak_ptr to the engine so
// an operation issued after the connection closed fails instead of reaching a
// destroyed nghttp3 connection. Model A: only used on the connection executor.
class H3Sink final : public ResponseSink {
  public:
    using ResponseSink::finish_body;
    using ResponseSink::send_head;

    H3Sink(std::weak_ptr<H3Engine> engine, std::int64_t stream_id, bool head_request, std::stop_token cancelled = {})
        : m_engine(std::move(engine)), m_stream_id(stream_id), m_head_request(head_request),
          m_cancelled(std::move(cancelled)) {}

    capy::task<Error> send_head(int status, Headers headers, std::optional<std::size_t> content_length, bool bodyless,
                                const Headers &trailers) override;
    capy::task<Error> write_body(std::string_view data) override;
    capy::task<Error> finish_body(std::string_view last, Headers trailers) override;

    [[nodiscard]] bool head_request() const noexcept override { return m_head_request; }
    [[nodiscard]] bool keep_alive() const noexcept override;
    void close_after() noexcept override {}
    capy::task<Error> abort() override;
    Error set_read_deadline(Deadline deadline) override;
    Error set_write_deadline(Deadline deadline) override;

  private:
    std::weak_ptr<H3Engine> m_engine;
    std::int64_t m_stream_id;
    bool m_head_request;
    std::stop_token m_cancelled;
};

inline std::string h3_peer_string(const corosio::endpoint &peer) {
    const std::string address = peer.address().to_string();
    const bool v6 = address.find(':') != std::string::npos;
    return (v6 ? "[" + address + "]" : address) + ":" + std::to_string(peer.port());
}

class H3Engine : public std::enable_shared_from_this<H3Engine>, public quic::Protocol, public H3CallbackSink {
    friend class H3Sink;

  public:
    using Stream = H3Stream;
    using StreamPtr = std::shared_ptr<Stream>;

    H3Engine(std::shared_ptr<quic::QuicConnection> connection, H3Limits limits = {},
             std::shared_ptr<ServerObserver> observer = nullptr, std::stop_token server_stop = {})
        : m_conn(std::move(connection)), m_context(m_conn->get_executor()), m_limits(std::move(limits)),
          m_server_observer(std::move(observer)), m_server_stop(std::move(server_stop)) {
        m_peer = h3_peer_string(m_conn->peer().to_corosio());
        m_deadlines = std::make_shared<DeadlineQueue>(m_context);
        m_deadlines->start();
    }

    H3Engine(const H3Engine &) = delete;
    H3Engine &operator=(const H3Engine &) = delete;

    ~H3Engine() override {
        if (m_deadlines) {
            m_deadlines->stop();
        }
        if (m_h3 != nullptr)
            nghttp3_conn_del(m_h3);
    }

    // Serve `connection` until it closes. `done` is invoked once the QUIC
    // connection is finished; the caller uses it to release endpoint bookkeeping.
    void run(Router &router, std::function<void()> done) {
        m_router = &router;
        m_done = std::move(done);
        // Register before driving: events ngtcp2 already reported (keys, stream
        // data) are replayed by set_protocol().
        m_conn->set_protocol(shared_from_this());
        m_conn->run();
        auto self = shared_from_this();
        capy::run_async(m_context.get_executor())(dispatch_loop(self));
        capy::run_async(m_context.get_executor())(finish_loop(std::move(self)));
    }

    [[nodiscard]] bool alive() const noexcept { return m_alive; }

    // --- response operations used by H3Sink (connection executor only) ------

    capy::task<Error> submit_response(std::int64_t stream_id, int status, Headers headers,
                                      std::optional<std::size_t> content_length, bool bodyless) {
        if (!m_alive || h3() == nullptr)
            co_return make_error_code(std::errc::not_connected);
        if (auto ec = check_stream_write_deadline(stream_id))
            co_return ec;
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end() || it->second->out_aborted)
            co_return make_error_code(std::errc::not_connected);
        Stream &stream = *it->second;

        ensure_date(headers);
        if (!headers.contains(field::server))
            headers.add_lower(field::server, std::string{server_product});
        headers.erase(field::content_length);
        // A HEAD response carries no DATA, so content-length would describe a
        // body the peer never receives. The old nghttp3 engine omitted it, and
        // strict clients (aioquic) reject the mismatch.
        if (content_length.has_value() && !stream.is_head)
            headers.add_lower(field::content_length, std::to_string(*content_length));

        // §4.2: fields that describe the connection are not the peer's to
        // receive. nghttp3 rejects them inbound; outbound it would encode them.
        std::vector<nghttp3_nv> nva;
        nva.reserve(headers.size() + 2);
        std::string status_text = std::to_string(status);
        nva.push_back(make_nv(":status", status_text));
        for (const auto &[name, value] : headers.fields()) {
            if (is_connection_specific_field(name) || (is_hop_by_hop_field(name) && name != field::proxy_authenticate))
                continue;
            if (contains_ctl(name) || contains_invalid_field_value(value) || has_leading_or_trailing_ws(value) ||
                !is_http_token(name))
                continue;
            nva.push_back(make_nv(name, value));
        }
        if (!headers.contains(field::alt_svc) && !m_limits.alt_svc_value().empty())
            nva.push_back(make_nv(field::alt_svc, m_limits.alt_svc_value()));

        // A reader supplied at submit time is asked for the body later; not
        // supplying one is itself the end-of-stream signal. That is why a
        // bodyless response passes null (nghttp3 puts END_STREAM on HEADERS).
        nghttp3_data_reader reader{};
        const nghttp3_data_reader *reader_ptr = nullptr;
        if (!bodyless) {
            reader.read_data = &H3Engine::read_data_trampoline;
            reader_ptr = &reader;
        }

        if (nghttp3_conn_submit_response(m_h3, stream_id, nva.data(), nva.size(), reader_ptr) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3: submit_response failed (stream={})", stream_id);
            reset_stream(stream_id, kH3InternalError);
            co_return make_error_code(std::errc::io_error);
        }
        stream.end_stream_sent = bodyless;
        if (bodyless) {
            stream.out_eof = true;
            arm_ack_progress_timer(stream_id, stream);
        }
        m_conn->flush();
        co_return Error{};
    }

    capy::task<Error> write_response_body(std::int64_t stream_id, std::string_view data, bool last) {
        // Backpressure: park while this stream's enqueued-but-unacknowledged
        // bytes are over the high mark. `out_bytes` includes data nghttp3 has
        // not pulled because the peer's window is full, which is the backlog
        // that can actually grow.
        for (;;) {
            if (!m_alive || h3() == nullptr)
                co_return make_error_code(std::errc::not_connected);
            if (auto ec = check_stream_write_deadline(stream_id))
                co_return ec;
            auto it = m_streams.find(stream_id);
            if (it == m_streams.end())
                co_return make_error_code(std::errc::not_connected);
            // The wait below can be cancelled by a timeout whose continuation
            // is posted to the executor; the read loop may erase this stream
            // before that continuation runs. Own it across the suspension.
            StreamPtr held = it->second;
            Stream &stream = *held;
            if (stream.out_aborted)
                co_return make_error_code(std::errc::operation_canceled);
            if (stream.out_bytes <= kOutHighWatermark)
                break;
            stream.out_space.clear();
            const Deadline deadline =
                operation_deadline(stream.write_deadline, m_limits.effective_write_byte_timeout());
            if (!deadline.has_value()) {
                auto [ec] = co_await stream.out_space.wait();
                if (ec)
                    co_return make_error_code(std::errc::operation_canceled);
            } else {
                auto [ec] = co_await corosio::timeout(stream.out_space.wait(), *deadline);
                if (ec == capy::cond::timeout) {
                    stream.write_timed_out = true;
                    reset_stream(stream_id, kH3InternalError, CancelReason::WriteTimeout);
                    co_return make_error_code(std::errc::timed_out);
                }
                if (ec)
                    co_return make_error_code(std::errc::operation_canceled);
            }
        }

        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            co_return make_error_code(std::errc::not_connected);
        Stream &stream = *it->second;
        if (stream.out_aborted)
            co_return make_error_code(std::errc::operation_canceled);
        // A bodyless response (HEAD/204/304) already ended with its HEADERS;
        // Response::send still calls finish_body({}) afterwards.
        if (stream.end_stream_sent)
            co_return Error{};

        stream.out_bytes += data.size();
        stream.out_q.emplace_back(data);
        if (last) {
            stream.out_eof = true;
            // The response is complete; later write-timeout checks have
            // nothing left to reset, but unacknowledged bytes still need a
            // progress bound.
            cancel_stream_write_timer(stream);
            arm_ack_progress_timer(stream_id, stream);
        }
        // nghttp3 stopped asking for this stream when it found nothing ready;
        // enqueueing is what resumes it.
        (void)nghttp3_conn_resume_stream(m_h3, stream_id);
        m_conn->flush();
        co_return Error{};
    }

    capy::task<Error> submit_trailers(std::int64_t stream_id, Headers trailers) {
        if (!m_alive || h3() == nullptr) {
            co_return make_error_code(std::errc::not_connected);
        }
        if (auto ec = check_stream_write_deadline(stream_id)) {
            co_return ec;
        }
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end() || it->second->out_aborted) {
            co_return make_error_code(std::errc::operation_canceled);
        }
        Stream &stream = *it->second;
        if (stream.end_stream_sent) {
            co_return make_error_code(std::errc::invalid_argument);
        }

        std::vector<nghttp3_nv> nva;
        nva.reserve(trailers.size());
        for (const auto &[name, value] : trailers.fields()) {
            if (is_forbidden_trailer_field(name) || is_connection_specific_field(name) || is_hop_by_hop_field(name)) {
                continue;
            }
            if (contains_ctl(name) || contains_invalid_field_value(value) || has_leading_or_trailing_ws(value) ||
                !is_http_token(name)) {
                continue;
            }
            nva.push_back(make_nv(name, value));
        }

        if (nghttp3_conn_submit_trailers(m_h3, stream_id, nva.data(), nva.size()) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3: submit_trailers failed (stream={})", stream_id);
            reset_stream(stream_id, kH3InternalError);
            co_return make_error_code(std::errc::io_error);
        }
        stream.trailers_pending = true;
        stream.out_eof = true;
        arm_ack_progress_timer(stream_id, stream);
        stream.end_stream_sent = true;
        (void)nghttp3_conn_resume_stream(m_h3, stream_id);
        m_conn->flush();
        co_return Error{};
    }

    // --- quic::Protocol: write side ----------------------------------------

    quic::StreamData next_stream_data() noexcept override {
        quic::StreamData out;
        if (h3() == nullptr)
            return out;

        std::int64_t stream_id = -1;
        int fin = 0;
        std::array<nghttp3_vec, 8> vec{};
        const nghttp3_ssize count = nghttp3_conn_writev_stream(m_h3, &stream_id, &fin, vec.data(), vec.size());
        if (count < 0) {
            m_h3_dead = true;
            out.error = nghttp3_err_infer_quic_app_error_code(static_cast<int>(count));
            return out;
        }
        // A zero count with a stream id is "0 length data + FIN", which must
        // still be handed to QUIC; only a negative stream id means idle.
        if (stream_id < 0)
            return out;

        m_vec_count = std::min<std::size_t>(static_cast<std::size_t>(count), m_vec.size());
        for (std::size_t i = 0; i < m_vec_count; ++i)
            m_vec[i] = quic::ByteVec{vec[i].base, vec[i].len};
        out.stream_id = stream_id;
        out.fin = fin;
        out.vec = span<const quic::ByteVec>{m_vec.data(), m_vec_count};
        return out;
    }

    void on_stream_data_written(std::int64_t stream_id, std::size_t datalen) noexcept override {
        // Zero is meaningful: it is how a FIN-only stream is advanced.
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            it->second->out_space.set();
            it->second->wire_written += datalen;
        }
        if (h3() != nullptr)
            (void)nghttp3_conn_add_write_offset(m_h3, stream_id, datalen);
    }

    void on_stream_blocked(std::int64_t stream_id) noexcept override {
        // Must be told for every stream, including the control and QPACK uni
        // streams that are not in m_streams, or the write loop re-offers the
        // same bytes forever.
        if (h3() != nullptr)
            (void)nghttp3_conn_block_stream(m_h3, stream_id);
    }

    void on_stream_shut_wr(std::int64_t stream_id) noexcept override {
        if (h3() != nullptr)
            nghttp3_conn_shutdown_stream_write(m_h3, stream_id);
    }

    // --- quic::Protocol: read side and events ------------------------------

    void on_stream_data(std::uint32_t flags, std::int64_t stream_id, span<const std::uint8_t> data) noexcept override {
        if ((flags & quic::kStreamData0Rtt) != 0) {
            // The request was sent as early data, whatever the current handshake
            // state is when this slice is finally processed.
            if (auto stream = ensure_stream(stream_id))
                stream->used_zero_rtt = true;
        }
        // Once bytes are queued for replay, new arrivals must join the queue:
        // nghttp3 was created inside an ngtcp2 callback and pending data is
        // only drained later by dispatch_loop, so passing new data straight
        // through would deliver stream bytes out of order.
        if (h3() == nullptr || !m_pending_reads.empty()) {
            if (m_h3_dead)
                return;
            if (m_pending_read_bytes + data.size() > kMaxPendingReadBytes) {
                SIMPLE_HTTP_ERROR_LOG("h3: too much stream data before nghttp3 was ready");
                m_alive = false;
                m_conn->close(kH3ExcessiveLoad, "http3: pending read overflow");
                return;
            }
            std::vector<std::uint8_t> copy(data.begin(), data.end());
            m_pending_read_bytes += copy.size();
            m_pending_reads.push_back(PendingRead{flags, stream_id, std::move(copy)});
            return;
        }

        const bool fin = (flags & quic::kStreamDataFin) != 0;
        const nghttp3_ssize nconsumed =
            nghttp3_conn_read_stream2(m_h3, stream_id, data.data(), data.size(), fin ? 1 : 0, m_conn->now());
        if (nconsumed < 0) {
            m_h3_dead = true;
            const std::uint64_t code = nghttp3_err_infer_quic_app_error_code(static_cast<int>(nconsumed));
            SIMPLE_HTTP_ERROR_LOG("h3: read_stream2 failed: {} (stream={})",
                                  nghttp3_strerror(static_cast<int>(nconsumed)), stream_id);
            m_conn->close(m_oversize_stream == stream_id ? kH3ExcessiveLoad : code, "http3");
            return;
        }
        // Framing bytes are consumed by nghttp3. DATA payload is credited later,
        // as the handler reads it (see on_body_consumed).
        m_conn->extend_stream_offset(stream_id, static_cast<std::uint64_t>(nconsumed));
        m_conn->extend_connection_offset(static_cast<std::uint64_t>(nconsumed));

        // Resets requested by a field callback are applied after the parse
        // returns: nghttp3 must not be re-entered from inside its own callback.
        if (!m_rejected_streams.empty()) {
            auto rejected = std::move(m_rejected_streams);
            m_rejected_streams.clear();
            for (std::int64_t id : rejected) {
                if (auto it = m_streams.find(id); it != m_streams.end())
                    reset_stream(id, it->second->reject_code);
            }
        }
        if (!m_zero_rtt_rejections.empty()) {
            auto rejected = std::move(m_zero_rtt_rejections);
            m_zero_rtt_rejections.clear();
            for (std::int64_t id : rejected) {
                capy::run_async(m_context.get_executor())(reject_zero_rtt_stream(shared_from_this(), id));
            }
        }
    }

    void on_acked_stream_data(std::int64_t stream_id, std::uint64_t datalen) noexcept override {
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            stream.wire_acked += datalen;
            if (stream.out_eof) {
                if (stream.wire_written != 0 && stream.wire_acked >= stream.wire_written) {
                    cancel_ack_progress_timer(stream);
                } else {
                    arm_ack_progress_timer(stream_id, stream);
                }
            }
        }
        if (h3() != nullptr)
            (void)nghttp3_conn_add_ack_offset(m_h3, stream_id, datalen);
    }

    void on_stream_close(std::int64_t stream_id, std::optional<std::uint64_t> rx_error,
                         std::optional<std::uint64_t> tx_error) noexcept override {
        if (h3() != nullptr) {
            const std::uint64_t code = rx_error.value_or(tx_error.value_or(0));
            const int rv = nghttp3_conn_close_stream(m_h3, stream_id, code);
            if (rv == NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM) {
                // RFC 9114 §6.2.1: closing a control/QPACK stream is a
                // connection error, not something to ignore.
                SIMPLE_HTTP_ERROR_LOG("h3: critical stream closed by peer (stream={})", stream_id);
                m_h3_dead = true;
                m_conn->close(NGHTTP3_H3_CLOSED_CRITICAL_STREAM, "http3: critical stream closed");
            } else if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
                SIMPLE_HTTP_ERROR_LOG("h3: close_stream failed: {} (stream={})", nghttp3_strerror(rv), stream_id);
            }
        }
        erase_stream(stream_id);
    }

    void on_stream_reset(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            stream.out_aborted = true;
            stream.reset = true; // a queued stream must not be dispatched
            stream.cancel_reason = CancelReason::PeerReset;
            cancel_active_request(stream, CancelReason::PeerReset);
            drop_queued(stream_id);
            if (stream.body)
                stream.body->fail(make_error_code(std::errc::connection_reset));
            stream.out_space.set();
        }
        // Our write half must be shut too, or the QUIC stream never reaches the
        // closed state and the MAX_STREAMS quota leaks.
        m_conn->shutdown_stream_write(stream_id, app_error_code);
        if (h3() != nullptr)
            (void)nghttp3_conn_shutdown_stream_read(m_h3, stream_id);
    }

    void on_stream_stop_sending(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            stream.out_aborted = true;
            if (!stream.dispatched) {
                drop_queued(stream_id);
                reset_stream(stream_id, app_error_code, CancelReason::PeerReset);
                return;
            }
            stream.cancel_reason = CancelReason::PeerReset;
            stream.read_stopped = true;
            cancel_active_request(stream, CancelReason::PeerReset);
            if (stream.body) {
                stream.body->fail(make_error_code(std::errc::operation_canceled));
                stream.body->clear();
            }
            stream.paused_frames.clear();
            stream.out_space.set();
        }
        if (h3() != nullptr) {
            (void)nghttp3_conn_shutdown_stream_write(m_h3, stream_id);
            (void)nghttp3_conn_shutdown_stream_read(m_h3, stream_id);
        }
        m_conn->shutdown_stream_read(stream_id, kH3RequestCancelled);
        m_conn->shutdown_stream_write(stream_id, app_error_code);
    }

    void on_extend_max_stream_data(std::int64_t stream_id, std::uint64_t /*max_data*/) noexcept override {
        if (h3() != nullptr)
            (void)nghttp3_conn_unblock_stream(m_h3, stream_id);
    }

    void on_extend_max_remote_streams_bidi(std::uint64_t max_streams) noexcept override {
        if (h3() != nullptr)
            nghttp3_conn_set_max_client_streams_bidi(m_h3, max_streams);
    }

    void on_tx_keys_ready() noexcept override { (void)ensure_h3(false); }

    void on_zero_rtt_keys_ready() noexcept override { (void)ensure_h3(true); }

    void on_connection_closed() noexcept override {
        m_alive = false;
        const CancelReason reason =
            m_server_stop.stop_requested() ? CancelReason::ServerShutdown : CancelReason::ClientDisconnected;
        for (auto &[id, stream] : m_streams) {
            stream->out_aborted = true;
            stream->cancel_reason = reason;
            cancel_active_request(*stream, reason);
            if (stream->body)
                stream->body->fail(make_error_code(std::errc::connection_reset));
            stream->out_space.set();
        }
        m_dispatch_queue.clear();
        m_dispatch_wake.set();
    }

    // Cancel the active handler's public Request token without re-entering the
    // transport cancel action (the caller is already handling transport state).
    static void cancel_active_request(Stream &stream, CancelReason reason) noexcept {
        if (stream.active_request == nullptr) {
            return;
        }
        stream.active_request->clear_cancel_handler();
        stream.active_request->cancel(reason);
    }

    // --- h3::H3CallbackSink -------------------------------------------------

    bool on_headers_begin(std::int64_t stream_id) noexcept override {
        if (m_h3 == nullptr)
            return false;
        if (auto stream = ensure_stream(stream_id))
            stream->decoded_field_bytes = 0;
        // The one limit nghttp3 declines to enforce. A false return is a
        // connection error, which is what nghttp3's own SETTINGS check does too;
        // keeping this check reports H3_EXCESSIVE_LOAD rather than INTERNAL_ERROR.
        if (m_limits.max_header_bytes != 0 &&
            nghttp3_conn_get_frame_payload_left2(m_h3, stream_id) > m_limits.max_header_bytes) {
            m_oversize_stream = stream_id;
            return false;
        }
        return true;
    }

    bool on_trailers_begin(std::int64_t stream_id) noexcept override {
        auto it = m_streams.find(stream_id);
        if (m_h3 == nullptr || it == m_streams.end())
            return false;
        // A trailer section is its own field section: reset the decoded-list
        // budget so it cannot inherit (or bypass) the initial header budget.
        it->second->decoded_field_bytes = 0;
        if (m_limits.max_header_bytes != 0 &&
            nghttp3_conn_get_frame_payload_left2(m_h3, stream_id) > m_limits.max_header_bytes) {
            m_oversize_stream = stream_id;
            return false;
        }
        return true;
    }

    void on_trailer(std::int64_t stream_id, std::int32_t /*token*/, std::string_view name,
                    std::string_view value) noexcept override {
        // Request trailers are not surfaced, but the section is still an HTTP
        // field section; apply the same field rules so a malformed trailer is
        // rejected rather than kept on a connection that might forward it.
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.headers_rejected)
            return;
        if (!account_decoded_field(stream, name, value)) {
            reject_stream(stream_id, stream, kH3ExcessiveLoad);
            return;
        }
        if (contains_ctl(name) || contains_ctl(value) || has_leading_or_trailing_ws(value) || !is_http_token(name)) {
            reject_stream(stream_id, stream, kH3MessageError);
            return;
        }
        for (char c : name) {
            if (c >= 'A' && c <= 'Z') {
                reject_stream(stream_id, stream, kH3MessageError);
                return;
            }
        }
        if (is_forbidden_trailer_field(name) || is_connection_specific_field(name)) {
            reject_stream(stream_id, stream, kH3MessageError);
            return;
        }
    }

    void on_header(std::int64_t stream_id, std::int32_t /*token*/, std::string_view name,
                   std::string_view value) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.headers_rejected)
            return;

        // Bound the decoded list, not just the compressed block: QPACK dynamic
        // references let a small block expand into a large name/value list.
        if (!account_decoded_field(stream, name, value)) {
            if (!stream.headers_done)
                reject_stream(stream_id, stream, kH3ExcessiveLoad);
            return;
        }

        // §4.2 forbids CR, LF and NUL in a field; HTTP/3 has no folding, so they
        // survive decoding. §8.2.1 also rejects leading/trailing SP/HTAB.
        if (contains_ctl(name) || contains_ctl(value) || has_leading_or_trailing_ws(value)) {
            reject_stream(stream_id, stream, kH3MessageError);
            return;
        }

        if (!name.empty() && name.front() == ':') {
            if (name == ":method") {
                if (!is_http_token(value)) {
                    reject_stream(stream_id, stream, kH3MessageError);
                    return;
                }
                stream.method_token = std::string{value};
                stream.method = method_from_string(value);
                stream.is_head = stream.method == Method::Head;
            } else if (name == ":path") {
                if (!valid_pseudo_path(value)) {
                    reject_stream(stream_id, stream, kH3MessageError);
                    return;
                }
                stream.target = std::string{value};
            } else if (name == ":scheme") {
                if (!valid_scheme(value)) {
                    reject_stream(stream_id, stream, kH3MessageError);
                    return;
                }
                stream.scheme = std::string{value};
            } else if (name == ":authority") {
                if (!h3_valid_authority_value(value)) {
                    reject_stream(stream_id, stream, kH3MessageError);
                    return;
                }
                stream.seen_authority = true;
                stream.authority = std::string{value};
            }
            return;
        }
        // §4.2: regular field names are lowercase tokens (the same rules the
        // h2 engine enforces). add_lower() would hide an uppercase name.
        if (!is_http_token(name)) {
            reject_stream(stream_id, stream, kH3MessageError);
            return;
        }
        for (char c : name) {
            if (c >= 'A' && c <= 'Z') {
                reject_stream(stream_id, stream, kH3MessageError);
                return;
            }
        }
        stream.headers.add_lower(std::string{name}, std::string{value});
    }

    void on_headers_end(std::int64_t stream_id, bool fin) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.headers_done)
            return; // trailers, which this layer does not surface
        stream.headers_done = true;
        if (stream.headers_rejected)
            return;
        if (!finish_request(stream)) {
            reject_stream(stream_id, stream, kH3MessageError);
            return;
        }
        // RFC 9001 §9.2 / RFC 8470: 0-RTT is only for safe, idempotent
        // requests. Reject any other early request with 425 Too Early instead
        // of replaying it into the router (the application's handler never
        // runs).
        if (stream.used_zero_rtt && stream.method != Method::Get && stream.method != Method::Head) {
            stream.headers_rejected = true;
            m_zero_rtt_rejections.push_back(stream_id);
            return;
        }
        // Per-stream deadlines start when the request head is complete, like
        // Go's HTTP/2 processHeaders path.
        arm_stream_deadlines(stream_id, stream);
        if (fin) {
            stream.request_complete = true;
            if (stream.body)
                stream.body->finish();
        }
        // Dispatch at the head, not at END_STREAM: a full-duplex "stream-one"
        // client keeps its request body open for the life of the session, so
        // waiting here would deadlock it.
        spawn_handler(stream_id);
    }

    void on_data(std::int64_t stream_id, span<const std::uint8_t> data) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            // The stream is already gone; the datagram still consumed the
            // connection-level window, so return its credit.
            m_conn->extend_connection_offset(data.size());
            return;
        }
        Stream &stream = *it->second;
        if (stream.reset || stream.out_aborted || stream.headers_rejected) {
            // The stream is going away or was rejected; do not park bytes
            // nobody will read, but return the credit.
            m_conn->extend_stream_offset(stream_id, data.size());
            m_conn->extend_connection_offset(data.size());
            return;
        }

        stream.body_received += data.size();
        if (m_limits.max_body_bytes != 0 && stream.body_received > m_limits.max_body_bytes) {
            SIMPLE_HTTP_ERROR_LOG("h3: request body exceeds max_body_bytes (stream={}, limit={})", stream_id,
                                  m_limits.max_body_bytes);
            // These bytes are not handed to anyone; return their connection
            // credit before the stream goes away.
            m_conn->extend_connection_offset(data.size());
            stream.body_consumed += data.size();
            reset_stream(stream_id, kH3ExcessiveLoad);
            return;
        }

        if (stream.paused_frames.size() >= kMaxPausedBodyFrames) {
            m_conn->extend_connection_offset(data.size());
            stream.body_consumed += data.size();
            stream.paused_frames.clear();
            reset_stream(stream_id, kH3ExcessiveLoad);
            return;
        }
        std::string chunk{reinterpret_cast<const char *>(data.data()), data.size()};
        if (stream.body == nullptr || !stream.paused_frames.empty() || !stream.body->has_space()) {
            stream.paused_frames.push_back(std::move(chunk));
        } else {
            (void)stream.body->try_push(std::move(chunk));
        }
    }

    void on_end_stream(std::int64_t stream_id) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.headers_rejected)
            return;
        stream.request_complete = true;
        if (stream.body == nullptr)
            return;
        if (stream.paused_frames.empty())
            stream.body->finish();
        else
            stream.finish_pending = true; // drained by drain_paused()
        spawn_handler(stream_id);
    }

    void on_stream_closed(std::int64_t stream_id, std::uint64_t /*app_error_code*/) noexcept override {
        erase_stream(stream_id);
    }

    void on_acked(std::int64_t stream_id, std::uint64_t datalen) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        stream.out_ack += datalen;
        // Release only acknowledged bytes: QUIC retransmits from this memory.
        while (!stream.out_q.empty() && stream.out_base + stream.out_q.front().size() <= stream.out_ack) {
            stream.out_base += stream.out_q.front().size();
            stream.out_bytes -= stream.out_q.front().size();
            stream.out_q.pop_front();
        }
        if (stream.out_bytes <= kOutLowWatermark)
            stream.out_space.set();
        if (stream.out_eof) {
            if (stream.wire_written != 0 && stream.wire_acked >= stream.wire_written) {
                cancel_ack_progress_timer(stream);
            } else {
                // Every ACK is progress; restart the no-progress budget.
                arm_ack_progress_timer(stream_id, stream);
            }
        }
    }

    void on_stop_sending(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        // nghttp3 asking us to send STOP_SENDING: stop reading the request and
        // wake a handler parked on response backpressure.
        m_conn->shutdown_stream_read(stream_id, app_error_code);
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            stream.out_aborted = true;
            if (!stream.dispatched) {
                drop_queued(stream_id);
                reset_stream(stream_id, app_error_code);
                return;
            }
            stream.read_stopped = true;
            if (stream.body) {
                stream.body->fail(make_error_code(std::errc::operation_canceled));
                stream.body->clear();
            }
            stream.paused_frames.clear();
            stream.out_space.set();
        }
    }

    void on_reset_stream(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        // The peer reset the stream: shut the write half and unblock a handler
        // parked on either the request body or response backpressure.
        m_conn->shutdown_stream_write(stream_id, app_error_code);
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            stream.out_aborted = true;
            stream.reset = true;
            stream.cancel_reason = CancelReason::PeerReset;
            cancel_active_request(stream, CancelReason::PeerReset);
            drop_queued(stream_id);
            if (stream.body)
                stream.body->fail(make_error_code(std::errc::connection_reset));
            stream.out_space.set();
        }
    }

    void on_deferred_consume(std::int64_t stream_id, std::size_t nconsumed) noexcept override {
        m_conn->extend_stream_offset(stream_id, nconsumed);
        m_conn->extend_connection_offset(nconsumed);
    }

    void on_peer_settings(const nghttp3_proto_settings & /*settings*/) noexcept override {}

    void on_shutdown(std::int64_t /*push_id*/) noexcept override {}

    nghttp3_ssize read_response_data(std::int64_t stream_id, nghttp3_vec *vec, std::size_t veccnt,
                                     std::uint32_t *flags) noexcept override {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            *flags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        Stream &stream = *it->second;

        // Fill from the queue past what has already been handed over. The bytes
        // are not removed: nghttp3 keeps the pointers until acknowledged.
        std::size_t filled = 0;
        std::size_t total = 0;
        std::uint64_t offset = stream.out_base;
        for (const std::string &chunk : stream.out_q) {
            if (filled >= veccnt || total >= kMaxBodyPerRead)
                break;
            const std::uint64_t chunk_end = offset + chunk.size();
            if (chunk_end <= stream.out_write) {
                offset = chunk_end;
                continue; // wholly handed over already
            }
            const std::size_t skip =
                stream.out_write > offset ? static_cast<std::size_t>(stream.out_write - offset) : 0;
            vec[filled].base = reinterpret_cast<std::uint8_t *>(const_cast<char *>(chunk.data())) + skip;
            vec[filled].len = chunk.size() - skip;
            total += vec[filled].len;
            ++filled;
            offset = chunk_end;
        }

        if (filled == 0) {
            if (stream.out_eof) {
                *flags |= NGHTTP3_DATA_FLAG_EOF;
                if (stream.trailers_pending)
                    *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
                return 0;
            }
            // More body is coming but none is here yet: zero vectors without EOF
            // trips an assertion inside nghttp3.
            return NGHTTP3_ERR_WOULDBLOCK;
        }
        if (stream.out_eof && stream.out_write + total >= stream.out_end()) {
            *flags |= NGHTTP3_DATA_FLAG_EOF;
            if (stream.trailers_pending)
                *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
        }
        stream.out_write += total;
        return static_cast<nghttp3_ssize>(filled);
    }

  private:
    struct PendingRead {
        std::uint32_t flags{0};
        std::int64_t stream_id{-1};
        std::vector<std::uint8_t> data;
    };

    // The nghttp3 connection, or null once it has reported a connection-level
    // error (after which only nghttp3_conn_del may be called).
    [[nodiscard]] nghttp3_conn *h3() const noexcept { return m_h3_dead ? nullptr : m_h3; }

    static nghttp3_ssize read_data_trampoline(nghttp3_conn *, std::int64_t stream_id, nghttp3_vec *vec,
                                              std::size_t veccnt, std::uint32_t *flags, void *conn_user_data, void *) {
        return static_cast<H3CallbackSink *>(conn_user_data)->read_response_data(stream_id, vec, veccnt, flags);
    }

    static nghttp3_nv make_nv(std::string_view name, std::string_view value) {
        nghttp3_nv nv{};
        nv.name = reinterpret_cast<const std::uint8_t *>(name.data());
        nv.value = reinterpret_cast<const std::uint8_t *>(value.data());
        nv.namelen = name.size();
        nv.valuelen = value.size();
        nv.flags = NGHTTP3_NV_FLAG_NONE;
        return nv;
    }

    bool ensure_h3(bool early) noexcept {
        if (h3() != nullptr)
            return true;
        if (m_h3_dead)
            return false;

        // Control + the two QPACK halves. In the early path the peer may not
        // have applied its transport parameters yet: wait for 1-RTT instead of
        // killing the connection.
        if (m_conn->streams_uni_left() < 3) {
            if (!early) {
                SIMPLE_HTTP_ERROR_LOG("h3: peer allows fewer than 3 unidirectional streams");
                m_alive = false;
                m_conn->close(kH3InternalError, "http3: no stream credit");
            }
            return false;
        }

        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        const Settings advertised = make_settings(m_limits);
        settings.max_field_section_size = advertised.max_field_section_size;
        settings.qpack_max_dtable_capacity = advertised.qpack_max_dtable_capacity;
        settings.qpack_blocked_streams = advertised.qpack_blocked_streams;
        // The encoder stays static-table-only (the previous engine's behaviour).
        settings.qpack_encoder_max_dtable_capacity = 0;

        // The user data is the sink subobject, not `this`: the trampolines cast
        // it to H3CallbackSink*, so it must already be adjusted.
        if (nghttp3_conn_server_new(&m_h3, &h3_callbacks(), &settings, nghttp3_mem_default(),
                                    static_cast<H3CallbackSink *>(this)) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3: nghttp3_conn_server_new failed");
            m_alive = false;
            m_conn->close(kH3InternalError, "http3: init");
            return false;
        }
        nghttp3_conn_set_max_client_streams_bidi(m_h3, m_conn->local_max_streams_bidi());

        const std::optional<std::int64_t> control = m_conn->open_uni_stream();
        if (!control || nghttp3_conn_bind_control_stream(m_h3, *control) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3: could not open the control stream");
            m_alive = false;
            m_conn->close(kH3InternalError, "http3: control stream");
            return false;
        }
        const std::optional<std::int64_t> qpack_enc = m_conn->open_uni_stream();
        const std::optional<std::int64_t> qpack_dec = m_conn->open_uni_stream();
        if (!qpack_enc || !qpack_dec || nghttp3_conn_bind_qpack_streams(m_h3, *qpack_enc, *qpack_dec) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3: could not open the QPACK streams");
            m_alive = false;
            m_conn->close(kH3InternalError, "http3: qpack streams");
            return false;
        }
        m_conn->flush();
        // Data that arrived before nghttp3 existed is drained by the pump, off
        // the ngtcp2 callback stack that may be running this.
        if (!m_pending_reads.empty())
            m_dispatch_wake.set();
        return true;
    }

    void drain_pending_reads() {
        if (h3() == nullptr || m_pending_reads.empty())
            return;
        std::deque<PendingRead> pending = std::move(m_pending_reads);
        m_pending_reads.clear();
        m_pending_read_bytes = 0;
        for (const PendingRead &read : pending)
            on_stream_data(read.flags, read.stream_id, span<const std::uint8_t>{read.data.data(), read.data.size()});
    }

    StreamPtr ensure_stream(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it != m_streams.end())
            return it->second;
        auto stream = std::make_shared<Stream>();
        stream->body = std::make_shared<ByteQueue>(kBodyQueueFrames);
        // Credit inbound request-body bytes back as the handler consumes them;
        // without this the connection receive window is spent exactly once.
        std::weak_ptr<H3Engine> weak = weak_from_this();
        stream->body->set_on_consumed([weak, stream_id](std::size_t n) {
            if (auto engine = weak.lock())
                engine->on_body_consumed(stream_id, n);
        });
        stream->body->set_on_space([weak, stream_id] {
            if (auto engine = weak.lock())
                engine->drain_paused(stream_id);
        });
        auto [inserted, _] = m_streams.emplace(stream_id, stream);
        return inserted->second;
    }

    // Apply the rules that are about the request rather than the protocol —
    // nghttp3 has already enforced the protocol ones.
    [[nodiscard]] bool finish_request(Stream &stream) noexcept {
        const bool authority_scheme = iequals_ci(stream.scheme, "http") || iequals_ci(stream.scheme, "https");
        if (stream.headers.count(field::host) > 1)
            return false;
        const auto host_value = stream.headers.get(field::host);
        const bool has_host = host_value.has_value();
        if (has_host && !h3_valid_authority_value(*host_value))
            return false;
        if (authority_scheme) {
            if (stream.authority.empty() && !has_host)
                return false;
            if (stream.seen_authority && stream.authority.empty())
                return false;
            if (has_host && host_value->empty())
                return false;
            if (stream.seen_authority && has_host && !iequals_ci(*host_value, stream.authority))
                return false;
        }
        // :authority is HTTP/3's Host; without this every request reaches
        // handlers host-less. Applied after the fields so a real Host wins.
        if (!stream.authority.empty() && !has_host)
            stream.headers.add_lower(field::host, std::move(stream.authority));
        return true;
    }

    [[nodiscard]] bool account_decoded_field(Stream &stream, std::string_view name, std::string_view value) noexcept {
        constexpr std::size_t kFieldOverhead = 32;
        const std::size_t limit = m_limits.max_header_bytes;
        if (limit == 0) {
            return true; // 0 means no extra limit, matching H1/H3 client paths
        }
        const std::size_t field_cost = name.size() + value.size() + kFieldOverhead;
        if (stream.decoded_field_bytes > limit || field_cost > limit - stream.decoded_field_bytes) {
            return false;
        }
        stream.decoded_field_bytes += field_cost;
        return true;
    }

    void reject_stream(std::int64_t stream_id, Stream &stream, std::uint64_t code) noexcept {
        if (stream.headers_rejected)
            return;
        stream.headers_rejected = true;
        stream.reject_code = code;
        m_rejected_streams.push_back(stream_id);
    }

    static capy::task<> reject_zero_rtt_stream(std::shared_ptr<H3Engine> self, std::int64_t stream_id) {
        if (!self->m_alive || self->h3() == nullptr)
            co_return;
        if (const auto ec = co_await self->submit_response(stream_id, kStatusTooEarly, Headers{}, std::nullopt,
                                                           /*bodyless=*/true)) {
            (void)ec;
            co_return;
        }
        // We already answered; stop waiting for the rest of the uploaded body.
        self->m_conn->shutdown_stream_read(stream_id, kH3RequestCancelled);
        self->m_conn->flush();
        co_return;
    }

    void spawn_handler(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.dispatched || stream.queued || stream.reset || stream.headers_rejected)
            return;

        // Rapid Reset (CVE-2023-44487) bound, as in the h2 engine: cap running
        // handlers and queue the excess; a queue past its own bound is excessive
        // load.
        const std::size_t handler_limit = m_limits.max_concurrent_streams;
        if (handler_limit != 0 && m_active_handlers >= handler_limit &&
            m_dispatch_queue.size() >= m_limits.effective_max_queued_streams()) {
            SIMPLE_HTTP_ERROR_LOG("h3: dispatch queue full ({} handlers, {} queued); refusing stream {}",
                                  m_active_handlers, m_dispatch_queue.size(), stream_id);
            reset_stream(stream_id, kH3ExcessiveLoad);
            return;
        }

        stream.queued = true;
        m_dispatch_queue.push_back(stream_id);
        m_dispatch_wake.set();
    }

    void pump_dispatch() {
        while (!m_dispatch_queue.empty()) {
            const std::size_t handler_limit = m_limits.max_concurrent_streams;
            if (handler_limit != 0 && m_active_handlers >= handler_limit)
                break;
            const std::int64_t stream_id = m_dispatch_queue.front();
            m_dispatch_queue.pop_front();
            auto it = m_streams.find(stream_id);
            if (it == m_streams.end())
                continue;
            Stream &stream = *it->second;
            stream.queued = false;
            if (stream.dispatched || stream.reset || stream.headers_rejected)
                continue;
            stream.dispatched = true;
            ++m_active_handlers;
            auto self = shared_from_this();
            capy::run_async(m_context.get_executor())(run_handler(std::move(self), stream_id));
        }
    }

    static capy::task<> run_handler(std::shared_ptr<H3Engine> self, std::int64_t stream_id);

    void handler_finished(std::int64_t stream_id) {
        if (m_active_handlers > 0)
            --m_active_handlers;
        if (auto it = m_streams.find(stream_id); it != m_streams.end()) {
            Stream &stream = *it->second;
            // The handler is the only reader of the request body. Return the
            // delivered-but-unread bytes now; waiting for the stream to close
            // leaves later requests blocked once the connection window is spent.
            release_unread_body(stream);
            stream.handler_done = true;
            if (stream.body) {
                stream.body->clear();
            }
            stream.paused_frames.clear();
            if (!stream.request_complete && !stream.read_stopped) {
                stream.read_stopped = true;
                m_conn->shutdown_stream_read(stream_id, kH3RequestCancelled);
            }
            // No response was ever ended: nobody will write it either.
            if (!stream.end_stream_sent && !stream.out_eof)
                reset_stream(stream_id, kH3InternalError);
        }
        m_dispatch_wake.set();
    }

    void arm_stream_deadlines(std::int64_t stream_id, Stream &stream) {
        stream.read_deadline = deadline_after(m_limits.effective_read_timeout());
        if (stream.body) {
            stream.body->set_read_deadline(stream.read_deadline);
        }
        stream.write_deadline = deadline_after(m_limits.effective_write_timeout());
        schedule_stream_write_timer(stream_id, stream);
    }

    void schedule_stream_write_timer(std::int64_t stream_id, Stream &stream) {
        if (!stream.write_deadline || !m_deadlines) {
            return;
        }
        std::weak_ptr<H3Engine> weak = weak_from_this();
        stream.write_timer = m_deadlines->schedule(*stream.write_deadline, [weak, stream_id] {
            if (auto self = weak.lock()) {
                self->on_stream_write_timeout(stream_id);
            }
        });
    }

    void cancel_stream_write_timer(Stream &stream) {
        if (m_deadlines && stream.write_timer != 0) {
            m_deadlines->cancel(stream.write_timer);
            stream.write_timer = 0;
        }
    }

    // After the response reaches nghttp3, the only remaining progress signal is
    // peer ACKs. Bound the wait so write_byte_timeout also covers small bodies
    // that never hit the backpressure watermark.
    void arm_ack_progress_timer(std::int64_t stream_id, Stream &stream) {
        if (!m_deadlines || m_limits.effective_write_byte_timeout().count() <= 0) {
            return;
        }
        if (!stream.out_eof) {
            return;
        }
        if (stream.wire_written != 0 && stream.wire_acked >= stream.wire_written) {
            return;
        }
        cancel_ack_progress_timer(stream);
        const Deadline deadline = deadline_after(m_limits.effective_write_byte_timeout());
        if (!deadline.has_value()) {
            return;
        }
        std::weak_ptr<H3Engine> weak = weak_from_this();
        stream.ack_timer = m_deadlines->schedule(*deadline, [weak, stream_id] {
            if (auto self = weak.lock()) {
                self->on_ack_progress_timeout(stream_id);
            }
        });
    }

    void cancel_ack_progress_timer(Stream &stream) {
        if (m_deadlines && stream.ack_timer != 0) {
            m_deadlines->cancel(stream.ack_timer);
            stream.ack_timer = 0;
        }
    }

    void on_ack_progress_timeout(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            return;
        }
        Stream &stream = *it->second;
        stream.ack_timer = 0;
        if (stream.reset || !stream.out_eof) {
            return;
        }
        if (stream.wire_written != 0 && stream.wire_acked >= stream.wire_written) {
            return;
        }
        SIMPLE_HTTP_ERROR_LOG("h3: no ACK progress, closing connection (stream={}, unacked={})", stream_id,
                              stream.wire_written > stream.wire_acked ? stream.wire_written - stream.wire_acked
                                                                      : stream.out_bytes);
        stream.write_timed_out = true;
        // A post-FIN stream reset cannot be expressed on the wire, and a peer
        // that is not acknowledging data has effectively lost the connection.
        m_conn->close(kH3InternalError, "no ACK progress");
    }

    void on_stream_write_timeout(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end() || it->second->reset) {
            return;
        }
        it->second->write_timer = 0;
        if (it->second->end_stream_sent || it->second->out_eof) {
            // The response already reached nghttp3; it cannot be reset, but
            // unacknowledged stream bytes remain bounded by the ACK timer.
            if (it->second->wire_written == 0 || it->second->wire_acked < it->second->wire_written) {
                arm_ack_progress_timer(stream_id, *it->second);
            }
            return;
        }
        it->second->write_timed_out = true;
        reset_stream(stream_id, kH3InternalError, CancelReason::WriteTimeout);
    }

    Error check_stream_write_deadline(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::not_connected);
        }
        if (it->second->write_timed_out) {
            return make_error_code(std::errc::timed_out);
        }
        if (it->second->out_aborted) {
            return make_error_code(std::errc::operation_canceled);
        }
        if (it->second->end_stream_sent || it->second->out_eof) {
            return Error{};
        }
        if (expired(it->second->write_deadline)) {
            it->second->write_timed_out = true;
            reset_stream(stream_id, kH3InternalError, CancelReason::WriteTimeout);
            return make_error_code(std::errc::timed_out);
        }
        return Error{};
    }

    Error set_stream_read_deadline(std::int64_t stream_id, Deadline deadline) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::not_connected);
        }
        it->second->read_deadline = deadline;
        if (it->second->body) {
            it->second->body->set_read_deadline(deadline);
        }
        return Error{};
    }

    Error set_stream_write_deadline(std::int64_t stream_id, Deadline deadline) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end()) {
            return make_error_code(std::errc::not_connected);
        }
        cancel_stream_write_timer(*it->second);
        Stream &stream = *it->second;
        stream.write_deadline = deadline;
        // SetWriteDeadline only governs future I/O; a response that already
        // reached nghttp3 must not be reset retroactively.
        if (stream.reset || stream.end_stream_sent || stream.out_eof) {
            return Error{};
        }
        if (expired(deadline)) {
            stream.write_timed_out = true;
            reset_stream(stream_id, kH3InternalError, CancelReason::WriteTimeout);
            return Error{};
        }
        schedule_stream_write_timer(stream_id, stream);
        return Error{};
    }

    void reset_stream(std::int64_t stream_id, std::uint64_t app_error_code,
                      CancelReason reason = CancelReason::PeerReset) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.reset || stream.end_stream_sent || stream.out_eof)
            return;
        stream.end_stream_sent = true;
        stream.reset = true;
        stream.cancel_reason = reason;
        stream.out_aborted = true;
        drop_queued(stream_id);
        if (stream.active_request != nullptr && !stream.active_request->transport_cancelled()) {
            cancel_active_request(stream, reason);
        }
        cancel_stream_write_timer(stream);
        cancel_ack_progress_timer(stream);
        // A locally generated reset must wake a handler parked in Body::read()
        // or on outbound backpressure, exactly like cancel_stream() and the
        // peer-initiated paths do.
        if (stream.body) {
            stream.body->fail(make_error_code(std::errc::operation_canceled));
            stream.body->clear();
        }
        stream.paused_frames.clear();
        stream.out_space.set();
        m_conn->reset_stream(stream_id, app_error_code);
    }

    // Local cancellation of one request stream: surface operation_canceled to
    // the handler's body reads, wake a writer parked on backpressure and reset
    // the stream. Other streams and the connection are unaffected.
    void cancel_stream(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        // A response that already ended must not be reset.
        if (stream.reset || stream.end_stream_sent || stream.out_eof)
            return;
        stream.cancel_reason = stream.active_request != nullptr && stream.active_request->transport_cancelled()
                                   ? stream.active_request->transport_cancel_reason()
                                   : CancelReason::HandlerAbort;
        if (stream.body)
            stream.body->fail(make_error_code(std::errc::operation_canceled));
        drop_queued(stream_id);
        stream.out_space.set();
        reset_stream(stream_id, kH3RequestCancelled, stream.cancel_reason);
    }

    void drop_queued(std::int64_t stream_id) {
        auto &q = m_dispatch_queue;
        q.erase(std::remove(q.begin(), q.end(), stream_id), q.end());
        if (auto it = m_streams.find(stream_id); it != m_streams.end())
            it->second->queued = false;
    }

    // Runs on the connection executor from ByteQueue's consume callback.
    void on_body_consumed(std::int64_t stream_id, std::size_t n) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.body_credit_closed)
            return;
        stream.body_consumed += n;
        m_conn->extend_stream_offset(stream_id, static_cast<std::uint64_t>(n));
        m_conn->extend_connection_offset(static_cast<std::uint64_t>(n));
        drain_paused(stream_id);
    }

    void drain_paused(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        Stream &stream = *it->second;
        if (stream.body == nullptr)
            return;
        while (!stream.paused_frames.empty() && stream.body->has_space()) {
            std::string frame = std::move(stream.paused_frames.front());
            stream.paused_frames.pop_front();
            if (!stream.body->try_push(std::move(frame))) {
                stream.paused_frames.push_front(std::move(frame));
                break;
            }
        }
        if (stream.paused_frames.empty() && stream.finish_pending) {
            stream.finish_pending = false;
            stream.body->finish();
        }
    }

    void release_unread_body(Stream &stream) noexcept {
        if (stream.body_credit_closed)
            return;
        stream.body_credit_closed = true;
        if (stream.body_received > stream.body_consumed) {
            m_conn->extend_connection_offset(stream.body_received - stream.body_consumed);
            stream.body_consumed = stream.body_received;
        }
    }

    void erase_stream(std::int64_t stream_id) {
        auto it = m_streams.find(stream_id);
        if (it == m_streams.end())
            return;
        drop_queued(stream_id);
        StreamPtr stream = std::move(it->second);
        // A normal completion closes the QUIC stream while the handler may
        // still be finishing its own work; only an explicitly reset stream
        // represents cancellation. Connection teardown cancels in
        // on_connection_closed() before this runs.
        if (stream->reset) {
            cancel_active_request(*stream, stream->cancel_reason);
        }
        cancel_stream_write_timer(*stream);
        cancel_ack_progress_timer(*stream);
        m_streams.erase(it);
        release_unread_body(*stream);
        stream->out_aborted = true;
        stream->out_space.set();
        if (stream->handler_done) {
            if (stream->body) {
                stream->body->clear();
            }
            stream->paused_frames.clear();
        }
        // `finish_pending` means END_STREAM arrived while DATA frames were still
        // parked: failing the queue is what unblocks a parked reader.
        if (stream->body && (!stream->request_complete || stream->finish_pending))
            stream->body->fail(make_error_code(std::errc::connection_reset));
    }

    static capy::task<> dispatch_loop(std::shared_ptr<H3Engine> self) {
        for (;;) {
            if (!self->m_alive)
                co_return;
            self->m_dispatch_wake.clear();
            self->drain_pending_reads();
            self->pump_dispatch();
            if (!self->m_alive)
                co_return;
            auto [ec] = co_await self->m_dispatch_wake.wait();
            if (ec)
                co_return;
        }
    }

    static capy::task<> finish_loop(std::shared_ptr<H3Engine> self) {
        co_await self->m_conn->await_closed();
        if (self->m_done) {
            auto done = std::move(self->m_done);
            done();
        }
    }

    std::shared_ptr<quic::QuicConnection> m_conn;
    corosio::io_context &m_context;
    H3Limits m_limits;
    std::shared_ptr<DeadlineQueue> m_deadlines;
    Router *m_router{nullptr};
    std::shared_ptr<ServerObserver> m_server_observer;
    std::stop_token m_server_stop;
    std::string m_peer;
    std::function<void()> m_done;

    nghttp3_conn *m_h3{nullptr};
    bool m_h3_dead{false};
    std::unordered_map<std::int64_t, StreamPtr> m_streams;

    std::size_t m_active_handlers{0};
    std::deque<std::int64_t> m_dispatch_queue;
    // Latched wake-up for the dispatch pump. Set from nghttp3/ngtcp2 callbacks
    // so that no handler ever starts inside a parse.
    capy::async_event m_dispatch_wake;

    std::vector<std::int64_t> m_rejected_streams;
    std::deque<PendingRead> m_pending_reads;
    // 0-RTT requests rejected with 425 Too Early (processed off the nghttp3
    // callback stack).
    std::vector<std::int64_t> m_zero_rtt_rejections;
    std::size_t m_pending_read_bytes{0};
    std::int64_t m_oversize_stream{-1};

    // Scratch for next_stream_data; the descriptors are copied but the bytes
    // stay in each stream's out_q.
    std::array<quic::ByteVec, 8> m_vec{};
    std::size_t m_vec_count{0};

    bool m_alive{true};
};

// --- H3Sink ----------------------------------------------------------------

inline capy::task<Error> H3Sink::send_head(int status, Headers headers, std::optional<std::size_t> content_length,
                                           bool bodyless, const Headers &trailers) {
    (void)trailers;
    if (m_cancelled.stop_requested()) {
        co_return make_error_code(std::errc::operation_canceled);
    }
    auto engine = m_engine.lock();
    if (!engine)
        co_return make_error_code(std::errc::not_connected);
    co_return co_await engine->submit_response(m_stream_id, status, std::move(headers), content_length, bodyless);
}

inline capy::task<Error> H3Sink::write_body(std::string_view data) {
    if (m_cancelled.stop_requested()) {
        co_return make_error_code(std::errc::operation_canceled);
    }
    auto engine = m_engine.lock();
    if (!engine)
        co_return make_error_code(std::errc::not_connected);
    co_return co_await engine->write_response_body(m_stream_id, data, /*last=*/false);
}

inline capy::task<Error> H3Sink::finish_body(std::string_view last, Headers trailers) {
    if (m_cancelled.stop_requested()) {
        co_return make_error_code(std::errc::operation_canceled);
    }
    auto engine = m_engine.lock();
    if (!engine)
        co_return make_error_code(std::errc::not_connected);
    if (trailers.empty()) {
        co_return co_await engine->write_response_body(m_stream_id, last, /*last=*/true);
    }
    if (!last.empty()) {
        if (auto ec = co_await engine->write_response_body(m_stream_id, last, /*last=*/false)) {
            co_return ec;
        }
    }
    co_return co_await engine->submit_trailers(m_stream_id, std::move(trailers));
}

inline bool H3Sink::keep_alive() const noexcept {
    auto engine = m_engine.lock();
    return engine && engine->alive();
}

inline capy::task<Error> H3Sink::abort() {
    if (auto engine = m_engine.lock()) {
        engine->cancel_stream(m_stream_id);
    }
    co_return Error{};
}

inline Error H3Sink::set_read_deadline(Deadline deadline) {
    auto engine = m_engine.lock();
    if (!engine) {
        return make_error_code(std::errc::not_connected);
    }
    return engine->set_stream_read_deadline(m_stream_id, deadline);
}

inline Error H3Sink::set_write_deadline(Deadline deadline) {
    auto engine = m_engine.lock();
    if (!engine) {
        return make_error_code(std::errc::not_connected);
    }
    return engine->set_stream_write_deadline(m_stream_id, deadline);
}

// --- handler coroutine -----------------------------------------------------

inline capy::task<> H3Engine::run_handler(std::shared_ptr<H3Engine> self, std::int64_t stream_id) {
    auto it = self->m_streams.find(stream_id);
    if (it == self->m_streams.end()) {
        self->handler_finished(stream_id);
        co_return;
    }
    StreamPtr stream = it->second;
    if (stream->reset || stream->headers_rejected) {
        self->handler_finished(stream_id);
        co_return;
    }

    auto queue = stream->body;
    Body body([queue]() -> capy::task<Result<ReadResult>> { co_return co_await queue->pop(); });
    Request request(stream->method, std::move(stream->method_token), Version::Http3, std::move(stream->target),
                    std::move(stream->headers), std::move(body), h3_peer_string(self->m_conn->peer().to_corosio()),
                    /*keep_alive=*/true, /*secure=*/true, &self->m_context, self->m_router->state_ptr());
    if (self->m_server_observer) {
        request.set_server_observer_override(self->m_server_observer);
    }
    // ngtcp2 sets the 0-RTT flag when stream data is delivered before the
    // handshake completes, not when the packet was originally sent. A 0-RTT
    // request whose first packet was lost and retransmitted in 1-RTT can
    // therefore report false; true always means "delivered early" and is the
    // conservative signal. See AGENTS.md §10.
    request.set_used_zero_rtt(stream->used_zero_rtt);
    request.set_body_known_empty(stream->request_complete && stream->body_received == 0);
    std::weak_ptr<H3Engine> weak_self = self;
    request.set_cancel_handler([weak_self, stream_id] {
        if (auto engine = weak_self.lock())
            engine->cancel_stream(stream_id);
    });
    H3Sink sink(self, stream_id, stream->is_head, request.transport_stop_token());
    Response response(sink, stream->is_head);
    ::simple_http::detail::ServerObservationFinishGuard observation_guard{request, response};
    struct ActiveRequestGuard {
        Stream *stream;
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
        co_await self->m_router->dispatch(request, response);
    } catch (const std::exception &e) {
        threw = true;
        SIMPLE_HTTP_ERROR_LOG("h3 handler(stream={}) threw: {}", stream_id, e.what());
    } catch (...) {
        threw = true;
        SIMPLE_HTTP_ERROR_LOG("h3 handler(stream={}) threw unknown exception", stream_id);
    }

    if (!request.transport_cancelled()) {
        if (!response.started()) {
            response.clear_bad_status();
            response.status(status::internal_server_error);
            (void)co_await response.send("internal server error\n");
        } else if (threw && !response.finished()) {
            // A handler exception is not a peer reset and the handler has
            // already unwound; detach it before the local reset so the
            // observer result is not misclassified as cancelled.
            active_request_guard.clear();
            self->reset_stream(stream_id, kH3InternalError);
        }
    }
    // A cancel whose transport action is still queued must be applied here so
    // the stream resets with REQUEST_CANCELLED, not INTERNAL_ERROR.
    if (request.transport_cancelled()) {
        self->cancel_stream(stream_id);
    }
    request.clear_cancel_handler();
    active_request_guard.clear();
    // Handler scope ended: background work observing the public token is
    // canceled; the observer result ignores HandlerDone as a normal abort.
    request.finish_handler_context();
    self->handler_finished(stream_id);
}

} // namespace simple_http::h3

#endif // SIMPLE_HTTP_ENABLE_HTTP3
