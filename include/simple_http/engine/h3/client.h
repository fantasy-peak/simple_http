#pragma once

// HTTP/3 client for the coroutine backend: one QUIC connection per exchange,
// buffered request and response. nghttp3 owns framing/QPACK; ngtcp2 owns QUIC.
//
// Requests are limited to an up-front body and a buffered response. 0-RTT early
// data is supported when the caller opts in and a ticket is cached; there is no
// request trailers, no proxies and no connection reuse.

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)

#include <nghttp3/nghttp3.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/client/errors.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/ip.h"
#include "simple_http/core/openssl_init.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/engine/h3/callbacks.h"
#include "simple_http/proto/headers.h"
#include "simple_http/quic/connection.h"
#include "simple_http/quic/datagram.h"
#include "simple_http/quic/tls.h"
#include "simple_http/quic/udp.h"
#include <boost/capy/cond.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ip_address.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/ipv6_address.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http::h3 {

struct H3Request {
    Method method{Method::Get};
    std::string method_token;
    std::string path_query{"/"};
    std::string authority;
    Headers headers;
    std::string body;
};

// A TLS 1.3 session ticket together with the server's remembered QUIC
// transport parameters. ngtcp2 refuses to open an early stream without the
// parameters, and OpenSSL needs the session to build the 0-RTT keys.
struct SessionEntry {
    std::shared_ptr<SSL_SESSION> session;
    std::vector<std::uint8_t> transport_params;
    std::chrono::steady_clock::time_point expires{};
};

// Per-Client cache of resumption state, keyed by origin. Entries are
// single-use: take() removes the entry, so a failed dial loses it rather than
// replaying a ticket whose server state may have moved on.
class SessionCache {
  public:
    static constexpr std::size_t max_entries = 64;

    void put(std::string key, SessionEntry entry) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            if (it->second.expires <= now) {
                it = m_entries.erase(it);
            } else {
                ++it;
            }
        }
        if (entry.expires <= now) {
            return;
        }
        const auto existing = m_entries.find(key);
        if (existing == m_entries.end() && m_entries.size() >= max_entries) {
            auto victim = m_entries.begin();
            for (auto it = std::next(m_entries.begin()); it != m_entries.end(); ++it) {
                if (it->second.expires < victim->second.expires) {
                    victim = it;
                }
            }
            m_entries.erase(victim);
        }
        m_entries.insert_or_assign(std::move(key), std::move(entry));
    }

    std::optional<SessionEntry> take(const std::string &key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_entries.find(key);
        if (it == m_entries.end()) {
            return std::nullopt;
        }
        SessionEntry entry = std::move(it->second);
        m_entries.erase(it);
        if (entry.expires <= std::chrono::steady_clock::now()) {
            return std::nullopt;
        }
        return entry;
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_entries.size();
    }

  private:
    mutable std::mutex m_mutex;
    std::unordered_map<std::string, SessionEntry> m_entries;
};

struct H3ClientConfig {
    bool verify_peer{true};
    std::string ca_file;
    std::string certificate_chain_file;
    std::string private_key_file;
    std::size_t max_header_bytes{64 * 1024};
    std::size_t max_body_bytes{64 * 1024 * 1024}; // 0 = unlimited
    std::uint32_t max_udp_payload_size{1200};
    ResolveFn resolve;
    // Resumption state. A null cache makes the exchange stateless (no ticket is
    // remembered and none is offered); `session_key` is the origin.
    std::shared_ptr<SessionCache> session_cache;
    std::string session_key;
    // Offer the cached ticket as 0-RTT early data (GET/HEAD only).
    bool allow_zero_rtt{false};
    // Total exchange deadline (ClientConfig::request_timeout); 0 disables.
    std::chrono::milliseconds timeout{0};
    // Response-header budget (starts after the QUIC handshake); 0 disables.
    std::chrono::milliseconds head_timeout{0};
    // Per-gap body idle budget after the head; 0 disables.
    std::chrono::milliseconds idle_timeout{0};
    // QUIC handshake/connect budget; 0 disables.
    std::chrono::milliseconds connect_timeout{0};
    std::chrono::milliseconds tls_handshake_timeout{0};
    // Optional client trace phases (client-trace callbacks on the executor).
    std::function<void(std::string_view phase, bool reused, Error error)> trace_phase;
};

struct H3Response {
    int status{0};
    Headers headers;
    std::string body;
    // True when the request was sent as 0-RTT and the server accepted it.
    bool used_zero_rtt{false};
};

namespace detail {

// RFC 9114 §4.2: response field names are tokens and MUST be lowercase.
inline bool h3_valid_response_field_name(std::string_view name) { return is_lowercase_http_token(name); }

// RFC 9000 §16 varint maximum; nghttp3's owns default is also 2^62-1.
inline std::uint64_t h3_max_field_section_size(std::size_t max_header_bytes) noexcept {
    constexpr std::uint64_t kMaxVarint = (std::uint64_t{1} << 62) - 1;
    if (max_header_bytes == 0) {
        return kMaxVarint;
    }
    return std::min<std::uint64_t>(max_header_bytes, kMaxVarint);
}

inline bool h3_valid_authority(std::string_view value) noexcept {
    return !value.empty() && !contains_invalid_url_byte(value) && !has_leading_or_trailing_ws(value) &&
           value.find_first_of("/@?#") == std::string_view::npos;
}

// Host override rule shared by H2/H3: at most one Host field, an empty value
// falls back to the URL authority, malformed values reject the request.
inline std::optional<std::string> h3_request_authority(const Headers &headers, std::string_view fallback) {
    if (headers.count(field::host) > 1) {
        return std::nullopt;
    }
    const auto host = headers.get(field::host);
    if (!host.has_value() || host->empty()) {
        return std::string{fallback};
    }
    if (!h3_valid_authority(*host)) {
        return std::nullopt;
    }
    return std::string{*host};
}

// nghttp3 shutdown callback: every client stream with id >= shutdown_id is
// guaranteed unprocessed; the graceful notice sentinel is not a stream cutoff.
inline bool h3_shutdown_excludes_stream(std::int64_t shutdown_id, bool /*is_client*/, std::int64_t stream_id) noexcept {
    if (shutdown_id == NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID) {
        return false;
    }
    return stream_id >= shutdown_id;
}

// One exchange: the QUIC connection, the nghttp3 client connection and the
// response state. Everything runs on the client's single-threaded io_context.
class Exchange final : public quic::Protocol, public H3CallbackSink, public std::enable_shared_from_this<Exchange> {
  public:
    Exchange(corosio::io_context &context, H3ClientConfig config, H3Request request)
        : m_context(context), m_config(std::move(config)), m_request(std::move(request)) {}

    ~Exchange() override {
        if (m_h3 != nullptr) {
            nghttp3_conn_del(m_h3);
        }
    }

    Exchange(const Exchange &) = delete;
    Exchange &operator=(const Exchange &) = delete;

    void attach_udp(std::shared_ptr<QuicUdp> udp) { m_udp = std::move(udp); }
    void attach_connection(std::shared_ptr<quic::QuicConnection> conn) { m_conn = std::move(conn); }
    void set_setup_deadline(simple_http::detail::Deadline deadline) {
        m_setup_deadline = deadline;
        m_has_setup_deadline = true;
    }

