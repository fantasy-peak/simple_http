#pragma once

// Glaze-backed typed handler helpers: JsonResult<T> and make_json_handler<T>().
//
// Kept separate from typed_handler.h so the glaze-free adapter never pulls
// <glaze/glaze.hpp>. When SIMPLE_HTTP_HAS_GLAZE is 0 this header defines
// nothing, matching json.h.

#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "simple_http/core/glaze_support.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/typed_handler.h"

namespace simple_http {

#if SIMPLE_HTTP_HAS_GLAZE

// Handler result that either holds a success value (serialized by glaze) or an
// HttpError. status == 0 means "use the adapter's default status". The
// single-argument constructors are intentionally implicit so a handler can
// write `co_return value;` or `co_return HttpError{...};`.
template <class T> struct JsonResult {
    std::optional<T> value;
    HttpError error;
    int status{0};

    JsonResult(T v, int s = 0) : value(std::move(v)), status(s) {}
    JsonResult(HttpError e) : error(std::move(e)) {}

    static JsonResult ok(T v, int s = 0) { return JsonResult(std::move(v), s); }
    static JsonResult fail(HttpError e) { return JsonResult(std::move(e)); }
};

namespace detail {

template <class T> struct is_json_result_type<JsonResult<T>> : std::true_type {};

template <class R, class T>
concept json_result_return = std::is_same_v<typename handler_return_traits<R>::inner, JsonResult<T>>;

template <class Fn, class T>
concept json_handler_fn = requires(Fn &fn, Request &req, Response &res) {
    { fn(req, res) } -> json_result_return<T>;
};

inline int normalize_success_status(int value, int fallback) noexcept {
    if (value != 0) {
        return is_valid_http_status(value) ? value : status::internal_server_error;
    }
    return is_valid_http_status(fallback) ? fallback : status::internal_server_error;
}

template <class T, class Mapper>
    requires error_mapper<Mapper>
capy::task<void> respond_json_result(Response &res, JsonResult<T> result, Mapper &&mapper, int default_status) {
    HttpError error = std::move(result.error);
    if (!error.failed() && !result.value.has_value()) {
        error = HttpError{.status = status::internal_server_error,
                          .code = "missing_result_value",
                          .message = "handler produced no value"};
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
        co_await respond_http_error(res,
                                    HttpError{.status = status::internal_server_error,
                                              .code = "serialization_failed",
                                              .message = "failed to serialize response body"},
                                    std::forward<Mapper>(mapper));
        co_return;
    }
    res.status(normalize_success_status(result.status, default_status));
    // Preserve any Content-Type the handler chose (for example a charset
    // parameter) instead of appending a duplicate header.
    if (!res.headers().contains(field::content_type)) {
        res.content_type("application/json");
    }
    (void)co_await res.send(std::move(*json));
    co_return;
}

template <class T, class Fn, class Mapper>
    requires json_handler_fn<Fn, T> && error_mapper<Mapper>
Handler make_json_handler_impl(Fn fn, Mapper mapper, int default_status) {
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
template <class T, class Fn>
    requires detail::json_handler_fn<Fn, T>
Handler make_json_handler(Fn fn, int default_status = status::ok) {
    return detail::make_json_handler_impl<T>(std::move(fn), &render_http_error, default_status);
}

template <class T, class Fn, class Mapper>
    requires detail::json_handler_fn<Fn, T> && detail::error_mapper<Mapper>
Handler make_json_handler(Fn fn, Mapper mapper, int default_status = status::ok) {
    return detail::make_json_handler_impl<T>(std::move(fn), std::move(mapper), default_status);
}

#endif // SIMPLE_HTTP_HAS_GLAZE

} // namespace simple_http
