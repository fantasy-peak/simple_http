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
#include "simple_http/core/url_encoding.h"
#include "simple_http/core/url_path.h"
#include "simple_http/detail/observer_runtime.h"
#include "simple_http/encoding/accept_encoding.h"
#include "simple_http/http/app_state.h"
#include "simple_http/http/conditional.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/file_response.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/openapi/openapi_doc.h"

namespace simple_http {

using Handler = std::function<capy::task<void>(Request &, Response &)>;
using RouteGuard = std::function<bool(const Request &)>;
using Next = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

namespace detail {

template <class R> struct handler_return_traits {
    using inner = R;
    static constexpr bool is_task = false;
};

template <class T> struct handler_return_traits<capy::task<T>> {
    using inner = T;
    static constexpr bool is_task = true;
};

template <class T> struct is_json_result_type : std::false_type {};

// Whether a handler invocation result is a coroutine task whose value is one
// of the supported shapes: void, HttpError, or (with json.h) JsonResult<T>.
// Handlers are coroutine-only; sync callables are not accepted.
template <class R> struct handler_result_supported {
    using inner = typename handler_return_traits<R>::inner;
    static constexpr bool value =
        handler_return_traits<R>::is_task &&
        (std::is_void_v<inner> || std::is_same_v<inner, HttpError> || is_json_result_type<inner>::value);
};

// Invokes fn(args...) and normalizes a direct return or a capy::task<Expected>
// return to capy::task<Expected>.
template <class Expected, class Fn, class... Args> capy::task<Expected> await_handler_call(Fn &fn, Args &&...args) {
    using R = std::invoke_result_t<Fn &, Args...>;
    if constexpr (handler_return_traits<R>::is_task) {
        static_assert(std::is_same_v<typename handler_return_traits<R>::inner, Expected>,
                      "handler return type does not match the expected result type");
        co_return co_await fn(std::forward<Args>(args)...);
    } else {
        static_assert(std::is_same_v<R, Expected>, "handler return type does not match the expected result type");
        co_return fn(std::forward<Args>(args)...);
    }
}

} // namespace detail

// ADL customization point for auto-wrapped handlers: the HttpError overload is
// here, and json.h adds the JsonResult<T> overload when glaze is available.
inline capy::task<void> write_adapted_handler_result(Response &res, HttpError error) {
    if (!error.failed()) {
        co_return;
    }
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    (void)co_await render_http_error(res, std::move(error));
}

namespace detail {

template <class R> struct adapted_handler_result {
    using inner = typename handler_return_traits<R>::inner;
    static constexpr bool value =
        handler_return_traits<R>::is_task &&
        (std::is_void_v<inner> || std::is_same_v<inner, HttpError> || is_json_result_type<inner>::value);
};

template <class F, class = void> struct is_adapted_callable : std::false_type {};
template <class F>
struct is_adapted_callable<F, std::void_t<std::invoke_result_t<F &, Request &, Response &>>>
    : std::bool_constant<adapted_handler_result<std::invoke_result_t<F &, Request &, Response &>>::value> {};

template <typename Fn, typename... Args>
capy::task<void> invoke_adapted_callable(Fn &fn, Response &res, Args &&...args) {
    using R = std::invoke_result_t<Fn &, Args...>;
    using Inner = typename handler_return_traits<R>::inner;
    if constexpr (std::is_void_v<Inner>) {
        co_await fn(std::forward<Args>(args)...);
        co_return;
    } else if constexpr (std::is_same_v<Inner, HttpError>) {
        HttpError error = co_await fn(std::forward<Args>(args)...);
        co_await write_adapted_handler_result(res, std::move(error));
        co_return;
    } else if constexpr (is_json_result_type<Inner>::value) {
        Inner result = co_await fn(std::forward<Args>(args)...);
        co_await write_adapted_handler_result(res, std::move(result));
        co_return;
    } else {
        static_assert(sizeof(Fn) == 0,
                      "route handler must be a coroutine returning capy::task<void | HttpError | JsonResult<T>>");
    }
}

template <typename Fn> Handler make_adapted_handler(Fn &&fn) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    return Handler([held](Request &req, Response &res) -> capy::task<void> {
        co_await invoke_adapted_callable(*held, res, req, res);
    });
}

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

class Server;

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

    // Registration is frozen when the server starts; further mutation would
    // race with worker threads reading the route table.
    void freeze() {
        m_frozen = true;
        for (auto &route : m_hosts) {
            if (route.router) {
                route.router->freeze();
            }
        }
    }
    [[nodiscard]] bool frozen() const noexcept { return m_frozen; }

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

    // Registers every standard method on one path (gin Any).
    Router &any(std::string pattern, Handler handler) {
        return route(all_methods(), std::move(pattern), std::move(handler));
    }