    [[nodiscard]] quic::Endpoint local_endpoint() const { return quic::Endpoint::from(m_udp->local_endpoint()); }

    quic::DatagramSink make_sink() {
        std::weak_ptr<Exchange> weak = weak_from_this();
        return [weak](quic::SendItem &&item) {
            if (auto self = weak.lock()) {
                self->m_out.push_back(std::move(item));
                self->m_send_wake.set();
            }
        };
    }

    [[nodiscard]] bool handshake_complete() const noexcept { return m_handshake_complete; }

    void begin() {
        auto self = shared_from_this();
        m_loops_running = 2;
        auto receive_work = tracked_loop(self, receive_loop(self));
        capy::run_async(m_context.get_executor(), m_stop.get_token())(std::move(receive_work));
        // Not tied to m_stop: shutdown needs this loop to flush a queued
        // CONNECTION_CLOSE before exiting.
        auto send_work = tracked_loop(self, send_loop(self));
        capy::run_async(m_context.get_executor())(std::move(send_work));
        m_conn->run();
    }

    // Completes when the response head+body (or an error or a configured
    // budget) is available. Head and idle budgets are separate from the outer
    // whole-exchange timeout.
    capy::task<Result<H3Response>> wait() {
        const auto setup_budget =
            simple_http::detail::min_positive(m_config.connect_timeout, m_config.tls_handshake_timeout);
        const simple_http::detail::Deadline setup_deadline =
            m_has_setup_deadline ? m_setup_deadline : simple_http::detail::deadline_after(setup_budget);
        simple_http::detail::Deadline head_deadline;
        bool head_timer_armed = false;
        auto last_activity = std::chrono::steady_clock::now();
        for (;;) {
            if (m_completed) {
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (!m_handshake_complete) {
                if (setup_deadline && *setup_deadline <= now) {
                    fail(make_error_code(std::errc::timed_out));
                    break;
                }
            } else {
                if (!m_head_seen && !head_timer_armed) {
                    head_deadline = m_config.head_timeout.count() > 0
                                        ? simple_http::detail::deadline_after(m_config.head_timeout)
                                        : simple_http::detail::Deadline{};
                    head_timer_armed = true;
                    last_activity = now;
                }
                if (!m_head_seen && head_deadline && *head_deadline <= now) {
                    fail(make_client_error(ClientErrc::response_head_timeout));
                    break;
                }
                if (m_head_seen && m_config.idle_timeout.count() > 0 && now - last_activity >= m_config.idle_timeout) {
                    fail(make_client_error(ClientErrc::body_idle_timeout));
                    break;
                }
            }

            simple_http::detail::Deadline wait_deadline;
            if (!m_handshake_complete) {
                wait_deadline = setup_deadline;
            } else if (!m_head_seen) {
                wait_deadline = head_deadline;
            } else if (m_config.idle_timeout.count() > 0) {
                const auto max = std::chrono::steady_clock::time_point::max();
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(max - last_activity);
                wait_deadline = m_config.idle_timeout > left ? max : last_activity + m_config.idle_timeout;
            }
            m_progress_event.clear();
            if (m_completed) {
                break;
            }
            if (wait_deadline) {
                auto [ec] = co_await corosio::timeout(m_progress_event.wait(), *wait_deadline);
                if (ec == capy::cond::timeout) {
                    continue;
                }
                if (ec) {
                    co_return Result<H3Response>{ec, std::move(m_response)};
                }
            } else {
                auto [ec] = co_await m_progress_event.wait();
                if (ec) {
                    co_return Result<H3Response>{ec, std::move(m_response)};
                }
            }
            if (m_head_seen) {
                last_activity = std::chrono::steady_clock::now();
            }
        }
        // Only an early submission the peer accepted counts; a server that
        // rejects early data never reaches a response.
        m_response.used_zero_rtt = m_sent_early && !m_early_rejected && m_conn != nullptr && m_conn->used_zero_rtt();
        if (!m_completed) {
            co_return Result<H3Response>{make_error_code(std::errc::connection_reset), std::move(m_response)};
        }
        if (m_error) {
            // The head may already be parsed; keep it alongside the error, as
            // the h1/h2 transports do.
            co_return Result<H3Response>{m_error, std::move(m_response)};
        }
        co_return Result<H3Response>{Error{}, std::move(m_response)};
    }

    [[nodiscard]] Error error() const noexcept { return m_error; }

    // Bytes held until ensure_h3() creates nghttp3 (test/observability).
    [[nodiscard]] std::size_t pending_stream_bytes() const noexcept { return m_pending_stream_bytes; }

    void shutdown() noexcept {
        drop_pending_stream_data();
        if (m_conn) {
            m_conn->close(m_close_code.value_or(NGHTTP3_H3_NO_ERROR), "client done");
        }
        m_stop.request_stop();
        m_send_wake.set();
    }

    capy::task<capy::results<>> wait_stopped() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{100};
        if (m_loops_running != 0) {
            (void)co_await corosio::timeout(m_loops_stopped.wait(), deadline);
        }
        if (m_conn && !m_conn->run_loop_stopped()) {
            (void)co_await corosio::timeout(wait_connection_stopped(m_conn), deadline);
        }
        co_return capy::results<>{};
    }

    // --- quic::Protocol: write side ---

    quic::StreamData next_stream_data() noexcept override {
        quic::StreamData out;
        if (h3() == nullptr) {
            return out;
        }
        std::int64_t stream_id = -1;
        int fin = 0;
        std::array<nghttp3_vec, 8> vec{};
        const nghttp3_ssize count = nghttp3_conn_writev_stream(h3(), &stream_id, &fin, vec.data(), vec.size());
        if (count < 0) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: writev_stream failed: {}", nghttp3_strerror(static_cast<int>(count)));
            m_h3_dead = true;
            fail(make_error_code(std::errc::protocol_error));
            out.error = nghttp3_err_infer_quic_app_error_code(static_cast<int>(count));
            return out;
        }
        if (stream_id < 0) {
            return out;
        }
        m_vec_count = std::min<std::size_t>(static_cast<std::size_t>(count), m_vec.size());
        for (std::size_t i = 0; i < m_vec_count; ++i) {
            m_vec[i].base = vec[i].base;
            m_vec[i].len = vec[i].len;
        }
        out.stream_id = stream_id;
        out.fin = fin;
        out.vec = span<const quic::ByteVec>(m_vec.data(), m_vec_count);
        return out;
    }

    void on_stream_data_written(std::int64_t stream_id, std::size_t datalen) noexcept override {
        if (h3() != nullptr) {
            (void)nghttp3_conn_add_write_offset(h3(), stream_id, datalen);
        }
    }

    void on_stream_blocked(std::int64_t stream_id) noexcept override {
        // Control and QPACK streams are not request streams; block them too or
        // the write loop re-offers the same bytes forever.
        if (h3() != nullptr) {
            (void)nghttp3_conn_block_stream(h3(), stream_id);
        }
    }

    void on_stream_shut_wr(std::int64_t stream_id) noexcept override {
        if (h3() != nullptr) {
            nghttp3_conn_shutdown_stream_write(h3(), stream_id);
        }
    }

