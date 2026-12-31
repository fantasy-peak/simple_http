#pragma once

// Coroutine-native request model. Owned by the connection coroutine; only
// touched on that executor.

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/http/app_state.h"
#include "simple_http/http/body.h"
#include "simple_http/proto/headers.h"
#include <boost/corosio/io_context.hpp>

namespace simple_http {

class Request {
  public:
    // The handler's io_context; the reverse proxy builds its Client on it.
    Request(Method method, std::string method_token, Version version, std::string target, Headers headers, Body body,
            std::string peer, bool keep_alive, bool secure = false, corosio::io_context *context = nullptr,
            const AppStateRegistry *app_state = nullptr)
        : m_method(method), m_method_token(std::move(method_token)), m_version(version), m_target(std::move(target)),
          m_headers(std::move(headers)), m_body(std::move(body)), m_peer(std::move(peer)), m_keep_alive(keep_alive),
          m_secure(secure), m_context(context), m_app_state(app_state), m_root_token(CancelToken::root()),
          m_cancel_token(m_root_token) {
        parse_target();
    }
    Request(const Request &) = delete;
    Request &operator=(const Request &) = delete;
    Request(Request &&) = default;
    Request &operator=(Request &&) = default;

    [[nodiscard]] Method method() const noexcept { return m_method; }
    void set_method(Method method) {
        m_method = method;
        m_method_token = std::string(to_string(method));
    }
    void set_method_token(std::string token) {
        m_method = method_from_string(token);
        m_method_token = std::move(token);
    }
    [[nodiscard]] std::string_view method_token() const noexcept { return m_method_token; }
    [[nodiscard]] Version version() const noexcept { return m_version; }
    [[nodiscard]] std::string_view target() const noexcept { return m_target; }
    [[nodiscard]] std::string_view path() const noexcept { return m_path; }
    [[nodiscard]] std::string_view query() const noexcept { return m_query; }
    [[nodiscard]] const Headers &headers() const noexcept { return m_headers; }
    [[nodiscard]] Headers &headers() noexcept { return m_headers; }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const { return m_headers.get(name); }

