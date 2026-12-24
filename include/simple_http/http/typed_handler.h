#pragma once

// Optional typed-error adapters for coroutine handlers (glaze-free).
//
// The core Handler stays `task<void>(Request&, Response&)`. Application code
// that prefers returning errors uses make_typed_handler() for response-writing
// handlers. JsonResult<T> and make_json_handler<T>() live in json_handler.h,
// which is gated on SIMPLE_HTTP_HAS_GLAZE, so including this header never pulls
// glaze. Extraction wrappers reuse the same HttpError path.
//
//     router.get("/users/{id}", make_typed_handler(
//         [](Request &req, Response &res) -> capy::task<HttpError> {
//             res.status(200).content_type("text/plain");
//             co_await res.send("ok");
//             co_return HttpError{};
//         }));
//
// Once a response has started (res.started()), a returned error can only close
// the connection; it never rewrites an already-sent status or body.

#include <memory>
#include <type_traits>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"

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

// Whether a handler invocation result is one of the supported shapes: void,
// HttpError, or (with json_handler.h) JsonResult<T>, directly or wrapped in
// capy::task<...>.
template <class R> struct handler_result_supported {
    using inner = handler_return_traits<R>::inner;
    static constexpr bool value = std::is_void_v<R> || std::is_void_v<inner> || std::is_same_v<inner, HttpError> ||
                                  is_json_result_type<inner>::value;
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

template <class R>
concept http_error_return = !std::is_void_v<R> && std::is_same_v<typename handler_return_traits<R>::inner, HttpError>;

template <class R>
concept mapper_return = std::is_same_v<R, capy::task<Error>> || std::is_same_v<R, capy::task<void>>;

// Mapper: (Response&, const HttpError&) -> capy::task<Error> or capy::task<void>
template <class Mapper>
concept error_mapper = requires(Mapper &mapper, Response &res, const HttpError &error) {
    { mapper(res, error) } -> mapper_return;
};

template <class Fn>
concept typed_handler_fn = requires(Fn &fn, Request &req, Response &res) {
    { fn(req, res) } -> http_error_return;
};

template <class Mapper>
    requires error_mapper<Mapper>
capy::task<void> respond_http_error(Response &res, HttpError error, Mapper &&mapper) {
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    (void)co_await std::forward<Mapper>(mapper)(res, error);
    co_return;
}

} // namespace detail

// Response-writing typed handler:
//   Fn: (Request&, Response&) -> capy::task<HttpError>  (or HttpError directly)
template <class Fn>
    requires detail::typed_handler_fn<Fn>
Handler make_typed_handler(Fn fn) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::move(fn));
    return Handler([held](Request &req, Response &res) -> capy::task<void> {
        HttpError error = co_await detail::await_handler_call<HttpError>(*held, req, res);
        if (!error.failed()) {
            co_return;
        }
        co_await detail::respond_http_error(res, std::move(error), &render_http_error);
    });
}

template <class Fn, class Mapper>
    requires detail::typed_handler_fn<Fn> && detail::error_mapper<Mapper>
Handler make_typed_handler(Fn fn, Mapper mapper) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::move(fn));
    auto map = std::make_shared<std::decay_t<Mapper>>(std::move(mapper));
    return Handler([held, map](Request &req, Response &res) -> capy::task<void> {
        HttpError error = co_await detail::await_handler_call<HttpError>(*held, req, res);
        if (!error.failed()) {
            co_return;
        }
        co_await detail::respond_http_error(res, std::move(error), *map);
    });
}

} // namespace simple_http
