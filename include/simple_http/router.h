#pragma once

// Coroutine-native router: exact paths first, then `{name}` / `{*rest}`
// templates. Handlers and middleware are coroutines.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/app_state.h"
#include "simple_http/config.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/mime.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_path.h"
#include "simple_http/core/validators.h"
#include "simple_http/openapi_doc.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/websocket.h"

namespace simple_http {

using Handler = std::function<capy::task<void>(Request &, Response &)>;
using WsHandler = std::function<capy::task<void>(Request &, WebSocket &)>;
using Next = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

struct HttpProxyHooks {
    std::function<void(const Request &, Request &)> rewrite;
    std::function<std::error_code(int &, Headers &, const Request &)> modify_response;
    std::function<capy::task<void>(Response &, const Request &, std::error_code)> error_handler;
};

struct HttpProxyTarget {
    std::string host;
    std::uint16_t port{0};
    std::string rewrite_path;
    bool tls{false};
    bool preserve_host{false};
    std::string host_header;
    bool preserve_inbound_forwarding{false};
    bool verify_peer{true};
    std::string ca_file;
    ResolveFn resolve;
    // Whole-request deadline for the upstream hop (0 = no deadline). Without
    // one an unresponsive backend parks the inbound request forever and the
    // failure surfaces as whatever an outer proxy decides, not as a logged 502.
    std::chrono::milliseconds request_timeout{0};
    HttpProxyHooks hooks;
};

// WebSocket reverse-proxy route. Both legs are spliced at the byte level by
// detail/ws_tunnel.h, which forwards the upgrade handshake and relays the
// backend's 101 (or its refusal) verbatim. The fields below select the backend.
struct WsProxyTarget {
    std::string host;
    std::uint16_t port{0};
    std::string rewrite_path;
    bool tls{false};
    bool preserve_host{true};
    std::string host_header;
    bool preserve_inbound_forwarding{false};
    bool verify_peer{true};
    std::string ca_file;
    Headers headers;
    // Runs before the tunnel is opened; false answers 403. Global `use()`
    // middleware does not run for upgrades, so this is the auth hook.
    std::function<bool(const Request &)> guard;
    ResolveFn resolve;
    // Per-request upstream request-target (path + query). Empty rewrite_path
    // means "use the frontend path as-is"; this hook is for a regex proxy that
    // must strip a prefix, which a fixed rewrite_path cannot express.
    std::function<std::string(const Request &)> rewrite_target;
    std::chrono::milliseconds connect_timeout{10000};
    // Per-message read budget on both tunnel legs (<= 0 disables it).
    std::chrono::milliseconds idle_timeout{120000};
};

enum class WsUpgradeKind { None, Local, Proxy };

struct WsUpgradePlan {
    WsUpgradeKind kind = WsUpgradeKind::None;
    std::optional<WsProxyTarget> proxy;
    // Route/group middleware; global use() runs before this chain.
    std::vector<Middleware> middleware;
};

namespace detail {
// Defined in http_proxy.h (pulls in the client stack).
capy::task<void> run_http_proxy(Request &, Response &, const HttpProxyTarget &);
} // namespace detail

// gorilla's default CheckOrigin: an absent Origin is allowed (non-browser
// client); otherwise the Origin's host[:port] must equal the request's Host.
inline bool ws_default_origin_allowed(const Request &req) {
    const auto origin = req.header(field::origin);
    if (!origin.has_value()) {
        return true;
    }
    const std::size_t scheme = origin->find("://");
    if (scheme == std::string_view::npos) {
        return false;
    }
    std::string_view host = *origin;
    host.remove_prefix(scheme + 3);
    if (const std::size_t slash = host.find('/'); slash != std::string_view::npos) {
        host = host.substr(0, slash);
    }
    const auto request_host = req.header(field::host);
    return request_host.has_value() && iequals_ci(host, *request_host);
}

class Router {
  public:
    Router() = default;
    explicit Router(std::shared_ptr<openapi::OpenApiSpec> spec) : m_openapi(std::move(spec)) {}
    Router(std::shared_ptr<openapi::OpenApiSpec> spec, std::shared_ptr<AppStateRegistry> state)
        : m_openapi(std::move(spec)), m_app_state(std::move(state)) {}

    [[nodiscard]] AppStateRegistry &state() noexcept { return *m_app_state; }
    [[nodiscard]] const AppStateRegistry *state_ptr() const noexcept { return m_app_state.get(); }

    template <typename T> void state(std::shared_ptr<T> value) { m_app_state->set<T>(std::move(value)); }

    // Handlers hold raw pointers into app state; reject late replacement.
    void freeze_state() { m_app_state->freeze(); }

    Router &get(std::string pattern, Handler handler) {
        return add(Method::Get, std::move(pattern), std::move(handler));
    }
    Router &post(std::string pattern, Handler handler) {
        return add(Method::Post, std::move(pattern), std::move(handler));
    }
    Router &put(std::string pattern, Handler handler) {
        return add(Method::Put, std::move(pattern), std::move(handler));
    }
    Router &del(std::string pattern, Handler handler) {
        return add(Method::Delete, std::move(pattern), std::move(handler));
    }
    Router &patch(std::string pattern, Handler handler) {
        return add(Method::Patch, std::move(pattern), std::move(handler));
    }

    Router &add(Method method, std::string pattern, Handler handler) {
        auto [full, middleware] = scoped(std::move(pattern));
        return add_scoped(method, std::move(full), std::move(handler), std::move(middleware));
    }

