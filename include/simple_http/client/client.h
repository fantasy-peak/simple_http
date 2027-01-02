#pragma once

// Public client facade. Implementation is split into internal detail headers;
// include this header for the Client API and client-side streaming helpers.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tls_context.hpp>

#include "simple_http/client/config.h"
#include "simple_http/client/cookie_jar.h"
#include "simple_http/client/detail/h1.h"
#include "simple_http/client/detail/h2_protocol.h"
#include "simple_http/client/detail/h2_session.h"
#include "simple_http/client/detail/helpers.h"
#include "simple_http/client/errors.h"
#include "simple_http/client/stream.h"
#include "simple_http/detail/linked_stop.h"
#include "simple_http/detail/run_with_cancel.h"
#include "simple_http/sse/stream.h"
#include "simple_http/websocket/websocket.h"

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
#include "simple_http/engine/h3/client.h"
#endif

namespace simple_http {

class Client;

class RequestBuilder {
  public:
    RequestBuilder(Client &client, Method method, std::string url)
        : m_client(client), m_method(method), m_url(std::move(url)) {}

    RequestBuilder &header(std::string name, std::string value) {
        m_headers.add(std::move(name), std::move(value));
        return *this;
    }
    template <typename Name>
        requires std::same_as<Name, std::string_view>
    RequestBuilder &header(Name name, std::string value) {
        return header(std::string{name}, std::move(value));
    }
    RequestBuilder &content_type(std::string_view type) { return header(field::content_type, std::string(type)); }
    RequestBuilder &body(std::string body) {
        m_body = std::move(body);
        return *this;
    }
    RequestBuilder &basic_auth(std::string_view user, std::string_view password) {
        const std::string encoded = base64_encode(std::string(user) + ":" + std::string(password));
        return header(field::authorization, "Basic " + encoded);
    }
    RequestBuilder &bearer_auth(std::string_view token) {
        return header(field::authorization, "Bearer " + std::string(token));
    }
    // Per-request protocol policy (e.g. opt into the h2c upgrade for one call).
    RequestBuilder &version(HttpVersionPolicy policy) {
        m_options.version = policy;
        return *this;
    }
    RequestBuilder &max_body_bytes(std::size_t limit) {
        m_options.max_body_bytes = limit;
        return *this;
    }
    // Overrides ClientConfig::max_redirects for this request; 0 disables
    // following redirects.
    RequestBuilder &max_redirects(int limit) {
        m_options.max_redirects = limit;
        return *this;
    }
    // Bounds the wait for the response head and the silence between body
    // chunks. Zero disables the corresponding budget.
    RequestBuilder &timeout(std::chrono::milliseconds head, std::chrono::milliseconds idle = {}) {
        m_options.head_timeout = head;
        m_options.head_timeout_set = true;
        m_options.idle_timeout = idle;
        return *this;
    }
    // Opt this GET/HEAD into HTTP/3 0-RTT when a cached ticket exists. Other
    // methods are rejected by send() with std::errc::invalid_argument.
    RequestBuilder &allow_zero_rtt() {
        m_allow_zero_rtt = true;
        return *this;
    }
    RequestBuilder &user_context(std::shared_ptr<void> context) {
        m_options.user_context = std::move(context);
        return *this;
    }
    RequestBuilder &cancel_token(CancelToken token) {
        m_options.cancel_token = std::move(token);
        return *this;
    }
    RequestBuilder &deadline(Deadline deadline) {
        m_options.deadline = deadline;
        return *this;
    }
    [[nodiscard]] capy::task<Result<ClientResponse>> send();

  private:
    Client &m_client;
    Method m_method;
    std::string m_url;
    Headers m_headers;
    std::string m_body;
    RequestOptions m_options;
    bool m_allow_zero_rtt = false;
};

class Client {
  public:
    explicit Client(corosio::io_context &context, ClientConfig config = {})
        : m_context(context), m_config(std::move(config)), m_budget(std::make_shared<PoolBudget>()) {
        detail::ensure_openssl_initialized();
        m_liveness->owner = this;
        m_stream_pool = std::make_shared<StreamPool>(context, m_config, m_budget, this);
    }

    // Sessions may outlive the pool entry while their read loop holds a
    // reference; close() makes that loop exit at its next poll.
    // Closes pooled connections and persistent sessions. Call while the bound
    // io_context is still running so their coroutines can unwind; the
    // destructor does the same but cannot wait for that to happen.
    void shutdown() noexcept {
        m_shutdown = true;
        for (auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            for (auto *waiter : entry.second->waiters) {
                waiter->set();
            }
            entry.second->waiters.clear();
            if (entry.second->handoff) {
                entry.second->handoff->close();
                entry.second->handoff.reset();
            }
            for (auto &idle : entry.second->idle) {
                if (idle.conn) {
                    idle.conn->close();
                }
            }
        }
        m_pool.clear();
        m_budget->idle_total = 0;
        for (auto &entry : m_h2_sessions) {
            if (!entry.second) {
                continue;
            }
            wake_h2_waiters(*entry.second);
            if (entry.second->session) {
                entry.second->session->close();
            }
        }
        m_h2_sessions.clear();
        if (m_stream_pool) {
            m_stream_pool->shutdown();
        }
        m_budget->conns.clear();
        m_budget->idle_conns.clear();
        m_budget->idle_total = 0;
        m_budget->idle_order = 0;
    }

    ~Client() {
        shutdown();
        if (m_liveness) {
            m_liveness->owner = nullptr;
        }
    }

    // Go Transport.CloseIdleConnections analogue: closes pooled idle HTTP/1.1
    // connections, idle streaming connections and idle HTTP/2 sessions without
    // canceling in-flight requests or user-owned streams.
    void close_idle_connections() noexcept {
        std::vector<ConnectionKey> keys;
        keys.reserve(m_pool.size());
        for (const auto &entry : m_pool) {
            if (entry.second) {
                keys.push_back(entry.first);
            }
        }
        for (const auto &key : keys) {
            drop_idle_for(key);
        }
        for (auto it = m_h2_sessions.begin(); it != m_h2_sessions.end();) {
            auto &entry = it->second;
            if (entry && !entry->connecting && entry->session && entry->session->idle()) {
                entry->session->close();
                entry->budget.reset();
                it = m_h2_sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (m_stream_pool) {
            m_stream_pool->close_idle();
        }
    }

    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;

    RequestBuilder get(std::string url) { return RequestBuilder(*this, Method::Get, std::move(url)); }
    // GET/HEAD that may be sent as HTTP/3 0-RTT when a cached ticket exists.
    RequestBuilder get_zero_rtt(std::string url) { return RequestBuilder(*this, Method::Get0RTT, std::move(url)); }
    RequestBuilder head_zero_rtt(std::string url) { return RequestBuilder(*this, Method::Head0RTT, std::move(url)); }
    RequestBuilder post(std::string url) { return RequestBuilder(*this, Method::Post, std::move(url)); }
    RequestBuilder put(std::string url) { return RequestBuilder(*this, Method::Put, std::move(url)); }
    RequestBuilder del(std::string url) { return RequestBuilder(*this, Method::Delete, std::move(url)); }
    RequestBuilder head(std::string url) { return RequestBuilder(*this, Method::Head, std::move(url)); }
    RequestBuilder patch(std::string url) { return RequestBuilder(*this, Method::Patch, std::move(url)); }
    RequestBuilder request(Method method, std::string url) { return RequestBuilder(*this, method, std::move(url)); }

    [[nodiscard]] Version initial_observation_version(const std::optional<HttpVersionPolicy> &policy) const noexcept {
        const auto resolved = policy.value_or(m_config.default_version);
        if (resolved == HttpVersionPolicy::Http3) {
            return Version::Http3;
        }
        if (resolved == HttpVersionPolicy::Http2) {
            return Version::Http2;
        }
        return Version::Http11;
    }

    using WebSocketResult = Result<std::unique_ptr<WebSocket>>;

    capy::task<WebSocketResult> open_websocket(std::string url, Headers headers = {}) {
        return open_websocket(std::move(url), WebSocketOptions{}, std::move(headers));
    }

    capy::task<WebSocketResult> open_websocket(std::string url, WebSocketOptions options, Headers headers = {}) {
        const CancelToken bound_token = options.cancel_token;
        const Deadline bound_deadline = options.deadline;
        std::shared_ptr<detail::ClientObservation> observation;
        auto perform = [&]() -> capy::task<WebSocketResult> {
            auto parsed = detail::parse_url(url);
            if (!parsed.has_value() || (parsed->scheme != "ws" && parsed->scheme != "wss")) {
                co_return WebSocketResult{make_error_code(std::errc::invalid_argument), nullptr};
            }
            observation = detail::ClientObservation::start(
                m_config.observer, Method::Get, {}, parsed->tls ? "https" : "http", parsed->authority,
                parsed->path_query,
                m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed),
                options.user_context, headers, Version::Http11);
            auto [ec, ws] =
                co_await open_websocket_negotiated(*parsed, std::move(options), std::move(headers), observation);
            if (!ec && ws && bound_token.valid()) {
                ws->bind_cancel_token(bound_token, m_context);
            }
            co_return WebSocketResult{ec, std::move(ws)};
        };
        auto [ec, ws] =
            co_await detail::run_with_cancel<WebSocketResult>(bound_token, bound_deadline, std::move(perform));
        ec = normalize_cancel_error(ec);
        if (observation && !observation->finished()) {
            if (ec) {
                const bool cancelled = ec == make_error_code(std::errc::operation_canceled);
                observation->finish(ec, cancelled, false, false, cancel_reason_for(ec, bound_token));
            } else {
                observation->finish(Error{}, false, true, false);
            }
        }
        co_return WebSocketResult{ec, std::move(ws)};
    }

    capy::task<WebSocketResult> open_websocket_negotiated(const detail::ParsedUrl &parsed, WebSocketOptions options,
                                                          Headers headers,
                                                          std::shared_ptr<detail::ClientObservation> observation) {
        if (observation) {
            observation->note_get_conn();
        }
        auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(parsed), options.deadline);
        if (permit_ec) {
            co_return WebSocketResult{permit_ec, nullptr};
        }
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(parsed, true, raw, observation)) {
            co_return WebSocketResult{ec, nullptr};
        }
        const auto handshake_timeout = options.handshake_timeout;
        if (!parsed.tls) {
            if (observation) {
                observation->note_got_conn(false);
            }
            auto [ws_ec, ws] = co_await detail::websocket_handshake(std::move(raw), parsed, std::move(options),
                                                                    std::move(headers), m_config.max_header_bytes,
                                                                    handshake_timeout, std::move(observation));
            if (!ws_ec && ws) {
                ws->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
            }
            co_return WebSocketResult{ws_ec, std::move(ws)};
        }

        if (const auto ec = ensure_tls_context(false)) {
            co_return WebSocketResult{ec, nullptr};
        }
        auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
        if (!tls) {
            co_return WebSocketResult{make_error_code(std::errc::connection_reset), nullptr};
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return WebSocketResult{handshake_ec, nullptr};
        }
        if (observation) {
            observation->note_got_conn(false);
        }
        auto [ws_ec, ws] =
            co_await detail::websocket_handshake(std::move(*tls), parsed, std::move(options), std::move(headers),
                                                 m_config.max_header_bytes, handshake_timeout, std::move(observation));
        if (!ws_ec && ws) {
            ws->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
        }
        co_return WebSocketResult{ws_ec, std::move(ws)};
    }

    capy::task<Result<ClientResponse>> send(Method method, std::string url, Headers headers, std::string body,
                                            RequestOptions options = {}) {
        const CancelToken bound_token = options.cancel_token;
        const Deadline bound_deadline = options.deadline;
        auto run_request = [&]() -> capy::task<Result<ClientResponse>> {
            if (bound_deadline.has_value() && *bound_deadline <= std::chrono::steady_clock::now()) {
                co_return Result<ClientResponse>{make_error_code(std::errc::timed_out), {}};
            }
            if (options.method_token.empty() && method == Method::Unknown) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            const std::string_view method_text = options.method_token.empty() ? std::string_view{to_string(method)}
                                                                              : std::string_view{options.method_token};
            if (!is_http_token(method_text)) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            // 0-RTT replays the request before the handshake, so only safe methods
            // are accepted (RFC 9114 §9.2.1 / RFC 9110 §9.2.2).
            if (is_zero_rtt(method)) {
                options.allow_zero_rtt = true;
            }
            if (!options.method_token.empty()) {
                method = method_from_string(options.method_token);
            }
            method = wire_method(method);
            if (options.allow_zero_rtt && (method != Method::Get && method != Method::Head
                                               ? true
                                               : (!options.method_token.empty() && options.method_token != "GET" &&
                                                  options.method_token != "HEAD"))) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            auto observation_slot = std::make_shared<SendObservationSlot>();
            const auto normalize_cancel = [](Error ec) { return normalize_cancel_error(ec); };
            // Client.Timeout plus an explicit per-request Deadline collapse to
            // one budget; expiry returns timed_out (not a cancellation).
            std::chrono::milliseconds request_budget = m_config.request_timeout;
            if (bound_deadline.has_value()) {
                const auto remaining = detail::remaining_budget(bound_deadline);
                if (remaining.count() <= 0) {
                    co_return Result<ClientResponse>{make_error_code(std::errc::timed_out), {}};
                }
                if (request_budget.count() <= 0 || remaining < request_budget) {
                    request_budget = remaining;
                }
            }
            if (request_budget.count() > 0) {
                auto [raw_ec, response] = co_await corosio::timeout(
                    send_impl(method, std::move(url), std::move(headers), std::move(body), options, observation_slot),
                    request_budget);
                const Error ec = normalize_cancel(raw_ec);
                if (observation_slot->observation && !observation_slot->observation->finished()) {
                    const Error final_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                    const bool cancelled = final_ec == std::errc::operation_canceled;
                    const CancelReason reason = cancelled && bound_token.valid() && bound_token.cancelled()
                                                    ? bound_token.cause()
                                                    : CancelReason::CallerCanceled;
                    observation_slot->observation->finish(final_ec, cancelled, false, false, reason);
                    observation_slot->observation.reset();
                }
                // A body-phase failure still carries the parsed head; only a timeout
                // (or a failure before the head) leaves status == 0.
                co_return Result<ClientResponse>{ec, std::move(response)};
            }
            auto [raw_ec, response] = co_await send_impl(method, std::move(url), std::move(headers), std::move(body),
                                                         options, observation_slot);
            const Error ec = normalize_cancel(raw_ec);
            if (observation_slot->observation && !observation_slot->observation->finished()) {
                const bool cancelled = ec == std::errc::operation_canceled;
                const CancelReason reason = cancelled && bound_token.valid() && bound_token.cancelled()
                                                ? bound_token.cause()
                                                : CancelReason::CallerCanceled;
                observation_slot->observation->finish(ec, cancelled, false, false, reason);
                observation_slot->observation.reset();
            }
            co_return Result<ClientResponse>{ec, std::move(response)};
        };

        co_return co_await detail::run_with_cancel<Result<ClientResponse>>(bound_token, Deadline{},
                                                                           std::move(run_request));
    }

    using SseResult = Result<std::unique_ptr<SseStream>>;

