#pragma once

// Optional typed-error and JSON-result adapters for coroutine handlers.
//
// The core Handler stays `task<void>(Request&, Response&)`. Application code
// that prefers returning errors uses make_typed_handler() for response-writing
// handlers, or make_json_handler<T>() (glaze-gated) to serialize a value on
// success. Extraction wrappers reuse the same HttpError / JsonResult paths.
//
//     router.get("/users/{id}", make_json_handler<User>(
//         [&repo](Request &req, Response &) -> capy::task<JsonResult<User>> {
//             auto user = co_await repo.find(req.path_param("id"));
//             if (!user) co_return HttpError{404, "user_not_found", "no such user"};
//             co_return *user;
//         }));
//
// Once a response has started (res.started()), a returned error can only close
// the connection; it never rewrites an already-sent status or body.

#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/glaze_support.h"
#include "simple_http/core/http_status.h"
#include "simple_http/error_body.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

#if SIMPLE_HTTP_HAS_GLAZE
#include "simple_http/json.h"
#endif

namespace simple_http {

#if SIMPLE_HTTP_HAS_GLAZE
// Handler result that either holds a success value (serialized by glaze) or an
// HttpError. status == 0 means "use the adapter's default status".
template <class T> struct JsonResult {
    std::optional<T> value;
    HttpError error;
    int status{0};

    JsonResult(T v, int s = 0) : value(std::move(v)), status(s) {}
    JsonResult(HttpError e) : error(std::move(e)) {}

    static JsonResult ok(T v, int s = 0) { return JsonResult(std::move(v), s); }
    static JsonResult fail(HttpError e) { return JsonResult(std::move(e)); }
};
#endif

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

#if SIMPLE_HTTP_HAS_GLAZE
template <class T> struct is_json_result_type<JsonResult<T>> : std::true_type {};
#endif

// Whether an extract/handler invocation result is one of the supported shapes:
// void, HttpError, or (with glaze) JsonResult<T>, either directly or wrapped in
// capy::task<...>.
template <class R> struct handler_result_supported {
    using inner = typename handler_return_traits<R>::inner;
    static constexpr bool value = std::is_void_v<R> || std::is_void_v<inner> || std::is_same_v<inner, HttpError>
#if SIMPLE_HTTP_HAS_GLAZE
                                  || is_json_result_type<inner>::value
#endif
        ;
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

template <class Mapper> capy::task<void> respond_http_error(Response &res, HttpError error, Mapper &&mapper) {
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    (void)co_await mapper(res, error);
    co_return;
}

inline int normalize_success_status(int value, int fallback) noexcept {
    if (value != 0) {
        return (value >= 100 && value <= 599) ? value : status::internal_server_error;
    }
    return (fallback >= 100 && fallback <= 599) ? fallback : status::internal_server_error;
}

#if SIMPLE_HTTP_HAS_GLAZE
template <class T, class Mapper>
capy::task<void> respond_json_result(Response &res, JsonResult<T> result, Mapper &&mapper, int default_status) {
    HttpError error = std::move(result.error);
    if (!error.failed() && !result.value.has_value()) {
        error = HttpError{status::internal_server_error, "missing_result_value", "handler produced no value"};
    }
    if (error.failed()) {
        co_await respond_http_error(res, std::move(error), std::forward<Mapper>(mapper));
        co_return;
    }
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    auto json = glz::write_json(*result.value);
    if (!json) {
        co_await respond_http_error(
            res, HttpError{status::internal_server_error, "serialization_failed", "failed to serialize response body"},
            std::forward<Mapper>(mapper));
        co_return;
    }
    res.status(normalize_success_status(result.status, default_status)).content_type("application/json");
    (void)co_await res.send(std::move(*json));
    co_return;
}
#endif

} // namespace detail

// Response-writing typed handler:
//   Fn: (Request&, Response&) -> capy::task<HttpError>  (or HttpError directly)
//   Mapper: (Response&, const HttpError&) -> capy::task<Error> (or task<void>)
template <class Fn> Handler make_typed_handler(Fn fn) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::move(fn));
    return Handler([held](Request &req, Response &res) -> capy::task<void> {
        HttpError error = co_await detail::await_handler_call<HttpError>(*held, req, res);
        if (!error.failed()) {
            co_return;
        }
        co_await detail::respond_http_error(res, std::move(error), &render_http_error);
    });
}

template <class Fn, class Mapper> Handler make_typed_handler(Fn fn, Mapper mapper) {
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

#if SIMPLE_HTTP_HAS_GLAZE

namespace detail {

template <class T, class Fn, class Mapper> Handler make_json_handler_impl(Fn fn, Mapper mapper, int default_status) {
    auto held = std::make_shared<std::decay_t<Fn>>(std::move(fn));
    auto map = std::make_shared<std::decay_t<Mapper>>(std::move(mapper));
    return Handler([held, map, default_status](Request &req, Response &res) -> capy::task<void> {
        JsonResult<T> result = co_await await_handler_call<JsonResult<T>>(*held, req, res);
        co_await respond_json_result(res, std::move(result), *map, default_status);
    });
}

} // namespace detail

// JSON-result handler:
//   Fn: (Request&, Response&) -> capy::task<JsonResult<T>> (or JsonResult<T>)
// A success value is serialized with glaze as application/json; an error goes
// through render_http_error() (or the supplied mapper).
template <class T, class Fn> Handler make_json_handler(Fn fn, int default_status = status::ok) {
    return detail::make_json_handler_impl<T>(std::move(fn), &render_http_error, default_status);
}

template <class T, class Fn, class Mapper>
    requires(!std::integral<std::decay_t<Mapper>>)
Handler make_json_handler(Fn fn, Mapper mapper, int default_status = status::ok) {
    return detail::make_json_handler_impl<T>(std::move(fn), std::move(mapper), default_status);
}

#endif // SIMPLE_HTTP_HAS_GLAZE

} // namespace simple_http
