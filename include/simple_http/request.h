#pragma once

// Coroutine-native request model. Owned by the connection coroutine; only
// touched on that executor.

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/app_state.h"
#include "simple_http/body.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/proto/headers.h"
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>

namespace simple_http {

namespace detail {

// Runs a request's cancellation action after Request::cancel() marshals it to
// the connection executor.
inline capy::task<> run_cancel_handler(std::function<void()> handler) {
    handler();
    co_return;
}

} // namespace detail

class Request {
  public:
    // The handler's io_context; the reverse proxy builds its Client on it.
    Request(Method method, std::string method_token, Version version, std::string target, Headers headers, Body body,
            std::string peer, bool keep_alive, bool secure = false, corosio::io_context *context = nullptr,
            const AppStateRegistry *app_state = nullptr)
        : m_method(method), m_method_token(std::move(method_token)), m_version(version), m_target(std::move(target)),
          m_headers(std::move(headers)), m_body(std::move(body)), m_peer(std::move(peer)), m_keep_alive(keep_alive),
          m_secure(secure), m_context(context), m_app_state(app_state) {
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
        const auto cookie_header = header(field::cookie);
        if (!cookie_header) {
            return std::nullopt;
        }
        std::size_t pos = 0;
        for (;;) {
            const std::size_t semi = cookie_header->find(';', pos);
            std::string_view pair =
                cookie_header->substr(pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos);
            while (!pair.empty() && pair.front() == ' ') {
                pair.remove_prefix(1);
            }
            const std::size_t eq = pair.find('=');
            if (eq != std::string_view::npos && pair.substr(0, eq) == name) {
                std::string_view value = pair.substr(eq + 1);
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                    value.remove_prefix(1);
                    value.remove_suffix(1);
                }
                return value;
            }
            if (semi == std::string_view::npos) {
                return std::nullopt;
            }
            pos = semi + 1;
        }
    }

    [[nodiscard]] Body &body() noexcept { return m_body; }
    // Trailer fields received after the request body (h1 chunked trailers,
    // h2 trailing HEADERS). Empty when the peer sent none.
    [[nodiscard]] const Headers &trailers() const noexcept { return m_body.trailers(); }
    [[nodiscard]] std::string_view peer_address() const noexcept { return m_peer; }
    [[nodiscard]] bool keep_alive() const noexcept { return m_keep_alive; }
    [[nodiscard]] bool secure() const noexcept { return m_secure; }
    [[nodiscard]] corosio::io_context *io_context() const noexcept { return m_context; }
    [[nodiscard]] bool used_zero_rtt() const noexcept { return m_used_zero_rtt; }
    void set_used_zero_rtt(bool value) noexcept { m_used_zero_rtt = value; }

    // Set by the session before middleware runs for a WebSocket upgrade
    // (h1 Upgrade or h2 RFC 8441 extended CONNECT).
    [[nodiscard]] bool is_websocket() const noexcept { return m_websocket; }
    void set_websocket(bool value) noexcept { m_websocket = value; }