    capy::task<SseResult> open_sse(std::string url, SseOptions options = {}) {
        const CancelToken bound_token = options.cancel_token;
        const Deadline bound_deadline = options.deadline;
        std::shared_ptr<detail::ClientObservation> observation;
        auto perform = [&]() -> capy::task<SseResult> {
            auto parsed = detail::parse_url(url);
            if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
                co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
            }
            if (options.deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (*options.deadline <= now) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                const Deadline effective =
                    detail::earliest(options.deadline, detail::deadline_after(options.request_timeout));
                if (*effective <= now) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                options.deadline = effective;
                options.request_timeout = detail::remaining_budget(effective);
            }
            maybe_sweep();
            observation = detail::ClientObservation::start(
                m_config.observer, Method::Get, {}, parsed->scheme, parsed->authority, parsed->path_query,
                m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed),
                options.user_context, options.headers, initial_observation_version(options.version));
            const auto request_deadline =
                options.deadline.has_value() ? options.deadline : detail::deadline_after(options.request_timeout);
            auto [ec, stream] =
                co_await open_sse_negotiated(*parsed, std::move(options), observation, request_deadline);
            if (!ec && stream && bound_token.valid()) {
                stream->bind_cancel_token(bound_token, m_context);
            }
            co_return SseResult{ec, std::move(stream)};
        };
        auto [ec, stream] =
            co_await detail::run_with_cancel<SseResult>(bound_token, bound_deadline, std::move(perform));
        ec = normalize_cancel_error(ec);
        if (ec && observation && !observation->finished()) {
            const bool cancelled = ec == make_error_code(std::errc::operation_canceled);
            observation->finish(ec, cancelled, false, false, cancel_reason_for(ec, bound_token));
        }
        co_return SseResult{ec, std::move(stream)};
    }

    capy::task<SseResult> open_sse_negotiated(const detail::ParsedUrl &parsed, SseOptions options,
                                              std::shared_ptr<detail::ClientObservation> observation,
                                              detail::Deadline request_deadline = {}) {
        if (observation) {
            observation->note_get_conn();
        }
        const auto apply_remaining = [&]() -> Error {
            if (!request_deadline.has_value()) {
                return Error{};
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= *request_deadline) {
                return make_error_code(std::errc::timed_out);
            }
            options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(*request_deadline - now);
            return Error{};
        };
        const HttpVersionPolicy policy = options.version.value_or(HttpVersionPolicy::Http11);
        if (policy == HttpVersionPolicy::Http3 || policy == HttpVersionPolicy::Http2Upgrade) {
            co_return SseResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        const bool auto_policy = policy == HttpVersionPolicy::Auto;
        const bool want_h2 = policy == HttpVersionPolicy::Http2 || (auto_policy && m_config.enable_http2);
        if (want_h2 && m_config.keep_alive) {
            const ConnectionKey h2_key = connection_key(parsed);
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, parsed, session, alpn_h2, session_reused,
                                                                h1_stream, observation, request_deadline)) {
                    co_return SseResult{ec, nullptr};
                }
                if (!session) {
                    if (!auto_policy) {
                        co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                    if (const auto budget_ec = apply_remaining()) {
                        co_return SseResult{budget_ec, nullptr};
                    }
                    const bool fallback_waiter = h1_stream == nullptr;
                    co_return co_await open_sse_h1(parsed, std::move(options), std::move(h1_stream), observation,
                                                   fallback_waiter);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                StreamOptions stream_options;
                stream_options.method = Method::Get;
                stream_options.headers = options.headers;
                // Same precedence as the h1 handshake: SSE owns these fields.
                stream_options.headers.erase(field::accept);
                stream_options.headers.erase(field::cache_control);
                stream_options.headers.erase("last-event-id");
                stream_options.headers.add_lower(field::accept, "text/event-stream");
                stream_options.headers.add_lower(field::cache_control, "no-cache");
                if (!options.last_event_id.empty()) {
                    if (contains_invalid_field_value(options.last_event_id)) {
                        co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
                    }
                    stream_options.headers.add_lower("last-event-id", options.last_event_id);
                }
                stream_options.max_header_bytes = m_config.max_header_bytes;
                if (const auto budget_ec = apply_remaining()) {
                    co_return SseResult{budget_ec, nullptr};
                }
                stream_options.request_timeout = options.request_timeout;
                stream_options.deadline = options.deadline;
                auto transport = std::make_shared<detail::H2SessionStreamTransport>(
                    session, Method::Get, parsed.path_query, std::move(stream_options), m_config, /*end_stream=*/true,
                    observation);
                if (const auto ec = co_await transport->start(m_context)) {
                    transport->close();
                    if (attempt == 0 && detail::is_retryable_transport_error(ec)) {
                        continue;
                    }
                    co_return SseResult{ec, nullptr};
                }
                if (const auto ec = co_await transport->read_head()) {
                    transport->close();
                    co_return SseResult{ec, nullptr};
                }
                const int status = transport->head().status;
                const Headers response_headers = transport->head().headers;
                if (observation) {
                    observation->note_response_head(status, Version::Http2, response_headers);
                }
                if (status != 200) {
                    transport->close();
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (options.require_event_stream) {
                    const auto content_type = response_headers.get(field::content_type);
                    const std::string_view media_type = content_type.has_value()
                                                            ? trim_ows(content_type->substr(0, content_type->find(';')))
                                                            : std::string_view{};
                    if (!content_type.has_value() || !iequals_ci(media_type, "text/event-stream")) {
                        transport->close();
                        co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                }
                co_return SseResult{
                    Error{}, std::make_unique<SseStream>(std::move(transport), status, response_headers, observation)};
            }
        }
        if (want_h2) {
            auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(parsed), request_deadline);
            if (permit_ec) {
                co_return SseResult{permit_ec, nullptr};
            }
            std::unique_ptr<ClientByteStream> h2_stream;
            bool alpn_h2 = false;
            Error connect_ec{};
            if (request_deadline.has_value()) {
                if (*request_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [wait_ec] = co_await corosio::timeout(
                    dial_result(connect_stream(parsed, true, h2_stream, alpn_h2, observation)),
                    detail::remaining_budget(*request_deadline));
                connect_ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
            } else {
                connect_ec = co_await connect_stream(parsed, true, h2_stream, alpn_h2, observation);
            }
            if (connect_ec) {
                co_return SseResult{connect_ec, nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            if (parsed.tls && !alpn_h2) {
                if (!auto_policy) {
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return SseResult{budget_ec, nullptr};
                }
                auto [ec, stream] = co_await detail::sse_handshake(std::move(*h2_stream), parsed, std::move(options),
                                                                   m_config.max_header_bytes, {}, {},
                                                                   effective_stream_head_timeout(m_config), nullptr,
                                                                   observation, stream_head_is_request_cap(m_config));
                if (!ec && stream) {
                    stream->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
                }
                co_return SseResult{ec, std::move(stream)};
            }
            StreamOptions stream_options;
            stream_options.method = Method::Get;
            stream_options.headers = std::move(options.headers);
            // Same precedence as the h1 handshake: SSE owns these fields.
            stream_options.headers.erase(field::accept);
            stream_options.headers.erase(field::cache_control);
            stream_options.headers.erase("last-event-id");
            stream_options.headers.add_lower(field::accept, "text/event-stream");
            stream_options.headers.add_lower(field::cache_control, "no-cache");
            if (!options.last_event_id.empty()) {
                if (contains_invalid_field_value(options.last_event_id)) {
                    co_return SseResult{make_error_code(std::errc::invalid_argument), nullptr};
                }
                stream_options.headers.add_lower("last-event-id", options.last_event_id);
            }
            stream_options.max_header_bytes = m_config.max_header_bytes;
            if (const auto budget_ec = apply_remaining()) {
                co_return SseResult{budget_ec, nullptr};
            }
            stream_options.request_timeout = options.request_timeout;
            stream_options.deadline = options.deadline;
            auto transport = std::make_shared<detail::H2StreamTransport>(
                std::move(h2_stream), parsed, std::move(stream_options), m_config, /*end_stream=*/true, observation);
            if (const auto ec = co_await transport->start(m_context)) {
                transport->close();
                co_return SseResult{ec, nullptr};
            }
            if (const auto ec = co_await transport->read_head()) {
                transport->close();
                co_return SseResult{ec, nullptr};
            }
            const auto &head = transport->head();
            if (observation) {
                observation->note_response_head(head.status, Version::Http2, head.headers);
            }
            if (head.status != 200) {
                transport->close();
                co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
            }
            if (options.require_event_stream) {
                const auto content_type = head.headers.get(field::content_type);
                const std::string_view media_type = content_type.has_value()
                                                        ? trim_ows(content_type->substr(0, content_type->find(';')))
                                                        : std::string_view{};
                if (!content_type.has_value() || !iequals_ci(media_type, "text/event-stream")) {
                    transport->close();
                    co_return SseResult{make_error_code(std::errc::protocol_error), nullptr};
                }
            }
            auto sse = std::make_unique<SseStream>(std::move(transport), head.status, head.headers, observation);
            sse->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
            co_return SseResult{Error{}, std::move(sse)};
        }

        if (const auto budget_ec = apply_remaining()) {
            co_return SseResult{budget_ec, nullptr};
        }
        co_return co_await open_sse_h1(parsed, std::move(options), nullptr, observation);
    }

    using StreamResult = Result<std::unique_ptr<ClientStream>>;

    capy::task<StreamResult> open_stream(std::string url, StreamOptions options) {
        const CancelToken bound_token = options.cancel_token;
        const Deadline bound_deadline = options.deadline;
        std::shared_ptr<detail::ClientObservation> observation;
        auto perform = [&]() -> capy::task<StreamResult> {
            auto parsed = detail::parse_url(url);
            if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
                co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
            }
            if (options.deadline.has_value()) {
                const auto now = std::chrono::steady_clock::now();
                if (*options.deadline <= now) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                const Deadline effective =
                    detail::earliest(options.deadline, detail::deadline_after(options.request_timeout));
                if (*effective <= now) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                options.deadline = effective;
                options.request_timeout = detail::remaining_budget(effective);
            }
            if (options.method_token.empty()) {
                if (options.method == Method::Unknown) {
                    co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
                }
            } else {
                if (!is_http_token(options.method_token)) {
                    co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
                }
                options.method = method_from_string(options.method_token);
            }
            if (!options.host_header.empty()) {
                if (!detail::valid_request_authority(options.host_header)) {
                    co_return StreamResult{make_error_code(std::errc::invalid_argument), nullptr};
                }
                options.headers.erase(field::host);
                options.headers.add_lower(field::host, options.host_header);
            }
            maybe_sweep();
            if (options.max_header_bytes == StreamOptions{}.max_header_bytes) {
                options.max_header_bytes = m_config.max_header_bytes;
            }
            // Go's transport advertises gzip itself and decodes the streamed body;
            // an explicit Accept-Encoding belongs to the caller.
            if (m_config.auto_decompress && options.connect_protocol.empty() && options.method != Method::Head &&
                !options.headers.contains(field::accept_encoding) && !options.headers.contains(field::range)) {
                const std::string value = detail::accept_encoding_value(m_config);
                if (!value.empty()) {
                    options.headers.add(field::accept_encoding, value);
                    options.auto_decompress = true;
                    if (options.max_body_bytes == 0) {
                        options.max_body_bytes = m_config.max_body_bytes;
                    }
                }
            }

            if (options.expect_continue_timeout == StreamOptions{}.expect_continue_timeout) {
                options.expect_continue_timeout = m_config.expect_continue_timeout;
            }
            observation = detail::ClientObservation::start(
                m_config.observer, options.method, {}, parsed->scheme, parsed->authority, parsed->path_query,
                m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed),
                options.user_context, options.headers);
            const auto request_deadline =
                options.deadline.has_value() ? options.deadline : detail::deadline_after(options.request_timeout);
            auto [ec, stream] =
                co_await open_stream_negotiated(*parsed, std::move(options), observation, request_deadline);
            if (!ec && stream && bound_token.valid()) {
                stream->bind_cancel_token(bound_token, m_context);
            }
            co_return StreamResult{ec, std::move(stream)};
        };
        auto [ec, stream] =
            co_await detail::run_with_cancel<StreamResult>(bound_token, bound_deadline, std::move(perform));
        ec = normalize_cancel_error(ec);
        if (ec && observation && !observation->finished()) {
            const bool cancelled = ec == make_error_code(std::errc::operation_canceled);
            observation->finish(ec, cancelled, false, false, cancel_reason_for(ec, bound_token));
        }
        co_return StreamResult{ec, std::move(stream)};
    }

    capy::task<StreamResult> open_stream_negotiated(const detail::ParsedUrl &parsed, StreamOptions options,
                                                    std::shared_ptr<detail::ClientObservation> observation,
                                                    detail::Deadline request_deadline = {}) {
        if (observation) {
            observation->note_get_conn();
        }
        const auto apply_remaining = [&]() -> Error {
            if (!request_deadline.has_value()) {
                return Error{};
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= *request_deadline) {
                return make_error_code(std::errc::timed_out);
            }
            options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(*request_deadline - now);
            return Error{};
        };
        const HttpVersionPolicy policy = options.version.value_or(HttpVersionPolicy::Http11);
        if (policy == HttpVersionPolicy::Http3 || policy == HttpVersionPolicy::Http2Upgrade) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        const bool auto_policy = policy == HttpVersionPolicy::Auto;
        const bool want_h2 = policy == HttpVersionPolicy::Http2 || (auto_policy && m_config.enable_http2);
        const bool request_end_stream = !options.request_has_body && options.connect_protocol.empty();
        if (!options.connect_protocol.empty() && !want_h2) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        if (want_h2 && m_config.keep_alive) {
            const Method method = options.method;
            const bool auto_decompress = options.auto_decompress;
            const std::size_t max_body_bytes = options.max_body_bytes;
            const std::size_t max_header_bytes = options.max_header_bytes;
            const ConnectionKey h2_key = connection_key(parsed);
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, parsed, session, alpn_h2, session_reused,
                                                                h1_stream, observation, request_deadline)) {
                    co_return StreamResult{ec, nullptr};
                }
                if (!session) {
                    if (!auto_policy) {
                        co_return StreamResult{make_error_code(std::errc::protocol_error), nullptr};
                    }
                    if (!options.connect_protocol.empty()) {
                        co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
                    }
                    if (const auto budget_ec = apply_remaining()) {
                        co_return StreamResult{budget_ec, nullptr};
                    }
                    const bool fallback_waiter = h1_stream == nullptr;
                    co_return co_await open_stream_h1(parsed, std::move(options), std::move(h1_stream), observation,
                                                      fallback_waiter);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return StreamResult{budget_ec, nullptr};
                }
                auto transport = std::make_shared<detail::H2SessionStreamTransport>(
                    session, method, parsed.path_query, options, m_config, request_end_stream, observation);
                if (const auto ec = co_await transport->start(m_context)) {
                    transport->close();
                    if (attempt == 0 && is_idempotent(method) && detail::is_retryable_transport_error(ec)) {
                        continue;
                    }
                    co_return StreamResult{ec, nullptr};
                }
                co_return StreamResult{Error{}, std::make_unique<ClientStream>(
                                                    std::move(transport), method, auto_decompress, max_body_bytes,
                                                    max_header_bytes, observation, options.body_idle_timeout)};
            }
        }
        if (want_h2) {
            auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(parsed), request_deadline);
            if (permit_ec) {
                co_return StreamResult{permit_ec, nullptr};
            }
            std::unique_ptr<ClientByteStream> h2_stream;
            bool alpn_h2 = false;
            Error connect_ec{};
            if (request_deadline.has_value()) {
                if (*request_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [wait_ec] = co_await corosio::timeout(
                    dial_result(connect_stream(parsed, true, h2_stream, alpn_h2, observation)),
                    detail::remaining_budget(*request_deadline));
                connect_ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
            } else {
                connect_ec = co_await connect_stream(parsed, true, h2_stream, alpn_h2, observation);
            }
            if (connect_ec) {
                co_return StreamResult{connect_ec, nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            if (parsed.tls && !alpn_h2) {
                if (!auto_policy) {
                    co_return StreamResult{make_error_code(std::errc::protocol_error), nullptr};
                }
                if (!options.connect_protocol.empty()) {
                    co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
                }
                if (const auto budget_ec = apply_remaining()) {
                    co_return StreamResult{budget_ec, nullptr};
                }
                // ALPN chose http/1.1: reuse the connection for the h1 stream.
                auto [ec, stream] = co_await detail::stream_handshake(
                    std::move(*h2_stream), parsed, std::move(options), {}, {}, effective_stream_head_timeout(m_config),
                    nullptr, observation, stream_head_is_request_cap(m_config));
                if (!ec && stream) {
                    stream->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
                }
                co_return StreamResult{ec, std::move(stream)};
            }
            const Method method = options.method;
            const bool auto_decompress = options.auto_decompress;
            const std::size_t max_body_bytes = options.max_body_bytes;
            const std::size_t max_header_bytes = options.max_header_bytes;
            if (const auto budget_ec = apply_remaining()) {
                co_return StreamResult{budget_ec, nullptr};
            }
            const auto body_idle_timeout = options.body_idle_timeout;
            auto transport = std::make_shared<detail::H2StreamTransport>(
                std::move(h2_stream), parsed, std::move(options), m_config, request_end_stream, observation);
            if (const auto ec = co_await transport->start(m_context)) {
                co_return StreamResult{ec, nullptr};
            }
            auto client_stream =
                std::make_unique<ClientStream>(std::move(transport), method, auto_decompress, max_body_bytes,
                                               max_header_bytes, observation, body_idle_timeout);
            client_stream->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
            co_return StreamResult{Error{}, std::move(client_stream)};
        }

        if (!options.connect_protocol.empty()) {
            co_return StreamResult{make_error_code(std::errc::operation_not_supported), nullptr};
        }
        if (const auto budget_ec = apply_remaining()) {
            co_return StreamResult{budget_ec, nullptr};
        }
        co_return co_await open_stream_h1(parsed, std::move(options), nullptr, observation);
    }

    capy::task<StreamResult> open_extended_connect(std::string url, std::string protocol, Headers headers = {},
                                                   StreamOptions options = {}) {
        options.method = Method::Connect;
        options.method_token = "CONNECT";
        options.connect_protocol = std::move(protocol);
        options.headers = std::move(headers);
        options.request_has_body = false;
        return open_stream(std::move(url), std::move(options));
    }

    capy::task<StreamResult> open_stream(std::string url, Method method = Method::Get, Headers headers = {}) {
        StreamOptions options;
        options.method = method;
        options.headers = std::move(headers);
        return open_stream(std::move(url), std::move(options));
    }

  private:
    // Applied after connect() on every client-owned TCP socket: set_option
    // needs an open descriptor. Failure is ignored; TCP_NODELAY is a latency
    // optimisation, not a correctness requirement.
    void configure_socket(corosio::tcp_socket &socket) const {
        if (m_config.tcp_no_delay) {
            (void)socket.set_option(corosio::socket_option::no_delay{true});
        }
    }

    // Enable keepalive through corosio's socket option; no native descriptor
    // access is needed.
    void configure_keepalive(corosio::tcp_socket &socket) const {
        if (m_config.tcp_keep_alive) {
            (void)socket.set_option(corosio::socket_option::keep_alive{true});
        }
    }

    // Idle HTTP/1.1 connections keyed by connect method (Go net/http model).
    // The Client is single-executor, so no mutex is needed: requests either take
    // an idle stream, dial, or park on an async_event until a slot frees.
    struct ConnectionKey {
        bool tls = false;
        std::string host;
        std::uint16_t port = 0;
        bool via_proxy = false;
        ProxyKind proxy_kind = ProxyKind::None;
        std::string proxy_host;
        std::uint16_t proxy_port = 0;

        bool operator==(const ConnectionKey &) const = default;
    };

    struct ConnectionKeyHash {
        std::size_t operator()(const ConnectionKey &key) const noexcept {
            std::size_t h = std::hash<std::string>{}(key.host);
            const auto mix = [&h](std::size_t value) { h ^= value + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
            mix(key.tls ? 1u : 0u);
            mix(key.port);
            mix(key.via_proxy ? 1u : 0u);
            mix(static_cast<std::size_t>(key.proxy_kind));
            mix(std::hash<std::string>{}(key.proxy_host));
            mix(key.proxy_port);
            return h;
        }
    };

    // Shared connection budget across the send() pool and the streaming pool.
    // `conns` counts dialing + active + idle connections per key; `idle_total`
    // and `idle_order` give both pools one global idle cap and LRU clock.
    struct PoolBudget {
        std::unordered_map<ConnectionKey, std::size_t, ConnectionKeyHash> conns;
        std::unordered_map<ConnectionKey, std::size_t, ConnectionKeyHash> idle_conns;
        std::size_t idle_total = 0;
        std::uint64_t idle_order = 0;
    };

    // HTTP/1.1 streaming connections are owned directly by ClientStream /
    // SseStream while active; once both request and a self-delimited response
    // complete they return here for reuse by later streams. The pool keeps its
    // own shared state so a stream's release hook stays valid even after the
    // Client is gone (the stream then simply closes its socket).
    struct IdleStreamMonitor {
        std::stop_source stop;
        capy::async_event done;
        bool started = false;
        bool finished = false;
        bool detached = false;
        bool bad = false; // watcher observed EOF/data/error before/without our detach
    };

    struct IdleStreamSlot {
        explicit IdleStreamSlot(ClientByteStream s) : stream(std::move(s)) {}
        ClientByteStream stream;
        IdleStreamMonitor monitor;
    };

    struct IdleStreamConnection {
        std::shared_ptr<IdleStreamSlot> slot;
        std::chrono::steady_clock::time_point idle_since{};
        std::uint64_t order = 0;
    };

    struct StreamPoolState {
        ConnectionKey key;
        std::deque<IdleStreamConnection> idle;
        std::size_t conns = 0; // dialing + active + idle
        std::deque<capy::async_event *> waiters;
        std::unique_ptr<ClientByteStream> handoff;
    };

    class StreamPool : public std::enable_shared_from_this<StreamPool> {
      public:
        StreamPool(corosio::io_context &context, const ClientConfig &config, std::shared_ptr<PoolBudget> budget,
                   Client *owner)
            : m_context(context), m_config(config), m_budget(std::move(budget)), m_owner(owner) {}

        struct Lease final : detail::H1StreamLease {
            std::shared_ptr<StreamPool> pool;
            ConnectionKey key;
            bool released = false;

            ~Lease() override {
                if (!released && pool) {
                    pool->release_slot(key);
                }
            }
            void release(ClientByteStream stream, bool reusable) noexcept override {
                released = true;
                if (pool) {
                    pool->release_stream(key, std::move(stream), reusable);
                }
            }
        };

        std::shared_ptr<detail::H1StreamLease> make_lease(const ConnectionKey &key) {
            auto lease = std::make_shared<Lease>();
            lease->pool = shared_from_this();
            lease->key = key;
            return lease;
        }

        void claim_slot(const ConnectionKey &key) {
            auto state = state_for(key);
            inc_conns(*state);
        }

        void ensure_timer() {
            if (m_timer_running || m_shutdown || m_config.idle_connection_timeout.count() <= 0) {
                return;
            }
            m_timer_running = true;
            auto self = shared_from_this();
            capy::run_async(m_context.get_executor(), m_stop.get_token())(timer_loop(std::move(self)));
        }

        std::shared_ptr<StreamPoolState> state_for(const ConnectionKey &key) {
            auto &slot = m_states[key];
            if (!slot) {
                slot = std::make_shared<StreamPoolState>();
                slot->key = key;
            }
            return slot;
        }

        [[nodiscard]] std::size_t conns_for(const ConnectionKey &key) const {
            const auto it = m_budget->conns.find(key);
            return it == m_budget->conns.end() ? 0 : it->second;
        }

        void inc_conns(StreamPoolState &state) {
            auto &count = m_budget->conns[state.key];
            ++state.conns;
            ++count;
        }

        void dec_conns(StreamPoolState &state) noexcept {
            if (state.conns > 0) {
                --state.conns;
            }
            if (auto it = m_budget->conns.find(state.key); it != m_budget->conns.end() && it->second > 0) {
                if (--it->second == 0) {
                    m_budget->conns.erase(it);
                }
            }
            if (m_owner != nullptr) {
                m_owner->wake_pool_waiters(state.key);
            }
        }

        [[nodiscard]] bool has_waiters(const ConnectionKey &key) const {
            const auto it = m_states.find(key);
            return it != m_states.end() && it->second && !it->second->waiters.empty();
        }

        void wake_waiters(const ConnectionKey &key) {
            const auto it = m_states.find(key);
            if (it != m_states.end() && it->second) {
                wake_one(*it->second);
            }
        }

        [[nodiscard]] std::uint64_t oldest_idle_order() const {
            std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
            for (const auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                for (const auto &idle : entry.second->idle) {
                    oldest = std::min(oldest, idle.order);
                }
            }
            return oldest;
        }

        static void wake_one(StreamPoolState &state) {
            if (state.waiters.empty()) {
                return;
            }
            capy::async_event *event = state.waiters.front();
            state.waiters.pop_front();
            event->set();
        }

        [[nodiscard]] bool idle_expired(const IdleStreamConnection &conn) const noexcept {
            return m_config.idle_connection_timeout.count() > 0 &&
                   std::chrono::steady_clock::now() - conn.idle_since >= m_config.idle_connection_timeout;
        }

        void note_idle_added(const ConnectionKey &key) {
            ++m_budget->idle_total;
            ++m_budget->idle_conns[key];
        }

        void note_idle_removed(const ConnectionKey &key) noexcept {
            if (m_budget->idle_total > 0) {
                --m_budget->idle_total;
            }
            if (auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end() && it->second > 0) {
                if (--it->second == 0) {
                    m_budget->idle_conns.erase(it);
                }
            }
        }

        [[nodiscard]] std::size_t idle_conns_for(const ConnectionKey &key) const {
            const auto it = m_budget->idle_conns.find(key);
            return it == m_budget->idle_conns.end() ? 0 : it->second;
        }

        static void detach_monitor(const std::shared_ptr<IdleStreamSlot> &slot) noexcept {
            if (!slot) {
                return;
            }
            slot->monitor.detached = true;
            if (slot->monitor.started && !slot->monitor.finished) {
                slot->monitor.stop.request_stop();
            }
        }

        capy::task<Result<std::unique_ptr<ClientByteStream>>> pop_idle(const ConnectionKey &key,
                                                                       StreamPoolState &state) {
            while (!state.idle.empty()) {
                if (m_shutdown || (m_owner != nullptr && m_owner->m_shutdown)) {
                    co_return Result<std::unique_ptr<ClientByteStream>>{make_error_code(std::errc::connection_reset),
                                                                        nullptr};
                }
                IdleStreamConnection candidate = std::move(state.idle.back());
                state.idle.pop_back();
                note_idle_removed(key);
                if (!candidate.slot || idle_expired(candidate)) {
                    detach_monitor(candidate.slot);
                    dec_conns(state);
                    continue;
                }
                auto &monitor = candidate.slot->monitor;
                monitor.detached = true;
                if (monitor.started && !monitor.finished) {
                    monitor.stop.request_stop();
                    auto [wait_ec] = co_await corosio::timeout(monitor.done.wait(), std::chrono::milliseconds{100});
                    if (wait_ec == capy::cond::timeout) {
                        // Watcher did not stop; cancel its stream so its parked
                        // read unwinds, then abandon this slot (never reuse a
                        // stream with a read still attached).
                        candidate.slot->stream.cancel();
                        dec_conns(state);
                        prune_empty(key, state);
                        continue;
                    }
                    if (wait_ec) {
                        // Cancellation: do not move the stream from under the
                        // watcher's still-parked read.
                        dec_conns(state);
                        prune_empty(key, state);
                        co_return Result<std::unique_ptr<ClientByteStream>>{wait_ec, nullptr};
                    }
                }
                if (monitor.bad) {
                    dec_conns(state);
                    continue;
                }
                if (m_shutdown || (m_owner != nullptr && m_owner->m_shutdown)) {
                    candidate.slot->stream.cancel();
                    dec_conns(state);
                    prune_empty(key, state);
                    co_return Result<std::unique_ptr<ClientByteStream>>{make_error_code(std::errc::connection_reset),
                                                                        nullptr};
                }
                co_return Result<std::unique_ptr<ClientByteStream>>{
                    Error{}, std::make_unique<ClientByteStream>(std::move(candidate.slot->stream))};
            }
            co_return Result<std::unique_ptr<ClientByteStream>>{Error{}, nullptr};
        }

        void prune_empty(const ConnectionKey &key, const StreamPoolState &state) noexcept {
            if (state.conns != 0 || !state.idle.empty() || !state.waiters.empty()) {
                return;
            }
            auto it = m_states.find(key);
            if (it != m_states.end() && it->second.get() == &state) {
                m_states.erase(it);
            }
        }

        void release_slot(const ConnectionKey &key) noexcept {
            auto it = m_states.find(key);
            if (it == m_states.end()) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            dec_conns(*state);
            wake_one(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                m_states.erase(it);
            }
        }

        // Closes one idle connection for `key` (oldest first) to free a shared
        // slot for a waiter in the send pool.
        bool evict_idle_for(const ConnectionKey &key) {
            auto it = m_states.find(key);
            if (it == m_states.end() || !it->second) {
                return false;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            if (state->idle.empty()) {
                return false;
            }
            std::size_t index = 0;
            for (std::size_t i = 1; i < state->idle.size(); ++i) {
                if (state->idle[i].order < state->idle[index].order) {
                    index = i;
                }
            }
            detach_monitor(state->idle[index].slot);
            state->idle.erase(state->idle.begin() + static_cast<std::ptrdiff_t>(index));
            note_idle_removed(key);
            dec_conns(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                m_states.erase(it);
            }
            return true;
        }

        void drop_oldest_idle() {
            std::shared_ptr<StreamPoolState> victim;
            ConnectionKey victim_key;
            std::size_t index = 0;
            std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
            for (auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                StreamPoolState &state = *entry.second;
                for (std::size_t i = 0; i < state.idle.size(); ++i) {
                    if (state.idle[i].order < oldest) {
                        oldest = state.idle[i].order;
                        victim = entry.second;
                        victim_key = entry.first;
                        index = i;
                    }
                }
            }
            if (victim) {
                detach_monitor(victim->idle[index].slot);
                victim->idle.erase(victim->idle.begin() + static_cast<std::ptrdiff_t>(index));
                note_idle_removed(victim_key);
                dec_conns(*victim);
                wake_one(*victim);
                if (victim->conns == 0 && victim->idle.empty() && victim->waiters.empty()) {
                    m_states.erase(victim_key);
                }
            }
        }

        void release_stream(const ConnectionKey &key, ClientByteStream stream, bool reusable) noexcept {
            auto it = m_states.find(key);
            if (it == m_states.end()) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            if (m_shutdown || !reusable || !m_config.keep_alive) {
                dec_conns(*state);
                wake_one(*state);
                if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                    m_states.erase(it);
                }
                return;
            }
            std::shared_ptr<IdleStreamSlot> held;
            try {
                held = std::make_shared<IdleStreamSlot>(std::move(stream));
            } catch (...) {
                // noexcept release: drop the connection instead of terminating.
                dec_conns(*state);
                wake_one(*state);
                if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                    m_states.erase(it);
                }
                return;
            }
            const auto park_idle = [&] {
                if (state->idle.size() < m_config.max_idle_connections_per_host &&
                    idle_conns_for(state->key) < m_config.max_idle_connections_per_host) {
                    if (m_config.max_idle_connections != 0 && m_budget->idle_total >= m_config.max_idle_connections) {
                        if (m_owner != nullptr) {
                            m_owner->evict_oldest_idle();
                        } else {
                            drop_oldest_idle();
                        }
                    }
                    if (m_config.max_connections_per_host != 0 &&
                        conns_for(state->key) >= m_config.max_connections_per_host && state->waiters.empty() &&
                        m_owner != nullptr && m_owner->pool_has_waiters(state->key)) {
                        held.reset();
                        dec_conns(*state);
                        return;
                    }
                    bool pushed = false;
                    try {
                        state->idle.push_back(
                            IdleStreamConnection{held, std::chrono::steady_clock::now(), ++m_budget->idle_order});
                        pushed = true;
                        note_idle_added(state->key);
                    } catch (...) {
                        if (pushed) {
                            state->idle.pop_back();
                        }
                        held.reset();
                        dec_conns(*state);
                        return;
                    }
                    // Park a read on each idle socket like Go's persistConn
                    // reader, so a peer FIN is noticed before the slot is
                    // handed to the next request. User-supplied erased streams
                    // cannot be cancelled/stopped, so do not park a read on
                    // them (pop_idle would block forever).
                    if (held->stream.cancellable()) {
                        auto self = shared_from_this();
                        auto &monitor = held->monitor;
                        monitor.started = true;
                        try {
                            capy::run_async(m_context.get_executor(),
                                            monitor.stop.get_token())(watch_idle(std::move(self), state->key, held));
                        } catch (...) {
                            monitor.started = false;
                        }
                    }
                } else {
                    held.reset();
                    dec_conns(*state);
                }
            };
            if (!state->waiters.empty()) {
                if (!state->handoff) {
                    try {
                        state->handoff = std::make_unique<ClientByteStream>(std::move(held->stream));
                    } catch (...) {
                        held.reset();
                        dec_conns(*state);
                    }
                } else {
                    park_idle();
                    ensure_timer();
                }
            } else {
                park_idle();
                ensure_timer();
            }
            wake_one(*state);
            if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                // park_idle() starts watch_idle(), which may complete inline and
                // erase this entry (via remove_idle_slot) before we get here, so
                // the iterator `it` may already be invalid. Erase by key.
                m_states.erase(key);
            }
        }

        void sweep() {
            for (auto it = m_states.begin(); it != m_states.end();) {
                if (!it->second) {
                    it = m_states.erase(it);
                    continue;
                }
                StreamPoolState &state = *it->second;
                for (auto jt = state.idle.begin(); jt != state.idle.end();) {
                    if (!jt->slot || idle_expired(*jt)) {
                        detach_monitor(jt->slot);
                        jt = state.idle.erase(jt);
                        note_idle_removed(state.key);
                        dec_conns(state);
                    } else {
                        ++jt;
                    }
                }
                if (state.conns == 0 && state.idle.empty() && state.waiters.empty()) {
                    it = m_states.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void close_idle() noexcept {
            for (auto it = m_states.begin(); it != m_states.end();) {
                auto &entry = it->second;
                if (!entry) {
                    it = m_states.erase(it);
                    continue;
                }
                StreamPoolState &state = *entry;
                for (auto &idle : state.idle) {
                    detach_monitor(idle.slot);
                    note_idle_removed(state.key);
                    dec_conns(state);
                }
                state.idle.clear();
                if (state.conns == 0 && state.waiters.empty()) {
                    it = m_states.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void shutdown() noexcept {
            if (m_shutdown) {
                return;
            }
            m_shutdown = true;
            m_timer_running = false;
            m_stop.request_stop();
            for (auto &entry : m_states) {
                if (!entry.second) {
                    continue;
                }
                StreamPoolState &state = *entry.second;
                for (auto *waiter : state.waiters) {
                    waiter->set();
                }
                state.waiters.clear();
                state.handoff.reset();
                for (auto &idle : state.idle) {
                    detach_monitor(idle.slot);
                }
                state.idle.clear();
            }
            m_states.clear();
            m_owner = nullptr;
            m_budget->idle_conns.clear();
            m_budget->idle_total = 0;
        }

        [[nodiscard]] bool shutdown_requested() const noexcept { return m_shutdown; }

      private:
        void remove_idle_slot(const ConnectionKey &key, const std::shared_ptr<IdleStreamSlot> &slot) {
            auto it = m_states.find(key);
            if (it == m_states.end() || !it->second) {
                return;
            }
            std::shared_ptr<StreamPoolState> state = it->second;
            for (auto jt = state->idle.begin(); jt != state->idle.end(); ++jt) {
                if (jt->slot == slot) {
                    detach_monitor(slot);
                    state->idle.erase(jt);
                    note_idle_removed(key);
                    dec_conns(*state);
                    if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
                        m_states.erase(key);
                    }
                    return;
                }
            }
        }

        static capy::task<void> watch_idle(std::shared_ptr<StreamPool> self, ConnectionKey key,
                                           std::shared_ptr<IdleStreamSlot> slot) {
            std::array<char, 1> probe{};
            auto [ec, n] = co_await slot->stream.read_some(capy::mutable_buffer(probe.data(), probe.size()));
            auto &monitor = slot->monitor;
            // A read that completed with EOF/data/error is a poisoned
            // connection. Only cancellation caused by our own detach is benign.
            const bool stopped =
                monitor.detached && (ec == capy::cond::canceled || ec == std::errc::operation_canceled);
            monitor.bad = !stopped;
            monitor.finished = true;
            if (!monitor.detached) {
                self->remove_idle_slot(key, slot);
            }
            monitor.done.set();
        }

        static capy::task<void> timer_loop(std::shared_ptr<StreamPool> self) {
            while (!self->m_shutdown) {
                if (self->m_budget->idle_total == 0) {
                    self->m_timer_running = false;
                    co_return;
                }
                auto poll = std::chrono::milliseconds{1000};
                if (const auto timeout = self->m_config.idle_connection_timeout;
                    timeout.count() > 0 && timeout < poll) {
                    poll = timeout;
                }
                if (poll.count() <= 0) {
                    poll = std::chrono::milliseconds{1};
                }
                auto [ec] = co_await corosio::delay(poll);
                if (ec || self->m_shutdown) {
                    break;
                }
                self->sweep();
            }
            self->m_timer_running = false;
        }

        corosio::io_context &m_context;
        ClientConfig m_config;
        std::shared_ptr<PoolBudget> m_budget;
        Client *m_owner = nullptr;
        std::unordered_map<ConnectionKey, std::shared_ptr<StreamPoolState>, ConnectionKeyHash> m_states;
        std::stop_source m_stop;
        bool m_timer_running = false;
        bool m_shutdown = false;
    };

    // An idle connection owned by its reader/writer coroutines.
    struct IdleConnection {
        std::shared_ptr<detail::H1ClientConnection> conn;
        std::chrono::steady_clock::time_point idle_since{};
        std::uint64_t order = 0; // global LRU order for the MaxIdleConns cap
    };

    struct PoolState {
        ConnectionKey key;
        std::vector<IdleConnection> idle;
        std::size_t conns = 0; // dialing + active + idle
        std::deque<capy::async_event *> waiters;
        // A released connection reserved for the head waiter, so a new request
        // cannot steal it before that waiter resumes.
        std::shared_ptr<detail::H1ClientConnection> handoff;
    };

    struct Liveness {
        Client *owner = nullptr;
    };

    // RAII per-origin connection permit shared by pooled and dedicated paths.
    // Kept alive beyond Client destruction safely via Liveness.
    struct BudgetPermit {
        Client *owner = nullptr;
        std::shared_ptr<Liveness> liveness;
        std::shared_ptr<PoolBudget> budget;
        std::shared_ptr<PoolState> state;
        ConnectionKey key;
        bool held = false;

        BudgetPermit() = default;
        BudgetPermit(const BudgetPermit &) = delete;
        BudgetPermit &operator=(const BudgetPermit &) = delete;
        BudgetPermit(BudgetPermit &&other) noexcept
            : owner(other.owner), liveness(std::move(other.liveness)), budget(std::move(other.budget)),
              state(std::move(other.state)), key(std::move(other.key)), held(std::exchange(other.held, false)) {}
        BudgetPermit &operator=(BudgetPermit &&other) noexcept {
            if (this != &other) {
                release();
                owner = other.owner;
                liveness = std::move(other.liveness);
                budget = std::move(other.budget);
                state = std::move(other.state);
                key = std::move(other.key);
                held = std::exchange(other.held, false);
            }
            return *this;
        }
        ~BudgetPermit() { release(); }

        void reset() noexcept { release(); }

        void release() noexcept {
            if (!held) {
                return;
            }
            held = false;
            Client *live_owner = liveness ? liveness->owner : owner;
            if (live_owner != nullptr) {
                live_owner->release_budget_permit(state, key, budget);
            } else if (state && budget) {
                if (state->conns > 0) {
                    --state->conns;
                }
                if (auto it = budget->conns.find(key); it != budget->conns.end() && it->second > 0) {
                    if (--it->second == 0) {
                        budget->conns.erase(it);
                    }
                }
            }
        }
    };

    struct PoolLease {
        std::shared_ptr<detail::H1ClientConnection> conn; // null: caller holds a slot to dial
        bool reused = false;
    };

    // Go sends plaintext HTTP through an HTTP proxy in absolute-form (TLS and
    // explicit tunnels use CONNECT).
    [[nodiscard]] bool http_proxy_plaintext(const detail::ParsedUrl &url) const noexcept {
        return !url.tls && m_config.proxy.kind == ProxyKind::Http && !detail::proxy_bypassed(m_config, url);
    }

    // Per-request targets append the path to this prefix.
    [[nodiscard]] std::string absolute_request_prefix(const detail::ParsedUrl &url) const {
        return url.scheme + "://" + url.authority;
    }

    [[nodiscard]] std::string proxy_authorization_value() const {
        if (m_config.proxy.username.empty()) {
            return {};
        }
        return "Basic " + base64_encode(m_config.proxy.username + ":" + m_config.proxy.password);
    }

    // Plain HTTP/1.1 streaming path, shared by the HTTP/1.1 entry and the
    // ALPN/keep_alive fallbacks out of the HTTP/2 branches.
    capy::task<StreamResult> open_stream_h1(const detail::ParsedUrl &parsed, StreamOptions options,
                                            std::unique_ptr<ClientByteStream> initial = nullptr,
                                            std::shared_ptr<detail::ClientObservation> observation = nullptr,
                                            bool prefer_existing = false) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        std::string target;
        std::string authorization;
        if (plain_proxy) {
            target = absolute_request_prefix(parsed) + parsed.path_query;
            authorization = proxy_authorization_value();
        }
        const auto budget_deadline =
            options.deadline.has_value() ? options.deadline : detail::deadline_after(options.request_timeout);
        if (!m_config.keep_alive) {
            auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(parsed), budget_deadline);
            if (permit_ec) {
                co_return StreamResult{permit_ec, nullptr};
            }
            ClientByteStream raw;
            Error dial_ec{};
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [ec] = co_await corosio::timeout(dial_result(dial_stream(parsed, !plain_proxy, raw, observation)),
                                                      *budget_deadline);
                dial_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                dial_ec = co_await dial_stream(parsed, !plain_proxy, raw, observation);
            }
            if (dial_ec) {
                co_return StreamResult{dial_ec, nullptr};
            }
            const auto apply_remaining_budget = [&]() -> bool {
                if (!budget_deadline) {
                    return true;
                }
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    return false;
                }
                options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
                return true;
            };
            if (!parsed.tls) {
                if (!apply_remaining_budget()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                if (observation) {
                    observation->note_got_conn(false);
                }
                auto [ec, client] =
                    co_await detail::stream_handshake(std::move(raw), parsed, std::move(options), target, authorization,
                                                      effective_stream_head_timeout(m_config), nullptr, observation,
                                                      stream_head_is_request_cap(m_config));
                if (!ec && client) {
                    client->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
                }
                co_return StreamResult{ec, std::move(client)};
            }
            if (const auto ec = ensure_tls_context(false)) {
                co_return StreamResult{ec, nullptr};
            }
            auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
            if (!tls) {
                co_return StreamResult{make_error_code(std::errc::connection_reset), nullptr};
            }
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [handshake_ec] = co_await corosio::timeout(handshake(*tls, observation), *budget_deadline);
                if (handshake_ec) {
                    co_return StreamResult{handshake_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out)
                                                                               : handshake_ec,
                                           nullptr};
                }
            } else if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
                co_return StreamResult{handshake_ec, nullptr};
            }
            if (!apply_remaining_budget()) {
                co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            auto [ec, client] = co_await detail::stream_handshake(
                std::move(*tls), parsed, std::move(options), target, authorization,
                effective_stream_head_timeout(m_config), nullptr, observation, stream_head_is_request_cap(m_config));
            if (!ec && client) {
                client->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
            }
            co_return StreamResult{ec, std::move(client)};
        }

        maybe_sweep();
        const ConnectionKey key = connection_key(parsed);
        std::unique_ptr<ClientByteStream> pending = std::move(initial);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (budget_deadline && *budget_deadline <= std::chrono::steady_clock::now()) {
                co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
            }
            std::unique_ptr<ClientByteStream> stream;
            bool reused = false;
            if (pending) {
                stream = std::move(pending);
                m_stream_pool->claim_slot(key);
            } else {
                auto outcome = co_await acquire_stream_lease(key, attempt > 0, budget_deadline, prefer_existing);
                if (outcome.ec) {
                    co_return StreamResult{outcome.ec, nullptr};
                }
                reused = outcome.reused;
                stream = std::move(outcome.stream);
            }
            auto lease = m_stream_pool->make_lease(key);
            if (!stream) {
                Error connect_ec{};
                if (budget_deadline) {
                    if (*budget_deadline <= std::chrono::steady_clock::now()) {
                        co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                    }
                    auto [ec] = co_await corosio::timeout(
                        dial_result(connect_h1_stream_any(parsed, stream, observation)), *budget_deadline);
                    connect_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                } else {
                    connect_ec = co_await connect_h1_stream_any(parsed, stream, observation);
                }
                if (connect_ec) {
                    stream.reset();
                    co_return StreamResult{connect_ec, nullptr};
                }
            }
            if (observation) {
                observation->note_got_conn(reused);
            }
            StreamOptions attempt_options = options;
            if (budget_deadline) {
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    co_return StreamResult{make_error_code(std::errc::timed_out), nullptr};
                }
                attempt_options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
            }
            auto raw = std::move(*stream);
            stream.reset();
            if (observation) {
                observation->set_retry_attempt(attempt);
            }
            auto [ec, client] = co_await detail::stream_handshake(
                std::move(raw), parsed, attempt_options, target, authorization, effective_stream_head_timeout(m_config),
                std::move(lease), observation, stream_head_is_request_cap(m_config));
            if (!ec) {
                co_return StreamResult{Error{}, std::move(client)};
            }
            if (attempt == 0 && reused && is_idempotent(options.method) && detail::is_retryable_transport_error(ec)) {
                continue;
            }
            co_return StreamResult{ec, nullptr};
        }
        co_return StreamResult{make_error_code(std::errc::connection_reset), nullptr};
    }

    capy::task<SseResult> open_sse_h1(const detail::ParsedUrl &parsed, SseOptions options,
                                      std::unique_ptr<ClientByteStream> initial = nullptr,
                                      std::shared_ptr<detail::ClientObservation> observation = nullptr,
                                      bool prefer_existing = false) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        std::string target;
        std::string authorization;
        if (plain_proxy) {
            target = absolute_request_prefix(parsed) + parsed.path_query;
            authorization = proxy_authorization_value();
        }
        const auto budget_deadline =
            options.deadline.has_value() ? options.deadline : detail::deadline_after(options.request_timeout);
        if (!m_config.keep_alive) {
            auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(parsed), budget_deadline);
            if (permit_ec) {
                co_return SseResult{permit_ec, nullptr};
            }
            ClientByteStream raw;
            Error dial_ec{};
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [ec] = co_await corosio::timeout(dial_result(dial_stream(parsed, !plain_proxy, raw, observation)),
                                                      *budget_deadline);
                dial_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                dial_ec = co_await dial_stream(parsed, !plain_proxy, raw, observation);
            }
            if (dial_ec) {
                co_return SseResult{dial_ec, nullptr};
            }
            const auto apply_remaining_budget = [&]() -> bool {
                if (!budget_deadline) {
                    return true;
                }
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    return false;
                }
                options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
                return true;
            };
            if (!parsed.tls) {
                if (!apply_remaining_budget()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                if (observation) {
                    observation->note_got_conn(false);
                }
                auto [ec, stream] = co_await detail::sse_handshake(std::move(raw), parsed, std::move(options),
                                                                   m_config.max_header_bytes, target, authorization,
                                                                   effective_stream_head_timeout(m_config), nullptr,
                                                                   observation, stream_head_is_request_cap(m_config));
                if (!ec && stream) {
                    stream->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
                }
                co_return SseResult{ec, std::move(stream)};
            }
            if (const auto ec = ensure_tls_context(false)) {
                co_return SseResult{ec, nullptr};
            }
            auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
            if (!tls) {
                co_return SseResult{make_error_code(std::errc::connection_reset), nullptr};
            }
            if (budget_deadline) {
                if (*budget_deadline <= std::chrono::steady_clock::now()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                auto [handshake_ec] = co_await corosio::timeout(handshake(*tls, observation), *budget_deadline);
                if (handshake_ec) {
                    co_return SseResult{handshake_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out)
                                                                            : handshake_ec,
                                        nullptr};
                }
            } else if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
                co_return SseResult{handshake_ec, nullptr};
            }
            if (!apply_remaining_budget()) {
                co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            auto [ec, stream] = co_await detail::sse_handshake(
                std::move(*tls), parsed, std::move(options), m_config.max_header_bytes, target, authorization,
                effective_stream_head_timeout(m_config), nullptr, observation, stream_head_is_request_cap(m_config));
            if (!ec && stream) {
                stream->hold_resource(std::make_shared<BudgetPermit>(std::move(permit)));
            }
            co_return SseResult{ec, std::move(stream)};
        }

        maybe_sweep();
        const ConnectionKey key = connection_key(parsed);
        std::unique_ptr<ClientByteStream> pending = std::move(initial);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (budget_deadline && *budget_deadline <= std::chrono::steady_clock::now()) {
                co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
            }
            std::unique_ptr<ClientByteStream> stream;
            bool reused = false;
            if (pending) {
                stream = std::move(pending);
                m_stream_pool->claim_slot(key);
            } else {
                auto outcome = co_await acquire_stream_lease(key, attempt > 0, budget_deadline, prefer_existing);
                if (outcome.ec) {
                    co_return SseResult{outcome.ec, nullptr};
                }
                reused = outcome.reused;
                stream = std::move(outcome.stream);
            }
            auto lease = m_stream_pool->make_lease(key);
            if (!stream) {
                Error connect_ec{};
                if (budget_deadline) {
                    if (*budget_deadline <= std::chrono::steady_clock::now()) {
                        co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                    }
                    auto [ec] = co_await corosio::timeout(
                        dial_result(connect_h1_stream_any(parsed, stream, observation)), *budget_deadline);
                    connect_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
                } else {
                    connect_ec = co_await connect_h1_stream_any(parsed, stream, observation);
                }
                if (connect_ec) {
                    stream.reset();
                    co_return SseResult{connect_ec, nullptr};
                }
            }
            if (observation) {
                observation->note_got_conn(reused);
            }
            SseOptions attempt_options = options;
            if (budget_deadline) {
                const auto remaining = *budget_deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    co_return SseResult{make_error_code(std::errc::timed_out), nullptr};
                }
                attempt_options.request_timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining);
            }
            auto raw = std::move(*stream);
            stream.reset();
            if (observation) {
                observation->set_retry_attempt(attempt);
            }
            auto [ec, sse] =
                co_await detail::sse_handshake(std::move(raw), parsed, attempt_options, m_config.max_header_bytes,
                                               target, authorization, effective_stream_head_timeout(m_config),
                                               std::move(lease), observation, stream_head_is_request_cap(m_config));
            if (!ec) {
                co_return SseResult{Error{}, std::move(sse)};
            }
            if (attempt == 0 && reused && detail::is_retryable_transport_error(ec)) {
                continue;
            }
            co_return SseResult{ec, nullptr};
        }
        co_return SseResult{make_error_code(std::errc::connection_reset), nullptr};
    }

    ConnectionKey connection_key(const detail::ParsedUrl &url) const {
        ConnectionKey key;
        key.tls = url.tls;
        key.host = url.host;
        key.port = url.port;
        if (!detail::proxy_bypassed(m_config, url)) {
            key.via_proxy = true;
            key.proxy_kind = m_config.proxy.kind;
            key.proxy_host = m_config.proxy.host;
            key.proxy_port = m_config.proxy.port;
        }
        return key;
    }

    [[nodiscard]] bool idle_expired(const IdleConnection &conn) const {
        return m_config.idle_connection_timeout.count() > 0 &&
               std::chrono::steady_clock::now() - conn.idle_since >= m_config.idle_connection_timeout;
    }

    // Pops the most recently used live connection. Expired or dead ones close
    // here and give their slot back.
    std::shared_ptr<detail::H1ClientConnection> pop_idle(PoolState &state) {
        while (!state.idle.empty()) {
            IdleConnection candidate = std::move(state.idle.back());
            state.idle.pop_back();
            note_idle_removed(state.key);
            if (!candidate.conn || idle_expired(candidate) || !candidate.conn->usable()) {
                if (candidate.conn) {
                    candidate.conn->close();
                }
                dec_pool_conns(state);
                continue;
            }
            return std::move(candidate.conn);
        }
        return nullptr;
    }

    static void wake_one(PoolState &state) {
        if (state.waiters.empty()) {
            return;
        }
        capy::async_event *event = state.waiters.front();
        state.waiters.pop_front();
        event->set();
    }

    // Finds or creates the pool entry. The returned shared_ptr keeps the state
    // alive even if another path erases the map entry while a waiter resumes.
    std::shared_ptr<PoolState> state_for(const ConnectionKey &key) {
        auto &slot = m_pool[key];
        if (!slot) {
            slot = std::make_shared<PoolState>();
            slot->key = key;
        }
        return slot;
    }

    [[nodiscard]] std::size_t budget_conns(const ConnectionKey &key) const {
        const auto it = m_budget->conns.find(key);
        return it == m_budget->conns.end() ? 0 : it->second;
    }

    [[nodiscard]] std::size_t idle_conns_for(const ConnectionKey &key) const {
        const auto it = m_budget->idle_conns.find(key);
        return it == m_budget->idle_conns.end() ? 0 : it->second;
    }

    void note_idle_added(const ConnectionKey &key) {
        ++m_budget->idle_total;
        ++m_budget->idle_conns[key];
    }

    void note_idle_removed(const ConnectionKey &key) noexcept {
        if (m_budget->idle_total > 0) {
            --m_budget->idle_total;
        }
        if (auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end() && it->second > 0) {
            if (--it->second == 0) {
                m_budget->idle_conns.erase(it);
            }
        }
    }

    void inc_pool_conns(PoolState &state) {
        auto &count = m_budget->conns[state.key];
        ++state.conns;
        ++count;
    }

    void dec_pool_conns(PoolState &state) noexcept {
        if (state.conns > 0) {
            --state.conns;
        }
        if (auto it = m_budget->conns.find(state.key); it != m_budget->conns.end() && it->second > 0) {
            if (--it->second == 0) {
                m_budget->conns.erase(it);
            }
        }
        wake_pool_waiters(state.key);
    }

    void wake_pool_waiters(const ConnectionKey &key) {
        if (const auto it = m_pool.find(key); it != m_pool.end() && it->second) {
            wake_one(*it->second);
        }
        if (m_stream_pool) {
            m_stream_pool->wake_waiters(key);
        }
    }

    [[nodiscard]] bool pool_has_waiters(const ConnectionKey &key) const {
        const auto it = m_pool.find(key);
        return it != m_pool.end() && it->second && !it->second->waiters.empty();
    }

    void release_slot(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        dec_pool_conns(*state);
        wake_one(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Closes the globally least recently idle connection (Go's MaxIdleConns
    // eviction) across both the send pool and the streaming pool.
    void drop_oldest_idle() {
        PoolState *victim = nullptr;
        ConnectionKey victim_key;
        std::size_t index = 0;
        std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
        for (auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            PoolState &state = *entry.second;
            for (std::size_t i = 0; i < state.idle.size(); ++i) {
                if (state.idle[i].order < oldest) {
                    oldest = state.idle[i].order;
                    victim = &state;
                    victim_key = entry.first;
                    index = i;
                }
            }
        }
        if (victim != nullptr) {
            if (victim->idle[index].conn) {
                victim->idle[index].conn->close();
            }
            victim->idle.erase(victim->idle.begin() + static_cast<std::ptrdiff_t>(index));
            note_idle_removed(victim_key);
            dec_pool_conns(*victim);
            wake_one(*victim);
            if (victim->conns == 0 && victim->idle.empty() && victim->waiters.empty()) {
                m_pool.erase(victim_key);
            }
        }
    }

    // Closes one idle connection for `key` (oldest first) to free a shared
    // slot for a waiter in the streaming pool.
    bool evict_main_idle_for(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end() || !it->second) {
            return false;
        }
        std::shared_ptr<PoolState> state = it->second;
        if (state->idle.empty()) {
            return false;
        }
        std::size_t index = 0;
        for (std::size_t i = 1; i < state->idle.size(); ++i) {
            if (state->idle[i].order < state->idle[index].order) {
                index = i;
            }
        }
        if (state->idle[index].conn) {
            state->idle[index].conn->close();
        }
        state->idle.erase(state->idle.begin() + static_cast<std::ptrdiff_t>(index));
        note_idle_removed(key);
        dec_pool_conns(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
        return true;
    }

    void evict_oldest_idle() {
        std::uint64_t main_oldest = std::numeric_limits<std::uint64_t>::max();
        for (const auto &entry : m_pool) {
            if (!entry.second) {
                continue;
            }
            for (const auto &idle : entry.second->idle) {
                main_oldest = std::min(main_oldest, idle.order);
            }
        }
        const std::uint64_t stream_oldest =
            m_stream_pool ? m_stream_pool->oldest_idle_order() : std::numeric_limits<std::uint64_t>::max();
        if (main_oldest <= stream_oldest && main_oldest != std::numeric_limits<std::uint64_t>::max()) {
            drop_oldest_idle();
        } else if (stream_oldest != std::numeric_limits<std::uint64_t>::max()) {
            m_stream_pool->drop_oldest_idle();
        }
    }

    // Returns a connection to the pool (or closes it) and wakes one waiter.
    void release(const ConnectionKey &key, std::shared_ptr<detail::H1ClientConnection> conn, bool reusable) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            if (conn) {
                conn->close();
            }
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        const auto park_idle = [&] {
            if (state->idle.size() < m_config.max_idle_connections_per_host &&
                idle_conns_for(key) < m_config.max_idle_connections_per_host) {
                if (m_config.max_idle_connections != 0 && m_budget->idle_total >= m_config.max_idle_connections) {
                    evict_oldest_idle();
                }
                if (m_config.max_connections_per_host != 0 && budget_conns(key) >= m_config.max_connections_per_host &&
                    state->waiters.empty() && m_stream_pool && m_stream_pool->has_waiters(key)) {
                    conn->close();
                    dec_pool_conns(*state);
                    return;
                }
                state->idle.push_back(
                    IdleConnection{std::move(conn), std::chrono::steady_clock::now(), ++m_budget->idle_order});
                note_idle_added(key);
            } else {
                conn->close();
                dec_pool_conns(*state);
            }
        };
        if (reusable && conn && m_config.keep_alive) {
            if (!state->waiters.empty()) {
                // Hand the connection straight to the head waiter. A second
                // release in the same turn must not overwrite an unconsumed
                // handoff: park it for the next waiter instead of dropping it.
                if (!state->handoff) {
                    state->handoff = std::move(conn);
                } else {
                    park_idle();
                }
            } else {
                park_idle();
            }
        } else {
            if (conn) {
                conn->close();
            }
            dec_pool_conns(*state);
        }
        wake_one(*state);
        if (state->conns == 0 && state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Closes every idle connection for one origin after a pooled request
    // failed; without a probe, its siblings are suspect too.
    void drop_idle_for(const ConnectionKey &key) {
        auto it = m_pool.find(key);
        if (it == m_pool.end()) {
            return;
        }
        std::shared_ptr<PoolState> state = it->second;
        for (auto &idle : state->idle) {
            if (idle.conn) {
                idle.conn->close();
            }
        }
        const auto count = state->idle.size();
        state->idle.clear();
        const auto removed = std::min(state->conns, count);
        if (removed > 0) {
            state->conns -= removed;
            if (auto bit = m_budget->conns.find(key); bit != m_budget->conns.end()) {
                const auto sub = std::min(bit->second, removed);
                bit->second -= sub;
                if (bit->second == 0) {
                    m_budget->conns.erase(bit);
                }
            }
            wake_pool_waiters(key);
        }
        if (const auto it = m_budget->idle_conns.find(key); it != m_budget->idle_conns.end()) {
            const auto sub = std::min(it->second, count);
            it->second -= sub;
            if (it->second == 0) {
                m_budget->idle_conns.erase(it);
            }
        }
        m_budget->idle_total -= std::min(m_budget->idle_total, count);
        if (state->conns == 0 && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Sweeping the whole pool on every request is O(pool size), so throttle it.
    void maybe_sweep() {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_last_sweep >= kSweepInterval) {
            m_last_sweep = now;
            sweep_idle();
        }
    }

    // Drops expired or already-dead idle connections.
    void sweep_idle() {
        for (auto it = m_pool.begin(); it != m_pool.end();) {
            if (!it->second) {
                it = m_pool.erase(it);
                continue;
            }
            PoolState &state = *it->second;
            for (auto jt = state.idle.begin(); jt != state.idle.end();) {
                if (idle_expired(*jt) || !jt->conn || !jt->conn->usable()) {
                    if (jt->conn) {
                        jt->conn->close();
                    }
                    jt = state.idle.erase(jt);
                    note_idle_removed(state.key);
                    dec_pool_conns(state);
                } else {
                    ++jt;
                }
            }
            if (state.conns == 0 && state.idle.empty() && state.waiters.empty()) {
                it = m_pool.erase(it);
            } else {
                ++it;
            }
        }
        // Drop dead or expired h2 sessions. In-flight requests keep their own
        // reference and finish on the old connection.
        for (auto it = m_h2_sessions.begin(); it != m_h2_sessions.end();) {
            auto &entry = it->second;
            if (!entry) {
                it = m_h2_sessions.erase(it);
            } else if (entry->connecting) {
                ++it;
            } else if (!entry->session) {
                it = entry->h1_only ? std::next(it) : m_h2_sessions.erase(it);
            } else {
                const bool expired = entry->session->idle_expired(m_config.idle_connection_timeout);
                if (expired) {
                    entry->session->close();
                }
                if (expired || !entry->session->usable()) {
                    entry->session.reset();
                    entry->budget.reset();
                    it = m_h2_sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (m_stream_pool) {
            m_stream_pool->sweep();
        }
    }

    void release_budget_permit(const std::shared_ptr<PoolState> &state, const ConnectionKey &key,
                               const std::shared_ptr<PoolBudget> &budget) noexcept {
        if (!state) {
            return;
        }
        if (state->conns > 0) {
            --state->conns;
        }
        if (budget) {
            if (auto it = budget->conns.find(key); it != budget->conns.end() && it->second > 0) {
                if (--it->second == 0) {
                    budget->conns.erase(it);
                }
            }
        }
        wake_pool_waiters(key);
        if (const auto it = m_pool.find(key); it != m_pool.end() && it->second == state && state->conns == 0 &&
                                              state->idle.empty() && state->waiters.empty()) {
            m_pool.erase(it);
        }
    }

    // Claims one live-connection slot for a dedicated (non-pooled) connection,
    // parking while max_connections_per_host is saturated.
    capy::task<Result<BudgetPermit>> acquire_budget_permit(const ConnectionKey &key, detail::Deadline deadline = {}) {
        for (;;) {
            if (m_shutdown) {
                co_return Result<BudgetPermit>{make_error_code(std::errc::connection_reset), BudgetPermit{}};
            }
            if (deadline.has_value() && *deadline <= std::chrono::steady_clock::now()) {
                co_return Result<BudgetPermit>{make_error_code(std::errc::timed_out), BudgetPermit{}};
            }
            std::shared_ptr<PoolState> state = state_for(key);
            if (m_config.max_connections_per_host == 0 || state->conns < m_config.max_connections_per_host) {
                inc_pool_conns(*state);
                BudgetPermit permit;
                permit.owner = this;
                permit.liveness = m_liveness;
                permit.budget = m_budget;
                permit.state = state;
                permit.key = key;
                permit.held = true;
                co_return Result<BudgetPermit>{Error{}, std::move(permit)};
            }
            capy::async_event event;
            state->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{state->waiters, event};
            Error wait_ec{};
            if (deadline.has_value()) {
                auto [ec] = co_await corosio::timeout(event.wait(), *deadline);
                wait_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                auto [ec] = co_await event.wait();
                wait_ec = ec;
            }
            if (wait_ec) {
                co_return Result<BudgetPermit>{wait_ec, BudgetPermit{}};
            }
        }
    }

    // Takes a live connection, or claims a slot to dial, or parks FIFO until a
    // connection is returned or a slot is freed. `avoid_idle` forces a dial,
    // used after a pooled request failed.
    capy::task<Result<PoolLease>> acquire(const ConnectionKey &key, bool avoid_idle = false,
                                          bool prefer_existing = false) {
        bool waited = false;
        for (;;) {
            if (m_shutdown) {
                co_return Result<PoolLease>{make_error_code(std::errc::connection_reset), PoolLease{}};
            }
            std::shared_ptr<PoolState> state = state_for(key);
            bool park_now = false;
            if (state->handoff) {
                if (!waited) {
                    // Reserved for the head waiter; do not steal it.
                    park_now = true;
                } else {
                    co_return Result<PoolLease>{Error{}, PoolLease{std::move(state->handoff), true}};
                }
            }
            if (!park_now && !waited && !state->waiters.empty()) {
                park_now = true; // queue behind existing waiters (FIFO)
            }
            if (!park_now && !avoid_idle) {
                if (auto conn = pop_idle(*state)) {
                    co_return Result<PoolLease>{Error{}, PoolLease{std::move(conn), true}};
                }
            }
            if (!park_now && prefer_existing && state->conns > 0) {
                park_now = true;
            }
            if (!park_now &&
                (m_config.max_connections_per_host == 0 || budget_conns(key) < m_config.max_connections_per_host)) {
                inc_pool_conns(*state);
                co_return Result<PoolLease>{Error{}, PoolLease{nullptr, false}};
            }
            if (!park_now && m_config.max_connections_per_host != 0 && m_stream_pool &&
                m_stream_pool->evict_idle_for(key)) {
                inc_pool_conns(*state);
                co_return Result<PoolLease>{Error{}, PoolLease{nullptr, false}};
            }

            capy::async_event event;
            state->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{state->waiters, event};
            waited = true;
            auto [ec] = co_await event.wait();
            if (ec) {
                guard.remove();
                if (state->handoff) {
                    auto conn = std::move(state->handoff);
                    if (conn && m_config.keep_alive && state->idle.size() < m_config.max_idle_connections_per_host &&
                        idle_conns_for(key) < m_config.max_idle_connections_per_host) {
                        if (m_config.max_idle_connections != 0 &&
                            m_budget->idle_total >= m_config.max_idle_connections) {
                            evict_oldest_idle();
                        }
                        state->idle.push_back(
                            IdleConnection{std::move(conn), std::chrono::steady_clock::now(), ++m_budget->idle_order});
                        note_idle_added(key);
                    } else {
                        if (conn) {
                            conn->close();
                        }
                        dec_pool_conns(*state);
                    }
                    wake_one(*state);
                }
                co_return Result<PoolLease>{ec, PoolLease{}};
            }
        }
    }

    struct StreamAcquireOutcome {
        Error ec;
        std::unique_ptr<ClientByteStream> stream;
        bool reused = false;
    };

    // Acquires a raw HTTP/1.1 connection for a streaming request, or claims a
    // slot to dial a fresh one (`stream == nullptr`).
    capy::task<StreamAcquireOutcome> acquire_stream_lease(const ConnectionKey &key, bool avoid_idle = false,
                                                          detail::Deadline deadline = detail::Deadline{},
                                                          bool prefer_existing = false) {
        bool waited = false;
        for (;;) {
            if (deadline.has_value() && *deadline <= std::chrono::steady_clock::now()) {
                co_return StreamAcquireOutcome{make_error_code(std::errc::timed_out), nullptr, false};
            }
            if (m_shutdown || !m_stream_pool || m_stream_pool->shutdown_requested()) {
                co_return StreamAcquireOutcome{make_error_code(std::errc::connection_reset), nullptr, false};
            }
            std::shared_ptr<StreamPoolState> state = m_stream_pool->state_for(key);
            bool park_now = false;
            if (state->handoff) {
                if (!waited) {
                    park_now = true;
                } else {
                    co_return StreamAcquireOutcome{Error{}, std::move(state->handoff), true};
                }
            }
            if (!park_now && !waited && !state->waiters.empty()) {
                park_now = true;
            }
            if (!park_now && !avoid_idle) {
                auto [pop_ec, stream] = co_await m_stream_pool->pop_idle(key, *state);
                if (pop_ec) {
                    co_return StreamAcquireOutcome{pop_ec, nullptr, false};
                }
                // shutdown() can run while pop_idle is suspended waiting for an
                // idle watcher. Re-check after it returns so shutdown never
                // starts a fresh dial or leaks a conns count.
                if (m_shutdown || !m_stream_pool || m_stream_pool->shutdown_requested()) {
                    if (stream) {
                        stream.reset();
                        m_stream_pool->dec_conns(*state);
                    }
                    co_return StreamAcquireOutcome{make_error_code(std::errc::connection_reset), nullptr, false};
                }
                if (stream) {
                    co_return StreamAcquireOutcome{Error{}, std::move(stream), true};
                }
            }
            if (!park_now && prefer_existing && state->conns > 0) {
                park_now = true;
            }
            if (!park_now && (m_config.max_connections_per_host == 0 ||
                              m_stream_pool->conns_for(key) < m_config.max_connections_per_host)) {
                m_stream_pool->inc_conns(*state);
                co_return StreamAcquireOutcome{Error{}, nullptr, false};
            }
            if (!park_now && m_config.max_connections_per_host != 0 && evict_main_idle_for(key)) {
                m_stream_pool->inc_conns(*state);
                co_return StreamAcquireOutcome{Error{}, nullptr, false};
            }

            capy::async_event event;
            state->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{state->waiters, event};
            waited = true;
            Error wait_ec{};
            if (deadline.has_value()) {
                auto [ec] = co_await corosio::timeout(event.wait(), *deadline);
                wait_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                auto [ec] = co_await event.wait();
                wait_ec = ec;
            }
            if (wait_ec) {
                guard.remove();
                if (state->handoff) {
                    auto stream = std::move(state->handoff);
                    if (stream) {
                        m_stream_pool->release_stream(key, std::move(*stream), true);
                    }
                } else {
                    m_stream_pool->prune_empty(key, *state);
                }
                co_return StreamAcquireOutcome{wait_ec, nullptr, false};
            }
        }
    }

    // Dials a raw HTTP/1.1 streaming connection, honoring the configured HTTP
    // proxy in absolute-form for plaintext and CONNECT for TLS.
    capy::task<Error> connect_h1_stream_any(const detail::ParsedUrl &parsed, std::unique_ptr<ClientByteStream> &out,
                                            std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const bool plain_proxy = http_proxy_plaintext(parsed);
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(parsed, !plain_proxy, raw, observation)) {
            co_return ec;
        }
        if (!parsed.tls) {
            out = std::make_unique<ClientByteStream>(std::move(raw));
            co_return Error{};
        }
        if (const auto ec = ensure_tls_context(false)) {
            co_return ec;
        }
        auto tls = make_tls_stream(std::move(raw), *m_tls_h1, parsed.host);
        if (!tls) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return handshake_ec;
        }
        out = std::make_unique<ClientByteStream>(std::move(*tls));
        co_return Error{};
    }

    // corosio::timeout requires a results-returning awaitable.
    static capy::task<Result<>> dial_result(capy::task<Error> dial) { co_return Result<>{co_await std::move(dial)}; }

    capy::task<Error> dial_hook(std::string_view host, std::uint16_t port, ClientByteStream &out,
                                std::shared_ptr<detail::ClientObservation> observation) {
        out.reset();
        const std::string address = detail::join_host_port(host, port);
        if (observation) {
            observation->note_connect_start();
        }
        Error ec{};
        ClientByteStream raw;
        try {
            auto [hook_ec, hook_stream] =
                co_await m_config.dial_context(std::string_view{"tcp"}, std::string_view{address});
            ec = hook_ec;
            raw = std::move(hook_stream);
        } catch (const std::exception &) {
            ec = make_error_code(std::errc::io_error);
        } catch (...) {
            ec = make_error_code(std::errc::io_error);
        }
        if (observation) {
            observation->note_connect_done(ec);
        }
        if (ec) {
            co_return ec;
        }
        if (!raw) {
            co_return make_error_code(std::errc::connection_reset);
        }
        out = std::move(raw);
        co_return Error{};
    }

    // Builds the TLS stream directly over a concrete TCP socket when possible so
    // openssl_stream keeps its cancel() hook instead of erasing it into any_stream.
    [[nodiscard]] std::unique_ptr<corosio::openssl_stream>
    make_tls_stream(ClientByteStream raw, corosio::tls_context &ctx, std::string_view host) {
        if (auto *socket_stream = raw.socket()) {
            auto tls = std::make_unique<corosio::openssl_stream>(std::move(*socket_stream), ctx);
            tls->set_hostname(host);
            return tls;
        }
        auto *erased_stream = raw.erased();
        if (erased_stream == nullptr || !*erased_stream) {
            return nullptr;
        }
        auto tls = std::make_unique<corosio::openssl_stream>(std::move(*erased_stream), ctx);
        tls->set_hostname(host);
        return tls;
    }

    // Dials one raw connection for `url` through the configured proxy (with
    // its CONNECT/SOCKS5 handshake when required). The dial_context hook, when
    // set, replaces resolution + the TCP socket exactly like Go's
    // Transport.DialContext; TLS and connection pooling stay above this layer.
    capy::task<Error> dial_stream(const detail::ParsedUrl &url, bool tunnel_plaintext, ClientByteStream &out,
                                  std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        if (m_config.connect_timeout.count() <= 0) {
            co_return co_await dial_stream_impl(url, tunnel_plaintext, out, observation);
        }
        auto [ec] = co_await corosio::timeout(dial_result(dial_stream_impl(url, tunnel_plaintext, out, observation)),
                                              m_config.connect_timeout);
        co_return ec;
    }

    capy::task<Error> dial_stream_impl(const detail::ParsedUrl &url, bool tunnel_plaintext, ClientByteStream &out,
                                       std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        out.reset();
        if (!detail::proxy_bypassed(m_config, url)) {
            const bool http_proxy = m_config.proxy.kind == ProxyKind::Http;
            if (m_config.dial_context) {
                if (const auto hook_ec = co_await dial_hook(m_config.proxy.host, m_config.proxy.port, out, observation);
                    hook_ec) {
                    co_return hook_ec;
                }
                // Go sends plaintext HTTP through an HTTP proxy in absolute-form;
                // TLS and explicit tunnels (h2, WS, SSE, streams) use CONNECT.
                if (http_proxy && !url.tls && !tunnel_plaintext) {
                    co_return Error{};
                }
                if (!out) {
                    co_return make_error_code(std::errc::connection_reset);
                }
                const auto tunnel_ec =
                    http_proxy
                        ? co_await detail::http_connect_tunnel(out, detail::authority_with_port(url), m_config.proxy)
                        : co_await detail::socks5_tunnel(out, url, m_config.proxy);
                if (tunnel_ec) {
                    out.reset();
                    co_return tunnel_ec;
                }
                co_return Error{};
            }
            if (observation) {
                observation->note_dns_start();
            }
            auto [proxy_ec, proxy_endpoints] =
                co_await resolve_endpoints(m_context, m_config.resolve, m_config.proxy.host, m_config.proxy.port);
            if (observation) {
                observation->note_dns_done(proxy_ec);
            }
            if (proxy_ec) {
                co_return detail::proxy_failure(proxy_ec);
            }
            if (proxy_endpoints.empty()) {
                co_return make_client_error(ClientErrc::proxy_error);
            }
            if (observation) {
                observation->note_connect_start();
            }
            std::optional<corosio::tcp_socket> socket;
            Error proxy_connect_ec{};
            for (const auto &endpoint : proxy_endpoints) {
                socket.emplace(m_context);
                auto [connect_ec] = co_await socket->connect(endpoint);
                if (!connect_ec) {
                    proxy_connect_ec = Error{};
                    break;
                }
                socket.reset();
                proxy_connect_ec = connect_ec;
                if (connect_ec == std::errc::operation_canceled || connect_ec == std::errc::timed_out) {
                    break;
                }
            }
            if (observation) {
                observation->note_connect_done(proxy_connect_ec);
            }
            if (proxy_connect_ec) {
                co_return detail::proxy_failure(proxy_connect_ec);
            }
            configure_socket(*socket);
            configure_keepalive(*socket);
            if (!(http_proxy && !url.tls && !tunnel_plaintext)) {
                const auto tunnel_ec = http_proxy ? co_await detail::http_connect_tunnel(
                                                        *socket, detail::authority_with_port(url), m_config.proxy)
                                                  : co_await detail::socks5_tunnel(*socket, url, m_config.proxy);
                if (tunnel_ec) {
                    co_return tunnel_ec;
                }
            }
            out = ClientByteStream(std::move(*socket));
            co_return Error{};
        }
        if (m_config.dial_context) {
            co_return co_await dial_hook(url.host, url.port, out, observation);
        }
        if (observation) {
            observation->note_dns_start();
        }
        auto [resolve_ec, endpoints] = co_await resolve_endpoints(m_context, m_config.resolve, url.host, url.port);
        if (observation) {
            observation->note_dns_done(resolve_ec);
        }
        if (resolve_ec) {
            co_return resolve_ec;
        }
        if (endpoints.empty()) {
            co_return make_error_code(std::errc::host_unreachable);
        }
        if (observation) {
            observation->note_connect_start();
        }
        std::optional<corosio::tcp_socket> socket;
        Error origin_connect_ec{};
        for (const auto &endpoint : endpoints) {
            socket.emplace(m_context);
            auto [connect_ec] = co_await socket->connect(endpoint);
            if (!connect_ec) {
                origin_connect_ec = Error{};
                break;
            }
            socket.reset();
            origin_connect_ec = connect_ec;
            if (connect_ec == std::errc::operation_canceled || connect_ec == std::errc::timed_out) {
                break;
            }
        }
        if (observation) {
            observation->note_connect_done(origin_connect_ec);
        }
        if (origin_connect_ec) {
            co_return origin_connect_ec;
        }
        configure_socket(*socket);
        configure_keepalive(*socket);
        out = ClientByteStream(std::move(*socket));
        co_return Error{};
    }

    // Bound the client-side TLS handshake (Go's TLSHandshakeTimeout).
    capy::task<capy::results<>> handshake(corosio::openssl_stream &tls,
                                          std::shared_ptr<detail::ClientObservation> observation = nullptr) const {
        if (observation)
            observation->note_tls_handshake_start();
        if (m_config.tls_handshake_timeout.count() > 0) {
            auto [ec] =
                co_await corosio::timeout(tls.handshake(corosio::tls_role::client), m_config.tls_handshake_timeout);
            if (observation)
                observation->note_tls_handshake_done(ec);
            co_return capy::results<>{ec};
        }
        auto [ec] = co_await tls.handshake(corosio::tls_role::client);
        if (observation)
            observation->note_tls_handshake_done(ec);
        co_return capy::results<>{ec};
    }

    // Dial + (for https) TLS handshake, type-erased so the same value can feed
    // the h1 exchange and then sit in the pool.
    capy::task<Error> connect_stream(const detail::ParsedUrl &url, bool want_h2, std::unique_ptr<ClientByteStream> &out,
                                     bool &alpn_h2, std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        alpn_h2 = false;
        ClientByteStream raw;
        if (const auto ec = co_await dial_stream(url, want_h2, raw, observation)) {
            co_return ec;
        }
        if (!url.tls) {
            out = std::make_unique<ClientByteStream>(std::move(raw));
            co_return Error{};
        }
        if (const auto ec = ensure_tls_context(want_h2)) {
            co_return ec;
        }
        auto tls = make_tls_stream(std::move(raw), want_h2 ? *m_tls_h2 : *m_tls_h1, url.host);
        if (!tls) {
            co_return make_error_code(std::errc::connection_reset);
        }
        if (auto [handshake_ec] = co_await handshake(*tls, observation); handshake_ec) {
            co_return handshake_ec;
        }
        alpn_h2 = want_h2 && tls->alpn_protocol() == "h2";
        out = std::make_unique<ClientByteStream>(std::move(*tls));
        co_return Error{};
    }

    // One persistent h2 session per (scheme, authority, proxy). Concurrent
    // first requests for a key wait for the single dial (`connecting`) instead
    // of each opening a connection, like hyper's `connecting` set.
    struct H2PoolEntry {
        std::shared_ptr<detail::H2ClientSession> session;
        BudgetPermit budget;
        bool connecting = false;
        // The peer's ALPN chose http/1.1. Remember it so later requests go
        // straight to the h1 pool instead of re-probing h2 every time.
        bool h1_only = false;
        std::deque<capy::async_event *> waiters;
    };

    static void wake_h2_waiters(H2PoolEntry &entry) {
        while (!entry.waiters.empty()) {
            capy::async_event *event = entry.waiters.front();
            entry.waiters.pop_front();
            event->set();
        }
    }

    // Returns a usable session in `out`. An empty `out` with no error means a
    // TLS peer selected http/1.1 during ALPN: the caller falls back to h1.
    // On success `out` is the session. When TLS ALPN negotiates http/1.1
    // instead, `out` stays null and `h1_stream` carries the connection that was
    // just established, so the caller does not have to dial a second time.
    capy::task<Error> acquire_h2_session(const ConnectionKey &key, const detail::ParsedUrl &url,
                                         std::shared_ptr<detail::H2ClientSession> &out, bool &alpn_h2, bool &reused,
                                         std::unique_ptr<ClientByteStream> &h1_stream,
                                         std::shared_ptr<detail::ClientObservation> observation = nullptr,
                                         detail::Deadline budget = {}) {
        alpn_h2 = false;
        reused = false;
        h1_stream.reset();
        for (;;) {
            if (m_shutdown) {
                co_return make_error_code(std::errc::connection_reset);
            }
            if (budget.has_value() && *budget <= std::chrono::steady_clock::now()) {
                co_return make_error_code(std::errc::timed_out);
            }
            // Keep the entry alive across suspension; sweep/shutdown may erase the node.
            std::shared_ptr<H2PoolEntry> entry;
            {
                auto &slot = m_h2_sessions[key];
                if (!slot) {
                    slot = std::make_shared<H2PoolEntry>();
                }
                entry = slot;
            }
            if (entry->h1_only) {
                co_return Error{}; // caller falls back to the h1 pool
            }
            if (entry->session) {
                if (entry->session->usable() && !entry->session->idle_expired(m_config.idle_connection_timeout)) {
                    out = entry->session;
                    alpn_h2 = true;
                    reused = true;
                    co_return Error{};
                }
                // An idle session is safe to close; a GOAWAY/dead one may still
                // have streams in flight, so only drop the pool's reference and
                // let those requests finish on the old connection.
                if (entry->session->idle_expired(m_config.idle_connection_timeout)) {
                    entry->session->close();
                }
                entry->session.reset();
                entry->budget.reset();
            }
            if (!entry->connecting) {
                entry->connecting = true;
                struct ConnectingGuard {
                    std::shared_ptr<H2PoolEntry> entry;
                    bool armed{true};
                    ~ConnectingGuard() {
                        if (armed) {
                            entry->budget.reset();
                            entry->connecting = false;
                            wake_h2_waiters(*entry);
                        }
                    }
                    void disarm() noexcept { armed = false; }
                } connecting_guard{entry};
                std::unique_ptr<ClientByteStream> stream;
                bool negotiated_h2 = false;
                Error ec{};
                {
                    auto [permit_ec, permit] = co_await acquire_budget_permit(key, budget);
                    if (permit_ec) {
                        connecting_guard.disarm();
                        entry->connecting = false;
                        wake_h2_waiters(*entry);
                        co_return permit_ec;
                    }
                    entry->budget = std::move(permit);
                }
                if (budget.has_value()) {
                    const auto left = simple_http::detail::remaining_budget(*budget);
                    if (left.count() <= 0) {
                        connecting_guard.disarm();
                        entry->budget.reset();
                        entry->connecting = false;
                        wake_h2_waiters(*entry);
                        co_return make_error_code(std::errc::timed_out);
                    }
                    auto [wait_ec] = co_await corosio::timeout(
                        dial_result(connect_stream(url, true, stream, negotiated_h2, observation)), left);
                    ec = wait_ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : wait_ec;
                } else {
                    ec = co_await connect_stream(url, true, stream, negotiated_h2, observation);
                }
                if (ec || !stream) {
                    connecting_guard.disarm();
                    entry->budget.reset();
                    entry->connecting = false;
                    wake_h2_waiters(*entry);
                    co_return ec ? ec : make_error_code(std::errc::connection_reset);
                }
                // shutdown() during dial/TLS: do not start a session the pool no
                // longer tracks; drop the connection and fail the request.
                if (m_shutdown) {
                    connecting_guard.disarm();
                    stream.reset();
                    entry->budget.reset();
                    entry->connecting = false;
                    wake_h2_waiters(*entry);
                    co_return make_error_code(std::errc::connection_reset);
                }
                if (url.tls && !negotiated_h2) {
                    connecting_guard.disarm();
                    entry->connecting = false;
                    entry->h1_only = true;
                    h1_stream = std::move(stream);
                    // The ALPN h1 connection becomes a pooled HTTP/1.1
                    // connection; the caller's pooled path counts its slot.
                    entry->budget.reset();
                    wake_h2_waiters(*entry);
                    co_return Error{}; // out stays empty: ALPN chose h1
                }
                auto session = std::make_shared<detail::H2ClientSession>(m_context, std::move(stream), m_config,
                                                                         url.authority, url.scheme);
                entry->session = session;
                session->start();
                connecting_guard.disarm();
                entry->connecting = false;
                wake_h2_waiters(*entry);
                out = session;
                alpn_h2 = true;
                co_return Error{};
            }
            capy::async_event event;
            entry->waiters.push_back(&event);
            struct WaiterGuard {
                std::deque<capy::async_event *> &waiters;
                capy::async_event &event;
                void remove() { waiters.erase(std::remove(waiters.begin(), waiters.end(), &event), waiters.end()); }
                ~WaiterGuard() { remove(); }
            } guard{entry->waiters, event};
            Error wait_ec{};
            if (budget.has_value()) {
                const auto left = simple_http::detail::remaining_budget(*budget);
                if (left.count() <= 0) {
                    guard.remove();
                    co_return make_error_code(std::errc::timed_out);
                }
                auto [ec] = co_await corosio::timeout(event.wait(), left);
                wait_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
            } else {
                auto [ec] = co_await event.wait();
                wait_ec = ec;
            }
            if (wait_ec) {
                guard.remove();
                co_return wait_ec;
            }
        }
    }

    // One TLS context per ALPN profile; the Client is single-executor, so a
    // shared SSL_CTX never races with another handshake.
    [[nodiscard]] Error ensure_tls_context(bool h2) {
        auto &slot = h2 ? m_tls_h2 : m_tls_h1;
        if (slot) {
            return Error{};
        }
        auto ctx = std::make_unique<corosio::tls_context>();
        if (const auto ec = detail::configure_client_tls(*ctx, m_config)) {
            return ec;
        }
        const Error alpn_ec = h2 ? ctx->set_alpn({"h2", "http/1.1"}) : ctx->set_alpn({"http/1.1"});
        if (alpn_ec) {
            return alpn_ec;
        }
        slot = std::move(ctx);
        return Error{};
    }

    // Go's shouldCopyHeaderOnRedirect: sensitive headers follow the
    // host/subdomain rule, so the scheme and port are not compared. The
    // CookieJar still applies each cookie's own scope.
    static bool copies_credentials_to(const detail::ParsedUrl &initial, const detail::ParsedUrl &dest) {
        if (iequals_ci(initial.host, dest.host)) {
            return true;
        }
        // isDomainOrSubdomain: dest is a subdomain only when it ends in
        // ".<initial>"; an address with ':' is not a hostname.
        if (dest.host.size() <= initial.host.size() || dest.host.find(':') != std::string::npos) {
            return false;
        }
        const std::size_t suffix = dest.host.size() - initial.host.size();
        return dest.host[suffix - 1] == '.' && iequals_ci(dest.host.substr(suffix), initial.host);
    }

    static Error normalize_cancel_error(Error ec) {
        if (ec == capy::cond::canceled) {
            return make_error_code(std::errc::operation_canceled);
        }
        if (ec == capy::cond::timeout) {
            return make_error_code(std::errc::timed_out);
        }
        return ec;
    }

    static CancelReason cancel_reason_for(Error ec, const CancelToken &token) {
        if (ec == make_error_code(std::errc::operation_canceled) && token.valid() && token.cancelled() &&
            token.cause() != CancelReason::None) {
            return token.cause();
        }
        return CancelReason::CallerCanceled;
    }

    struct SendObservationSlot {
        std::shared_ptr<detail::ClientObservation> observation;
        ~SendObservationSlot() {
            if (observation && !observation->finished()) {
                observation->finish(make_error_code(std::errc::operation_canceled), true);
            }
        }
    };

    capy::task<Result<ClientResponse>> send_impl(Method method, std::string url, Headers headers, std::string body,
                                                 RequestOptions options,
                                                 std::shared_ptr<SendObservationSlot> observation_slot = {}) {
        // Idle connections close themselves from their timer loop; sweeping the
        // whole pool on every request is O(pool size), so throttle it.
        maybe_sweep();
        // Inject the negotiation header once, for the whole redirect chain, and
        // only remember whether we own the decoding. An explicit
        // Accept-Encoding or a Range request disables both, like Go.
        bool decode_encoding = false;
        if (m_config.auto_decompress && method != Method::Head && !headers.contains(field::accept_encoding) &&
            !headers.contains(field::range)) {
            const std::string value = detail::accept_encoding_value(m_config);
            if (!value.empty()) {
                headers.add(field::accept_encoding, value);
                decode_encoding = true;
            }
        }
        // A caller-supplied Cookie header is preserved (Go appends jar cookies
        // to it) until a redirect to a non-matching host drops it.
        std::string manual_cookie;
        if (m_config.cookies) {
            headers.for_each(field::cookie, [&manual_cookie](std::string_view value) {
                if (!manual_cookie.empty()) {
                    manual_cookie += "; ";
                }
                manual_cookie.append(value);
            });
        }
        const std::string initial_manual_cookie = manual_cookie;
        // net/http re-derives Referer from the URL of the request that produced
        // each redirect, unless the caller set one explicitly on the first
        // request; an automatically-set value must not be mistaken for that.
        const auto explicit_referer_view = headers.get(field::referer);
        const std::string explicit_referer =
            explicit_referer_view ? std::string{*explicit_referer_view} : std::string{};
        int redirects = 0;
        auto parsed = detail::parse_url(url);
        if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https")) {
            co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
        }
        // net/http compares every redirect target with the *initial* request
        // URL (reqs[0]), not with the previous hop, before latching the strip.
        const detail::ParsedUrl initial_parsed = *parsed;
        // Go's Client copies every hop from the initial request headers, so a
        // sensitive header stripped for a cross-host hop must come back if a
        // later hop returns to the initial host/subdomain.
        const Headers initial_headers = headers;
        bool previous_credentials_allowed = true;
        struct HopObservationGuard {
            std::shared_ptr<detail::ClientObservation> observation;
            std::shared_ptr<SendObservationSlot> slot;
            HopObservationGuard(std::shared_ptr<detail::ClientObservation> observation,
                                std::shared_ptr<SendObservationSlot> slot)
                : observation(std::move(observation)), slot(std::move(slot)) {
                if (this->slot) {
                    this->slot->observation = this->observation;
                }
            }
            ~HopObservationGuard() {
                if (observation && !observation->finished()) {
                    if (slot) {
                        slot->observation = observation;
                    } else {
                        observation->finish(make_error_code(std::errc::operation_canceled), true);
                    }
                }
            }
        };
        // RFC 6265 §5.3: the cookie request-host comes from the request URI,
        // never from a caller-supplied Host header (which may be forged).
        const auto hop_cookie_url = [](const detail::ParsedUrl &current) {
            std::string out;
            out.reserve(current.scheme.size() + 3 + current.authority.size() + current.path_query.size());
            out += current.scheme;
            out += "://";
            out += current.authority;
            out += current.path_query;
            return out;
        };
        for (;;) {
            const std::string cookie_url = hop_cookie_url(*parsed);
            const bool copy_manual_cookie = copies_credentials_to(initial_parsed, *parsed);
            if (m_config.cookies) {
                headers.erase(field::cookie);
                std::string cookie = copy_manual_cookie ? manual_cookie : std::string{};
                const std::string jar = m_cookies.cookie_header(cookie_url);
                if (!jar.empty()) {
                    if (!cookie.empty()) {
                        cookie += "; ";
                    }
                    cookie += jar;
                }
                if (!cookie.empty()) {
                    headers.add(field::cookie, std::move(cookie));
                }
            }
            const bool via_proxy = m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, *parsed);
            const auto requested_policy = options.version.value_or(m_config.default_version);
            const Version initial_version = requested_policy == HttpVersionPolicy::Http3   ? Version::Http3
                                            : requested_policy == HttpVersionPolicy::Http2 ? Version::Http2
                                                                                           : Version::Http11;
            HopObservationGuard observation_guard(
                detail::ClientObservation::start(m_config.observer, method, options.method_token, parsed->scheme,
                                                 parsed->authority, parsed->path_query, via_proxy, options.user_context,
                                                 headers, initial_version, redirects),
                observation_slot);
            auto &observation = observation_guard.observation;
            const auto store_hop_cookies = [&](const Headers &hop_headers) {
                if (!m_config.cookies) {
                    return;
                }
                m_cookies.store(cookie_url, hop_headers);
                if (copy_manual_cookie && !manual_cookie.empty()) {
                    for (const auto &[name, value] : hop_headers) {
                        if (name != field::set_cookie) {
                            continue;
                        }
                        const auto cookie_name = detail::set_cookie_field_name(value);
                        if (!cookie_name.empty()) {
                            detail::erase_manual_cookie(manual_cookie, cookie_name);
                        }
                    }
                }
            };
            ClientResponse response;
            Error body_error{};
            for (int attempt = 0;; ++attempt) {
                if (observation) {
                    observation->set_retry_attempt(attempt);
                }
                auto [ec, attempt_response] = co_await send_once(*parsed, method, headers, body, options, observation);
                if (ec) {
                    // A body-phase failure still carries the parsed head, like
                    // Go's resp + Body.Read error pair.
                    if (observation) {
                        if (attempt_response.status != 0) {
                            observation->note_response_head(attempt_response.status, attempt_response.version,
                                                            attempt_response.headers);
                            observation->set_request_body_bytes(body.size());
                            observation->set_response_body_bytes(attempt_response.body.size());
                        }
                        if (observation_slot && (ec == capy::cond::canceled || ec == capy::cond::timeout ||
                                                 ec == std::errc::operation_canceled)) {
                            // The timeout/cancel wrapper in send() owns the
                            // final error classification.
                            observation_slot->observation = observation;
                        } else {
                            observation->finish(ec);
                        }
                    }
                    if (attempt_response.status != 0) {
                        // CookieJar is populated from the response head, like
                        // Go's Client, even if reading the body later failed.
                        store_hop_cookies(attempt_response.headers);
                        const bool redirect_status = attempt_response.status == 301 || attempt_response.status == 302 ||
                                                     attempt_response.status == 303 || attempt_response.status == 307 ||
                                                     attempt_response.status == 308;
                        const int max_redirects = options.max_redirects.value_or(m_config.max_redirects);
                        const bool cancellable = ec == capy::cond::canceled || ec == capy::cond::timeout ||
                                                 ec == std::errc::operation_canceled || ec == std::errc::timed_out;
                        const auto attempt_location = attempt_response.headers.get(field::location);
                        const bool has_attempt_location =
                            attempt_location.has_value() && !trim_ows(*attempt_location).empty();
                        if (redirect_status && max_redirects > 0 && !cancellable && has_attempt_location) {
                            // A failed/truncated 3xx body must not prevent the
                            // redirect; Go drains and discards it best-effort.
                            response = std::move(attempt_response);
                            body_error = ec;
                            break;
                        }
                    }
                    co_return Result<ClientResponse>{ec, std::move(attempt_response)};
                }
                response = std::move(attempt_response);
                const bool retry_status = std::find(m_config.retry_statuses.begin(), m_config.retry_statuses.end(),
                                                    response.status) != m_config.retry_statuses.end();
                const bool replay_safe = is_idempotent(method) || m_config.retry_non_idempotent;
                if (!retry_status || attempt >= m_config.max_retries || !replay_safe) {
                    break;
                }
                std::chrono::milliseconds wait = m_config.retry_initial_backoff;
                if (const auto after = response.headers.get(field::retry_after); after.has_value()) {
                    int seconds = 0;
                    const auto [ptr, parse_ec] = std::from_chars(after->data(), after->data() + after->size(), seconds);
                    if (parse_ec == std::errc{} && ptr == after->data() + after->size() && seconds > 0) {
                        wait = std::chrono::seconds{seconds};
                        if (wait > max_retry_after) {
                            wait = max_retry_after;
                        }
                    }
                }
                if (wait.count() > 0) {
                    auto [wait_ec] = co_await corosio::delay(wait);
                    if (wait_ec) {
                        co_return Result<ClientResponse>{normalize_cancel_error(wait_ec), {}};
                    }
                }
            }
            const bool redirect_status = response.status == 301 || response.status == 302 || response.status == 303 ||
                                         response.status == 307 || response.status == 308;
            const int max_redirects = options.max_redirects.value_or(m_config.max_redirects);
            const auto location = response.headers.get(field::location);
            const bool location_valid = location.has_value() && !trim_ows(*location).empty();
            const bool follow_redirect = redirect_status && max_redirects > 0 && location_valid;
            if (!body_error) {
                if (observation) {
                    if (observation->wants_body_events()) {
                        observation->note_request_body_write(body.size());
                    } else {
                        observation->set_request_body_bytes(body.size());
                    }
                    observation->note_response_head(response.status, response.version, response.headers);
                }
                // CookieJar updates from the response head, before body
                // decoding can fail.
                store_hop_cookies(response.headers);
                if (decode_encoding && !follow_redirect) {
                    const std::size_t decoded_cap =
                        options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
                    if (const auto ec = detail::decode_response_body(response, method, decoded_cap)) {
                        if (observation) {
                            observation->finish(ec);
                        }
                        co_return Result<ClientResponse>{ec, std::move(response)};
                    }
                }
                if (observation) {
                    if (observation->wants_body_events()) {
                        observation->note_response_body_read(response.body.size());
                    } else {
                        observation->set_response_body_bytes(response.body.size());
                    }
                    observation->note_eof();
                    observation->finish();
                }
            }
            if (!redirect_status || max_redirects <= 0) {
                co_return Result<ClientResponse>{body_error, std::move(response)};
            }
            if (!location_valid) {
                co_return Result<ClientResponse>{body_error, std::move(response)};
            }
            std::string next_url = detail::resolve_redirect_location(*parsed, *location);
            // Go allows one follow per max_redirects; the next 3xx over the
            // budget is an error, not the last response.
            if (redirects >= max_redirects) {
                co_return Result<ClientResponse>{make_client_error(ClientErrc::too_many_redirects), {}};
            }
            ++redirects;
            // Go resets a caller-supplied Host unless the Location is relative
            // (url.Parse(loc).IsAbs(), i.e. it has a scheme). A "://" in the
            // query or fragment of a relative Location must not count.
            if (detail::has_uri_scheme(*location)) {
                headers.erase(field::host);
            }
            auto next_parsed = detail::parse_url(next_url);
            if (!next_parsed.has_value() || (next_parsed->scheme != "http" && next_parsed->scheme != "https")) {
                co_return Result<ClientResponse>{make_error_code(std::errc::invalid_argument), {}};
            }
            // Match net/http: an auto-derived Referer uses the URL that produced
            // the redirect (without userinfo) and is suppressed on an https ->
            // http downgrade; a caller-supplied Referer is copied on every hop,
            // including the downgrade (copyHeaders runs before refererForURL).
            const bool secure_downgrade = parsed->scheme == "https" && next_parsed->scheme == "http";
            std::string referer;
            if (!explicit_referer.empty()) {
                referer = explicit_referer;
            } else if (!secure_downgrade) {
                referer = parsed->scheme + "://" + parsed->authority + parsed->path_query;
            }
            headers.erase(field::referer);
            if (!referer.empty()) {
                headers.add(field::referer, std::move(referer));
            }
            {
                // Go net/http drops these only when the target is not the
                // initial host or a subdomain of it; a port or scheme change
                // keeps them. Re-derive from the initial snapshot on every hop
                // so A -> B -> A restores Authorization and the manual Cookie.
                const bool allow_credentials = copies_credentials_to(initial_parsed, *next_parsed);
                static constexpr std::string_view kCredentialFields[] = {
                    field::authorization,      field::cookie,           field::cookie2, field::proxy_authorization,
                    field::proxy_authenticate, field::www_authenticate,
                };
                for (const auto name : kCredentialFields) {
                    headers.erase(name);
                }
                if (allow_credentials) {
                    for (const auto name : kCredentialFields) {
                        for (const auto value : initial_headers.get_all(name)) {
                            headers.add(std::string{name}, std::string{value});
                        }
                    }
                    if (!previous_credentials_allowed) {
                        manual_cookie = initial_manual_cookie;
                    }
                }
                previous_credentials_allowed = allow_credentials;
            }
            // Go's redirectBehavior: 301/302/303 always drop the body and its
            // representation headers; a non-GET/HEAD method also becomes GET.
            if (response.status == 301 || response.status == 302 || response.status == 303) {
                if (method != Method::Get && method != Method::Head) {
                    method = Method::Get;
                    options.method_token.clear();
                }
                body.clear();
                headers.erase(field::content_type);
                headers.erase(field::content_length);
                headers.erase(field::content_encoding);
                headers.erase(field::content_language);
                headers.erase("content-location");
            }
            url = std::move(next_url);
            parsed = std::move(*next_parsed);
        }
    }

    capy::task<Result<ClientResponse>> send_pooled_h1(Method method, const detail::ParsedUrl &url, Headers headers,
                                                      const std::string &body, RequestOptions options,
                                                      std::shared_ptr<detail::ClientObservation> observation,
                                                      bool prefer_existing = false) {
        const ConnectionKey key = connection_key(url);
        std::shared_ptr<detail::H1ClientConnection> conn;
        bool reused = false;
        bool force_fresh = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!conn) {
                auto [lease_ec, lease] = co_await acquire(key, force_fresh, prefer_existing);
                if (lease_ec) {
                    co_return Result<ClientResponse>{lease_ec, {}};
                }
                conn = std::move(lease.conn);
                reused = lease.reused;
                if (!conn) {
                    std::unique_ptr<ClientByteStream> stream;
                    bool alpn_h2 = false;
                    if (const auto connect_ec = co_await connect_stream(url, false, stream, alpn_h2, observation)) {
                        release_slot(key);
                        co_return Result<ClientResponse>{connect_ec, {}};
                    }
                    std::string target;
                    std::string authorization;
                    if (http_proxy_plaintext(url)) {
                        target = absolute_request_prefix(url);
                        authorization = proxy_authorization_value();
                    }
                    conn = std::make_shared<detail::H1ClientConnection>(m_context, std::move(stream), m_config,
                                                                        url.authority, std::move(target),
                                                                        std::move(authorization));
                    conn->start();
                }
            }
            if (observation) {
                observation->note_got_conn(reused);
            }
            std::size_t written = 0;
            auto [request_ec, response] =
                co_await conn->send(method, url.path_query, headers, body, options, &written, observation);
            if (request_ec && reused && attempt == 0 && detail::is_retryable_transport_error(request_ec) &&
                (is_idempotent(method) || written == 0)) {
                conn->close();
                drop_idle_for(key);
                release_slot(key);
                conn.reset();
                reused = false;
                force_fresh = true;
                continue;
            }
            const bool reusable = !request_ec && conn->usable();
            release(key, std::move(conn), reusable);
            if (observation) {
                observation->note_put_idle_conn(
                    reusable && m_config.keep_alive ? Error{} : make_error_code(std::errc::connection_reset));
            }
            co_return Result<ClientResponse>{request_ec, std::move(response)};
        }
        co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
    }

    capy::task<Result<ClientResponse>> send_once(const detail::ParsedUrl &url, Method method, Headers headers,
                                                 const std::string &body, RequestOptions options,
                                                 std::shared_ptr<detail::ClientObservation> observation = nullptr) {
        const auto policy = options.version.value_or(m_config.default_version);
        if (policy == HttpVersionPolicy::Http3) {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
            if (!url.tls) {
                // QUIC carries its own TLS 1.3; there is no plaintext form.
                co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
            }
            if (m_config.proxy.kind != ProxyKind::None && !detail::proxy_bypassed(m_config, url)) {
                co_return Result<ClientResponse>{make_error_code(std::errc::operation_not_supported), {}};
            }
            h3::H3Request request;
            request.method = method;
            request.method_token = options.method_token;
            request.path_query = url.path_query;
            request.authority = url.authority;
            request.headers = std::move(headers);
            request.body = body;
            h3::H3ClientConfig h3_config;
            h3_config.verify_peer = m_config.verify_peer;
            h3_config.ca_file = m_config.ca_file;
            h3_config.certificate_chain_file = m_config.certificate_chain_file;
            h3_config.private_key_file = m_config.private_key_file;
            h3_config.max_header_bytes = m_config.max_header_bytes;
            h3_config.max_body_bytes = options.max_body_bytes != 0 ? options.max_body_bytes : m_config.max_body_bytes;
            h3_config.max_udp_payload_size = m_config.quic_max_udp_payload_size;
            h3_config.resolve = m_config.resolve;
            h3_config.session_cache = m_h3_sessions;
            h3_config.session_key = "https://" + url.authority;
            h3_config.allow_zero_rtt = options.allow_zero_rtt && m_config.h3_enable_zero_rtt;
            h3_config.timeout = m_config.request_timeout;
            h3_config.head_timeout = (options.head_timeout_set || options.head_timeout.count() > 0)
                                         ? options.head_timeout
                                         : m_config.response_header_timeout;
            h3_config.idle_timeout = options.idle_timeout;
            h3_config.connect_timeout = m_config.connect_timeout;
            h3_config.tls_handshake_timeout = m_config.tls_handshake_timeout;
            if (observation) {
                h3_config.trace_phase = [observation](std::string_view phase, bool reused, Error error) {
                    if (phase == "get_conn") {
                        observation->note_get_conn();
                    } else if (phase == "got_conn") {
                        observation->note_got_conn(reused);
                    } else if (phase == "dns_start") {
                        observation->note_dns_start();
                    } else if (phase == "dns_done") {
                        observation->note_dns_done(error);
                    } else if (phase == "connect_start") {
                        observation->note_connect_start();
                    } else if (phase == "connect_done") {
                        observation->note_connect_done(error);
                    } else if (phase == "tls_handshake_start") {
                        observation->note_tls_handshake_start();
                    } else if (phase == "tls_handshake_done") {
                        observation->note_tls_handshake_done(error);
                    } else if (phase == "wrote_headers") {
                        observation->note_wrote_headers();
                    } else if (phase == "wrote_request") {
                        observation->note_wrote_request(error);
                    } else if (phase == "got_first_response_byte") {
                        observation->note_got_first_response_byte();
                    }
                };
            }
            auto [h3_ec, h3_response] =
                co_await h3::exchange(m_context, url.host, url.port, std::move(request), std::move(h3_config));
            // Like h1/h2, keep the parsed head when the failure happened after
            // the response header section.
            if (h3_ec && h3_response.status == 0) {
                co_return Result<ClientResponse>{h3_ec, {}};
            }
            ClientResponse response;
            response.status = h3_response.status;
            response.version = Version::Http3;
            response.headers = std::move(h3_response.headers);
            response.body = std::move(h3_response.body);
            response.used_zero_rtt = h3_response.used_zero_rtt;
            co_return Result<ClientResponse>{h3_ec, std::move(response)};
#else
            // This build has no HTTP/3 client.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
#endif
        }
        if (policy == HttpVersionPolicy::Http2Upgrade && url.tls) {
            // h2c is a plaintext-only upgrade; TLS negotiates h2 with ALPN.
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }

        // ResponseHeaderTimeout covers transparent HTTP/2 too, but h3 has its
        // own whole-exchange budget and must not inherit a header-only one.
        // The h1 paths fall back to the same value on their own.
        if (!options.head_timeout_set && options.head_timeout.count() <= 0) {
            options.head_timeout = m_config.response_header_timeout;
        }
        if (observation) {
            observation->note_get_conn();
        }

        const bool h2 =
            policy == HttpVersionPolicy::Http2 || (policy == HttpVersionPolicy::Auto && m_config.enable_http2);
        // A previous h2 attempt on this origin negotiated http/1.1. Skip the
        // ALPN probe and use the h1 pool directly.
        bool h2_h1_only = false;
        if (h2 && m_config.keep_alive) {
            const auto it = m_h2_sessions.find(connection_key(url));
            h2_h1_only = it != m_h2_sessions.end() && it->second && it->second->h1_only;
        }

        if (policy == HttpVersionPolicy::Http2Upgrade) {
            // The 101 response and the server's h2 preface share this byte
            // stream, so Upgrade never runs on a pooled connection.
            auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(url), options.deadline);
            if (permit_ec) {
                co_return Result<ClientResponse>{permit_ec, {}};
            }
            ClientByteStream raw;
            if (const auto connect_ec = co_await dial_stream(url, true, raw, observation)) {
                co_return Result<ClientResponse>{connect_ec, {}};
            }
            if (observation) {
                observation->note_got_conn(false);
            }
            co_return co_await detail::h2c_upgrade_exchange(raw, method, url, std::move(headers), body, m_config,
                                                            options, observation);
        }
        if (policy == HttpVersionPolicy::Http2 && h2_h1_only) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }

        // Persistent HTTP/2 session: one connection carries concurrent streams.
        // keep_alive=false keeps the old one-shot h2_exchange below.
        if (h2 && m_config.keep_alive && !h2_h1_only) {
            const ConnectionKey h2_key = connection_key(url);
            for (int attempt = 0; attempt < 2; ++attempt) {
                std::shared_ptr<detail::H2ClientSession> session;
                bool alpn_h2 = false;
                bool session_reused = false;
                std::unique_ptr<ClientByteStream> h1_stream;
                if (const auto ec = co_await acquire_h2_session(h2_key, url, session, alpn_h2, session_reused,
                                                                h1_stream, observation)) {
                    co_return Result<ClientResponse>{ec, {}};
                }
                if (!session) {
                    if (policy == HttpVersionPolicy::Http2 && url.tls) {
                        co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
                    }
                    // ALPN chose http/1.1. Reuse (and pool) the connection that
                    // was just negotiated instead of dialing a second one.
                    if (h1_stream) {
                        auto pool_state = state_for(h2_key);
                        inc_pool_conns(*pool_state);
                        auto conn = std::make_shared<detail::H1ClientConnection>(m_context, std::move(h1_stream),
                                                                                 m_config, url.authority);
                        conn->start();
                        if (observation) {
                            observation->note_got_conn(false);
                        }
                        std::size_t written = 0;
                        auto [request_ec, response] =
                            co_await conn->send(method, url.path_query, headers, body, options, &written, observation);
                        const bool reusable = !request_ec && conn->usable();
                        release(h2_key, std::move(conn), reusable);
                        if (observation) {
                            observation->note_put_idle_conn(reusable && m_config.keep_alive
                                                                ? Error{}
                                                                : make_error_code(std::errc::connection_reset));
                        }
                        co_return Result<ClientResponse>{request_ec, std::move(response)};
                    }
                    // A concurrent waiter woke after the first probe recorded
                    // h1_only: use the same H1 pool and wait for the connection
                    // established by the probe instead of dialing a fresh one.
                    co_return co_await send_pooled_h1(method, url, std::move(headers), body, options, observation,
                                                      /*prefer_existing=*/true);
                }
                if (observation) {
                    observation->note_got_conn(session_reused);
                }
                auto [request_ec, response] =
                    co_await session->request(method, url.path_query, headers, body, options, observation);
                // A dead/draining session or a reset stream: idempotent requests
                // may be replayed; acquire_h2_session rebuilds when necessary.
                if (request_ec && attempt == 0 &&
                    (is_idempotent(method) || request_ec == std::errc::connection_refused) &&
                    detail::is_retryable_transport_error(request_ec)) {
                    continue;
                }
                co_return Result<ClientResponse>{request_ec, std::move(response)};
            }
            co_return Result<ClientResponse>{make_error_code(std::errc::connection_reset), {}};
        }

        // HTTP/1.1 connections are pooled by origin (+ proxy); a one-shot h2
        // exchange (keep_alive=false or an ALPN h1 fallback) uses a fresh
        // connection.
        const bool pooled = m_config.keep_alive && (!h2 || h2_h1_only);
        if (pooled) {
            co_return co_await send_pooled_h1(method, url, std::move(headers), body, options, observation);
        }

        // One-shot path: keep_alive=false, or an h2 exchange when the ALPN
        // fallback below prefers h1.
        auto [permit_ec, permit] = co_await acquire_budget_permit(connection_key(url), options.deadline);
        if (permit_ec) {
            co_return Result<ClientResponse>{permit_ec, {}};
        }
        std::unique_ptr<ClientByteStream> stream;
        bool alpn_h2 = false;
        if (const auto connect_ec = co_await connect_stream(url, h2, stream, alpn_h2, observation)) {
            co_return Result<ClientResponse>{connect_ec, {}};
        }
        if (observation) {
            observation->note_got_conn(false);
        }
        if (h2 && (!url.tls || alpn_h2)) {
            co_return co_await detail::h2_exchange(*stream, method, url, std::move(headers), body, m_config, options,
                                                   observation);
        }
        if (policy == HttpVersionPolicy::Http2 && url.tls) {
            co_return Result<ClientResponse>{make_error_code(std::errc::protocol_error), {}};
        }
        std::string target;
        std::string authorization;
        if (http_proxy_plaintext(url)) {
            target = absolute_request_prefix(url) + url.path_query;
            authorization = proxy_authorization_value();
        }
        co_return co_await detail::exchange(*stream, method, url, headers, body, m_config, options, nullptr, nullptr,
                                            target, authorization, observation);
    }

    corosio::io_context &m_context;
    ClientConfig m_config;
    CookieJar m_cookies;
    std::unique_ptr<corosio::tls_context> m_tls_h1;
    std::unique_ptr<corosio::tls_context> m_tls_h2;
    // PoolState is shared: a woken waiter keeps a reference while it resumes,
    // so erasing the map entry must not free the state it is still using.
    bool m_shutdown = false;
    std::shared_ptr<Liveness> m_liveness{std::make_shared<Liveness>()};
    std::shared_ptr<PoolBudget> m_budget;
    std::unordered_map<ConnectionKey, std::shared_ptr<PoolState>, ConnectionKeyHash> m_pool;
    // In-flight requests hold their own shared_ptr; sweep/shutdown may erase the node.
    std::unordered_map<ConnectionKey, std::shared_ptr<H2PoolEntry>, ConnectionKeyHash> m_h2_sessions;
    std::shared_ptr<StreamPool> m_stream_pool;
    static constexpr std::chrono::milliseconds kSweepInterval{1000};

    std::chrono::steady_clock::time_point m_last_sweep{};
#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
    // Per-Client resumption state; a null pointer in the exchange config makes
    // a request stateless.
    std::shared_ptr<h3::SessionCache> m_h3_sessions{std::make_shared<h3::SessionCache>()};
#endif
};

inline capy::task<Result<ClientResponse>> RequestBuilder::send() {
    m_options.allow_zero_rtt = is_zero_rtt(m_method) || m_allow_zero_rtt;
    return m_client.send(wire_method(m_method), m_url, std::move(m_headers), std::move(m_body), m_options);
}
} // namespace simple_http