    // The value of a cookie in the Cookie request header (first match), or
    // nullopt. Values are returned as sent - no percent-decoding - like Go's
    // r.Cookie. A quoted value is returned without its quotes.
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const {
        // RFC 9110 §5.3 / RFC 9113 §8.2.3: Cookie may arrive split across
        // multiple field lines (h2 in particular); parse every occurrence.
        for (const auto &field_line : m_headers.fields()) {
            if (!iequals_ci(field_line.first, field::cookie)) {
                continue;
            }
            const std::string_view cookie_header = field_line.second;
            std::size_t pos = 0;
            while (pos <= cookie_header.size()) {
                const std::size_t semi = cookie_header.find(';', pos);
                const std::string_view part = trim_ows(
                    cookie_header.substr(pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos));
                if (!part.empty()) {
                    const std::size_t eq = part.find('=');
                    const std::string_view part_name = trim_ows(part.substr(0, eq));
                    if (!part_name.empty() && is_http_token(part_name) && part_name == name) {
                        std::string_view value = eq == std::string_view::npos
                                                     ? std::string_view{field_line.second.data(), 0}
                                                     : part.substr(eq + 1);
                        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                            value.remove_prefix(1);
                            value.remove_suffix(1);
                        }
                        bool valid = true;
                        for (const unsigned char c : value) {
                            if (c < 0x20 || c >= 0x7F || c == '"' || c == ';' || c == '\\') {
                                valid = false;
                                break;
                            }
                        }
                        if (valid) {
                            return value;
                        }
                    }
                }
                if (semi == std::string_view::npos) {
                    break;
                }
                pos = semi + 1;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] Body &body() noexcept { return m_body; }
    // Per-request body read limit (middleware::body_limit). nullopt disables
    // the extra limit; 0 is normalized to nullopt.
    void set_body_limit(std::optional<std::size_t> max_bytes) noexcept { m_body.set_read_limit(max_bytes); }
    [[nodiscard]] std::optional<std::size_t> body_limit() const noexcept { return m_body.read_limit(); }
    // Trailer fields received after the request body (h1 chunked trailers,
    // h2 trailing HEADERS). Empty when the peer sent none.
    [[nodiscard]] const Headers &trailers() const noexcept { return m_body.trailers(); }
    [[nodiscard]] std::string_view peer_address() const noexcept { return m_peer; }
    [[nodiscard]] bool keep_alive() const noexcept { return m_keep_alive; }
    [[nodiscard]] bool secure() const noexcept { return m_secure; }
    // True when the engine already knows the request has no body (for example
    // h2/h3 END_STREAM arrived on HEADERS with no DATA). Lets the reverse proxy
    // choose bodyless framing instead of inventing chunked.
    [[nodiscard]] bool body_known_empty() const noexcept { return m_body_known_empty; }
    void set_body_known_empty(bool known) noexcept { m_body_known_empty = known; }
    [[nodiscard]] corosio::io_context *io_context() const noexcept { return m_context; }
    [[nodiscard]] bool used_zero_rtt() const noexcept { return m_used_zero_rtt; }
    void set_used_zero_rtt(bool value) noexcept { m_used_zero_rtt = value; }

    // Route template matched by Router::dispatch (e.g. "/users/{id}"), empty
    // when no route matched. Points into the Router's frozen route storage.
    [[nodiscard]] std::string_view matched_route() const noexcept { return m_matched_route; }
    void set_matched_route(std::string_view pattern) noexcept { m_matched_route = pattern; }

    // Explicit per-request user context. Observability adapters store their
    // trace/exchange state here; the core never interprets it. Passing it to
    // client options is the C++ equivalent of Go's req.WithContext.
    [[nodiscard]] const std::shared_ptr<void> &user_context() const noexcept { return m_user_context; }
    void set_user_context(std::shared_ptr<void> context) noexcept { m_user_context = std::move(context); }

    // Per-listener observer override installed by protocol sessions before
    // Router::dispatch. Internal; null falls back to Router's observer.
    [[nodiscard]] const std::shared_ptr<ServerObserver> &server_observer_override() const noexcept {
        return m_server_observer_override;
    }
    void set_server_observer_override(std::shared_ptr<ServerObserver> observer) noexcept {
        m_server_observer_override = std::move(observer);
    }

    // Set by the session before middleware runs for a WebSocket upgrade
    // (h1 Upgrade or h2 RFC 8441 extended CONNECT).
    [[nodiscard]] bool is_websocket() const noexcept { return m_websocket; }
    void set_websocket(bool value) noexcept { m_websocket = value; }

    // Request-scoped cancellation. The session installs a transport action
    // with set_cancel_handler(); cancel() aborts the server exchange (transport
    // token + handler token) and runs that action inline at most once.
    // `cancelled()` / `cancel_reason()` / `cancel_token()` observe the current
    // handler token; sinks/body pumps use transport_stop_token().
    // Caller contract (Model A): all of these run on the request's executor.
    void cancel(CancelReason reason = CancelReason::HandlerAbort) {
        if (reason == CancelReason::None) {
            reason = CancelReason::HandlerAbort;
        }
        if (m_cancel.source.stop_requested()) {
            return;
        }
        m_cancel.reason = reason;
        m_cancel.source.request_stop();
        if (m_root_token.valid()) {
            m_root_token.cancel(reason);
        }
        if (m_cancel_token.valid()) {
            m_cancel_token.cancel(reason);
        }
        invoke_cancel_handler();
    }
    // Explicit handler-side abort; identical to cancel(HandlerAbort).
    void abort() { cancel(CancelReason::HandlerAbort); }
    [[nodiscard]] bool cancelled() const noexcept { return m_cancel_token.valid() && m_cancel_token.cancelled(); }
    [[nodiscard]] CancelReason cancel_reason() const noexcept { return m_cancel_token.cause(); }
    // Handler-facing cancellation token and deadline (Rust-style explicit
    // propagation; pass them to outbound client options).
    [[nodiscard]] const CancelToken &cancel_token() const noexcept { return m_cancel_token; }
    [[nodiscard]] Deadline deadline() const noexcept { return m_deadline; }
    // Middleware installs a child token/deadline for the inner chain; the
    // caller restores the previous values on scope exit.
    void set_cancel_token(CancelToken token) { m_cancel_token = std::move(token); }
    void set_deadline(Deadline deadline) noexcept { m_deadline = deadline; }
    // Internal: transport/server token observed by sinks and body pumps.
    [[nodiscard]] std::stop_token transport_stop_token() const noexcept { return m_cancel.source.get_token(); }
    [[nodiscard]] bool transport_cancelled() const noexcept { return m_cancel.source.stop_requested(); }
    [[nodiscard]] CancelReason transport_cancel_reason() const noexcept { return m_cancel.reason; }
    // Internal: handler scope ended; cancels background work observing the
    // handler token without aborting the transport or exchange result.
    void finish_handler_context() noexcept {
        if (m_root_token.valid()) {
            m_root_token.cancel(CancelReason::HandlerDone);
        }
        if (m_cancel_token.valid()) {
            m_cancel_token.cancel(CancelReason::HandlerDone);
        }
    }
    // Internal: set by the h1/h2/h3 session after the request is built and
    // before it is dispatched. Setting a handler after cancel() runs it
    // immediately.
    void set_cancel_handler(std::function<void()> handler) {
        m_cancel.action = std::move(handler);
        m_cancel.handler_fn = nullptr;
        m_cancel.handler_ctx = nullptr;
        m_cancel.active = true;
        if (m_cancel.source.stop_requested()) {
            invoke_cancel_handler();
        }
    }
    // Internal: allocation-free form for protocol sessions. The action runs
    // only while active; the session calls clear_cancel_handler() before its
    // stream goes away.
    void set_cancel_handler(void (*fn)(void *), void *ctx) {
        m_cancel.action = {};
        m_cancel.handler_fn = fn;
        m_cancel.handler_ctx = ctx;
        m_cancel.active = true;
        if (m_cancel.source.stop_requested()) {
            invoke_cancel_handler();
        }
    }
    // Internal: disables the session's transport cancel action.
    void clear_cancel_handler() noexcept {
        m_cancel.active = false;
        m_cancel.handler_fn = nullptr;
        m_cancel.handler_ctx = nullptr;
    }

    template <typename T> [[nodiscard]] T *app_state() const noexcept {
        const auto value = m_app_state != nullptr ? m_app_state->get<T>() : nullptr;
        return value.get();
    }

    // Rewrites used by path-rewriting middleware (clean_path / strip_prefix).
    // set_target reparses the query; set_path keeps the existing query.
    void set_target(std::string target) {
        m_target = std::move(target);
        parse_target();
    }
    void set_path(std::string path) {
        m_path = std::move(path);
        m_target = m_path;
        if (!m_query.empty()) {
            m_target.push_back('?');
            m_target.append(m_query);
        }
    }
    // Installs a decoded/normalized path (as produced by decode_and_normalize)
    // while keeping the wire target unambiguous: characters that would split
    // the target or be re-decoded are percent-encoded in m_target.
    void set_normalized_path(std::string path) {
        m_path = std::move(path);
        m_target = detail::percent_encode_bytes(m_path, "%?# ");
        if (!m_query.empty()) {
            m_target.push_back('?');
            m_target.append(m_query);
        }
    }
    // real_ip writes the resolved client address back through here.
    void set_peer(std::string peer) { m_peer = std::move(peer); }

    // Route parameters, filled by Router before the handler runs.
    void clear_path_params() { m_params.clear(); }
    void set_path_param(std::string name, std::string value) {
        m_params.emplace_back(std::move(name), std::move(value));
    }
    [[nodiscard]] std::string_view path_param(std::string_view name) const noexcept {
        for (const auto &p : m_params) {
            if (p.first == name) {
                return p.second;
            }
        }
        return {};
    }
    std::vector<std::pair<std::string, std::string>> &path_params_mutable() noexcept { return m_params; }
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>> &path_params() const noexcept {
        return m_params;
    }

    // Per-request extension state. Middleware publishes values here for later
    // middleware and handlers (the session handle, the CSRF token). Values are
    // held by shared_ptr so the publisher keeps control of their lifetime; the
    // map dies with the Request, so nothing survives into the next request on
    // a keep-alive connection. Access is owner-thread only, like the rest of
    // Request.
    template <typename T>
        requires std::is_object_v<T>
    void set_request_state(std::shared_ptr<T> state) {
        m_state.insert_or_assign(std::type_index{typeid(T)}, std::move(state));
    }
    template <typename T>
        requires std::is_object_v<T>
    [[nodiscard]] std::shared_ptr<T> get_request_state() const {
        const auto it = m_state.find(std::type_index{typeid(T)});
        if (it != m_state.end()) {
            return std::static_pointer_cast<T>(it->second);
        }
        return nullptr;
    }

  private:
    struct CancelState {
        std::stop_source source;
        CancelReason reason = CancelReason::None;
        std::function<void()> action;
        void (*handler_fn)(void *) = nullptr;
        void *handler_ctx = nullptr;
        bool active = false;
    };

    void invoke_cancel_handler() const {
        if (!m_cancel.active) {
            return;
        }
        if (m_cancel.handler_fn != nullptr) {
            m_cancel.handler_fn(m_cancel.handler_ctx);
        } else if (m_cancel.action) {
            m_cancel.action();
        }
    }

    void parse_target() {
        const std::size_t q = m_target.find('?');
        if (q == std::string::npos) {
            m_path = m_target;
            m_query.clear();
        } else {
            m_path = m_target.substr(0, q);
            m_query = m_target.substr(q + 1);
        }
    }

    Method m_method;
    std::string m_method_token;
    Version m_version;
    std::string m_target;
    std::string m_path;
    std::string m_query;
    Headers m_headers;
    Body m_body;
    std::string m_peer;
    bool m_keep_alive;
    bool m_secure;
    corosio::io_context *m_context = nullptr;
    const AppStateRegistry *m_app_state = nullptr;
    bool m_used_zero_rtt = false;
    bool m_websocket = false;
    bool m_body_known_empty = false;
    std::string_view m_matched_route;
    std::shared_ptr<void> m_user_context;
    std::shared_ptr<ServerObserver> m_server_observer_override;
    std::vector<std::pair<std::string, std::string>> m_params;
    std::unordered_map<std::type_index, std::shared_ptr<void>> m_state;
    CancelState m_cancel;
    CancelToken m_root_token;
    CancelToken m_cancel_token;
    Deadline m_deadline;
};

} // namespace simple_http