    // Path prefix + middleware inherited by every route registered inside.
    void group(std::string prefix, std::vector<Middleware> middleware, std::function<void(Router &)> registrar) {
        if (!prefix.empty() && prefix.front() != '/') {
            prefix.insert(prefix.begin(), '/');
        }
        while (prefix.size() > 1 && prefix.back() == '/') {
            prefix.pop_back();
        }
        m_scopes.push_back(Scope{std::move(prefix), std::move(middleware)});
        registrar(*this);
        m_scopes.pop_back();
    }

    // Route registration with an optional OpenAPI descriptor. A route without
    // one is not documented.
    template <typename Doc = openapi::NoDoc>
    Router &route(Method method, std::string pattern, Handler handler, Doc doc = {}) {
        return route(std::vector<Method>{method}, std::move(pattern), std::move(handler), std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(Method method, std::string pattern, std::vector<Middleware> middleware, Handler handler,
                  Doc doc = {}) {
        return route(std::vector<Method>{method}, std::move(pattern), std::move(middleware), std::move(handler),
                     std::move(doc));
    }

    // Braced method lists: `route({Method::Get}, ...)` for one method and
    // `route({Method::Get, Method::Post}, ...)` for several. Without these
    // overloads a single-element braced list silently list-initialises the
    // scalar `Method` overload above (clang warns -Wbraced-scalar-init), so
    // the documented `{methods...}` spelling needs an initializer_list
    // candidate to win overload resolution.
    template <typename Doc = openapi::NoDoc>
    Router &route(std::initializer_list<Method> methods, std::string pattern, Handler handler, Doc doc = {}) {
        return route(std::vector<Method>(methods), std::move(pattern), std::move(handler), std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(std::initializer_list<Method> methods, std::string pattern, std::vector<Middleware> middleware,
                  Handler handler, Doc doc = {}) {
        return route(std::vector<Method>(methods), std::move(pattern), std::move(middleware), std::move(handler),
                     std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(const std::vector<Method> &methods, std::string pattern, Handler handler, Doc doc = {}) {
        return route(methods, std::move(pattern), {}, std::move(handler), std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(const std::vector<Method> &methods, std::string pattern, std::vector<Middleware> middleware,
                  Handler handler, Doc doc = {}) {
        auto [full, inherited] = scoped(std::move(pattern));
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            if (!doc.path_params_match(full)) {
                SIMPLE_HTTP_ERROR_LOG("route [{}]: template {{name}}s do not match the Params fields", full);
                return *this;
            }
        }
        inherited.insert(inherited.end(), std::make_move_iterator(middleware.begin()),
                         std::make_move_iterator(middleware.end()));
        for (const Method method : methods) {
            add_scoped(method, full, handler, inherited);
        }
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            openapi::record_operation(*m_openapi, doc, methods, full);
        }
        return *this;
    }

    // A regular-expression path stage, evaluated after exact/template matching
    // and before static files. std::regex_match, so the expression must describe
    // the whole path ("/api/.*").
    Router &route_regex(Method method, std::string pattern, Handler handler) {
        auto [full, middleware] = scoped(std::move(pattern));
        try {
            RegexRoute route;
            route.method = method;
            route.pattern = std::move(full);
            route.regex = std::regex(route.pattern);
            route.handler = std::move(handler);
            route.middleware = std::move(middleware);
            m_regex.push_back(std::move(route));
        } catch (const std::regex_error &) {
            SIMPLE_HTTP_ERROR_LOG("invalid route regex [{}]", full);
        }
        return *this;
    }

    // Proxy stage: exact first, then regex, after local routes and before static.
    Router &http_proxy(std::string path, HttpProxyTarget target) {
        m_proxy_runner = &detail::run_http_proxy;
        auto [full, middleware] = scoped(std::move(path));
        m_proxy_exact.emplace(std::move(full), HttpProxyRoute{std::move(target), std::move(middleware)});
        return *this;
    }

    Router &http_proxy_regex(std::string pattern, HttpProxyTarget target) {
        m_proxy_runner = &detail::run_http_proxy;
        auto [full, middleware] = scoped(std::move(pattern));
        try {
            m_proxy_regex.emplace_back(std::regex(full), HttpProxyRoute{std::move(target), std::move(middleware)});
        } catch (const std::regex_error &) {
            SIMPLE_HTTP_ERROR_LOG("invalid proxy regex [{}]", full);
        }
        return *this;
    }

    // --- OpenAPI document ---
    [[nodiscard]] openapi::OpenApiSpec &openapi() { return *m_openapi; }

    void verify_openapi() const {
        for (const auto &[path, methods] : m_openapi->operations()) {
            for (const Method method : methods) {
                if (!serves_route(method, path)) {
                    SIMPLE_HTTP_WARN_LOG("openapi: documented {} {} is not served", to_string(method), path);
                }
            }
        }
    }

    Router &serve_openapi(std::string path = "/openapi.json") {
        verify_openapi();
        auto spec = m_openapi;
        add(Method::Get, std::move(path), [spec](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok).content_type(mime::app_json);
            co_await res.send(spec->render_json());
        });
        return *this;
    }

    Router &serve_swagger_ui(std::string path = "/swagger", std::string spec_url = "/openapi.json") {
        auto html = openapi::swagger_ui_html(spec_url);
        add(Method::Get, std::move(path), [html = std::move(html)](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok).content_type("text/html; charset=utf-8");
            co_await res.send(html);
        });
        return *this;
    }

    // Origin-form fallback for requests no stage claims. Without one the
    // router's built-in 404 ("not found\n") is used.
    Router &fallback(Handler handler) {
        m_fallback = std::move(handler);
        return *this;
    }

    // Host-scoped routes (vhosting): `pattern` is a host, optionally with a
    // port or a leading "*." subdomain wildcard. A request whose Host matches a
    // host route is dispatched only inside that router, matching the Asio
    // tree's precedence.
    void host(std::string pattern, std::function<void(Router &)> registrar) {
        auto sub = std::make_shared<Router>(m_openapi, m_app_state);
        registrar(*sub);
        m_hosts.push_back(HostRoute{std::move(pattern), std::move(sub)});
    }

    Router &ws(std::string pattern, WsHandler handler) { return ws(std::move(pattern), std::move(handler), {}); }

    // Group middleware runs before the handshake; `guard` gates the upgrade.
    Router &ws(std::string pattern, WsHandler handler, std::function<bool(const Request &)> guard) {
        auto [full, middleware] = scoped(std::move(pattern));
        WsRoute route;
        route.handler = std::move(handler);
        route.guard = std::move(guard);
        route.middleware = std::move(middleware);
        split_pattern(std::move(full), route);
        (route.templated ? m_ws_templated : m_ws_exact).push_back(std::move(route));
        return *this;
    }

    // Local ws route with a regular-expression path. It is looked up after the
    // ws proxy stage, matching the Asio tree's local exact -> proxy -> regex
    // order.
    Router &ws_regex(std::string pattern, WsHandler handler, std::function<bool(const Request &)> guard = {}) {
        auto [full, middleware] = scoped(std::move(pattern));
        try {
            WsRegexRoute route;
            route.pattern = std::move(full);
            route.regex = std::regex(route.pattern);
            route.handler = std::move(handler);
            route.guard = std::move(guard);
            route.middleware = std::move(middleware);
            m_ws_regex.push_back(std::move(route));
        } catch (const std::regex_error &) {
            SIMPLE_HTTP_ERROR_LOG("invalid ws regex [{}]", full);
        }
        return *this;
    }

    // Byte-transparent WebSocket reverse proxy; group prefix/middleware apply.
    Router &ws_proxy(std::string path, WsProxyTarget target) {
        m_ws_proxy_registered = true;
        auto [full, middleware] = scoped(std::move(path));
        m_ws_proxy_exact.emplace(std::move(full), WsProxyRoute{std::move(target), std::move(middleware)});
        return *this;
    }

    Router &ws_proxy_regex(std::string pattern, WsProxyTarget target) {
        m_ws_proxy_registered = true;
        auto [full, middleware] = scoped(std::move(pattern));
        try {
            m_ws_proxy_regex.emplace_back(std::regex(full), WsProxyRoute{std::move(target), std::move(middleware)});
        } catch (const std::regex_error &) {
            SIMPLE_HTTP_ERROR_LOG("invalid ws proxy regex [{}]", full);
        }
        return *this;
    }

    // Nginx order: local ws exact -> ws proxy (exact, then regex) -> local ws
    // template/regex. Sessions call this once per upgrade.
    [[nodiscard]] WsUpgradePlan ws_upgrade_plan(std::string_view path) const { return ws_upgrade_plan(path, nullptr); }

    // Also fills `params` for middleware and the handler.
    [[nodiscard]] WsUpgradePlan ws_upgrade_plan(std::string_view path,
                                                std::vector<std::pair<std::string, std::string>> *params) const {
        WsUpgradePlan plan;
        std::vector<std::string> parts;
        split(path, parts);
        if (params != nullptr) {
            params->clear();
        }
        for (const auto &route : m_ws_exact) {
            if (route.segments == parts) {
                plan.kind = WsUpgradeKind::Local;
                plan.middleware = route.middleware;
                return plan;
            }
        }
        if (auto proxy = find_ws_proxy(path)) {
            plan.kind = WsUpgradeKind::Proxy;
            plan.proxy = std::move(proxy->target);
            plan.middleware = std::move(proxy->middleware);
            return plan;
        }
        std::vector<std::pair<std::string, std::string>> local_params;
        auto &matched = params != nullptr ? *params : local_params;
        for (const auto &route : m_ws_templated) {
            if (match_route(route, parts, matched)) {
                plan.kind = WsUpgradeKind::Local;
                plan.middleware = route.middleware;
                return plan;
            }
        }
        for (const auto &route : m_ws_regex) {
            if (std::regex_match(path.begin(), path.end(), route.regex)) {
                plan.kind = WsUpgradeKind::Local;
                plan.middleware = route.middleware;
                return plan;
            }
        }
        if (params != nullptr) {
            params->clear();
        }
        return plan;
    }

    [[nodiscard]] bool ws_proxy_ready() const noexcept { return m_ws_proxy_registered; }

    // Whether the WebSocket route matching `req.path()` accepts this upgrade.
    [[nodiscard]] bool ws_allowed(Request &req) const {
        req.clear_params();
        if (const WsRoute *route = find_ws(req.path(), req.params_mutable())) {
            return route->guard ? route->guard(req) : ws_default_origin_allowed(req);
        }
        if (const WsRegexRoute *route = find_ws_regex(req.path())) {
            return route->guard ? route->guard(req) : ws_default_origin_allowed(req);
        }
        return true;
    }

    // Run global/route middleware before the handshake; middleware may reply.
    using WsUpgradeTerminal = std::function<capy::task<bool>(const WsUpgradePlan &)>;

    capy::task<bool> run_ws_upgrade(Request &req, Response &res, WsUpgradeTerminal terminal) {
        bool handled = false;
        bool routed = false;
        bool terminal_ran = false;
        std::optional<WsUpgradePlan> plan;

        Next final = [&]() -> capy::task<void> {
            if (res.started() || terminal_ran || !plan.has_value()) {
                co_return;
            }
            terminal_ran = true;
            handled = co_await terminal(*plan);
        };

        Next route_stage = [&]() -> capy::task<void> {
            if (res.started() || routed) {
                co_return;
            }
            routed = true;
            req.clear_params();
            plan.emplace(ws_upgrade_plan(req.path(), &req.params_mutable()));
            if (plan->kind == WsUpgradeKind::None) {
                res.status(status::not_found).content_type("text/plain; charset=utf-8");
                co_await res.send("not found\n");
                co_return;
            }
            co_await run_ws_middleware(plan->middleware, 0, req, res, final);
        };

        co_await run_ws_middleware(m_middleware, 0, req, res, route_stage);
        if (!handled && !res.started()) {
            res.clear_bad_status();
            res.status(status::internal_server_error).content_type("text/plain; charset=utf-8");
            co_await res.send("websocket upgrade not handled\n");
        }
        co_return handled;
    }

    void use(Middleware mw) { m_middleware.push_back(std::move(mw)); }

    // Serves files under `root` at URL paths under `prefix`. Lookup happens
    // after exact/template routing and before the 404.
    Router &static_files(std::string prefix, std::filesystem::path root, std::size_t max_bytes = 64 * 1024 * 1024) {
        PathError error = PathError::None;
        auto key = decode_and_normalize(prefix.empty() ? "/" : prefix, error);
        if (!key.has_value()) {
            return *this;
        }
        m_static = StaticMount{std::move(*key), std::move(root), max_bytes};
        return *this;
    }

    [[nodiscard]] bool ws_matches(std::string_view path) const {
        return ws_upgrade_plan(path).kind != WsUpgradeKind::None;
    }

    capy::task<void> dispatch_ws(Request &req, WebSocket &ws) {
        req.clear_params();
        if (const WsRoute *route = find_ws(req.path(), req.params_mutable())) {
            if (route->handler) {
                co_await route->handler(req, ws);
            }
            co_return;
        }
        if (const WsRegexRoute *route = find_ws_regex(req.path())) {
            if (route->handler) {
                co_await route->handler(req, ws);
            }
        }
    }

    // Middleware runs before route selection so path rewrites (clean_path,
    // strip_prefix) affect the match, and CORS preflight can short-circuit
    // before 404/405.
    void set_request_counter(std::atomic<std::size_t> *counter) noexcept { m_request_counter = counter; }

    capy::task<void> dispatch(Request &req, Response &res) {
        const CounterGuard guard{m_request_counter};
        req.clear_params();
        co_await run_chain(0, req, res);
        if (!res.started()) {
            res.status(status::internal_server_error);
            co_await res.send("handler produced no response\n");
        }
    }

  private:
    struct Pattern {
        std::vector<std::string> segments;
        std::vector<std::string> names; // empty entry = literal segment
        bool templated = false;
    };

    struct Route : Pattern {
        Method method = Method::Unknown;
        Handler handler;
        std::vector<Middleware> middleware;
    };

    struct Scope {
        std::string prefix;
        std::vector<Middleware> middleware;
    };

    struct WsRoute : Pattern {
        WsHandler handler;
        std::function<bool(const Request &)> guard;
        std::vector<Middleware> middleware;
    };

    struct WsRegexRoute {
        std::string pattern;
        std::regex regex;
        WsHandler handler;
        std::function<bool(const Request &)> guard;
        std::vector<Middleware> middleware;
    };

    struct WsProxyRoute {
        WsProxyTarget target;
        std::vector<Middleware> middleware;
    };

    struct RegexRoute {
        Method method = Method::Unknown;
        std::string pattern;
        std::regex regex;
        Handler handler;
        std::vector<Middleware> middleware;
    };

    struct HostRoute {
        std::string pattern;
        std::shared_ptr<Router> router;
    };

    Router &add_scoped(Method method, std::string pattern, Handler handler, std::vector<Middleware> middleware) {
        Route route;
        route.method = method;
        route.handler = std::move(handler);
        route.middleware = std::move(middleware);
        split_pattern(pattern, route);
        (route.templated ? m_templated : m_exact).push_back(std::move(route));
        return *this;
    }

    // The scoped path and every enclosing group's middleware (outer first).
    std::pair<std::string, std::vector<Middleware>> scoped(std::string path) const {
        std::vector<Middleware> middleware;
        std::string full;
        for (const auto &scope : m_scopes) {
            middleware.insert(middleware.end(), scope.middleware.begin(), scope.middleware.end());
            full += scope.prefix;
        }
        if (full.empty()) {
            full = std::move(path);
        } else if (!path.empty()) {
            if (path.front() == '/') {
                if (full.back() == '/') {
                    full.append(path.substr(1));
                } else {
                    full += path;
                }
            } else {
                full.push_back('/');
                full += path;
            }
        }
        if (full.empty()) {
            full = "/";
        }
        return {std::move(full), std::move(middleware)};
    }

    static void split_pattern(const std::string &pattern, Pattern &route) {
        split(pattern, route.segments);
        for (const auto &segment : route.segments) {
            if (segment.size() >= 2 && segment.front() == '{' && segment.back() == '}') {
                route.names.push_back(segment.substr(1, segment.size() - 2));
                route.templated = true;
            } else {
                route.names.emplace_back();
            }
        }
    }

    static void split(std::string_view path, std::vector<std::string> &out) {
        out.clear();
        if (path == "/") {
            return;
        }
        std::size_t pos = 0;
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        while (pos <= path.size()) {
            const std::size_t slash = path.find('/', pos);
            out.emplace_back(path.substr(pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos));
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
    }

    static bool method_matches(Method route, Method request) {
        return route == request || (request == Method::Head && route == Method::Get);
    }

    const Route *find_route(std::string_view path, Method method,
                            std::vector<std::pair<std::string, std::string>> &params) const {
        std::vector<std::string> parts;
        split(path, parts);
        if (const Route *route = find_in(m_exact, parts, method, params); route != nullptr) {
            return route;
        }
        return find_in(m_templated, parts, method, params);
    }

    static const Route *find_in(const std::vector<Route> &routes, const std::vector<std::string> &parts, Method method,
                                std::vector<std::pair<std::string, std::string>> &params) {
        // An explicit method always wins over the GET fallback used for HEAD.
        for (const auto &route : routes) {
            if (route.method == method && match_route(route, parts, params)) {
                return &route;
            }
        }
        if (method != Method::Head) {
            return nullptr;
        }
        for (const auto &route : routes) {
            if (route.method == Method::Get && match_route(route, parts, params)) {
                return &route;
            }
        }
        return nullptr;
    }

    static bool match_route(const Pattern &route, const std::vector<std::string> &parts,
                            std::vector<std::pair<std::string, std::string>> &params) {
        params.clear();
        const std::size_t count = route.segments.size();
        const bool wildcard = count != 0 && !route.names.back().empty() && route.names.back().front() == '*';
        if ((!wildcard && count != parts.size()) || (wildcard && parts.size() + 1 < count)) {
            return false;
        }
        for (std::size_t i = 0; i < count; ++i) {
            const std::string &name = route.names[i];
            if (!name.empty() && name.front() == '*') {
                std::string rest;
                for (std::size_t j = i; j < parts.size(); ++j) {
                    if (j != i) {
                        rest.push_back('/');
                    }
                    rest += parts[j];
                }
                params.emplace_back(name.substr(1), std::move(rest));
                return true;
            }
            if (name.empty()) {
                if (route.segments[i] != parts[i]) {
                    return false;
                }
            } else {
                // `{param}` must name a non-empty segment; an empty one falls
                // through to a `{*rest}` sibling (or no match).
                if (parts[i].empty()) {
                    return false;
                }
                params.emplace_back(name, parts[i]);
            }
        }
        return true;
    }

    bool serves_route(Method method, std::string_view path) const {
        std::vector<std::string> parts;
        std::vector<std::pair<std::string, std::string>> params;
        split(path, parts);
        for (const auto &route : m_exact) {
            if (method_matches(route.method, method) && match_route(route, parts, params)) {
                return true;
            }
        }
        for (const auto &route : m_templated) {
            if (method_matches(route.method, method) && match_route(route, parts, params)) {
                return true;
            }
        }
        for (const auto &route : m_regex) {
            if (method_matches(route.method, method) && std::regex_match(path.begin(), path.end(), route.regex)) {
                return true;
            }
        }
        return false;
    }

    bool path_matches(std::string_view path) const {
        std::vector<std::string> parts;
        std::vector<std::pair<std::string, std::string>> params;
        split(path, parts);
        for (const auto &route : m_exact) {
            if (route.segments == parts) {
                return true;
            }
        }
        for (const auto &route : m_templated) {
            if (match_route(route, parts, params)) {
                return true;
            }
        }
        for (const auto &route : m_regex) {
            if (std::regex_match(path.begin(), path.end(), route.regex)) {
                return true;
            }
        }
        return false;
    }

    std::string allowed(std::string_view path) const {
        std::vector<std::string> parts;
        std::vector<std::pair<std::string, std::string>> params;
        std::vector<Method> methods;
        split(path, parts);
        auto add_method = [&methods](Method method) {
            for (const Method existing : methods) {
                if (existing == method) {
                    return;
                }
            }
            methods.push_back(method);
        };
        for (const auto &route : m_exact) {
            if (route.segments == parts) {
                add_method(route.method);
            }
        }
        for (const auto &route : m_templated) {
            if (match_route(route, parts, params)) {
                add_method(route.method);
            }
        }
        for (const auto &route : m_regex) {
            if (std::regex_match(path.begin(), path.end(), route.regex)) {
                add_method(route.method);
            }
        }

        std::string out;
        auto append = [&out](std::string_view token) {
            if (!out.empty()) {
                out.append(", ");
            }
            out.append(token);
        };
        auto token = [](Method method) -> std::string_view {
            switch (method) {
            case Method::Get:
                return "GET";
            case Method::Head:
                return "HEAD";
            case Method::Post:
                return "POST";
            case Method::Put:
                return "PUT";
            case Method::Delete:
                return "DELETE";
            case Method::Options:
                return "OPTIONS";
            case Method::Patch:
                return "PATCH";
            case Method::Trace:
                return "TRACE";
            case Method::Connect:
                return "CONNECT";
            default:
                return {};
            }
        };
        bool has_get = false;
        bool has_head = false;
        bool has_options = false;
        for (const Method method : methods) {
            const std::string_view name = token(method);
            if (!name.empty()) {
                append(name);
            }
            has_get = has_get || method == Method::Get;
            has_head = has_head || method == Method::Head;
            has_options = has_options || method == Method::Options;
        }
        if (has_get && !has_head) {
            append("HEAD");
        }
        if (!has_options) {
            append("OPTIONS");
        }
        return out;
    }

    capy::task<void> dispatch_route(Request &req, Response &res) {
        req.clear_params();

        // A host route owns the request once its Host matches: the parent's
        // remaining stages (including its fallback) do not run.
        if (Router *sub = find_host_router(req)) {
            // Run the child's own middleware chain, not just its routes: a
            // host-scoped `use()` is how a virtual host installs auth/limits.
            co_await sub->run_chain(0, req, res);
            co_return;
        }

        const Route *route = find_route(req.path(), req.method(), req.params_mutable());
        if (route != nullptr) {
            if (route->handler) {
                co_await run_route_chain(route->middleware, 0, req, res, route->handler);
            }
            co_return;
        }
        // A failed template match may have appended some of its captures before
        // a later segment failed. They belong to a route that did not match;
        // regex/static/fallback handlers must not see them.
        req.clear_params();
        for (const auto &regex_route : m_regex) {
            if (method_matches(regex_route.method, req.method()) &&
                std::regex_match(req.path().begin(), req.path().end(), regex_route.regex)) {
                if (regex_route.handler) {
                    co_await run_route_chain(regex_route.middleware, 0, req, res, regex_route.handler);
                }
                co_return;
            }
        }
        if (const HttpProxyRoute *proxy = find_http_proxy(req.path()); proxy != nullptr) {
            if (m_proxy_runner != nullptr) {
                const auto runner = m_proxy_runner;
                Handler handler = [runner, proxy](Request &request, Response &response) -> capy::task<void> {
                    co_await runner(request, response, proxy->target);
                };
                co_await run_route_chain(proxy->middleware, 0, req, res, handler);
                co_return;
            }
        }
        if (path_matches(req.path())) {
            const std::string allow = allowed(req.path());
            res.header("allow", allow);
            if (req.method() == Method::Options) {
                res.status(status::no_content);
                co_await res.send({});
            } else {
                res.status(status::method_not_allowed);
                res.content_type("text/plain; charset=utf-8");
                co_await res.send("method not allowed\n");
            }
            co_return;
        }
        if (co_await serve_static(req, res)) {
            co_return;
        }
        if (m_fallback) {
            co_await m_fallback(req, res);
            co_return;
        }
        res.status(status::not_found);
        co_await res.send("not found\n");
    }

    Router *find_host_router(const Request &req) {
        const auto host = req.header("host");
        if (!host) {
            return nullptr;
        }
        for (const auto &route : m_hosts) {
            if (route.router && match_host(route.pattern, *host)) {
                return route.router.get();
            }
        }
        return nullptr;
    }

    // Case-insensitive host match with an optional port and a leading "*."
    // subdomain wildcard. A request host that carries a port only matches a
    // pattern that names one, which keeps "api.example.com" and
    // "api.example.com:8080" distinct (the Go reference's precedence).
    static bool match_host(std::string_view pattern, std::string_view host) {
        while (!host.empty() && host.back() == '.') {
            host.remove_suffix(1);
        }
        const auto host_port = host.find(':');
        const bool host_has_port =
            host_port != std::string_view::npos && host.find(':', host_port + 1) == std::string_view::npos;
        const auto pattern_port = pattern.find(':');
        const bool pattern_has_port =
            pattern_port != std::string_view::npos && pattern.find(':', pattern_port + 1) == std::string_view::npos;
        if (host_has_port != pattern_has_port) {
            return false;
        }
        if (!pattern.empty() && pattern.front() == '*' && pattern.size() > 2 && pattern[1] == '.') {
            const std::string_view suffix = pattern.substr(1); // ".example.com"
            if (host.size() <= suffix.size()) {
                return false;
            }
            return iequals_ci(host.substr(host.size() - suffix.size()), suffix);
        }
        return iequals_ci(pattern, host);
    }

    capy::task<bool> serve_static(Request &req, Response &res) {
        if (!m_static.has_value()) {
            co_return false;
        }
        if (req.method() != Method::Get && req.method() != Method::Head) {
            co_return false;
        }
        PathError error = PathError::None;
        auto normalized = decode_and_normalize(req.path(), error);
        if (!normalized.has_value() || !under_prefix(*normalized, m_static->prefix)) {
            co_return false;
        }
        std::string relative = normalized->substr(m_static->prefix.size());
        if (relative.empty() || relative == "/") {
            relative = "/index.html";
        }
        std::error_code ec;
        const auto root = std::filesystem::weakly_canonical(m_static->root, ec);
        if (ec) {
            co_return false;
        }
        std::string_view relative_key = relative;
        if (!relative_key.empty() && relative_key.front() == '/') {
            relative_key.remove_prefix(1);
        }
        auto file = std::filesystem::weakly_canonical(root / relative_key, ec);
        if (ec) {
            co_return false;
        }
        const auto root_text = root.string();
        auto file_text = file.string();
        // A bare string prefix lets a symlink escape into a sibling whose path
        // merely starts with the root's text ("/srv/www" vs "/srv/www2"). Require
        // a path-component boundary (or an already-separated root).
        const auto is_under_root = [&root_text](const std::string &text) {
            const auto separator = std::filesystem::path::preferred_separator;
            return text == root_text ||
                   (text.size() > root_text.size() && text.compare(0, root_text.size(), root_text) == 0 &&
                    ((!root_text.empty() && root_text.back() == separator) || text[root_text.size()] == separator));
        };
        if (!is_under_root(file_text)) {
            co_return false;
        }

        struct stat original{};
        if (::stat(file_text.c_str(), &original) != 0 || !S_ISREG(original.st_mode)) {
            // SPA fallback: an extensionless path that names no file serves
            // index.html (the Go reference's staticHandler rule).
            const std::filesystem::path base = std::filesystem::path(relative).filename();
            if (base.string().find('.') != std::string::npos) {
                co_return false;
            }
            file = std::filesystem::weakly_canonical(root / "index.html", ec);
            if (ec) {
                co_return false;
            }
            file_text = file.string();
            if (!is_under_root(file_text) || ::stat(file_text.c_str(), &original) != 0 || !S_ISREG(original.st_mode)) {
                co_return false;
            }
        }

        const std::string content_type{mime::by_extension(file_text)};
        const bool index = std::filesystem::path(file_text).filename() == "index.html";

        // Precompressed siblings are served with the original type.
        auto accept = req.header(field::accept_encoding);
        bool encoding_chosen = false;
        if (accept) {
            const auto try_sibling = [&](std::string_view suffix, std::string_view coding) {
                std::string sibling_text = file_text;
                sibling_text.append(suffix);
                std::error_code sibling_ec;
                const auto sibling = std::filesystem::weakly_canonical(sibling_text, sibling_ec);
                if (sibling_ec || !is_under_root(sibling.string())) {
                    return false;
                }
                sibling_text = sibling.string();
                struct stat st{};
                if (::stat(sibling_text.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                    file_text = std::move(sibling_text);
                    original = st;
                    res.header(std::string{field::content_encoding}, std::string{coding});
                    encoding_chosen = true;
                    return true;
                }
                return false;
            };
            if (value_has_token(*accept, "br")) {
                (void)try_sibling(".br", "br");
            }
            if (!encoding_chosen && (value_has_token(*accept, "gzip") || value_has_token(*accept, "x-gzip"))) {
                (void)try_sibling(".gz", "gzip");
            }
        }
        (void)encoding_chosen;

        const auto size = static_cast<std::uint64_t>(original.st_size);
        if (size > m_static->max_bytes) {
            co_return false;
        }

        char etag_buf[96];
        const auto nanos = static_cast<long long>(original.st_mtim.tv_sec) * 1000000000LL + original.st_mtim.tv_nsec;
        std::snprintf(etag_buf, sizeof(etag_buf), "W/\"%llx-%llx\"", static_cast<unsigned long long>(nanos),
                      static_cast<unsigned long long>(size));
        const std::string etag{etag_buf};
        const auto modified = static_cast<std::int64_t>(original.st_mtime);

        res.header(std::string{field::content_type}, content_type);
        res.header(std::string{field::vary}, "Accept-Encoding");
        res.header(std::string{field::accept_ranges}, "bytes");
        res.header(std::string{field::cache_control}, index ? "no-cache" : "max-age=86400, public");
        res.header(std::string{field::last_modified}, http_date(modified));
        res.header(std::string{field::etag}, etag);

        bool not_modified = false;
        if (const auto inm = req.header(field::if_none_match); inm) {
            not_modified = etag_matches(*inm, etag);
        } else if (const auto ims = req.header(field::if_modified_since); ims) {
            const auto since = parse_http_date(*ims);
            not_modified = since.has_value() && modified <= *since;
        }
        if (not_modified) {
            // Go's writeNotModified drops the representation metadata on a 304;
            // in particular Last-Modified is omitted when an ETag is present.
            res.remove_header(field::content_type);
            res.remove_header(field::last_modified);
            res.status(status::not_modified);
            co_await res.send({});
            co_return true;
        }

        std::uint64_t first = 0;
        std::uint64_t last = size == 0 ? 0 : size - 1;
        int code = status::ok;
        if (const auto range_header = req.header(field::range); range_header) {
            // RFC 9110 §13.1.5: a mismatched If-Range makes Range ignored. The
            // static ETag is weak, so only a matching date can enable a range.
            bool range_allowed = true;
            if (const auto if_range = req.header(field::if_range); if_range) {
                const auto date = parse_http_date(*if_range);
                range_allowed = date.has_value() && modified <= *date;
            }
            if (range_allowed) {
                bool unsatisfiable = false;
                auto range = parse_range(*range_header, size, unsatisfiable);
                if (unsatisfiable) {
                    res.header(std::string{field::content_range}, "bytes */" + std::to_string(size));
                    res.status(status::range_not_satisfiable);
                    co_await res.send({});
                    co_return true;
                }
                if (range) {
                    first = range->first;
                    last = range->last;
                    code = status::partial_content;
                    res.header(std::string{field::content_range}, "bytes " + std::to_string(first) + "-" +
                                                                      std::to_string(last) + "/" +
                                                                      std::to_string(size));
                }
            }
        }

        std::ifstream input(file_text, std::ios::binary);
        if (!input) {
            co_return false;
        }
        std::string body((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (code == status::partial_content) {
            if (first >= body.size()) {
                body.clear();
            } else {
                body = body.substr(static_cast<std::size_t>(first), static_cast<std::size_t>(last - first + 1));
            }
        }
        res.status(code);
        co_await res.send(std::move(body));
        co_return true;
    }

    struct CounterGuard {
        std::atomic<std::size_t> *counter;
        explicit CounterGuard(std::atomic<std::size_t> *value) noexcept : counter(value) {
            if (counter != nullptr) {
                counter->fetch_add(1, std::memory_order_relaxed);
            }
        }
        ~CounterGuard() {
            if (counter != nullptr) {
                counter->fetch_sub(1, std::memory_order_relaxed);
            }
        }
        CounterGuard(const CounterGuard &) = delete;
        CounterGuard &operator=(const CounterGuard &) = delete;
    };

    static capy::task<void> run_route_chain(const std::vector<Middleware> &middleware, std::size_t index, Request &req,
                                            Response &res, const Handler &handler) {
        if (index >= middleware.size()) {
            co_await handler(req, res);
            co_return;
        }
        Next next = [&middleware, index, &req, &res, &handler]() -> capy::task<void> {
            co_await run_route_chain(middleware, index + 1, req, res, handler);
        };
        co_await middleware[index](req, res, std::move(next));
    }

    static capy::task<void> run_ws_middleware(const std::vector<Middleware> &middleware, std::size_t index,
                                              Request &req, Response &res, Next terminal) {
        if (index >= middleware.size()) {
            co_await terminal();
            co_return;
        }
        Next next = [&middleware, index, &req, &res, terminal]() -> capy::task<void> {
            co_await run_ws_middleware(middleware, index + 1, req, res, terminal);
        };
        co_await middleware[index](req, res, std::move(next));
    }

    capy::task<void> run_chain(std::size_t index, Request &req, Response &res) {
        if (index >= m_middleware.size()) {
            co_await dispatch_route(req, res);
            co_return;
        }
        Next next = [this, index, &req, &res]() -> capy::task<void> { co_await run_chain(index + 1, req, res); };
        co_await m_middleware[index](req, res, std::move(next));
    }

    const WsRoute *find_ws(std::string_view path, std::vector<std::pair<std::string, std::string>> &params) const {
        std::vector<std::string> parts;
        split(path, parts);
        for (const auto &route : m_ws_exact) {
            if (route.segments == parts) {
                return &route;
            }
        }
        for (const auto &route : m_ws_templated) {
            if (match_route(route, parts, params)) {
                return &route;
            }
        }
        return nullptr;
    }

    const WsRegexRoute *find_ws_regex(std::string_view path) const {
        for (const auto &route : m_ws_regex) {
            if (std::regex_match(path.begin(), path.end(), route.regex)) {
                return &route;
            }
        }
        return nullptr;
    }

    // $0 = whole match, $1..$9 = capture groups, $$ = a literal '$'.
    static std::string expand_rewrite(const std::string &tmpl, const std::smatch &match) {
        std::string out;
        out.reserve(tmpl.size());
        for (std::size_t i = 0; i < tmpl.size(); ++i) {
            if (tmpl[i] != '$') {
                out.push_back(tmpl[i]);
                continue;
            }
            if (i + 1 >= tmpl.size()) {
                out.push_back('$');
                break;
            }
            const char c = tmpl[i + 1];
            if (c == '$') {
                out.push_back('$');
                ++i;
            } else if (c >= '0' && c <= '9') {
                const std::size_t idx = static_cast<std::size_t>(c - '0');
                if (idx < match.size() && match[idx].matched) {
                    out.append(match[idx].str());
                }
                ++i;
            } else {
                out.push_back('$');
            }
        }
        return out;
    }

    std::optional<WsProxyRoute> find_ws_proxy(std::string_view path) const {
        if (const auto it = m_ws_proxy_exact.find(std::string{path}); it != m_ws_proxy_exact.end()) {
            return it->second;
        }
        const std::string subject{path};
        for (const auto &[regex, route] : m_ws_proxy_regex) {
            std::smatch match;
            if (!std::regex_match(subject, match, regex)) {
                continue;
            }
            WsProxyRoute out = route;
            if (!out.target.rewrite_path.empty()) {
                out.target.rewrite_path = expand_rewrite(route.target.rewrite_path, match);
            }
            return out;
        }
        return std::nullopt;
    }

    struct StaticMount {
        std::string prefix;
        std::filesystem::path root;
        std::size_t max_bytes = 64 * 1024 * 1024;
    };

    std::optional<StaticMount> m_static;
    using HttpProxyRunner = capy::task<void> (*)(Request &, Response &, const HttpProxyTarget &);
    struct HttpProxyRoute {
        HttpProxyTarget target;
        std::vector<Middleware> middleware;
    };
    std::unordered_map<std::string, HttpProxyRoute> m_proxy_exact;
    std::vector<std::pair<std::regex, HttpProxyRoute>> m_proxy_regex;
    HttpProxyRunner m_proxy_runner{nullptr};

    const HttpProxyRoute *find_http_proxy(std::string_view path) const {
        if (const auto it = m_proxy_exact.find(std::string{path}); it != m_proxy_exact.end()) {
            return &it->second;
        }
        for (const auto &[regex, route] : m_proxy_regex) {
            if (std::regex_match(path.begin(), path.end(), regex)) {
                return &route;
            }
        }
        return nullptr;
    }

    std::vector<Route> m_exact;
    std::vector<Route> m_templated;
    std::vector<RegexRoute> m_regex;
    std::vector<WsRoute> m_ws_exact;
    std::vector<WsRoute> m_ws_templated;
    std::vector<WsRegexRoute> m_ws_regex;
    std::unordered_map<std::string, WsProxyRoute> m_ws_proxy_exact;
    std::vector<std::pair<std::regex, WsProxyRoute>> m_ws_proxy_regex;
    bool m_ws_proxy_registered{false};
    std::vector<HostRoute> m_hosts;
    std::vector<Middleware> m_middleware;
    std::vector<Scope> m_scopes;
    Handler m_fallback;
    std::shared_ptr<openapi::OpenApiSpec> m_openapi{std::make_shared<openapi::OpenApiSpec>()};
    std::shared_ptr<AppStateRegistry> m_app_state{std::make_shared<AppStateRegistry>()};
    std::atomic<std::size_t> *m_request_counter = nullptr;
};

} // namespace simple_http
