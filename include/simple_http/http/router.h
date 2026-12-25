#pragma once

// Coroutine-native router: exact paths first, then `{name}` / `{*rest}`
// templates. Handlers and middleware are coroutines.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/mime.h"
#include "simple_http/core/observer.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_path.h"
#include "simple_http/detail/observer_runtime.h"
#include "simple_http/encoding/accept_encoding.h"
#include "simple_http/http/app_state.h"
#include "simple_http/http/conditional.h"
#include "simple_http/http/file_response.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/openapi/openapi_doc.h"

namespace simple_http {

using Handler = std::function<capy::task<void>(Request &, Response &)>;
using Next = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

namespace detail {

// RFC 9110 §5.3: repeated field lines (HTTP/2 may split a list field) combine
// in order into one comma-separated value.
inline std::optional<std::string> combined_header_value(const Headers &headers, std::string_view name) {
    bool any = false;
    std::string out;
    headers.for_each(name, [&](std::string_view part) {
        if (any) {
            out.append(", ");
        }
        out.append(part);
        any = true;
    });
    if (!any) {
        return std::nullopt;
    }
    return out;
}

} // namespace detail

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
    // and before the HTTP proxy/static stages. std::regex_match, so the
    // expression must describe the whole path ("/api/.*"). An invalid pattern
    // throws std::runtime_error at registration so a bad route fails at startup
    // instead of silently disappearing.
    Router &route_regex(Method method, std::string pattern, Handler handler) {
        return route_regex(std::vector<Method>{method}, std::move(pattern), {}, std::move(handler));
    }

    Router &route_regex(Method method, std::string pattern, std::vector<Middleware> middleware, Handler handler) {
        return route_regex(std::vector<Method>{method}, std::move(pattern), std::move(middleware), std::move(handler));
    }

    // Braced method lists need an initializer_list candidate, or a single-element
    // list would instead initialise the scalar Method overload (see route()).
    Router &route_regex(std::initializer_list<Method> methods, std::string pattern, Handler handler) {
        return route_regex(std::vector<Method>(methods), std::move(pattern), {}, std::move(handler));
    }

    Router &route_regex(std::initializer_list<Method> methods, std::string pattern, std::vector<Middleware> middleware,
                        Handler handler) {
        return route_regex(std::vector<Method>(methods), std::move(pattern), std::move(middleware), std::move(handler));
    }

    Router &route_regex(const std::vector<Method> &methods, std::string pattern, Handler handler) {
        return route_regex(methods, std::move(pattern), {}, std::move(handler));
    }

