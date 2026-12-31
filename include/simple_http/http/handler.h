#pragma once

// Lightweight handler/middleware vocabulary shared by Router, middleware,
// extractors, proxies and JSON helpers. Keeping the type aliases and handler
// result adapters out of router.h lets headers that only need Handler or
// Middleware avoid pulling the full Router implementation and RE2.

#include <memory>
#include <type_traits>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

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

// Invokes a coroutine handler returning capy::task<Expected>. Synchronous
// callables are rejected: server handlers are coroutine-only.
template <class Expected, class Fn, class... Args> capy::task<Expected> await_handler_call(Fn &fn, Args &&...args) {
    using R = std::invoke_result_t<Fn &, Args...>;
    static_assert(handler_return_traits<R>::is_task,
                  "server handler must return capy::task<void | HttpError | JsonResult<T>>; "
                  "synchronous functions are not accepted");
    static_assert(std::is_same_v<typename handler_return_traits<R>::inner, Expected>,
                  "handler return type does not match the expected result type");
    co_return co_await fn(std::forward<Args>(args)...);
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
    static_assert(handler_return_traits<R>::is_task,
                  "server handler must return capy::task<void | HttpError | JsonResult<T>>; "
                  "synchronous functions are not accepted");
    using Inner = typename handler_return_traits<R>::inner;
    if constexpr (std::is_void_v<Inner>) {
        co_await fn(std::forward<Args>(args)...);
        co_return;
    } else if constexpr (std::is_same_v<Inner, HttpError>) {
        HttpError error = co_await await_handler_call<HttpError>(fn, std::forward<Args>(args)...);
        co_await write_adapted_handler_result(res, std::move(error));
        co_return;
    } else if constexpr (is_json_result_type<Inner>::value) {
        Inner result = co_await await_handler_call<Inner>(fn, std::forward<Args>(args)...);
        co_await write_adapted_handler_result(res, std::move(result));
        co_return;
    } else {
        static_assert(sizeof(Fn) == 0, "server handler must return capy::task<void | HttpError | JsonResult<T>>");
    }
}

template <typename Fn> Handler make_adapted_handler(Fn &&fn) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    return Handler([held](Request &req, Response &res) -> capy::task<void> {
        co_await invoke_adapted_callable(*held, res, req, res);
    });
}

} // namespace detail

} // namespace simple_http