    // --- quic::Protocol: read side and events ---

    void on_stream_data(std::uint32_t flags, std::int64_t stream_id, span<const std::uint8_t> data) noexcept override {
        if (h3() == nullptr) {
            // A completed exchange has nobody to replay into; ngtcp2 already
            // handed these bytes over, so return the credit and drop them.
            if (m_completed || m_h3_dead) {
                credit_stream_data(stream_id, data.size());
                return;
            }
            if (m_pending_stream_bytes + data.size() > quic::kMaxPendingStreamBytes) {
                SIMPLE_HTTP_ERROR_LOG("h3 client: early stream data exceeds {} bytes", quic::kMaxPendingStreamBytes);
                fail(make_error_code(std::errc::protocol_error));
                if (m_conn) {
                    m_conn->close(NGHTTP3_H3_INTERNAL_ERROR, "early stream data");
                }
                return;
            }
            m_pending_stream_bytes += data.size();
            m_pending_stream_data.push_back(PendingStreamData{
                flags, stream_id, std::string(reinterpret_cast<const char *>(data.data()), data.size())});
            return;
        }
        const bool fin = (flags & quic::kStreamDataFin) != 0;
        m_pending_stream_credit.clear();
        const nghttp3_ssize consumed =
            nghttp3_conn_read_stream2(h3(), stream_id, data.data(), data.size(), fin ? 1 : 0, m_conn->now());
        if (consumed < 0) {
            m_pending_stream_credit.clear();
            SIMPLE_HTTP_ERROR_LOG("h3 client: read_stream2 failed: {} (stream={})",
                                  nghttp3_strerror(static_cast<int>(consumed)), stream_id);
            m_h3_dead = true;
            const std::uint64_t code =
                m_close_code.value_or(nghttp3_err_infer_quic_app_error_code(static_cast<int>(consumed)));
            fail(make_error_code(std::errc::protocol_error), code);
            if (m_conn) {
                m_conn->close(code, "http3");
            }
            return;
        }
        const auto consumed_bytes = static_cast<std::uint64_t>(consumed);
        if (consumed_bytes != 0) {
            m_conn->extend_stream_offset(stream_id, consumed_bytes);
            m_conn->extend_connection_offset(consumed_bytes);
        }
        // nghttp3 can deliver DATA on another stream while reading the QPACK
        // encoder stream (a blocked response is released synchronously). The
        // callback recorded each stream id, so credit the right stream rather
        // than the stream_id whose read_stream2 call happened to return.
        for (const auto &[credit_stream_id, credit_bytes] : m_pending_stream_credit) {
            if (credit_bytes == 0) {
                continue;
            }
            const auto bytes = static_cast<std::uint64_t>(credit_bytes);
            m_conn->extend_stream_offset(credit_stream_id, bytes);
            m_conn->extend_connection_offset(bytes);
        }
        m_pending_stream_credit.clear();
    }

    void on_acked_stream_data(std::int64_t stream_id, std::uint64_t datalen) noexcept override {
        if (h3() != nullptr) {
            (void)nghttp3_conn_add_ack_offset(h3(), stream_id, datalen);
        }
    }