    Router &route_regex(const std::vector<Method> &methods, std::string pattern, std::vector<Middleware> middleware,
                        Handler handler) {
        auto [full, inherited] = scoped(std::move(pattern));
        inherited.insert(inherited.end(), std::make_move_iterator(middleware.begin()),
                         std::make_move_iterator(middleware.end()));

        RegexRoute route;
        route.pattern = full;
        route.methods.assign(methods.begin(), methods.end());
        try {
            route.regex = std::regex(full);
        } catch (const std::regex_error &error) {
            throw std::runtime_error("simple_http: invalid route regex [" + full + "]: " + error.what());
        }
        route.handler = std::move(handler);
        route.middleware = std::move(inherited);
        m_regex.push_back(std::move(route));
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
        // Routes are frozen once the server starts; render once on the first
        // request and serve the same bytes to every worker thereafter.
        auto document = std::make_shared<std::string>();
        auto rendered = std::make_shared<std::once_flag>();
        add(Method::Get, std::move(path), [spec, document, rendered](Request &, Response &res) -> capy::task<void> {
            std::call_once(*rendered, [&] { *document = spec->render_json(); });
            res.status(status::ok).content_type(mime::app_json);
            co_await res.send(*document);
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
    // router answers with net/http's implicit 404 ("404 page not found\n").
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

    void use(Middleware mw) { m_middleware.push_back(std::move(mw)); }

    // Serves files under `root` at URL paths under `prefix`. Lookup happens
    // after exact/template routing and before the 404.
    Router &static_files(std::string prefix, std::filesystem::path root, std::size_t max_bytes = 64 * 1024 * 1024) {
        auto [full, middleware] = scoped(std::move(prefix));
        PathError error = PathError::None;
        auto key = decode_and_normalize(full.empty() ? "/" : full, error);
        if (!key.has_value()) {
            return *this;
        }
        std::string mount_pattern = *key;
        if (mount_pattern.empty() || mount_pattern.back() != '/') {
            mount_pattern.push_back('/');
        }
        mount_pattern += "{*path}";
        StaticMount mount{*key,      std::move(mount_pattern), std::move(root), {}, {}, false,
                          max_bytes, std::move(middleware)};
        std::error_code ec;
        mount.canonical_root = std::filesystem::weakly_canonical(mount.root, ec);
        if (!ec) {
            mount.root_text = mount.canonical_root.string();
            mount.canonical_ready = true;
        }
        m_static = std::move(mount);
        return *this;
    }

    // Middleware runs before route selection so path rewrites (clean_path,
    // strip_prefix) affect the match, and CORS preflight can short-circuit
    // before 404/405.
    void set_request_counter(std::atomic<std::size_t> *counter) noexcept { m_request_counter = counter; }
    void set_server_observer(std::shared_ptr<ServerObserver> observer) { m_server_observer = std::move(observer); }

    capy::task<void> dispatch(Request &req, Response &res) {
        const CounterGuard guard{m_request_counter};
        req.set_matched_route({});
        req.clear_path_params();
        std::optional<detail::RouterObservationGuard> observation;
        std::shared_ptr<ServerObserver> effective_observer;
        if (const auto &override_observer = req.server_observer_override(); override_observer) {
            effective_observer = override_observer;
        } else {
            effective_observer = m_server_observer;
        }
        if (effective_observer && detail::start_server_observation(std::move(effective_observer), req, res)) {
            observation.emplace(req, res);
        }
        // RFC 9110 §9.3.7: asterisk-form OPTIONS addresses the server itself,
        // not a resource. Answer before routing and middleware, as Go's
        // serverHandler does, so `OPTIONS *` never turns into a 404.
        if (req.method() == Method::Options && req.path() == "*") {
            res.status(status::ok);
            co_await res.send({});
            co_return;
        }
        // Go's ServeMux matches percent-unescaped segments, and global
        // middleware runs against the same path. Canonicalize once before the
        // chain so routing, middleware and static lookup cannot disagree about
        // which resource a target names (e.g. /%73ecret.txt vs /secret.txt).
        if (!path_is_normalized(req.path())) {
            PathError path_error = PathError::None;
            auto normalized = decode_and_normalize(req.path(), path_error);
            if (!normalized.has_value()) {
                // CONNECT authority-form targets ("host:port") are not origin-form
                // paths; leave them for method routing instead of decoding.
                const bool connect_authority =
                    req.method() == Method::Connect && !req.path().empty() && req.path().front() != '/';
                if (!connect_authority) {
                    const bool too_long = path_error == PathError::TooLong;
                    res.status(too_long ? status::uri_too_long : status::bad_request).content_type("text/plain");
                    co_await res.send(too_long ? "uri too long\n" : "bad request\n");
                    co_return;
                }
            } else if (*normalized != req.path()) {
                // decode_and_normalize drops a trailing slash; routing middleware
                // (redirect_slashes) and regex patterns observe the original shape.
                if (req.path().ends_with('/') && !normalized->ends_with('/')) {
                    normalized->push_back('/');
                }
                if (*normalized != req.path()) {
                    req.set_normalized_path(std::move(*normalized));
                }
            }
        }
        if (m_middleware.empty()) {
            co_await dispatch_route(req, res);
        } else {
            co_await run_chain(0, req, res);
        }
        if (!res.started()) {
            res.clear_bad_status();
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
        std::string pattern;
        Method method = Method::Unknown;
        Handler handler;
        std::vector<Middleware> middleware;
    };

    struct Scope {
        std::string prefix;
        std::vector<Middleware> middleware;
    };

    struct RegexRoute {
        std::string pattern;
        std::vector<Method> methods;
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
        route.pattern = pattern;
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
        split_owned(pattern, route.segments);
        for (const auto &segment : route.segments) {
            if (segment.size() >= 2 && segment.front() == '{' && segment.back() == '}') {
                route.names.push_back(segment.substr(1, segment.size() - 2));
                route.templated = true;
            } else {
                route.names.emplace_back();
            }
        }
    }

    // Segments are views into `path`. Small paths stay on the stack so the
    // common route lookup does not allocate.
    struct PathParts {
        static constexpr std::size_t inline_capacity = 16;
        std::array<std::string_view, inline_capacity> small{};
        std::vector<std::string_view> large;
        std::size_t count = 0;
        bool overflowed = false;

        void clear() noexcept {
            count = 0;
            overflowed = false;
            large.clear();
        }
        void push_back(std::string_view part) {
            if (!overflowed && count < inline_capacity) {
                small[count++] = part;
                return;
            }
            if (!overflowed) {
                large.assign(small.begin(), small.begin() + static_cast<std::ptrdiff_t>(count));
                overflowed = true;
            }
            large.push_back(part);
            ++count;
        }
        [[nodiscard]] std::size_t size() const noexcept { return count; }
        [[nodiscard]] std::string_view operator[](std::size_t index) const noexcept {
            return overflowed ? large[index] : small[index];
        }
    };

    static void split(std::string_view path, PathParts &out) {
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
            out.push_back(path.substr(pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos));
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
    }

    // Registration-time variant that owns the segments.
    static void split_owned(std::string_view path, std::vector<std::string> &out) {
        PathParts parts;
        split(path, parts);
        out.reserve(parts.size());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            out.emplace_back(parts[i]);
        }
    }

    static bool segments_equal(const std::vector<std::string> &pattern, const PathParts &parts) {
        if (pattern.size() != parts.size()) {
            return false;
        }
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            if (std::string_view{pattern[i]} != parts[i]) {
                return false;
            }
        }
        return true;
    }

    static bool method_matches(Method route, Method request) {
        return route == request || (request == Method::Head && route == Method::Get);
    }

    static bool methods_match(const std::vector<Method> &methods, Method request) {
        return std::any_of(methods.begin(), methods.end(),
                           [request](Method route) { return method_matches(route, request); });
    }

    const Route *find_route(std::string_view path, Method method,
                            std::vector<std::pair<std::string, std::string>> &params) const {
        PathParts parts;
        split(path, parts);
        if (const Route *route = find_in(m_exact, parts, method, params); route != nullptr) {
            return route;
        }
        return find_in(m_templated, parts, method, params);
    }

    static const Route *find_in(const std::vector<Route> &routes, const PathParts &parts, Method method,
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

    static bool match_route(const Pattern &route, const PathParts &parts,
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
                if (std::string_view{route.segments[i]} != parts[i]) {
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
        PathParts parts;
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
            if (methods_match(route.methods, method) && std::regex_match(path.begin(), path.end(), route.regex)) {
                return true;
            }
        }
        return false;
    }

    // Returns the sorted, unique Allow tokens, or nullopt when no route matches
    // this path. Sorted like net/http's ServeMux (slices.Sorted).
    std::optional<std::vector<std::string>> allowed(std::string_view path) const {
        PathParts parts;
        std::vector<std::pair<std::string, std::string>> params;
        std::vector<Method> methods;
        split(path, parts);
        bool matched = false;
        auto add_method = [&methods](Method method) {
            for (const Method existing : methods) {
                if (existing == method) {
                    return;
                }
            }
            methods.push_back(method);
        };
        for (const auto &route : m_exact) {
            if (segments_equal(route.segments, parts)) {
                matched = true;
                add_method(route.method);
            }
        }
        for (const auto &route : m_templated) {
            if (match_route(route, parts, params)) {
                matched = true;
                add_method(route.method);
            }
        }
        for (const auto &route : m_regex) {
            if (std::regex_match(path.begin(), path.end(), route.regex)) {
                matched = true;
                for (const Method method : route.methods) {
                    add_method(method);
                }
            }
        }
        if (!matched) {
            return std::nullopt;
        }

        std::vector<std::string> tokens;
        auto add = [&tokens](std::string_view name) {
            if (!name.empty()) {
                tokens.emplace_back(name);
            }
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
            case Method::Get0RTT:
                return "GET";
            case Method::Head0RTT:
                return "HEAD";
            case Method::Unknown:
                return {};
            default:
                return {};
            }
        };
        bool has_get = false;
        bool has_head = false;
        for (const Method method : methods) {
            add(token(method));
            has_get = has_get || method == Method::Get;
            has_head = has_head || method == Method::Head;
        }
        if (has_get && !has_head) {
            add("HEAD");
        }
        std::sort(tokens.begin(), tokens.end());
        tokens.erase(std::unique(tokens.begin(), tokens.end()), tokens.end());
        return tokens;
    }

    capy::task<void> dispatch_route(Request &req, Response &res) {
        req.clear_path_params();

        // A host route owns the request once its Host matches: the parent's
        // remaining stages (including its fallback) do not run.
        if (Router *sub = find_host_router(req)) {
            // Run the child's own middleware chain, not just its routes: a
            // host-scoped `use()` is how a virtual host installs auth/limits.
            co_await sub->run_chain(0, req, res);
            co_return;
        }

        const Route *route = find_route(req.path(), req.method(), req.path_params_mutable());
        if (route != nullptr) {
            req.set_matched_route(route->pattern);
            if (route->handler) {
                if (route->middleware.empty()) {
                    co_await route->handler(req, res);
                } else {
                    co_await run_route_chain(route->middleware, 0, req, res, route->handler);
                }
            }
            co_return;
        }
        // A failed template match may have appended some of its captures before
        // a later segment failed. They belong to a route that did not match;
        // regex/static/fallback handlers must not see them.
        req.clear_path_params();
        for (const auto &regex_route : m_regex) {
            if (methods_match(regex_route.methods, req.method()) &&
                std::regex_match(req.path().begin(), req.path().end(), regex_route.regex)) {
                req.set_matched_route(regex_route.pattern);
                if (regex_route.handler) {
                    co_await run_route_chain(regex_route.middleware, 0, req, res, regex_route.handler);
                }
                co_return;
            }
        }
        std::optional<std::vector<std::string>> allow = allowed(req.path());
        const bool static_cover = static_covers(req.path());
        // An extended CONNECT is a tunnel setup, not a request for a mounted
        // resource; a route miss must stay 404 rather than inherit the static
        // mount's 405.
        const bool static_method = req.method() == Method::Get || req.method() == Method::Head || req.is_websocket();
        if (static_cover && !static_method) {
            // net/http's method-pattern file server also matches GET and HEAD,
            // so a non-GET request over the mount is a 405 with those methods
            // in Allow, not the implicit 404 the static stage alone would leave.
            if (!allow) {
                allow.emplace();
            }
            allow->emplace_back("GET");
            allow->emplace_back("HEAD");
            std::sort(allow->begin(), allow->end());
            allow->erase(std::unique(allow->begin(), allow->end()), allow->end());
        }
        if (allow) {
            // Like net/http's ServeMux: no automatic OPTIONS handler; an
            // unmatched method gets 405 + Allow (GET implies HEAD).
            std::string allow_value;
            for (const auto &method : *allow) {
                if (!allow_value.empty()) {
                    allow_value.append(", ");
                }
                allow_value.append(method);
            }
            res.header(field::allow, std::move(allow_value));
            res.status(status::method_not_allowed);
            res.content_type("text/plain; charset=utf-8");
            res.header(field::x_content_type_options, "nosniff");
            co_await res.send("Method Not Allowed\n");
            co_return;
        }
        if (co_await serve_static(req, res)) {
            co_return;
        }
        if (m_fallback) {
            co_await m_fallback(req, res);
            co_return;
        }
        // net/http's implicit 404 (http.NotFound): same body and headers.
        res.status(status::not_found);
        res.content_type("text/plain; charset=utf-8");
        res.header(field::x_content_type_options, "nosniff");
        co_await res.send("404 page not found\n");
    }

    Router *find_host_router(const Request &req) {
        if (m_hosts.empty()) {
            return nullptr;
        }
        const auto host = req.header(field::host);
        if (!host) {
            return nullptr;
        }
        const HostRoute *best = nullptr;
        bool best_wildcard = false;
        std::size_t best_len = 0;
        for (const auto &route : m_hosts) {
            if (!route.router || !match_host(route.pattern, *host)) {
                continue;
            }
            const bool wildcard = route.pattern.size() > 2 && route.pattern.front() == '*' && route.pattern[1] == '.';
            if (best == nullptr || (best_wildcard && !wildcard) ||
                (best_wildcard == wildcard && wildcard && route.pattern.size() > best_len)) {
                best = &route;
                best_wildcard = wildcard;
                best_len = route.pattern.size();
            }
        }
        return best != nullptr ? best->router.get() : nullptr;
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

    // Whether the static mount covers this path. Used only for the 405
    // decision: net/http's method-pattern file server matches the path whether
    // or not a file exists.
    [[nodiscard]] bool static_covers(std::string_view path) const {
        if (!m_static.has_value()) {
            return false;
        }
        std::string_view key = path;
        if (key.size() > 1 && key.back() == '/') {
            key.remove_suffix(1);
        }
        return under_prefix(key, m_static->prefix);
    }

    capy::task<bool> serve_static(Request &req, Response &res) {
        if (!m_static.has_value()) {
            co_return false;
        }
        if (req.method() != Method::Get && req.method() != Method::Head) {
            co_return false;
        }
        // Router::dispatch already decoded and normalized req.path(); the only
        // remaining canonicalization is the optional mount-root trailing slash.
        const std::string_view raw_path = req.path();
        std::string_view key = raw_path;
        if (key.size() > 1 && key.back() == '/') {
            key.remove_suffix(1);
        }
        if (!under_prefix(key, m_static->prefix)) {
            co_return false;
        }
        req.set_matched_route(m_static->pattern);
        const bool trailing_slash = raw_path.size() > 1 && raw_path.back() == '/';
        if (m_static->middleware.empty()) {
            const bool served = co_await serve_static_inner(req, res, key, trailing_slash);
            if (!served && !res.started()) {
                req.set_matched_route({});
            }
            co_return served;
        }
        bool served = false;
        const std::string path{key};
        Handler handler = [this, &served, &path, trailing_slash](Request &inner_req,
                                                                 Response &inner_res) -> capy::task<void> {
            served = co_await serve_static_inner(inner_req, inner_res, path, trailing_slash);
        };
        co_await run_route_chain(m_static->middleware, 0, req, res, handler);
        const bool result = served || res.started();
        if (!result) {
            req.set_matched_route({});
        }
        co_return result;
    }

    capy::task<bool> serve_static_inner(Request &req, Response &res, std::string_view normalized, bool trailing_slash) {
        std::string relative{normalized.substr(m_static->prefix.size())};
        const bool directory_request = relative.empty() || relative == "/" || trailing_slash;
        if (relative.empty() || relative == "/") {
            relative = "/index.html";
        } else if (trailing_slash) {
            relative += "/index.html";
        }
        // The canonical root is computed at registration; fall back only when
        // it could not be resolved then.
        std::filesystem::path fallback_root;
        std::string fallback_root_text;
        const std::filesystem::path *root = &m_static->canonical_root;
        const std::string *root_text = &m_static->root_text;
        if (!m_static->canonical_ready) {
            std::error_code root_ec;
            fallback_root = std::filesystem::weakly_canonical(m_static->root, root_ec);
            if (root_ec) {
                co_return false;
            }
            fallback_root_text = fallback_root.string();
            root = &fallback_root;
            root_text = &fallback_root_text;
        }
        std::string_view relative_key = relative;
        if (!relative_key.empty() && relative_key.front() == '/') {
            relative_key.remove_prefix(1);
        }
        std::error_code ec;
        auto file = std::filesystem::weakly_canonical(*root / relative_key, ec);
        if (ec) {
            co_return false;
        }
        auto file_text = file.string();
        // A bare string prefix lets a symlink escape into a sibling whose path
        // merely starts with the root's text ("/srv/www" vs "/srv/www2").
        const auto is_under_root = [root_text](std::string_view text) {
            const auto separator = std::filesystem::path::preferred_separator;
            return text == *root_text ||
                   (text.size() > root_text->size() && text.compare(0, root_text->size(), *root_text) == 0 &&
                    ((!root_text->empty() && root_text->back() == separator) || text[root_text->size()] == separator));
        };
        if (!is_under_root(file_text)) {
            co_return false;
        }

        struct stat original{};
        if (::stat(file_text.c_str(), &original) != 0 || !S_ISREG(original.st_mode)) {
            // SPA fallback: an extensionless path that names no file serves
            // index.html (the Go reference's staticHandler rule). A trailing
            // slash is a directory request appended with index.html, not a
            // literal ".html" file path.
            if (!directory_request) {
                const std::filesystem::path base = std::filesystem::path(relative).filename();
                if (base.string().find('.') != std::string::npos) {
                    co_return false;
                }
            }
            file = std::filesystem::weakly_canonical(*root / "index.html", ec);
            if (ec) {
                co_return false;
            }
            file_text = file.string();
            if (!is_under_root(file_text) || ::stat(file_text.c_str(), &original) != 0 || !S_ISREG(original.st_mode)) {
                co_return false;
            }
        }

        const std::string content_type{mime::by_extension(file_text)};

        // Precompressed siblings are served with the original type. Selection
        // is recorded but not written to the Response until the request is
        // actually served, so a later miss/416/fallback cannot inherit
        // Content-Encoding for a body that never carried that representation.
        const auto accept_values = req.headers().get_all(field::accept_encoding);
        const bool vary_accept_encoding = !accept_values.empty();
        std::string selected_encoding;
        bool refuse_identity = false;
        if (!accept_values.empty()) {
            refuse_identity = identity_q(parse_accept_encoding(accept_values)) == 0.0;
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
                    selected_encoding.assign(coding);
                    return true;
                }
                return false;
            };
            const AcceptEncoding ae = parse_accept_encoding(accept_values);
            const double br_q = coding_q(ae.br, ae);
            const double gzip_q = coding_q(ae.gzip, ae);
            // Highest q wins; ties go to brotli (negotiate_encoding's rule).
            if (br_q > 0 && br_q >= gzip_q) {
                (void)try_sibling(".br", "br");
                if (selected_encoding.empty() && gzip_q > 0) {
                    (void)try_sibling(".gz", "gzip");
                }
            } else if (gzip_q > 0) {
                (void)try_sibling(".gz", "gzip");
                if (selected_encoding.empty() && br_q > 0) {
                    (void)try_sibling(".br", "br");
                }
            }
        }
        const bool encoding_chosen = !selected_encoding.empty();
        bool has_encoded_variant = false;
        if (!encoding_chosen && !refuse_identity) {
            // Whether a compressed sibling exists decides the identity
            // response's Vary too: a shared cache must not reuse it for a
            // client that accepts gzip/br.
            const auto sibling_exists = [&](std::string_view suffix) {
                std::string sibling_text = file_text;
                sibling_text.append(suffix);
                std::error_code sibling_ec;
                const auto sibling = std::filesystem::weakly_canonical(sibling_text, sibling_ec);
                if (sibling_ec || !is_under_root(sibling.string())) {
                    return false;
                }
                struct stat st{};
                return ::stat(sibling.string().c_str(), &st) == 0 && S_ISREG(st.st_mode);
            };
            has_encoded_variant = sibling_exists(".br") || sibling_exists(".gz");
        }
        const bool should_vary = encoding_chosen || refuse_identity || has_encoded_variant;
        if (!encoding_chosen && refuse_identity) {
            if (should_vary) {
                res.header(std::string{field::vary}, "Accept-Encoding");
            }
            res.status(status::not_acceptable).content_type("text/plain; charset=utf-8");
            co_await res.send("Not Acceptable\n");
            co_return true;
        }
        const auto add_vary = [&] {
            if (should_vary) {
                res.header(std::string{field::vary}, "Accept-Encoding");
            }
        };

        const auto size = static_cast<std::uint64_t>(original.st_size);
        if (size > m_static->max_bytes) {
            co_return false;
        }

        const auto modified = static_cast<std::int64_t>(original.st_mtime);
        const int prior_status = res.status_code();
        const auto snapshot_header = [&res](std::string_view name) {
            std::vector<std::string> values;
            for (const auto value : res.headers().get_all(name)) {
                values.emplace_back(value);
            }
            return values;
        };
        const std::vector<std::string> prior_last_modified = snapshot_header(field::last_modified);
        const std::vector<std::string> prior_content_type = snapshot_header(field::content_type);
        const std::vector<std::string> prior_accept_ranges = snapshot_header(field::accept_ranges);
        const std::vector<std::string> prior_content_range = snapshot_header(field::content_range);

        // Go's ServeContent sets Last-Modified before evaluating preconditions.
        res.replace_header(field::last_modified, http_date(modified));

        // RFC 9110 §13.1.1/§13.1.4: If-Match takes precedence, and
        // If-Unmodified-Since is evaluated only when If-Match is absent. A
        // failure is 412 before any representation metadata is attached.
        bool precondition_failed = false;
        if (const auto if_match = detail::combined_header_value(req.headers(), field::if_match);
            if_match && !if_match->empty()) {
            const auto current_etag = res.headers().get(field::etag);
            precondition_failed = !etag_strong_matches(*if_match, current_etag.value_or(std::string_view{}));
        } else if (const auto ius = req.header(field::if_unmodified_since); ius && !ius->empty()) {
            const auto since = parse_http_date(*ius);
            precondition_failed = since.has_value() && modified > *since;
        }
        if (precondition_failed) {
            add_vary();
            res.remove_header(field::content_encoding);
            res.status(status::precondition_failed);
            co_await res.send({});
            co_return true;
        }

        // RFC 9110 §13.1.2/§13.1.3: If-None-Match is evaluated first, and an
        // If-Modified-Since MUST be ignored whenever it is present. Static
        // files get no generated ETag (net/http's ServeContent makes none
        // either), so beyond "*" only a validator set by an outer middleware
        // can match.
        bool not_modified = false;
        // An empty field value is treated as absent, like net/http's
        // Header.Get; only a non-empty If-None-Match suppresses If-Modified-Since.
        if (const auto inm = detail::combined_header_value(req.headers(), field::if_none_match); inm && !inm->empty()) {
            const auto current_etag = res.headers().get(field::etag);
            not_modified = etag_matches(*inm, current_etag.value_or(std::string_view{}));
        } else if (const auto ims = req.header(field::if_modified_since); ims) {
            const auto since = parse_http_date(*ims);
            not_modified = since.has_value() && modified <= *since;
        }
        if (not_modified) {
            // Go's writeNotModified: drop representation metadata, and drop
            // Last-Modified once an ETag is present (here only when an outer
            // middleware supplied one).
            add_vary();
            res.remove_header(field::content_encoding);
            if (res.headers().contains(field::etag)) {
                res.remove_header(field::last_modified);
            }
            res.status(status::not_modified);
            co_await res.send({});
            co_return true;
        }

        std::optional<ByteRange> range;
        if (const auto range_header = req.header(field::range); range_header) {
            // RFC 9110 §13.1.5: an HTTP-date validator matches only when it
            // equals Last-Modified exactly (unlike If-Unmodified-Since). An
            // entity-tag validator cannot match here; a strong ETag would have
            // to come from an outer middleware.
            bool range_allowed = true;
            if (const auto if_range = req.header(field::if_range); if_range) {
                const auto date = parse_http_date(*if_range);
                range_allowed = date.has_value() && modified == *date;
            }
            if (range_allowed) {
                bool unsatisfiable = false;
                range = parse_range(*range_header, size, unsatisfiable);
                if (unsatisfiable) {
                    add_vary();
                    res.remove_header(field::content_encoding);
                    res.header(std::string{field::content_range}, "bytes */" + std::to_string(size));
                    res.status(status::range_not_satisfiable);
                    co_await res.send({});
                    co_return true;
                }
            }
        }

        const bool had_vary = res.headers().contains(field::vary);
        if (encoding_chosen) {
            res.header(std::string{field::content_encoding}, selected_encoding);
        }
        if (should_vary) {
            add_vary();
        }

        // Open and verify the descriptor once, then stream that fd: checking a
        // path and reopening it later is a symlink TOCTOU window.
        Error send_ec{};
#if !defined(_WIN32)
        {
            const int fd = open_under_root_nofollow(*root_text, file_text);
            if (fd < 0) {
                send_ec = make_error_code(std::errc::no_such_file_or_directory);
            } else {
                send_ec = co_await async_send_file_fd(res, fd, file_text, content_type, range);
            }
        }
#else
        send_ec = co_await async_send_file(res, file_text, content_type, range);
#endif
        if (send_ec && !res.started()) {
            const auto restore_header = [&res](std::string_view name, const std::vector<std::string> &values) {
                res.remove_header(name);
                for (const auto &value : values) {
                    res.header(std::string{name}, value);
                }
            };
            restore_header(field::last_modified, prior_last_modified);
            restore_header(field::content_type, prior_content_type);
            restore_header(field::accept_ranges, prior_accept_ranges);
            restore_header(field::content_range, prior_content_range);
            if (encoding_chosen) {
                res.remove_header(field::content_encoding);
            }
            if (should_vary && !had_vary) {
                res.remove_header(field::vary);
            }
            res.status(prior_status);
            co_return false;
        }
        co_return true;
    }

    // Opens `file_text` beneath `root_text` component by component with
    // O_NOFOLLOW, so a symlink swapped in after canonicalization cannot escape
    // the root on any POSIX platform.
    static int open_under_root_nofollow(const std::string &root_text, const std::string &file_text) noexcept {
#if defined(_WIN32)
        (void)root_text;
        (void)file_text;
        return -1;
#else
        if (file_text.size() <= root_text.size() || !file_text.starts_with(root_text)) {
            return -1;
        }
        std::string_view rel{file_text};
        rel.remove_prefix(root_text.size());
        while (!rel.empty() && rel.front() == '/') {
            rel.remove_prefix(1);
        }
        if (rel.empty()) {
            return -1;
        }
        int dir = ::open(root_text.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) {
            return -1;
        }
        while (!rel.empty()) {
            const std::size_t slash = rel.find('/');
            const bool last = slash == std::string_view::npos;
            const std::string part{rel.substr(0, last ? rel.size() : slash)};
            if (part.empty() || part == "." || part == "..") {
                ::close(dir);
                return -1;
            }
            const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (last ? O_NONBLOCK : O_DIRECTORY);
            const int next = ::openat(dir, part.c_str(), flags);
            ::close(dir);
            dir = next;
            if (dir < 0) {
                return -1;
            }
            if (last) {
                struct stat info{};
                if (::fstat(dir, &info) != 0 || !S_ISREG(info.st_mode)) {
                    ::close(dir);
                    return -1;
                }
                return dir;
            }
            rel.remove_prefix(slash + 1);
        }
        ::close(dir);
        return -1;
#endif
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

    capy::task<void> run_chain(std::size_t index, Request &req, Response &res) {
        if (index >= m_middleware.size()) {
            co_await dispatch_route(req, res);
            co_return;
        }
        Next next = [this, index, &req, &res]() -> capy::task<void> { co_await run_chain(index + 1, req, res); };
        co_await m_middleware[index](req, res, std::move(next));
    }

    struct StaticMount {
        std::string prefix;
        std::string pattern;
        std::filesystem::path root;
        std::filesystem::path canonical_root;
        std::string root_text;
        bool canonical_ready = false;
        std::size_t max_bytes = 64 * 1024 * 1024;
        std::vector<Middleware> middleware;
    };

    std::shared_ptr<ServerObserver> m_server_observer;
    std::optional<StaticMount> m_static;
    std::vector<Route> m_exact;
    std::vector<Route> m_templated;
    std::vector<RegexRoute> m_regex;
    std::vector<HostRoute> m_hosts;
    std::vector<Middleware> m_middleware;
    std::vector<Scope> m_scopes;
    Handler m_fallback;
    std::shared_ptr<openapi::OpenApiSpec> m_openapi{std::make_shared<openapi::OpenApiSpec>()};
    std::shared_ptr<AppStateRegistry> m_app_state{std::make_shared<AppStateRegistry>()};
    std::atomic<std::size_t> *m_request_counter = nullptr;
};

} // namespace simple_http