    // Auto-wrapped coroutine handlers: capy::task<void | HttpError | JsonResult<T>>.
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &get(std::string pattern, F &&handler) {
        return get(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &post(std::string pattern, F &&handler) {
        return post(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &put(std::string pattern, F &&handler) {
        return put(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &del(std::string pattern, F &&handler) {
        return del(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &patch(std::string pattern, F &&handler) {
        return patch(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }
    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &any(std::string pattern, F &&handler) {
        return any(std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }

    // Introspection view of the registered routes (trie routes and regex
    // routes; static mounts and host routers are separate).
    struct RouteInfo {
        std::string pattern;
        Method method = Method::Unknown;
        std::string method_token;
        std::string name;
        bool guarded = false;
    };

    [[nodiscard]] std::vector<RouteInfo> routes() const {
        std::vector<RouteInfo> out;
        out.reserve(m_routes.size() + m_regex.size());
        for (const auto &route : m_routes) {
            RouteInfo info;
            info.pattern = route.pattern;
            info.method = route.method;
            info.method_token = route.method_token.empty() ? std::string(to_string(route.method)) : route.method_token;
            info.name = route.name;
            info.guarded = static_cast<bool>(route.guard);
            out.push_back(std::move(info));
        }
        for (const auto &route : m_regex) {
            for (const Method method : route.methods) {
                RouteInfo info;
                info.pattern = route.pattern;
                info.method = method;
                info.method_token = std::string(to_string(method));
                out.push_back(std::move(info));
            }
            for (const auto &token : route.custom_methods) {
                RouteInfo info;
                info.pattern = route.pattern;
                info.method = Method::Unknown;
                info.method_token = token;
                out.push_back(std::move(info));
            }
        }
        return out;
    }

    // Names an already-registered route so url_for() can build its path.
    Router &name(std::string_view route_name, Method method, std::string pattern) {
        ensure_mutable();
        if (route_name.empty()) {
            throw std::runtime_error("simple_http: route name must not be empty");
        }
        auto [full, middleware] = scoped(std::move(pattern));
        (void)middleware;
        Pattern parsed;
        std::string normalized;
        parse_route_pattern(std::move(full), normalized, parsed);
        for (const auto &route : m_routes) {
            if (!route.name.empty() && route.name == route_name) {
                throw std::runtime_error("simple_http: duplicate route name [" + std::string(route_name) + "]");
            }
        }
        for (auto &route : m_routes) {
            if (route.method == method && route.method_token.empty() && route.pattern == normalized) {
                route.name = std::string(route_name);
                return *this;
            }
        }
        throw std::runtime_error("simple_http: route not registered [" + normalized + "]");
    }

    // Names a route registered with a custom method token.
    Router &name(std::string_view route_name, std::string_view method_token, std::string pattern) {
        const Method standard = method_from_string(method_token);
        if (standard != Method::Unknown) {
            return name(route_name, standard, std::move(pattern));
        }
        ensure_mutable();
        if (route_name.empty()) {
            throw std::runtime_error("simple_http: route name must not be empty");
        }
        validate_method_token(method_token);
        auto [full, middleware] = scoped(std::move(pattern));
        (void)middleware;
        Pattern parsed;
        std::string normalized;
        parse_route_pattern(std::move(full), normalized, parsed);
        for (const auto &route : m_routes) {
            if (!route.name.empty() && route.name == route_name) {
                throw std::runtime_error("simple_http: duplicate route name [" + std::string(route_name) + "]");
            }
        }
        for (auto &route : m_routes) {
            if (route.method_token == method_token && route.pattern == normalized) {
                route.name = std::string(route_name);
                return *this;
            }
        }
        throw std::runtime_error("simple_http: route not registered [" + normalized + "]");
    }

    // Builds a path for a named route. Path parameters are percent-encoded;
    // catch-all values keep '/' separators.
    [[nodiscard]] Result<std::string>
    url_for(std::string_view route_name, const std::vector<std::pair<std::string, std::string>> &params = {}) const {
        const Route *found = nullptr;
        for (const auto &route : m_routes) {
            if (route.name == route_name) {
                found = &route;
                break;
            }
        }
        if (found == nullptr) {
            return Result<std::string>{make_error_code(std::errc::invalid_argument), std::string{}};
        }
        std::string out;
        if (found->segments.empty()) {
            out = "/";
        } else {
            for (const Segment &segment : found->segments) {
                out.push_back('/');
                if (segment.kind == SegmentKind::Literal) {
                    out.append(segment.literal);
                    continue;
                }
                const auto it = std::find_if(params.begin(), params.end(),
                                             [&](const auto &entry) { return entry.first == segment.name; });
                if (it == params.end()) {
                    return Result<std::string>{make_error_code(std::errc::invalid_argument), std::string{}};
                }
                out.append(detail::percent_encode(it->second, segment.kind == SegmentKind::Wildcard, false));
            }
        }
        return Result<std::string>{Error{}, std::move(out)};
    }

    Router &add(Method method, std::string pattern, Handler handler) {
        ensure_mutable();
        auto [full, middleware] = scoped(std::move(pattern));
        return add_scoped(method, std::move(full), std::move(handler), std::move(middleware));
    }

    // Custom HTTP method tokens (e.g. PROPFIND); standard tokens map to Method.
    Router &add(std::string_view method_token, std::string pattern, Handler handler) {
        ensure_mutable();
        const Method standard = method_from_string(method_token);
        if (standard != Method::Unknown) {
            return add(standard, std::move(pattern), std::move(handler));
        }
        validate_method_token(method_token);
        auto [full, middleware] = scoped(std::move(pattern));
        return add_scoped_with_token(Method::Unknown, std::string(method_token), std::move(full), std::move(handler),
                                     std::move(middleware));
    }

    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &add(std::string_view method_token, std::string pattern, F &&handler) {
        return add(method_token, std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }

    template <typename F>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &add(Method method, std::string pattern, F &&handler) {
        return add(method, std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)));
    }

    // Path prefix + middleware inherited by every route registered inside.
    // `use()` called inside the registrar scopes its middleware to this group.
    Router &group(std::string prefix, std::vector<Middleware> middleware, std::function<void(Router &)> registrar) {
        ensure_mutable();
        if (!prefix.empty() && prefix.front() != '/') {
            prefix.insert(prefix.begin(), '/');
        }
        while (prefix.size() > 1 && prefix.back() == '/') {
            prefix.pop_back();
        }
        while (prefix.size() > 1 && prefix[0] == '/' && prefix[1] == '/') {
            prefix.erase(prefix.begin());
        }
        const std::size_t previous_scopes = m_scopes.size();
        m_scopes.push_back(Scope{std::move(prefix), std::move(middleware)});
        struct ScopeGuard {
            std::vector<Scope> &scopes;
            std::size_t previous;
            ~ScopeGuard() { scopes.resize(previous); }
        } guard{m_scopes, previous_scopes};
        registrar(*this);
        return *this;
    }

    Router &group(std::string prefix, std::function<void(Router &)> registrar) {
        return group(std::move(prefix), {}, std::move(registrar));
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
        return route(methods, std::move(pattern), std::vector<Middleware>{}, std::move(handler), std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(const std::vector<Method> &methods, std::string pattern, std::vector<Middleware> middleware,
                  Handler handler, Doc doc = {}) {
        ensure_mutable();
        auto [full, inherited] = scoped(std::move(pattern));
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            if (!doc.path_params_match(full)) {
                throw std::runtime_error("simple_http: route [" + full +
                                         "]: template {name}s do not match the Params fields");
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

    // Auto-wrapped handler overloads mirroring route(): callables returning
    // void, HttpError, JsonResult<T>, or a task of those.
    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(Method method, std::string pattern, F &&handler, Doc doc = {}) {
        return route(std::vector<Method>{method}, std::move(pattern), std::vector<Middleware>{},
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(Method method, std::string pattern, std::vector<Middleware> middleware, F &&handler, Doc doc = {}) {
        return route(std::vector<Method>{method}, std::move(pattern), std::move(middleware),
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(std::initializer_list<Method> methods, std::string pattern, F &&handler, Doc doc = {}) {
        return route(std::vector<Method>(methods), std::move(pattern), std::vector<Middleware>{},
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(std::initializer_list<Method> methods, std::string pattern, std::vector<Middleware> middleware,
                  F &&handler, Doc doc = {}) {
        return route(std::vector<Method>(methods), std::move(pattern), std::move(middleware),
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(const std::vector<Method> &methods, std::string pattern, F &&handler, Doc doc = {}) {
        return route(methods, std::move(pattern), std::vector<Middleware>{},
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(const std::vector<Method> &methods, std::string pattern, std::vector<Middleware> middleware,
                  F &&handler, Doc doc = {}) {
        return route(methods, std::move(pattern), std::move(middleware),
                     detail::make_adapted_handler(std::forward<F>(handler)), std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(std::string_view method_token, std::string pattern, Handler handler, Doc doc = {}) {
        const Method standard = method_from_string(method_token);
        if (standard != Method::Unknown) {
            return route(standard, std::move(pattern), std::move(handler), std::move(doc));
        }
        validate_method_token(method_token);
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            throw std::runtime_error("simple_http: custom methods cannot carry an OpenAPI descriptor");
        }
        auto [full, inherited] = scoped(std::move(pattern));
        add_scoped_with_token(Method::Unknown, std::string(method_token), std::move(full), std::move(handler),
                              std::move(inherited));
        return *this;
    }

    template <typename F, typename Doc = openapi::NoDoc>
        requires(!std::is_convertible_v<std::decay_t<F>, Handler> &&
                 detail::is_adapted_callable<std::decay_t<F>>::value)
    Router &route(std::string_view method_token, std::string pattern, F &&handler, Doc doc = {}) {
        return route(method_token, std::move(pattern), detail::make_adapted_handler(std::forward<F>(handler)),
                     std::move(doc));
    }

    // Guarded routes: the guard runs before the handler; a false result skips
    // the route (falling through to regex/static/fallback/404).
    template <typename Doc = openapi::NoDoc>
    Router &route(Method method, std::string pattern, RouteGuard guard, Handler handler, Doc doc = {}) {
        return route(std::vector<Method>{method}, std::move(pattern), std::move(guard), std::move(handler),
                     std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(std::initializer_list<Method> methods, std::string pattern, RouteGuard guard, Handler handler,
                  Doc doc = {}) {
        return route(std::vector<Method>(methods), std::move(pattern), std::move(guard), std::move(handler),
                     std::move(doc));
    }

    template <typename Doc = openapi::NoDoc>
    Router &route(const std::vector<Method> &methods, std::string pattern, RouteGuard guard, Handler handler,
                  Doc doc = {}) {
        ensure_mutable();
        auto [full, inherited] = scoped(std::move(pattern));
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            if (!doc.path_params_match(full)) {
                throw std::runtime_error("simple_http: route [" + full +
                                         "]: template {name}s do not match the Params fields");
            }
        }
        for (const Method method : methods) {
            add_scoped_with_token(method, {}, full, handler, inherited, guard);
        }
        if constexpr (!std::is_same_v<std::decay_t<Doc>, openapi::NoDoc>) {
            openapi::record_operation(*m_openapi, doc, methods, full);
        }
        return *this;
    }

    // Attaches a guard to an already-registered route.
    Router &guard(Method method, std::string pattern, RouteGuard route_guard) {
        ensure_mutable();
        auto [full, middleware] = scoped(std::move(pattern));
        (void)middleware;
        Pattern parsed;
        std::string normalized;
        parse_route_pattern(std::move(full), normalized, parsed);
        for (auto &route : m_routes) {
            if (route.method == method && route.method_token.empty() && route.pattern == normalized) {
                route.guard = std::move(route_guard);
                return *this;
            }
        }
        throw std::runtime_error("simple_http: route not registered [" + normalized + "]");
    }

    Router &guard(std::string_view method_token, std::string pattern, RouteGuard route_guard) {
        const Method standard = method_from_string(method_token);
        if (standard != Method::Unknown) {
            return guard(standard, std::move(pattern), std::move(route_guard));
        }
        validate_method_token(method_token);
        ensure_mutable();
        auto [full, middleware] = scoped(std::move(pattern));
        (void)middleware;
        Pattern parsed;
        std::string normalized;
        parse_route_pattern(std::move(full), normalized, parsed);
        for (auto &route : m_routes) {
            if (route.method_token == method_token && route.pattern == normalized) {
                route.guard = std::move(route_guard);
                return *this;
            }
        }
        throw std::runtime_error("simple_http: route not registered [" + normalized + "]");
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
        return add_regex_route(methods, {}, std::move(pattern), std::move(middleware), std::move(handler));
    }

    // Custom method token on a regex route (e.g. REPORT /reports/.*).
    Router &route_regex(std::string_view method_token, std::string pattern, Handler handler) {
        return route_regex(method_token, std::move(pattern), {}, std::move(handler));
    }

    Router &route_regex(std::string_view method_token, std::string pattern, std::vector<Middleware> middleware,
                        Handler handler) {
        const Method standard = method_from_string(method_token);
        if (standard != Method::Unknown) {
            return add_regex_route({standard}, {}, std::move(pattern), std::move(middleware), std::move(handler));
        }
        validate_method_token(method_token);
        return add_regex_route({}, {std::string(method_token)}, std::move(pattern), std::move(middleware),
                               std::move(handler));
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
        ensure_mutable();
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
        ensure_mutable();
        m_fallback = std::move(handler);
        return *this;
    }

    // Host-scoped routes (vhosting): `pattern` is a host, optionally with a
    // port or a leading "*." subdomain wildcard. A request whose Host matches a
    // host route is dispatched only inside that router.
    void host(std::string pattern, std::function<void(Router &)> registrar) {
        ensure_mutable();
        auto sub = std::make_shared<Router>(m_openapi, m_app_state);
        registrar(*sub);
        m_hosts.push_back(HostRoute{std::move(pattern), std::move(sub)});
    }

    // Inside a group, use() attaches the middleware to that group's scope so
    // routes registered after it inherit it (gin Group.Use semantics).
    void use(Middleware mw) {
        ensure_mutable();
        if (!m_scopes.empty()) {
            m_scopes.back().middleware.push_back(std::move(mw));
        } else {
            m_middleware.push_back(std::move(mw));
        }
    }

    // Serves files under `root` at URL paths under `prefix`. Multiple mounts
    // are allowed; the longest matching prefix wins. Lookup happens after
    // route/regex matching and before the 404.
    Router &static_files(std::string prefix, std::filesystem::path root, std::size_t max_bytes = 64 * 1024 * 1024) {
        ensure_mutable();
        if (!prefix.empty() && prefix.front() != '/') {
            prefix.insert(prefix.begin(), '/');
        }
        auto [full, middleware] = scoped(std::move(prefix));
        add_static_mount(std::move(full), std::move(root), max_bytes, std::move(middleware), {});
        return *this;
    }

    // Combines another router's routes into this one. The other router's
    // global middleware is prepended to each imported route, so its chain
    // still runs at the right nesting depth.
    Router &merge(Router &&other) {
        ensure_mutable();
        if (&other == this) {
            throw std::runtime_error("simple_http: a router cannot merge or nest itself");
        }
        auto [prefix, scope_middleware] = scoped({});
        import_router(std::move(prefix), std::move(scope_middleware), std::move(other), false);
        return *this;
    }

    // Mounts another router under `prefix`. Routes are combined under the
    // prefix; the other router's fallback only answers under that prefix.
    Router &nest(std::string prefix, Router &&other) {
        ensure_mutable();
        if (&other == this) {
            throw std::runtime_error("simple_http: a router cannot merge or nest itself");
        }
        auto [full, scope_middleware] = scoped(std::move(prefix));
        import_router(std::move(full), std::move(scope_middleware), std::move(other), true);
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
    static constexpr std::size_t kNoNode = static_cast<std::size_t>(-1);
    static constexpr std::size_t kMethodSlots = static_cast<std::size_t>(Method::Head0RTT) + 1;
    static_assert(static_cast<std::size_t>(Method::Unknown) < kMethodSlots);

    struct TransparentHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view text) const noexcept { return std::hash<std::string_view>{}(text); }
    };
    struct TransparentEqual {
        using is_transparent = void;
        bool operator()(std::string_view left, std::string_view right) const noexcept { return left == right; }
    };

    enum class SegmentKind : std::uint8_t { Literal, Param, Wildcard };

    struct Segment {
        SegmentKind kind = SegmentKind::Literal;
        std::string literal;
        std::string name;
    };

    struct Pattern {
        std::vector<Segment> segments;
        std::vector<std::string> param_names;
        bool templated = false;
    };

    struct Route : Pattern {
        std::string pattern;
        Method method = Method::Unknown;
        std::string method_token; // non-empty for custom methods outside Method
        std::string name;         // optional route name for url_for()
        RouteGuard guard;         // optional pre-handler condition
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
        std::vector<std::string> custom_methods;
        std::regex regex;
        Handler handler;
        std::vector<Middleware> middleware;
        std::string mount_prefix; // set by nest(); matched against the stripped path
    };

    struct HostRoute {
        std::string pattern;
        std::shared_ptr<Router> router;
    };

    struct TrieNode {
        std::unordered_map<std::string, std::size_t, TransparentHash, TransparentEqual> literals;
        std::size_t param = kNoNode;
        std::size_t wildcard = kNoNode;
        std::array<std::ptrdiff_t, kMethodSlots> routes{};
        std::vector<std::size_t> custom_routes;

        TrieNode() { routes.fill(-1); }
    };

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

    struct NestedFallback {
        std::string prefix;
        Handler handler;
    };

    void ensure_mutable() const {
        if (m_frozen) {
            throw std::runtime_error("simple_http: router is frozen after server start");
        }
    }

    void thaw() noexcept { m_frozen = false; }

    // Normalizes a route pattern and rejects malformed template syntax at
    // registration time: partial `{name}` segments, empty/duplicate names, and
    // `{*rest}` outside the final segment all throw std::runtime_error.
    static void parse_route_pattern(std::string text, std::string &normalized, Pattern &out) {
        if (text.empty()) {
            text = "/";
        }
        if (text.front() != '/') {
            text.insert(text.begin(), '/');
        }
        normalized = text;

        std::vector<std::string> raw;
        if (text != "/") {
            std::size_t pos = 1;
            for (;;) {
                const std::size_t slash = text.find('/', pos);
                if (slash == std::string::npos) {
                    raw.push_back(text.substr(pos));
                    break;
                }
                raw.push_back(text.substr(pos, slash - pos));
                pos = slash + 1;
            }
        }

        out.segments.clear();
        out.param_names.clear();
        out.templated = false;
        out.segments.reserve(raw.size());
        const auto invalid = [&](std::string_view why) -> std::runtime_error {
            return std::runtime_error("simple_http: invalid route pattern [" + normalized + "]: " + std::string(why));
        };
        for (std::size_t i = 0; i < raw.size(); ++i) {
            const std::string &part = raw[i];
            Segment segment;
            const bool has_brace = part.find('{') != std::string::npos || part.find('}') != std::string::npos;
            if (has_brace) {
                if (part.size() < 2 || part.front() != '{' || part.back() != '}') {
                    throw invalid("a wildcard must occupy a whole path segment");
                }
                const std::string inner = part.substr(1, part.size() - 2);
                if (inner.empty()) {
                    throw invalid("empty wildcard name");
                }
                if (inner.find('{') != std::string::npos || inner.find('}') != std::string::npos) {
                    throw invalid("invalid wildcard name");
                }
                // Go 1.22 `{$}` end anchor: matches only the path ending here.
                if (inner == "$") {
                    if (i + 1 != raw.size()) {
                        throw invalid("{$} must be the final segment");
                    }
                    if (i == 0 && raw.size() == 1) {
                        continue; // "/{$}" is the root path
                    }
                    segment.kind = SegmentKind::Literal;
                    out.segments.push_back(std::move(segment));
                    continue;
                }
                const bool go_catch_all = inner.size() > 3 && inner.compare(inner.size() - 3, 3, "...") == 0;
                std::string catch_name;
                if (inner.front() == '*' || go_catch_all) {
                    catch_name = inner.front() == '*' ? inner.substr(1) : inner.substr(0, inner.size() - 3);
                    if (catch_name.empty() || catch_name.find('*') != std::string::npos) {
                        throw invalid("invalid catch-all name");
                    }
                    if (i + 1 != raw.size()) {
                        throw invalid("a catch-all wildcard must be the final segment");
                    }
                    if (std::find(out.param_names.begin(), out.param_names.end(), catch_name) !=
                        out.param_names.end()) {
                        throw invalid("duplicate parameter name {" + catch_name + "}");
                    }
                    segment.kind = SegmentKind::Wildcard;
                    segment.name = catch_name;
                } else {
                    if (inner.find('*') != std::string::npos) {
                        throw invalid("invalid parameter name");
                    }
                    if (std::find(out.param_names.begin(), out.param_names.end(), inner) != out.param_names.end()) {
                        throw invalid("duplicate parameter name {" + inner + "}");
                    }
                    segment.kind = SegmentKind::Param;
                    segment.name = inner;
                }
                out.param_names.push_back(segment.name);
                out.templated = true;
            } else {
                if (part.empty() && i + 1 != raw.size()) {
                    throw invalid("empty path segment");
                }
                segment.kind = SegmentKind::Literal;
                segment.literal = part;
            }
            out.segments.push_back(std::move(segment));
        }
    }

    static void parse_route_pattern(std::string text, Route &route) {
        std::string normalized;
        parse_route_pattern(std::move(text), normalized, static_cast<Pattern &>(route));
        route.pattern = std::move(normalized);
    }

    std::size_t new_trie_node() {
        m_nodes.push_back(std::make_unique<TrieNode>());
        return m_nodes.size() - 1;
    }

    void ensure_root() {
        if (m_nodes.empty()) {
            (void)new_trie_node();
        }
    }

    const Route *route_at(const TrieNode &node, Method method, std::string_view method_token) const {
        auto slot = [&](Method candidate) -> std::ptrdiff_t {
            return node.routes[static_cast<std::size_t>(candidate)];
        };
        if (const std::ptrdiff_t direct = slot(method); direct >= 0) {
            return &m_routes[static_cast<std::size_t>(direct)];
        }
        // An explicit method always wins over the GET fallback used for HEAD.
        if (method == Method::Head) {
            if (const std::ptrdiff_t get = slot(Method::Get); get >= 0) {
                return &m_routes[static_cast<std::size_t>(get)];
            }
        }
        if (!method_token.empty()) {
            for (const std::size_t index : node.custom_routes) {
                if (m_routes[index].method_token == method_token) {
                    return &m_routes[index];
                }
            }
        }
        return nullptr;
    }

    std::ptrdiff_t find_conflicting_route(const Route &route) const {
        if (m_nodes.empty()) {
            return -1;
        }
        std::size_t node = 0;
        for (const Segment &segment : route.segments) {
            const TrieNode &current = *m_nodes[node];
            switch (segment.kind) {
            case SegmentKind::Literal: {
                const auto it = current.literals.find(segment.literal);
                if (it == current.literals.end()) {
                    return -1;
                }
                node = it->second;
                break;
            }
            case SegmentKind::Param:
                if (current.param == kNoNode) {
                    return -1;
                }
                node = current.param;
                break;
            case SegmentKind::Wildcard:
                if (current.wildcard == kNoNode) {
                    return -1;
                }
                node = current.wildcard;
                break;
            }
        }
        if (route.method_token.empty()) {
            return m_nodes[node]->routes[static_cast<std::size_t>(route.method)];
        }
        for (const std::size_t index : m_nodes[node]->custom_routes) {
            if (m_routes[index].method_token == route.method_token) {
                return static_cast<std::ptrdiff_t>(index);
            }
        }
        return -1;
    }

    void insert_into_trie(const Route &route, std::size_t route_index) {
        ensure_root();
        std::size_t node = 0;
        for (const Segment &segment : route.segments) {
            switch (segment.kind) {
            case SegmentKind::Literal: {
                auto &literals = m_nodes[node]->literals;
                auto it = literals.find(segment.literal);
                if (it == literals.end()) {
                    const std::size_t child = new_trie_node();
                    // Re-fetch after push_back: m_nodes may have reallocated.
                    m_nodes[node]->literals.emplace(segment.literal, child);
                    node = child;
                } else {
                    node = it->second;
                }
                break;
            }
            case SegmentKind::Param: {
                if (m_nodes[node]->param == kNoNode) {
                    const std::size_t child = new_trie_node();
                    m_nodes[node]->param = child;
                    node = child;
                } else {
                    node = m_nodes[node]->param;
                }
                break;
            }
            case SegmentKind::Wildcard: {
                if (m_nodes[node]->wildcard == kNoNode) {
                    const std::size_t child = new_trie_node();
                    m_nodes[node]->wildcard = child;
                    node = child;
                } else {
                    node = m_nodes[node]->wildcard;
                }
                break;
            }
            }
        }
        if (route.method_token.empty()) {
            m_nodes[node]->routes[static_cast<std::size_t>(route.method)] = static_cast<std::ptrdiff_t>(route_index);
        } else {
            m_nodes[node]->custom_routes.push_back(route_index);
        }
    }

    // Adds a prepared Route, rejecting a duplicate method+shape at registration
    // time (Go 1.22 ServeMux / axum conflict semantics).
    void store_route(Route route) {
        const std::size_t slot = static_cast<std::size_t>(route.method);
        if (slot >= kMethodSlots) {
            throw std::runtime_error("simple_http: invalid route method for pattern [" + route.pattern + "]");
        }
        if (const std::ptrdiff_t existing = find_conflicting_route(route); existing >= 0) {
            const std::string token =
                route.method_token.empty() ? std::string(to_string(route.method)) : route.method_token;
            throw std::runtime_error("simple_http: conflicting route " + token + " " + route.pattern +
                                     ": already registered as [" +
                                     m_routes[static_cast<std::size_t>(existing)].pattern + "]");
        }
        const std::size_t index = m_routes.size();
        insert_into_trie(route, index);
        m_routes.push_back(std::move(route));
    }

    Router &add_regex_route(std::vector<Method> methods, std::vector<std::string> custom_methods, std::string pattern,
                            std::vector<Middleware> middleware, Handler handler) {
        ensure_mutable();
        auto [full, inherited] = scoped(std::move(pattern));
        inherited.insert(inherited.end(), std::make_move_iterator(middleware.begin()),
                         std::make_move_iterator(middleware.end()));

        RegexRoute route;
        route.pattern = full;
        route.methods = std::move(methods);
        route.custom_methods = std::move(custom_methods);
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

    Router &add_scoped(Method method, std::string pattern, Handler handler, std::vector<Middleware> middleware) {
        return add_scoped_with_token(method, {}, std::move(pattern), std::move(handler), std::move(middleware));
    }

    Router &add_scoped_with_token(Method method, std::string method_token, std::string pattern, Handler handler,
                                  std::vector<Middleware> middleware, RouteGuard guard = {}) {
        ensure_mutable();
        Route route;
        route.method = method;
        route.method_token = std::move(method_token);
        route.guard = std::move(guard);
        route.handler = std::move(handler);
        route.middleware = std::move(middleware);
        parse_route_pattern(std::move(pattern), route);
        store_route(std::move(route));
        return *this;
    }

    // The scoped path and every enclosing group's middleware (outer first).
    std::pair<std::string, std::vector<Middleware>> scoped(std::string path) const {
        std::vector<Middleware> middleware;
        std::string full;
        for (const auto &scope : m_scopes) {
            middleware.insert(middleware.end(), scope.middleware.begin(), scope.middleware.end());
            if (scope.prefix.empty()) {
                continue;
            }
            if (full.empty()) {
                full = scope.prefix;
            } else if (full.back() == '/' && scope.prefix.front() == '/') {
                full.append(scope.prefix.substr(1));
            } else if (full.back() != '/' && scope.prefix.front() != '/') {
                full.push_back('/');
                full += scope.prefix;
            } else {
                full += scope.prefix;
            }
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
                if (full.back() != '/') {
                    full.push_back('/');
                }
                full += path;
            }
        }
        if (full.empty()) {
            full = "/";
        }
        return {std::move(full), std::move(middleware)};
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

    struct ParamValues {
        static constexpr std::size_t inline_capacity = 16;
        std::array<std::string_view, inline_capacity> small{};
        std::vector<std::string_view> large;
        std::size_t count = 0;
        bool overflowed = false;

        void push_back(std::string_view value) {
            if (!overflowed && count < inline_capacity) {
                small[count++] = value;
                return;
            }
            if (!overflowed) {
                large.assign(small.begin(), small.begin() + static_cast<std::ptrdiff_t>(count));
                overflowed = true;
            }
            large.push_back(value);
            ++count;
        }
        void resize(std::size_t next) noexcept {
            if (!overflowed) {
                count = next;
                return;
            }
            large.resize(next);
            count = next;
        }
        [[nodiscard]] std::size_t size() const noexcept { return count; }
        [[nodiscard]] std::string_view operator[](std::size_t index) const noexcept {
            return overflowed ? large[index] : small[index];
        }
    };

    static std::string join_mount_prefix(std::string_view prefix, std::string_view child) {
        if (prefix.empty() || prefix == "/") {
            return child.empty() ? std::string{"/"} : std::string{child};
        }
        std::string out{prefix};
        while (out.size() > 1 && out.back() == '/') {
            out.pop_back();
        }
        if (child.empty() || child == "/") {
            return out;
        }
        if (child.front() == '/') {
            out.append(child);
        } else {
            out.push_back('/');
            out.append(child);
        }
        return out;
    }

    static bool is_http_token_char(unsigned char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '!' || c == '#' ||
               c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' || c == '.' ||
               c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
    }

    static void validate_method_token(std::string_view token) {
        if (token.empty()) {
            throw std::runtime_error("simple_http: empty HTTP method token");
        }
        for (const char ch : token) {
            if (!is_http_token_char(static_cast<unsigned char>(ch))) {
                throw std::runtime_error("simple_http: invalid HTTP method token [" + std::string(token) + "]");
            }
        }
    }

    static std::vector<Method> all_methods() {
        return {Method::Get,     Method::Head,  Method::Post,  Method::Put,    Method::Delete,
                Method::Options, Method::Patch, Method::Trace, Method::Connect};
    }

    static bool method_matches(Method route, Method request) {
        return route == request || (request == Method::Head && route == Method::Get);
    }

    static bool methods_match(const std::vector<Method> &methods, Method request) {
        return std::any_of(methods.begin(), methods.end(),
                           [request](Method route) { return method_matches(route, request); });
    }

    static bool regex_method_matches(const RegexRoute &route, Method method, std::string_view method_token) {
        if (methods_match(route.methods, method)) {
            return true;
        }
        if (method_token.empty()) {
            return false;
        }
        return std::find(route.custom_methods.begin(), route.custom_methods.end(), method_token) !=
               route.custom_methods.end();
    }

    bool regex_matches_path(const RegexRoute &route, std::string_view path) const {
        if (route.mount_prefix.empty() || route.mount_prefix == "/") {
            return std::regex_match(path.begin(), path.end(), route.regex);
        }
        if (path.size() < route.mount_prefix.size() ||
            path.compare(0, route.mount_prefix.size(), route.mount_prefix) != 0) {
            return false;
        }
        if (path.size() > route.mount_prefix.size() && path[route.mount_prefix.size()] != '/') {
            return false;
        }
        const std::string_view rest = path.substr(route.mount_prefix.size());
        return std::regex_match(rest.begin(), rest.end(), route.regex);
    }

    // Segment trie lookup: literal child > `{param}` child > `{*rest}` child.
    // Specificity is structural, so registration order does not change which
    // matching route wins. Values are collected in pattern order into `values`.
    bool match_trie(std::size_t node_index, const PathParts &parts, std::size_t part_index, std::string_view path,
                    Method method, std::string_view method_token, const Route *&out, ParamValues &values) const {
        const TrieNode &node = *m_nodes[node_index];
        if (part_index == parts.size()) {
            if (const Route *route = route_at(node, method, method_token); route != nullptr) {
                out = route;
                return true;
            }
            if (node.wildcard != kNoNode) {
                if (const Route *route = route_at(*m_nodes[node.wildcard], method, method_token); route != nullptr) {
                    out = route;
                    values.push_back(std::string_view{});
                    return true;
                }
            }
            return false;
        }

        const std::string_view segment = parts[part_index];
        if (const auto it = node.literals.find(segment); it != node.literals.end()) {
            if (match_trie(it->second, parts, part_index + 1, path, method, method_token, out, values)) {
                return true;
            }
        }
        if (node.param != kNoNode && !segment.empty()) {
            const std::size_t mark = values.size();
            values.push_back(segment);
            if (match_trie(node.param, parts, part_index + 1, path, method, method_token, out, values)) {
                return true;
            }
            values.resize(mark);
        }
        if (node.wildcard != kNoNode) {
            if (const Route *route = route_at(*m_nodes[node.wildcard], method, method_token); route != nullptr) {
                const std::size_t offset = static_cast<std::size_t>(parts[part_index].data() - path.data());
                values.push_back(path.substr(offset));
                out = route;
                return true;
            }
        }
        return false;
    }

    const Route *find_route(std::string_view path, Method method, std::string_view method_token,
                            std::vector<std::pair<std::string, std::string>> &params) const {
        params.clear();
        if (m_nodes.empty()) {
            return nullptr;
        }
        PathParts parts;
        split(path, parts);
        ParamValues values;
        const Route *route = nullptr;
        if (!match_trie(0, parts, 0, path, method, method_token, route, values) || route == nullptr) {
            return nullptr;
        }
        const std::size_t count = std::min(values.size(), route->param_names.size());
        params.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            params.emplace_back(route->param_names[i], std::string(values[i]));
        }
        return route;
    }

    bool serves_route(Method method, std::string_view path, std::string_view method_token = {}) const {
        if (!m_nodes.empty()) {
            PathParts parts;
            split(path, parts);
            ParamValues values;
            const Route *route = nullptr;
            if (match_trie(0, parts, 0, path, method, method_token, route, values)) {
                return true;
            }
        }
        for (const auto &route : m_regex) {
            if (regex_method_matches(route, method, method_token) && regex_matches_path(route, path)) {
                return true;
            }
        }
        return false;
    }

    void collect_methods(std::size_t node_index, const PathParts &parts, std::size_t part_index,
                         std::vector<Method> &methods, std::vector<std::string> &custom_methods) const {
        const TrieNode &node = *m_nodes[node_index];
        const auto add_slots = [&](const TrieNode &leaf) {
            for (std::size_t i = 0; i < kMethodSlots; ++i) {
                if (leaf.routes[i] >= 0) {
                    methods.push_back(static_cast<Method>(i));
                }
            }
            for (const std::size_t index : leaf.custom_routes) {
                custom_methods.push_back(m_routes[index].method_token);
            }
        };
        if (part_index == parts.size()) {
            add_slots(node);
            if (node.wildcard != kNoNode) {
                add_slots(*m_nodes[node.wildcard]);
            }
            return;
        }
        const std::string_view segment = parts[part_index];
        if (const auto it = node.literals.find(segment); it != node.literals.end()) {
            collect_methods(it->second, parts, part_index + 1, methods, custom_methods);
        }
        if (node.param != kNoNode && !segment.empty()) {
            collect_methods(node.param, parts, part_index + 1, methods, custom_methods);
        }
        if (node.wildcard != kNoNode) {
            add_slots(*m_nodes[node.wildcard]);
        }
    }

    // Returns the sorted, unique Allow tokens, or nullopt when no route matches
    // this path. Sorted like net/http's ServeMux (slices.Sorted).
    std::optional<std::vector<std::string>> allowed(std::string_view path) const {
        std::vector<Method> methods;
        std::vector<std::string> custom_methods;
        if (!m_nodes.empty()) {
            PathParts parts;
            split(path, parts);
            collect_methods(0, parts, 0, methods, custom_methods);
        }
        for (const auto &route : m_regex) {
            if (regex_matches_path(route, path)) {
                for (const Method method : route.methods) {
                    methods.push_back(method);
                }
                for (const auto &token : route.custom_methods) {
                    custom_methods.push_back(token);
                }
            }
        }
        if (methods.empty() && custom_methods.empty()) {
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
        for (const auto &token_text : custom_methods) {
            add(token_text);
        }
        if (has_get && !has_head) {
            add("HEAD");
        }
        std::sort(tokens.begin(), tokens.end());
        tokens.erase(std::unique(tokens.begin(), tokens.end()), tokens.end());
        return tokens;
    }

    void add_static_mount(std::string prefix_text, std::filesystem::path root, std::size_t max_bytes,
                          std::vector<Middleware> middleware, std::vector<Middleware> leading) {
        PathError error = PathError::None;
        auto key = decode_and_normalize(prefix_text.empty() ? "/" : prefix_text, error);
        if (!key.has_value()) {
            throw std::runtime_error("simple_http: invalid static mount prefix [" + prefix_text + "]");
        }
        for (const auto &existing : m_static) {
            if (existing.prefix == *key) {
                throw std::runtime_error("simple_http: duplicate static mount prefix [" + *key + "]");
            }
        }
        std::vector<Middleware> combined;
        combined.reserve(leading.size() + middleware.size());
        combined.insert(combined.end(), std::make_move_iterator(leading.begin()),
                        std::make_move_iterator(leading.end()));
        combined.insert(combined.end(), std::make_move_iterator(middleware.begin()),
                        std::make_move_iterator(middleware.end()));
        std::string mount_pattern = *key;
        if (mount_pattern.empty() || mount_pattern.back() != '/') {
            mount_pattern.push_back('/');
        }
        mount_pattern += "{*path}";
        StaticMount mount;
        mount.prefix = *key;
        mount.pattern = std::move(mount_pattern);
        mount.root = std::move(root);
        mount.max_bytes = max_bytes;
        mount.middleware = std::move(combined);
        std::error_code ec;
        mount.canonical_root = std::filesystem::weakly_canonical(mount.root, ec);
        if (!ec) {
            mount.root_text = mount.canonical_root.string();
            mount.canonical_ready = true;
        }
        m_static.push_back(std::move(mount));
    }

    static Handler wrap_handler(const std::vector<Middleware> &middleware, Handler handler) {
        if (middleware.empty()) {
            return handler;
        }
        auto mw = std::make_shared<std::vector<Middleware>>(middleware);
        auto held = std::make_shared<Handler>(std::move(handler));
        return [mw, held](Request &req, Response &res) -> capy::task<void> {
            co_await run_route_chain(*mw, 0, req, res, *held);
        };
    }

    void import_router(std::string scope_prefix, std::vector<Middleware> scope_middleware, Router &&other,
                       bool nest_mode) {
        if (&other == this) {
            throw std::runtime_error("simple_http: a router cannot merge or nest itself");
        }
        if (other.m_frozen) {
            throw std::runtime_error("simple_http: cannot import a frozen router");
        }
        if (!other.m_scopes.empty()) {
            throw std::runtime_error("simple_http: import a router outside a group scope");
        }
        if (nest_mode && !other.m_hosts.empty()) {
            throw std::runtime_error("simple_http: nest() does not accept a router with host routes");
        }
        if (scope_prefix.empty()) {
            scope_prefix = "/";
        }
        while (scope_prefix.size() > 1 && scope_prefix.back() == '/') {
            scope_prefix.pop_back();
        }
        if (scope_prefix.front() != '/') {
            scope_prefix.insert(scope_prefix.begin(), '/');
        }
        const bool prefixed = scope_prefix != "/";
        const auto compose = [&](std::vector<Middleware> route_middleware) {
            std::vector<Middleware> combined;
            combined.reserve(scope_middleware.size() + other.m_middleware.size() + route_middleware.size());
            combined.insert(combined.end(), scope_middleware.begin(), scope_middleware.end());
            combined.insert(combined.end(), other.m_middleware.begin(), other.m_middleware.end());
            combined.insert(combined.end(), std::make_move_iterator(route_middleware.begin()),
                            std::make_move_iterator(route_middleware.end()));
            return combined;
        };

        for (auto &route : other.m_routes) {
            Route imported = std::move(route);
            if (prefixed) {
                parse_route_pattern(join_mount_prefix(scope_prefix, imported.pattern), imported);
            }
            imported.middleware = compose(std::move(imported.middleware));
            store_route(std::move(imported));
        }
        for (auto &route : other.m_regex) {
            RegexRoute imported = std::move(route);
            if (prefixed) {
                imported.mount_prefix = imported.mount_prefix.empty()
                                            ? scope_prefix
                                            : join_mount_prefix(scope_prefix, imported.mount_prefix);
            }
            imported.middleware = compose(std::move(imported.middleware));
            m_regex.push_back(std::move(imported));
        }
        for (auto &mount : other.m_static) {
            const std::string combined_prefix = join_mount_prefix(scope_prefix, mount.prefix);
            add_static_mount(combined_prefix, std::move(mount.root), mount.max_bytes,
                             compose(std::move(mount.middleware)), {});
        }
        std::vector<Middleware> fallback_mw = scope_middleware;
        fallback_mw.insert(fallback_mw.end(), other.m_middleware.begin(), other.m_middleware.end());
        for (auto &nested : other.m_nested_fallbacks) {
            NestedFallback imported;
            imported.prefix = join_mount_prefix(scope_prefix, nested.prefix);
            imported.handler = wrap_handler(fallback_mw, std::move(nested.handler));
            m_nested_fallbacks.push_back(std::move(imported));
        }
        if (other.m_fallback) {
            Handler wrapped = wrap_handler(fallback_mw, std::move(other.m_fallback));
            if (prefixed) {
                m_nested_fallbacks.push_back(NestedFallback{scope_prefix, std::move(wrapped)});
            } else {
                if (m_fallback) {
                    throw std::runtime_error("simple_http: both routers define a fallback handler");
                }
                m_fallback = std::move(wrapped);
            }
        }
        for (auto &host : other.m_hosts) {
            for (const auto &existing : m_hosts) {
                if (existing.pattern == host.pattern) {
                    throw std::runtime_error("simple_http: conflicting host route [" + host.pattern + "]");
                }
            }
            if (host.router) {
                std::vector<Middleware> combined;
                combined.reserve(scope_middleware.size() + other.m_middleware.size() +
                                 host.router->m_middleware.size());
                combined.insert(combined.end(), scope_middleware.begin(), scope_middleware.end());
                combined.insert(combined.end(), other.m_middleware.begin(), other.m_middleware.end());
                combined.insert(combined.end(), std::make_move_iterator(host.router->m_middleware.begin()),
                                std::make_move_iterator(host.router->m_middleware.end()));
                host.router->m_middleware = std::move(combined);
            }
            m_hosts.push_back(std::move(host));
        }
        if (other.m_openapi && other.m_openapi.get() == m_openapi.get()) {
            if (prefixed) {
                throw std::runtime_error("simple_http: nest() with a shared OpenAPI spec cannot prefix paths");
            }
        } else if (other.m_openapi) {
            m_openapi->merge_from(*other.m_openapi, prefixed ? std::string_view{scope_prefix} : std::string_view{});
        }
    }

    const StaticMount *find_static_mount(std::string_view path) const {
        const StaticMount *best = nullptr;
        std::string_view key = path;
        if (key.size() > 1 && key.back() == '/') {
            key.remove_suffix(1);
        }
        for (const auto &mount : m_static) {
            if (under_prefix(key, mount.prefix) && (best == nullptr || mount.prefix.size() > best->prefix.size())) {
                best = &mount;
            }
        }
        return best;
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

        const Route *route = find_route(req.path(), req.method(), req.method_token(), req.path_params_mutable());
        bool guard_rejected = false;
        if (route != nullptr && route->guard && !route->guard(req)) {
            route = nullptr;
            guard_rejected = true;
            req.clear_path_params();
            req.set_matched_route({});
        }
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
            if (regex_method_matches(regex_route, req.method(), req.method_token()) &&
                regex_matches_path(regex_route, req.path())) {
                req.set_matched_route(regex_route.pattern);
                if (regex_route.handler) {
                    co_await run_route_chain(regex_route.middleware, 0, req, res, regex_route.handler);
                }
                co_return;
            }
        }
        std::optional<std::vector<std::string>> allow;
        bool static_cover = false;
        // A guard reject is a route miss, not a method mismatch: do not turn
        // it into a 405 from the guarded pattern.
        if (!guard_rejected) {
            allow = allowed(req.path());
            static_cover = static_covers(req.path());
        }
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
        if (const Handler *nested = find_nested_fallback(req.path())) {
            co_await (*nested)(req, res);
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
    [[nodiscard]] bool static_covers(std::string_view path) const { return find_static_mount(path) != nullptr; }

    const Handler *find_nested_fallback(std::string_view path) const {
        const Handler *best = nullptr;
        std::size_t best_length = 0;
        std::string_view key = path;
        if (key.size() > 1 && key.back() == '/') {
            key.remove_suffix(1);
        }
        for (const auto &nested : m_nested_fallbacks) {
            if (under_prefix(key, nested.prefix) && (best == nullptr || nested.prefix.size() > best_length)) {
                best = &nested.handler;
                best_length = nested.prefix.size();
            }
        }
        return best;
    }

    capy::task<bool> serve_static(Request &req, Response &res) {
        const StaticMount *mount = find_static_mount(req.path());
        if (mount == nullptr) {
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
        if (!under_prefix(key, mount->prefix)) {
            co_return false;
        }
        req.set_matched_route(mount->pattern);
        const bool trailing_slash = raw_path.size() > 1 && raw_path.back() == '/';
        if (mount->middleware.empty()) {
            const bool served = co_await serve_static_inner(req, res, *mount, key, trailing_slash);
            if (!served && !res.started()) {
                req.set_matched_route({});
            }
            co_return served;
        }
        auto served = std::make_shared<bool>(false);
        const std::string path{key};
        Handler handler = [this, served, path, trailing_slash, mount](Request &inner_req,
                                                                      Response &inner_res) -> capy::task<void> {
            *served = co_await serve_static_inner(inner_req, inner_res, *mount, path, trailing_slash);
        };
        co_await run_route_chain(mount->middleware, 0, req, res, handler);
        const bool result = *served || res.started();
        if (!result) {
            req.set_matched_route({});
        }
        co_return result;
    }

    capy::task<bool> serve_static_inner(Request &req, Response &res, const StaticMount &mount,
                                        std::string_view normalized, bool trailing_slash) {
        std::string relative{normalized.substr(mount.prefix.size())};
        const bool directory_request = relative.empty() || relative == "/" || trailing_slash;
        if (relative.empty() || relative == "/") {
            relative = "/index.html";
        } else if (trailing_slash) {
            relative += "/index.html";
        }
        // Resolve everything through openat(O_NOFOLLOW) beneath the canonical
        // root: one walk per candidate and no weakly_canonical/stat round
        // trips on the event-loop thread.
        std::filesystem::path fallback_root;
        std::string fallback_root_text;
        [[maybe_unused]] const std::filesystem::path *root = &mount.canonical_root;
        const std::string *root_text = &mount.root_text;
        if (!mount.canonical_ready) {
            std::error_code root_ec;
            fallback_root = std::filesystem::weakly_canonical(mount.root, root_ec);
            if (root_ec) {
                co_return false;
            }
            fallback_root_text = fallback_root.string();
            root = &fallback_root;
            root_text = &fallback_root_text;
        }
        int fd = -1;
        std::string file_text;
        struct stat original{};
        struct FdCloser {
            int &fd;
            ~FdCloser() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } fd_closer{fd};
        const auto rooted_path = [&](std::string_view rel) {
            std::string_view stripped = rel;
            while (!stripped.empty() && stripped.front() == '/') {
                stripped.remove_prefix(1);
            }
            std::string out = *root_text;
            if (out.empty() || out.back() != '/') {
                out.push_back('/');
            }
            out.append(stripped);
            return out;
        };
#if defined(_WIN32)
        (void)rooted_path;
#endif
        // Opens a candidate without disturbing the currently selected fd, so a
        // failed `.br`/`.gz` probe leaves the identity file intact.
        const auto try_open_candidate = [&](std::string_view rel, int &out_fd, struct stat &out_stat,
                                            std::string &out_path) -> bool {
            out_fd = -1;
#if !defined(_WIN32)
            std::string abs = rooted_path(rel);
            const int handle = open_under_root_nofollow(*root_text, abs);
            if (handle < 0) {
                return false;
            }
            struct stat st{};
            if (::fstat(handle, &st) != 0 || !S_ISREG(st.st_mode)) {
                ::close(handle);
                return false;
            }
            out_fd = handle;
            out_stat = st;
            out_path = std::move(abs);
            return true;
#else
            std::error_code ec;
            auto candidate = std::filesystem::weakly_canonical(*root / std::string{rel}, ec);
            if (ec) {
                return false;
            }
            const auto separator = std::filesystem::path::preferred_separator;
            const auto text = candidate.string();
            const bool under =
                text == *root_text ||
                (text.size() > root_text->size() && text.compare(0, root_text->size(), *root_text) == 0 &&
                 ((!root_text->empty() && root_text->back() == separator) || text[root_text->size()] == separator));
            if (!under || ::stat(text.c_str(), &out_stat) != 0 || !S_ISREG(out_stat.st_mode)) {
                return false;
            }
            out_path = text;
            return true;
#endif
        };
        const auto open_candidate = [&](std::string_view rel) -> bool {
            int next_fd = -1;
            struct stat next_stat{};
            std::string next_path;
            if (!try_open_candidate(rel, next_fd, next_stat, next_path)) {
                return false;
            }
            if (fd >= 0) {
                ::close(fd);
            }
            fd = next_fd;
            original = next_stat;
            file_text = std::move(next_path);
            return true;
        };
        const auto candidate_exists = [&](std::string_view rel) -> bool {
            int next_fd = -1;
            struct stat next_stat{};
            std::string next_path;
            if (!try_open_candidate(rel, next_fd, next_stat, next_path)) {
                return false;
            }
#if !defined(_WIN32)
            if (next_fd >= 0) {
                ::close(next_fd);
            }
#endif
            return true;
        };

        const std::string requested_relative = relative;
        std::string served_relative = relative;
        if (!open_candidate(served_relative)) {
            // SPA fallback: an extensionless path that names no file serves
            // index.html (the Go reference's staticHandler rule). A trailing
            // slash is a directory request appended with index.html, not a
            // literal ".html" file path.
            if (!directory_request) {
                const std::filesystem::path base = std::filesystem::path(requested_relative).filename();
                if (base.string().find('.') != std::string::npos) {
                    co_return false;
                }
            }
            served_relative = "/index.html";
            if (!open_candidate(served_relative)) {
                co_return false;
            }
        }

        const std::string content_type{mime::by_extension(file_text)};

        // Precompressed siblings are served with the original type. Selection
        // is recorded but not written to the Response until the request is
        // actually served, so a later miss/416/fallback cannot inherit
        // Content-Encoding for a body that never carried that representation.
        const auto accept_values = req.headers().get_all(field::accept_encoding);
        std::string selected_encoding;
        bool refuse_identity = false;
        if (!accept_values.empty()) {
            refuse_identity = identity_q(parse_accept_encoding(accept_values)) == 0.0;
            const auto try_sibling = [&](std::string_view suffix, std::string_view coding) {
                std::string sibling_relative = served_relative;
                sibling_relative.append(suffix);
                if (!open_candidate(sibling_relative)) {
                    return false;
                }
                selected_encoding.assign(coding);
                return true;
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
            std::string br_relative = served_relative;
            br_relative.append(".br");
            std::string gz_relative = served_relative;
            gz_relative.append(".gz");
            has_encoded_variant = candidate_exists(br_relative) || candidate_exists(gz_relative);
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
        if (size > mount.max_bytes) {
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

        // The descriptor opened during candidate selection is streamed
        // directly: the path is not resolved a second time (no TOCTOU swap).
        Error send_ec{};
#if !defined(_WIN32)
        if (fd < 0) {
            send_ec = make_error_code(std::errc::no_such_file_or_directory);
        } else {
            const int send_fd = fd;
            fd = -1;
            send_ec = co_await async_send_file_fd(res, send_fd, file_text, content_type, range);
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

    // The Next closures hold a shared context with an alive flag. A middleware
    // that illegally defers Next until after the chain frame has unwound gets a
    // no-op instead of dereferencing the destroyed stack frame.
    struct RouteChainContext {
        const std::vector<Middleware> *middleware;
        const Handler *handler;
        Request *req;
        Response *res;
        std::size_t index;
        bool alive = true;
    };
    struct GlobalChainContext {
        Router *router;
        Request *req;
        Response *res;
        std::size_t index;
        bool alive = true;
    };

    static capy::task<void> invoke_route_chain_next(std::shared_ptr<RouteChainContext> context) {
        if (!context || !context->alive) {
            co_return;
        }
        co_await run_route_chain(*context->middleware, context->index, *context->req, *context->res, *context->handler);
    }

    static capy::task<void> invoke_global_chain_next(std::shared_ptr<GlobalChainContext> context) {
        if (!context || !context->alive) {
            co_return;
        }
        co_await context->router->run_chain(context->index, *context->req, *context->res);
    }

    template <typename Context> struct ChainContextGuard {
        std::shared_ptr<Context> context;
        ~ChainContextGuard() {
            if (context) {
                context->alive = false;
            }
        }
    };

    static capy::task<void> run_route_chain(const std::vector<Middleware> &middleware, std::size_t index, Request &req,
                                            Response &res, const Handler &handler) {
        if (index >= middleware.size()) {
            co_await handler(req, res);
            co_return;
        }
        auto context =
            std::make_shared<RouteChainContext>(RouteChainContext{&middleware, &handler, &req, &res, index + 1, true});
        ChainContextGuard<RouteChainContext> guard{context};
        Next next = [context]() -> capy::task<void> { return invoke_route_chain_next(context); };
        co_await middleware[index](req, res, std::move(next));
    }

    capy::task<void> run_chain(std::size_t index, Request &req, Response &res) {
        if (index >= m_middleware.size()) {
            co_await dispatch_route(req, res);
            co_return;
        }
        auto context = std::make_shared<GlobalChainContext>(GlobalChainContext{this, &req, &res, index + 1, true});
        ChainContextGuard<GlobalChainContext> guard{context};
        Next next = [context]() -> capy::task<void> { return invoke_global_chain_next(context); };
        co_await m_middleware[index](req, res, std::move(next));
    }

    std::shared_ptr<ServerObserver> m_server_observer;
    std::vector<StaticMount> m_static;
    std::vector<NestedFallback> m_nested_fallbacks;
    std::vector<Route> m_routes;
    std::vector<std::unique_ptr<TrieNode>> m_nodes;
    std::vector<RegexRoute> m_regex;
    std::vector<HostRoute> m_hosts;
    std::vector<Middleware> m_middleware;
    std::vector<Scope> m_scopes;
    Handler m_fallback;
    bool m_frozen = false;
    std::shared_ptr<openapi::OpenApiSpec> m_openapi{std::make_shared<openapi::OpenApiSpec>()};
    std::shared_ptr<AppStateRegistry> m_app_state{std::make_shared<AppStateRegistry>()};
    std::atomic<std::size_t> *m_request_counter = nullptr;

    friend class Server;
};

} // namespace simple_http