    void on_stream_close(std::int64_t stream_id, std::optional<std::uint64_t> rx_error,
                         std::optional<std::uint64_t> tx_error) noexcept override {
        if (h3() != nullptr) {
            const std::uint64_t code = rx_error.value_or(tx_error.value_or(0));
            const int rv = nghttp3_conn_close_stream(h3(), stream_id, code);
            if (rv == NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM) {
                SIMPLE_HTTP_ERROR_LOG("h3 client: critical stream closed by peer (stream={})", stream_id);
                m_h3_dead = true;
                fail(make_error_code(std::errc::protocol_error));
                if (m_conn)
                    m_conn->close(NGHTTP3_H3_CLOSED_CRITICAL_STREAM, "http3: critical stream closed");
            } else if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
                SIMPLE_HTTP_DEBUG_LOG("h3 client: close_stream failed: {}", nghttp3_strerror(rv));
            }
        }
        if (stream_id == m_stream_id && !m_end) {
            if (!m_head_seen) {
                fail(make_error_code(std::errc::connection_reset));
                return;
            }
            m_end = true;
            maybe_complete();
        }
    }

    void on_stream_reset(std::int64_t stream_id, std::uint64_t /*app_error_code*/) noexcept override {
        if (h3() != nullptr) {
            (void)nghttp3_conn_shutdown_stream_read(h3(), stream_id);
        }
        if (stream_id == m_stream_id) {
            fail(make_error_code(std::errc::connection_reset));
        }
    }

    void on_stream_stop_sending(std::int64_t stream_id, std::uint64_t /*app_error_code*/) noexcept override {
        if (h3() != nullptr) {
            nghttp3_conn_shutdown_stream_write(h3(), stream_id);
        }
    }

    void on_extend_max_stream_data(std::int64_t stream_id, std::uint64_t /*max_data*/) noexcept override {
        if (h3() != nullptr) {
            (void)nghttp3_conn_unblock_stream(h3(), stream_id);
        }
    }

    void on_extend_max_remote_streams_bidi(std::uint64_t /*max_streams*/) noexcept override {}

    void on_tx_keys_ready() noexcept override {}

    // The early write keys are installed. If this request opted into 0-RTT and
    // the cached transport parameters let us open the control/QPACK streams,
    // create nghttp3 and submit now; the handshake is still in progress.
    [[nodiscard]] bool zero_rtt_safe_request() const noexcept {
        if (!m_request.method_token.empty()) {
            return m_request.method_token == "GET" || m_request.method_token == "HEAD";
        }
        return m_request.method == Method::Get || m_request.method == Method::Head ||
               m_request.method == Method::Get0RTT || m_request.method == Method::Head0RTT;
    }

    void on_zero_rtt_keys_ready() noexcept override {
        if (m_submitted || m_completed || !m_config.allow_zero_rtt || !m_conn->can_send_zero_rtt() ||
            !zero_rtt_safe_request()) {
            return;
        }
        if (!ensure_h3(/*early=*/true)) {
            return; // not enough stream credit yet; the handshake retries
        }
        if (m_conn->streams_bidi_left() == 0) {
            return; // 0-RTT bidi credit unavailable; retry on 1-RTT params
        }
        if (const auto ec = submit_request()) {
            if (m_submit_failed_credit) {
                m_submit_failed_credit = false;
                return; // retry after handshake completes with 1-RTT params
            }
            SIMPLE_HTTP_ERROR_LOG("h3 client: could not submit the 0-RTT request: {}", ec.message());
            fail(ec);
            m_conn->close(NGHTTP3_H3_INTERNAL_ERROR, "submit failed");
            return;
        }
        m_sent_early = true;
    }

    // The peer refused the early data. ngtcp2 already discarded every early
    // stream, so nghttp3 cannot be reused; if a request was actually sent as
    // early data, fail the exchange rather than replaying it. If nothing was
    // submitted (e.g. 0-RTT bidi credit was unavailable), wait for the
    // handshake to complete and submit normally in 1-RTT.
    void on_early_data_rejected() noexcept override {
        m_early_rejected = true;
        const bool sent_early = m_sent_early;
        m_sent_early = false;
        if (m_h3 != nullptr) {
            nghttp3_conn_del(m_h3);
            m_h3 = nullptr;
        }
        m_pending_stream_credit.clear();
        drop_pending_stream_data();
        if (sent_early) {
            fail(make_client_error(ClientErrc::zero_rtt_rejected));
        }
    }

    void on_handshake_complete() noexcept override {
        m_handshake_complete = true;
        m_progress_event.set();
        if (m_conn->alpn_selected() != quic::kHttp3Alpn) {
            trace("tls_handshake_done", false, make_error_code(std::errc::protocol_error));
            trace("connect_done", false, make_error_code(std::errc::protocol_error));
            SIMPLE_HTTP_ERROR_LOG("h3 client: peer selected ALPN '{}', not 'h3'", m_conn->alpn_selected());
            fail(make_error_code(std::errc::protocol_error));
            m_conn->close(NGHTTP3_H3_NO_ERROR, "bad alpn");
            return;
        }
        trace("tls_handshake_done", false, Error{});
        trace("connect_done", false, Error{});
        trace("got_conn", false, Error{});
        if (m_completed) {
            return; // an early request was rejected
        }
        if (m_submitted) {
            // The request went out in 0-RTT and the peer accepted it.
            m_conn->flush();
            return;
        }
        if (!ensure_h3(/*early=*/false)) {
            return;
        }
        if (const auto ec = submit_request()) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: could not submit the request: {}", ec.message());
            fail(ec);
            m_conn->close(NGHTTP3_H3_INTERNAL_ERROR, "submit failed");
        }
    }

    void on_connection_closed() noexcept override {
        if (!m_completed) {
            fail(make_error_code(std::errc::connection_reset));
        }
    }

    // --- H3CallbackSink: the response ---

    bool on_headers_begin(std::int64_t stream_id) noexcept override {
        if (stream_id != m_stream_id) {
            return true;
        }
        if (!m_trace_first_byte) {
            m_trace_first_byte = true;
            trace("got_first_response_byte");
        }
        m_decoded_field_bytes = 0;
        m_status_text.clear();
        m_header_tmp.clear();
        if (m_config.max_header_bytes != 0 && h3() != nullptr &&
            nghttp3_conn_get_frame_payload_left2(h3(), stream_id) > m_config.max_header_bytes) {
            m_close_code = NGHTTP3_H3_EXCESSIVE_LOAD;
            return false;
        }
        return true;
    }

    void on_header(std::int64_t stream_id, std::int32_t /*token*/, std::string_view name,
                   std::string_view value) noexcept override {
        if (stream_id != m_stream_id || m_completed) {
            return;
        }
        if (!field_within_budget(name, value)) {
            return;
        }
        if (!name.empty() && name.front() == ':') {
            if (name == ":status") {
                m_status_text.assign(value);
            }
            return;
        }
        if (!h3_valid_response_field_name(name)) {
            fail(make_error_code(std::errc::protocol_error), NGHTTP3_H3_MESSAGE_ERROR);
            return;
        }
        // RFC 9114 §4.2: connection-specific fields (including TE) are not
        // valid in a response. nghttp3 already rejects most; TE: trailers slips
        // through shared request/response validation.
        if (is_connection_specific_field(name) || name == field::te) {
            fail(make_error_code(std::errc::protocol_error), NGHTTP3_H3_MESSAGE_ERROR);
            return;
        }
        if (contains_invalid_field_value(value)) {
            fail(make_error_code(std::errc::protocol_error), NGHTTP3_H3_MESSAGE_ERROR);
            return;
        }
        m_header_tmp.emplace_back(std::string{name}, std::string{value});
    }

    bool on_trailers_begin(std::int64_t stream_id) noexcept override {
        if (stream_id != m_stream_id) {
            return true;
        }
        m_decoded_field_bytes = 0;
        if (m_config.max_header_bytes != 0 && h3() != nullptr &&
            nghttp3_conn_get_frame_payload_left2(h3(), stream_id) > m_config.max_header_bytes) {
            m_close_code = NGHTTP3_H3_EXCESSIVE_LOAD;
            return false;
        }
        return true;
    }

    void on_trailer(std::int64_t stream_id, std::int32_t /*token*/, std::string_view name,
                    std::string_view value) noexcept override {
        if (stream_id != m_stream_id || m_completed) {
            return;
        }
        if (!field_within_budget(name, value)) {
            return;
        }
        if (!h3_valid_response_field_name(name) || is_connection_specific_field(name) || name == field::te ||
            contains_invalid_field_value(value)) {
            fail(make_error_code(std::errc::protocol_error), NGHTTP3_H3_MESSAGE_ERROR);
            return;
        }
    }

    void on_trailers_end(std::int64_t stream_id, bool fin) noexcept override {
        if (stream_id != m_stream_id || m_completed) {
            return;
        }
        if (fin) {
            m_end = true;
            maybe_complete();
        }
    }

    void on_headers_end(std::int64_t stream_id, bool fin) noexcept override {
        if (stream_id != m_stream_id || m_completed) {
            return;
        }
        if (m_head_seen) {
            // Trailers are reported through the trailer callbacks; ignore any
            // additional header section rather than replacing the response.
            return;
        }
        int status = 0;
        const auto [ptr, ec] =
            std::from_chars(m_status_text.data(), m_status_text.data() + m_status_text.size(), status);
        if (ec != std::errc{} || ptr != m_status_text.data() + m_status_text.size() || status < 100 || status > 999) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: invalid :status '{}'", m_status_text);
            fail(make_error_code(std::errc::protocol_error), NGHTTP3_H3_MESSAGE_ERROR);
            return;
        }
        if (status < 200) {
            // Informational; the final response follows.
            m_header_tmp.clear();
            m_status_text.clear();
            return;
        }
        m_response.status = status;
        for (auto &[name, value] : m_header_tmp) {
            m_response.headers.add_lower(std::move(name), std::move(value));
        }
        m_header_tmp.clear();
        m_head_seen = true;
        m_progress_event.set();
        if (fin) {
            m_end = true;
        }
        maybe_complete();
    }

    void on_data(std::int64_t stream_id, span<const std::uint8_t> data) noexcept override {
        if (stream_id != m_stream_id || m_completed) {
            return;
        }
        if (m_config.max_body_bytes != 0 && data.size() > m_config.max_body_bytes - m_response.body.size()) {
            fail(make_error_code(std::errc::message_size), NGHTTP3_H3_EXCESSIVE_LOAD);
            if (m_conn) {
                m_conn->close(NGHTTP3_H3_EXCESSIVE_LOAD, "response too large");
            }
            return;
        }
        m_response.body.append(reinterpret_cast<const char *>(data.data()), data.size());
        m_progress_event.set();
        if (!data.empty()) {
            if (!m_pending_stream_credit.empty() && m_pending_stream_credit.back().first == stream_id) {
                m_pending_stream_credit.back().second += data.size();
            } else {
                m_pending_stream_credit.emplace_back(stream_id, data.size());
            }
        }
    }

    void on_end_stream(std::int64_t stream_id) noexcept override {
        if (stream_id != m_stream_id) {
            return;
        }
        m_end = true;
        maybe_complete();
    }

    void on_stream_closed(std::int64_t stream_id, std::uint64_t /*app_error_code*/) noexcept override {
        if (stream_id == m_stream_id) {
            m_end = true;
            maybe_complete();
        }
    }

    void on_acked(std::int64_t /*stream_id*/, std::uint64_t /*datalen*/) noexcept override {}

    void on_stop_sending(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        if (m_conn) {
            m_conn->shutdown_stream_read(stream_id, app_error_code);
        }
    }

    void on_reset_stream(std::int64_t stream_id, std::uint64_t app_error_code) noexcept override {
        if (m_conn) {
            m_conn->shutdown_stream_write(stream_id, app_error_code);
        }
    }

    void on_deferred_consume(std::int64_t stream_id, std::size_t nconsumed) noexcept override {
        if (m_conn) {
            m_conn->extend_stream_offset(stream_id, nconsumed);
            m_conn->extend_connection_offset(nconsumed);
        }
    }

    void on_peer_settings(const nghttp3_proto_settings & /*settings*/) noexcept override {}

    void on_shutdown(std::int64_t shutdown_id) noexcept override {
        if (m_completed || shutdown_id == NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID) {
            return;
        }
        if (m_submitted && m_stream_id >= 0 && !h3_shutdown_excludes_stream(shutdown_id, true, m_stream_id)) {
            return; // this request's stream may still complete
        }
        fail(make_error_code(std::errc::connection_reset));
    }

    nghttp3_ssize read_response_data(std::int64_t stream_id, nghttp3_vec *vec, std::size_t veccnt,
                                     std::uint32_t *flags) noexcept override {
        if (stream_id != m_stream_id) {
            *flags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        if (m_body_off >= m_request.body.size()) {
            *flags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        if (veccnt == 0) {
            return NGHTTP3_ERR_WOULDBLOCK;
        }
        vec[0].base = reinterpret_cast<std::uint8_t *>(const_cast<char *>(m_request.body.data())) + m_body_off;
        vec[0].len = m_request.body.size() - m_body_off;
        m_body_off = m_request.body.size();
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        trace_wrote_request(Error{});
        return 1;
    }

  private:
    static capy::task<capy::results<>> wait_connection_stopped(std::shared_ptr<quic::QuicConnection> conn) {
        (void)co_await conn->await_stopped();
        co_return capy::results<>{};
    }

    void loop_exited() noexcept {
        if (m_loops_running > 0 && --m_loops_running == 0) {
            m_loops_stopped.set();
        }
    }

    static capy::task<> tracked_loop(std::shared_ptr<Exchange> self, capy::task<> work) {
        struct Guard {
            Exchange *exchange;
            void fire() noexcept {
                if (exchange != nullptr) {
                    exchange->loop_exited();
                    exchange = nullptr;
                }
            }
            ~Guard() { fire(); }
        } guard{self.get()};
        try {
            co_await std::move(work);
        } catch (...) {
        }
        guard.fire();
        co_return;
    }

    static capy::task<> receive_loop(std::shared_ptr<Exchange> self) {
        for (;;) {
            if (self->m_stop.stop_requested()) {
                break;
            }
            auto [ec, received] = co_await self->m_udp->receive(self->m_stop.get_token());
            if (ec) {
                if (self->m_stop.stop_requested() || ec == capy::cond::canceled) {
                    break;
                }
                continue;
            }
            for (const auto &datagram : received) {
                for_each_datagram(datagram, [&](span<const std::uint8_t> payload) {
                    if (!payload.empty()) {
                        self->m_conn->on_datagram(payload, datagram.from);
                    }
                });
            }
        }
    }

    static capy::task<> send_loop(std::shared_ptr<Exchange> self) {
        const std::size_t send_batch = std::max<std::size_t>(1, self->m_udp->capabilities().max_send_batch);
        std::vector<quic::SendItem> inflight;
        inflight.reserve(send_batch);
        std::vector<UdpDatagram> batch;
        batch.reserve(send_batch);
        for (;;) {
            while (!self->m_out.empty()) {
                inflight.clear();
                while (!self->m_out.empty() && inflight.size() < send_batch) {
                    inflight.push_back(std::move(self->m_out.front()));
                    self->m_out.pop_front();
                }
                batch.resize(inflight.size());
                for (std::size_t i = 0; i < inflight.size(); ++i) {
                    batch[i].destination = &inflight[i].to;
                    batch[i].data = span<const std::uint8_t>{inflight[i].data.data(), inflight[i].data.size()};
                    batch[i].segment_size = inflight[i].segment_size;
                }
                // Once shutdown has begun, make one non-blocking best-effort
                // flush. A full UDP send buffer must not park the close loop
                // forever; tail packets are allowed to be dropped on close.
                Error ec{};
                std::size_t sent = 0;
                if (self->m_stop.stop_requested()) {
                    auto [try_ec, try_sent] = self->m_udp->try_send(batch);
                    if (!try_ec) {
                        sent = try_sent;
                    } else {
                        // On WouldBlock/error, consume the batch on shutdown:
                        // the queued close/tail datagrams are best effort.
                        sent = batch.size();
                    }
                } else {
                    auto [send_ec, send_sent] = co_await self->m_udp->send(batch, self->m_stop.get_token());
                    ec = send_ec;
                    sent = send_sent;
                }
                if (ec) {
                    // UDP loss is QUIC's business; only teardown stops the loop.
                    if (ec == capy::cond::canceled) {
                        // The stop token cancelled this in-flight batch after it
                        // was popped; put it back and flush it without the token.
                        for (std::size_t i = inflight.size(); i > 0; --i) {
                            self->m_out.push_front(std::move(inflight[i - 1]));
                        }
                        if (!self->m_stop.stop_requested()) {
                            co_return;
                        }
                        continue;
                    }
                    continue;
                }
                // The platform may have accepted only a prefix; retain the
                // unsent suffix in order for the next iteration.
                for (std::size_t i = inflight.size(); i > sent; --i) {
                    self->m_out.push_front(std::move(inflight[i - 1]));
                }
            }
            if (self->m_stop.stop_requested() && self->m_out.empty()) {
                co_return;
            }
            self->m_send_wake.clear();
            if (!self->m_out.empty()) {
                continue;
            }
            auto [ec] = co_await self->m_send_wake.wait();
            if (ec) {
                co_return;
            }
            if (self->m_stop.stop_requested() && self->m_out.empty()) {
                co_return;
            }
        }
    }

    void fail(Error ec, std::optional<std::uint64_t> close_code = std::nullopt) noexcept {
        if (m_completed) {
            return;
        }
        m_completed = true;
        m_error = ec;
        if (close_code.has_value()) {
            m_close_code = *close_code;
        }
        drop_pending_stream_data();
        m_done_event.set();
        m_progress_event.set();
    }

    void credit_stream_data(std::int64_t stream_id, std::size_t bytes) noexcept {
        if (m_conn != nullptr && bytes != 0) {
            m_conn->extend_stream_offset(stream_id, bytes);
            m_conn->extend_connection_offset(bytes);
        }
    }

    void drop_pending_stream_data() noexcept {
        for (const PendingStreamData &event : m_pending_stream_data) {
            credit_stream_data(event.stream_id, event.data.size());
        }
        m_pending_stream_data.clear();
        m_pending_stream_bytes = 0;
    }

    void maybe_complete() noexcept {
        if (m_completed || !m_head_seen || !m_end) {
            return;
        }
        m_completed = true;
        m_done_event.set();
        m_progress_event.set();
    }

    bool field_within_budget(std::string_view name, std::string_view value) noexcept {
        constexpr std::size_t kOverhead = 32;
        const std::size_t cost = name.size() + value.size() + kOverhead;
        const std::size_t limit = m_config.max_header_bytes;
        if (limit == 0) {
            return true; // no extra limit, matching the h1 path
        }
        if (m_decoded_field_bytes > limit || cost > limit - m_decoded_field_bytes) {
            fail(make_error_code(std::errc::message_size), NGHTTP3_H3_EXCESSIVE_LOAD);
            return false;
        }
        m_decoded_field_bytes += cost;
        return true;
    }

    bool ensure_h3(bool early) noexcept {
        if (h3() != nullptr) {
            return true;
        }
        if (m_conn->streams_uni_left() < 3) {
            if (!early) {
                SIMPLE_HTTP_ERROR_LOG("h3 client: peer allows fewer than 3 unidirectional streams");
                fail(make_error_code(std::errc::protocol_error));
                m_conn->close(NGHTTP3_H3_INTERNAL_ERROR, "no unidirectional streams");
            }
            return false;
        }

        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = h3_max_field_section_size(m_config.max_header_bytes);
        settings.qpack_max_dtable_capacity = 4096;
        settings.qpack_blocked_streams = 16;
        settings.qpack_encoder_max_dtable_capacity = 0;

        if (nghttp3_conn_client_new(&m_h3, &h3_callbacks(), &settings, nghttp3_mem_default(),
                                    static_cast<H3CallbackSink *>(this)) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: nghttp3_conn_client_new failed");
            m_h3 = nullptr;
            fail(make_error_code(std::errc::protocol_error));
            return false;
        }
        const std::optional<std::int64_t> control = m_conn->open_uni_stream();
        if (!control || nghttp3_conn_bind_control_stream(m_h3, *control) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: could not open the control stream");
            fail(make_error_code(std::errc::protocol_error));
            return false;
        }
        const std::optional<std::int64_t> qpack_enc = m_conn->open_uni_stream();
        const std::optional<std::int64_t> qpack_dec = m_conn->open_uni_stream();
        if (!qpack_enc || !qpack_dec || nghttp3_conn_bind_qpack_streams(m_h3, *qpack_enc, *qpack_dec) != 0) {
            SIMPLE_HTTP_ERROR_LOG("h3 client: could not open the QPACK streams");
            fail(make_error_code(std::errc::protocol_error));
            return false;
        }
        // Replay stream data that arrived before nghttp3 existed. Control and
        // QPACK streams carry SETTINGS and table state, so dropping them would
        // desync the connection.
        if (!m_pending_stream_data.empty()) {
            std::deque<PendingStreamData> pending = std::move(m_pending_stream_data);
            m_pending_stream_data.clear();
            m_pending_stream_bytes = 0;
            for (const PendingStreamData &event : pending) {
                on_stream_data(event.flags, event.stream_id,
                               span<const std::uint8_t>{reinterpret_cast<const std::uint8_t *>(event.data.data()),
                                                        event.data.size()});
                if (m_h3_dead || m_completed) {
                    return false;
                }
            }
        }
        return true;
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

    Error build_headers(std::vector<nghttp3_nv> &nva, std::deque<std::string> &owned) const {
        const std::string_view method =
            m_request.method_token.empty() ? to_string(m_request.method) : std::string_view{m_request.method_token};
        if (!is_http_token(method)) {
            return make_error_code(std::errc::protocol_error);
        }
        if (m_request.method == Method::Connect || method == "CONNECT") {
            return make_error_code(std::errc::operation_not_supported);
        }
        if (!valid_pseudo_path(m_request.path_query)) {
            return make_error_code(std::errc::protocol_error);
        }
        owned.emplace_back(method);
        nva.push_back(make_nv(":method", owned.back()));
        owned.emplace_back("https");
        nva.push_back(make_nv(":scheme", owned.back()));
        {
            const auto authority = h3_request_authority(m_request.headers, m_request.authority);
            if (!authority.has_value()) {
                return make_error_code(std::errc::invalid_argument);
            }
            owned.emplace_back(*authority);
            nva.push_back(make_nv(":authority", owned.back()));
        }
        owned.emplace_back(m_request.path_query);
        nva.push_back(make_nv(":path", owned.back()));

        for (const auto &[name, value] : m_request.headers) {
            if (name.empty() || name.front() == ':' || is_hop_by_hop_field(name) || name == field::host ||
                name == field::content_length) {
                continue;
            }
            if (!is_http_token(name) || contains_invalid_field_value(value) || has_leading_or_trailing_ws(value)) {
                return make_error_code(std::errc::invalid_argument);
            }
            owned.emplace_back(name);
            owned.emplace_back(value);
            nva.push_back(make_nv(owned[owned.size() - 2], owned.back()));
        }
        if (!m_request.body.empty()) {
            owned.emplace_back(std::to_string(m_request.body.size()));
            nva.push_back(make_nv(field::content_length, owned.back()));
        }
        return {};
    }

    Error submit_request() {
        if (h3() == nullptr) {
            trace("wrote_request", false, make_error_code(std::errc::protocol_error));
            return make_error_code(std::errc::protocol_error);
        }
        const std::optional<std::int64_t> id = m_conn->open_bidi_stream();
        if (!id) {
            m_submit_failed_credit = true;
            trace("wrote_request", false, make_error_code(std::errc::protocol_error));
            return make_error_code(std::errc::protocol_error);
        }
        m_stream_id = *id;

        std::vector<nghttp3_nv> nva;
        std::deque<std::string> owned;
        if (const auto ec = build_headers(nva, owned)) {
            trace("wrote_request", false, ec);
            return ec;
        }
        nghttp3_data_reader reader{};
        const nghttp3_data_reader *reader_ptr = nullptr;
        if (!m_request.body.empty()) {
            reader.read_data = &Exchange::read_request_data_trampoline;
            reader_ptr = &reader;
        }
        if (nghttp3_conn_submit_request(h3(), m_stream_id, nva.data(), nva.size(), reader_ptr, nullptr) != 0) {
            trace("wrote_request", false, make_error_code(std::errc::protocol_error));
            return make_error_code(std::errc::protocol_error);
        }
        m_submitted = true;
        trace("wrote_headers", false, Error{});
        if (m_request.body.empty()) {
            trace_wrote_request(Error{});
        }
        m_conn->flush();
        return {};
    }

    void trace(std::string_view phase, bool reused = false, Error error = {}) const noexcept {
        if (!m_config.trace_phase) {
            return;
        }
        try {
            m_config.trace_phase(phase, reused, error);
        } catch (...) {
        }
    }

    void trace_wrote_request(Error error) noexcept {
        if (m_trace_wrote_request) {
            return;
        }
        m_trace_wrote_request = true;
        trace("wrote_request", false, error);
    }

    // The nghttp3 connection, or null once it reported a connection-level
    // error (after which it may only be deleted).
    [[nodiscard]] nghttp3_conn *h3() const noexcept { return m_h3_dead ? nullptr : m_h3; }

    static nghttp3_ssize read_request_data_trampoline(nghttp3_conn *, std::int64_t stream_id, nghttp3_vec *vec,
                                                      std::size_t veccnt, std::uint32_t *flags, void *conn_user_data,
                                                      void *) {
        return static_cast<H3CallbackSink *>(conn_user_data)->read_response_data(stream_id, vec, veccnt, flags);
    }

    corosio::io_context &m_context;
    H3ClientConfig m_config;
    H3Request m_request;
    std::shared_ptr<QuicUdp> m_udp;
    std::shared_ptr<quic::QuicConnection> m_conn;
    std::deque<quic::SendItem> m_out;
    capy::async_event m_send_wake;
    capy::async_event m_done_event;
    capy::async_event m_progress_event;
    std::stop_source m_stop;
    std::uint32_t m_loops_running{0};
    capy::async_event m_loops_stopped;
    nghttp3_conn *m_h3{nullptr};
    bool m_h3_dead{false};
    bool m_trace_wrote_request{false};
    bool m_trace_first_byte{false};
    std::int64_t m_stream_id{-1};
    std::size_t m_body_off{0};
    std::array<quic::ByteVec, 8> m_vec{};
    std::size_t m_vec_count{0};
    std::vector<std::pair<std::int64_t, std::size_t>> m_pending_stream_credit;

    // Stream data that arrived before nghttp3 existed; replayed by ensure_h3().
    struct PendingStreamData {
        std::uint32_t flags;
        std::int64_t stream_id;
        std::string data;
    };
    std::deque<PendingStreamData> m_pending_stream_data;
    std::size_t m_pending_stream_bytes{0};

    H3Response m_response;
    Error m_error{};
    std::optional<std::uint64_t> m_close_code;
    bool m_completed{false};
    bool m_handshake_complete{false};
    bool m_head_seen{false};
    bool m_end{false};
    bool m_submitted{false};
    bool m_submit_failed_credit{false};
    bool m_sent_early{false};
    bool m_early_rejected{false};
    simple_http::detail::Deadline m_setup_deadline;
    bool m_has_setup_deadline{false};
    std::string m_status_text;
    std::vector<std::pair<std::string, std::string>> m_header_tmp;
    std::size_t m_decoded_field_bytes{0};
};

// OpenSSL's new-session callback. Only QUIC SSLs carry a connection in ex-data;
// the connection duplicates the session outside the OpenSSL stack, so OpenSSL
// keeps ownership of the reference it passed in.
inline int client_new_session_cb(SSL *ssl, SSL_SESSION *session) {
    auto *owner = static_cast<quic::ConnectionCryptoBase *>(SSL_get_ex_data(ssl, quic::session_owner_ex_index()));
    if (owner != nullptr) {
        owner->on_new_session_ticket(session);
    }
    return 0;
}

inline SSL_CTX *make_client_ssl_ctx(const H3ClientConfig &config) {
    ::simple_http::detail::ensure_openssl_initialized();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) {
        return nullptr;
    }
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    SSL_CTX_set_verify(ctx, config.verify_peer ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
    if (!config.ca_file.empty()) {
        if (SSL_CTX_load_verify_locations(ctx, config.ca_file.c_str(), nullptr) != 1) {
            SSL_CTX_free(ctx);
            return nullptr;
        }
    } else if (config.verify_peer && SSL_CTX_set_default_verify_paths(ctx) != 1) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    if (!config.certificate_chain_file.empty() &&
        SSL_CTX_use_certificate_chain_file(ctx, config.certificate_chain_file.c_str()) != 1) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    if (!config.private_key_file.empty() &&
        SSL_CTX_use_PrivateKey_file(ctx, config.private_key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    // Capture TLS 1.3 tickets for resumption/0-RTT. The context is per exchange,
    // so the callback never sees an SSL without a QUIC connection.
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
    SSL_CTX_sess_set_new_cb(ctx, &client_new_session_cb);
    return ctx;
}

// Transport parameters the client advertises for one exchange. Extracted so a
// test can assert the flow-control direction without a live QUIC peer.
inline quic::QuicConnectionConfig make_h3_client_quic_config(const H3ClientConfig &config) {
    quic::QuicConnectionConfig qcfg;
    qcfg.max_udp_payload_size = config.max_udp_payload_size;
    qcfg.initial_max_data = 4u << 20;
    // Responses run on locally initiated bidi streams, so their window is
    // governed by bidi_local (RFC 9000 §18.2).
    qcfg.initial_max_stream_data_bidi_local = 1u << 20;
    return qcfg;
}

} // namespace detail

// One buffered HTTP/3 exchange to `host:port`.
inline capy::task<Result<H3Response>> exchange(corosio::io_context &context, std::string host, std::uint16_t port,
                                               H3Request request, H3ClientConfig config) {
    if (request.method == Method::Connect || request.method_token == "CONNECT") {
        co_return Result<H3Response>{make_error_code(std::errc::operation_not_supported), H3Response{}};
    }
    simple_http::detail::ensure_openssl_initialized();
    const simple_http::detail::Deadline total_deadline = config.timeout.count() > 0
                                                             ? simple_http::detail::deadline_after(config.timeout)
                                                             : simple_http::detail::Deadline{};
    auto trace_fn = config.trace_phase;
    const auto trace = [trace_fn = std::move(trace_fn)](std::string_view phase, bool reused = false,
                                                        Error error = {}) noexcept {
        if (!trace_fn) {
            return;
        }
        try {
            trace_fn(phase, reused, error);
        } catch (...) {
        }
    };
    trace("get_conn");
    trace("dns_start");
    const auto setup_budget = simple_http::detail::min_positive(config.connect_timeout, config.tls_handshake_timeout);
    const simple_http::detail::Deadline setup_deadline =
        simple_http::detail::earliest(simple_http::detail::deadline_after(setup_budget), total_deadline);
    Result<std::vector<corosio::endpoint>> resolved{Error{}, {}};
    if (setup_deadline) {
        if (simple_http::detail::expired(setup_deadline)) {
            const auto ec = make_error_code(std::errc::timed_out);
            trace("dns_done", false, ec);
            co_return Result<H3Response>{ec, H3Response{}};
        }
        auto [resolve_ec, resolve_endpoints_value] =
            co_await corosio::timeout(resolve_endpoints(context, config.resolve, host, port), *setup_deadline);
        if (resolve_ec == capy::cond::timeout) {
            const auto ec = make_error_code(std::errc::timed_out);
            trace("dns_done", false, ec);
            co_return Result<H3Response>{ec, H3Response{}};
        }
        resolved = Result<std::vector<corosio::endpoint>>{resolve_ec, std::move(resolve_endpoints_value)};
    } else {
        resolved = co_await resolve_endpoints(context, config.resolve, host, port);
    }
    auto [resolve_ec, endpoints] = std::move(resolved);
    trace("dns_done", false, resolve_ec);
    if (resolve_ec) {
        co_return Result<H3Response>{resolve_ec, H3Response{}};
    }
    if (endpoints.empty()) {
        co_return Result<H3Response>{make_error_code(std::errc::host_unreachable), H3Response{}};
    }

    SSL_CTX *ssl_ctx = detail::make_client_ssl_ctx(config);
    if (ssl_ctx == nullptr) {
        SIMPLE_HTTP_ERROR_LOG("h3 client: could not create the TLS context");
        co_return Result<H3Response>{make_error_code(std::errc::protocol_error), H3Response{}};
    }
    struct SslCtxGuard {
        SSL_CTX *ctx;
        ~SslCtxGuard() { SSL_CTX_free(ctx); }
    } guard{ssl_ctx};

    const corosio::endpoint remote = endpoints.front();
    const corosio::endpoint local = remote.is_v4()
                                        ? corosio::endpoint(corosio::ip_address(corosio::ipv4_address{}), 0)
                                        : corosio::endpoint(corosio::ip_address(corosio::ipv6_address::any()), 0);

    trace("connect_start");
    trace("tls_handshake_start");
    const auto trace_connect_failed = [&trace](Error ec) {
        trace("tls_handshake_done", false, ec);
        trace("connect_done", false, ec);
    };
    std::shared_ptr<QuicUdp> udp;
    try {
        QuicUdpOptions udp_options{};
        udp_options.max_datagram_size = quic::max_datagram_size(config.max_udp_payload_size);
        udp = std::make_shared<QuicUdp>(context, local, /*reuse_port=*/false, udp_options);
    } catch (const std::system_error &error) {
        trace_connect_failed(error.code());
        co_return Result<H3Response>{error.code(), H3Response{}};
    } catch (const std::exception &) {
        const auto ec = make_errc_code(std::errc::io_error);
        trace_connect_failed(ec);
        co_return Result<H3Response>{ec, H3Response{}};
    }

    // A client is the receiver: the windows below pace a large response.
    quic::QuicConnectionConfig qcfg = detail::make_h3_client_quic_config(config);

    quic::QuicClientOptions options;
    options.configure_ssl = [sni = host, verify = config.verify_peer](SSL *ssl) -> Error {
        if (SSL_set_min_proto_version(ssl, TLS1_3_VERSION) != 1 ||
            SSL_set_max_proto_version(ssl, TLS1_3_VERSION) != 1) {
            return make_errc_code(std::errc::invalid_argument);
        }
        if (SSL_set_alpn_protos(ssl, quic::kHttp3AlpnWire.data(),
                                static_cast<unsigned int>(quic::kHttp3AlpnWire.size())) != 0) {
            return make_errc_code(std::errc::invalid_argument);
        }
        if (!sni.empty() && !::simple_http::detail::is_ip_literal(sni)) {
            (void)SSL_set_tlsext_host_name(ssl, sni.c_str());
        }
        if (verify) {
            X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
            X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (::simple_http::detail::is_ip_literal(sni)) {
                if (X509_VERIFY_PARAM_set1_ip_asc(param, sni.c_str()) != 1) {
                    return make_errc_code(std::errc::invalid_argument);
                }
            } else if (!sni.empty() && X509_VERIFY_PARAM_set1_host(param, sni.data(), sni.size()) != 1) {
                return make_errc_code(std::errc::invalid_argument);
            }
        }
        return {};
    };

    auto session_cache = config.session_cache;
    const std::string session_key = config.session_key;
    if (session_cache && !session_key.empty()) {
        // Resumption and 0-RTT both start from the cached session. The entry is
        // single-use, so a dial that never reaches the server loses it.
        if (auto entry = session_cache->take(session_key)) {
            options.session_ticket = std::move(entry->session);
            options.zero_rtt_transport_params = std::move(entry->transport_params);
            options.allow_zero_rtt = config.allow_zero_rtt;
        }
        options.on_session_ticket = [session_cache, session_key](std::shared_ptr<SSL_SESSION> session,
                                                                 std::vector<std::uint8_t> params) {
            SessionEntry entry;
            entry.session = std::move(session);
            entry.transport_params = std::move(params);
            const long lifetime = entry.session ? SSL_SESSION_get_timeout(entry.session.get()) : 0;
            entry.expires = std::chrono::steady_clock::now() + std::chrono::seconds(lifetime > 0 ? lifetime : 0);
            session_cache->put(session_key, std::move(entry));
        };
    }

    auto engine = std::make_shared<detail::Exchange>(context, std::move(config), std::move(request));
    engine->set_setup_deadline(setup_deadline);
    engine->attach_udp(udp);
    auto conn = std::make_shared<quic::QuicConnection>(context, ssl_ctx, qcfg, std::move(options),
                                                       engine->local_endpoint(), quic::Endpoint::from(remote),
                                                       engine->make_sink(), udp->capabilities().max_gso_segments);
    if (conn->init_failed() || !conn->init()) {
        SIMPLE_HTTP_ERROR_LOG("h3 client: could not create the QUIC connection");
        const auto ec = make_error_code(std::errc::protocol_error);
        trace_connect_failed(ec);
        co_return Result<H3Response>{ec, H3Response{}};
    }
    engine->attach_connection(conn);
    conn->set_protocol(engine);
    engine->begin();

    Result<H3Response> waited{Error{}, H3Response{}};
    if (total_deadline.has_value()) {
        if (simple_http::detail::expired(total_deadline)) {
            waited = Result<H3Response>{make_error_code(std::errc::timed_out), H3Response{}};
        } else {
            waited = co_await corosio::timeout(engine->wait(), *total_deadline);
        }
    } else {
        waited = co_await engine->wait();
    }
    auto [wait_ec, response] = std::move(waited);
    const Error engine_error = engine->error();
    if (session_cache) {
        // One loop turn so the connection can flush a NewSessionTicket that
        // arrived with the response before the socket is torn down.
        (void)co_await corosio::delay(std::chrono::milliseconds(0));
    }
    engine->shutdown();
    // Let the receive/send loops and the QUIC run loop observe the close and
    // release their socket/engine references before the caller tears down the
    // context. Bounded so a broken transport cannot hang exchange() forever.
    (void)co_await engine->wait_stopped();
    if (wait_ec == capy::cond::timeout) {
        const auto ec = make_error_code(std::errc::timed_out);
        if (!engine->handshake_complete()) {
            trace_connect_failed(ec);
        }
        co_return Result<H3Response>{ec, std::move(response)};
    }
    if (wait_ec) {
        if (!engine->handshake_complete()) {
            trace_connect_failed(wait_ec);
        }
        co_return Result<H3Response>{wait_ec, std::move(response)};
    }
    if (engine_error) {
        if (!engine->handshake_complete()) {
            trace_connect_failed(engine_error);
        }
        co_return Result<H3Response>{engine_error, std::move(response)};
    }
    co_return Result<H3Response>{Error{}, std::move(response)};
}

} // namespace simple_http::h3

#endif // SIMPLE_HTTP_ENABLE_HTTP3