    // Request-scoped cancellation, built on std::stop_source (the same model
    // capy uses for per-operation cancellation). `cancel()` is idempotent and
    // may be called from any thread. The session installs a transport action
    // with set_cancel_handler(); std::stop_callback runs it at most once,
    // marshalled to the connection executor through `io_context()`. `cancelled()`
    // is a cheap stop-token poll.
    void cancel() {
        if (m_cancel != nullptr) {
            m_cancel->source.request_stop();
        }
    }
    [[nodiscard]] bool cancelled() const noexcept { return m_cancel != nullptr && m_cancel->source.stop_requested(); }
    // The token form lets sinks/sessions observe cancellation without touching
    // connection state (stop_requested() is thread-safe).
    [[nodiscard]] std::stop_token stop_token() const noexcept {
        return m_cancel != nullptr ? m_cancel->source.get_token() : std::stop_token{};
    }
    // Internal: set by the h1/h2/h3 session after the request is built and
    // before it is dispatched. Registering on an already-stopped source runs
    // the action immediately (std::stop_callback semantics).
    void set_cancel_handler(std::function<void()> handler) {
        ensure_cancel_state();
        m_cancel->action = std::move(handler);
        m_cancel->handler_fn = nullptr;
        m_cancel->handler_ctx = nullptr;
        m_cancel->active = true;
        install_cancel_callback();
    }
    // Internal: allocation-free form for protocol sessions. The action runs
    // only while active; the session calls clear_cancel_handler() before its
    // stream goes away.
    void set_cancel_handler(void (*fn)(void *), void *ctx) {
        ensure_cancel_state();
        m_cancel->action = {};
        m_cancel->handler_fn = fn;
        m_cancel->handler_ctx = ctx;
        m_cancel->active = true;
        install_cancel_callback();
    }
    // Internal: disables the session's transport cancel action.
    void clear_cancel_handler() noexcept {
        if (m_cancel != nullptr) {
            m_cancel->active = false;
            m_cancel->handler_fn = nullptr;
            m_cancel->handler_ctx = nullptr;
        }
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
        if (it == m_state.end()) {
            return nullptr;
        }
        return std::static_pointer_cast<T>(it->second);
    }

  private:
    struct CancelState;

    // std::stop_callback body. A weak reference breaks the callback -> state
    // ownership cycle; the action keeps its own keep-alives.
    struct CancelCallback {
        std::weak_ptr<CancelState> state;
        void operator()() const;
    };

    struct CancelState {
        std::stop_source source;
        std::function<void()> action;
        void (*handler_fn)(void *) = nullptr;
        void *handler_ctx = nullptr;
        bool active = true;
        corosio::io_context *context = nullptr;
        std::thread::id owner_thread{};
        std::optional<std::stop_callback<CancelCallback>> callback;
    };

    void ensure_cancel_state() {
        if (m_cancel == nullptr) {
            m_cancel = std::make_shared<CancelState>();
        }
    }

    void install_cancel_callback() {
        m_cancel->context = m_context;
        m_cancel->owner_thread = std::this_thread::get_id();
        m_cancel->callback.emplace(m_cancel->source.get_token(), CancelCallback{m_cancel});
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
    std::vector<std::pair<std::string, std::string>> m_params;
    std::unordered_map<std::type_index, std::shared_ptr<void>> m_state;
    std::shared_ptr<CancelState> m_cancel{std::make_shared<CancelState>()};
};

// std::stop_callback may run on the thread calling cancel(). Transport state
// is single-threaded, so a foreign thread only posts the action; the owning
// thread runs it inline.
inline void Request::CancelCallback::operator()() const {
    const auto state_ptr = state.lock();
    if (!state_ptr || !state_ptr->active) {
        return;
    }
    if (state_ptr->handler_fn != nullptr) {
        auto invoke = [state_ptr] {
            if (state_ptr->active && state_ptr->handler_fn != nullptr) {
                state_ptr->handler_fn(state_ptr->handler_ctx);
            }
        };
        if (state_ptr->context == nullptr) {
            if (std::this_thread::get_id() == state_ptr->owner_thread) {
                invoke();
            }
            return;
        }
        if (!state_ptr->context->get_executor().running_in_this_thread()) {
            capy::run_async(state_ptr->context->get_executor())(
                detail::run_cancel_handler(std::function<void()>{std::move(invoke)}));
        } else {
            invoke();
        }
        return;
    }
    if (!state_ptr->action) {
        return;
    }
    // Without the connection executor there is no thread to marshal to. A
    // same-thread cancel is the owner thread and may run inline; one from any
    // other thread must not touch transport state, so only the stop token is
    // signalled.
    if (state_ptr->context == nullptr) {
        if (std::this_thread::get_id() == state_ptr->owner_thread) {
            state_ptr->action();
        }
        return;
    }
    if (!state_ptr->context->get_executor().running_in_this_thread()) {
        capy::run_async(state_ptr->context->get_executor())(detail::run_cancel_handler(state_ptr->action));
    } else {
        state_ptr->action();
    }
}

} // namespace simple_http
