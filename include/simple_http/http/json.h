#pragma once

// JSON helpers for the coroutine-native backend: read a request body into a
// glaze-reflected struct and serialize a struct into a response.
//
//     struct Pet { std::int64_t id{}; std::string name; };
//
//     auto [ec, pet] = co_await simple_http::async_read_json_body<Pet>(req);
//     if (ec) {
//         res.status(simple_http::status::bad_request);
//         co_await res.send("{}");
//         co_return;
//     }
//     co_await simple_http::async_write_json(res, *pet, simple_http::status::created);
//
// This is the coroutine counterpart of the Asio tree's proto/json.h. Everything
// here is gated on SIMPLE_HTTP_HAS_GLAZE (core/glaze_support.h); a build without
// glaze does not see these helpers.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <cstddef>
#include <optional>
#include <type_traits>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/mime.h"
#include "simple_http/http/body.h"
#include "simple_http/http/error_body.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"

namespace simple_http {

// Handler result that either holds a success value (serialized by glaze) or an
// HttpError. status == 0 means "use 200". The single-argument constructors are
// intentionally implicit so a handler can write `co_return value;` or
// `co_return HttpError{...};`.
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

inline int normalize_json_result_status(int value, int fallback) noexcept {
    if (value != 0) {
        return is_valid_http_status(value) ? value : status::internal_server_error;
    }
    return is_valid_http_status(fallback) ? fallback : status::internal_server_error;
}

} // namespace detail

// Reads the whole request body and parses it as JSON into T (glaze reflection).
// A body read failure surfaces as the underlying error; an unparseable or
// type-mismatched body is invalid_argument, leaving the caller to answer 400.
// `max_bytes == 0` means "no extra limit" (the engine's framing limits apply).
template <typename T> capy::task<Result<T>> async_read_json_body(Request &request, std::size_t max_bytes = 0) {
    static_assert(!detail::has_non_owning_view_fields<T>(),
                  "async_read_json_body<T>: non-owning view fields (string_view/span) would dangle; use std::string");
    auto [ec, raw] = co_await request.body().read_all(max_bytes);
    if (ec) {
        co_return Result<T>{ec, T{}};
    }
    constexpr simple_http::detail::StrictJsonOpts strict_json{};
    T value{};
    if (glz::read<strict_json>(value, raw)) {
        co_return Result<T>{make_error_code(std::errc::invalid_argument), T{}};
    }
    co_return Result<T>{Error{}, std::move(value)};
}

// Serializes `value` (glaze reflection) and sends it as a one-shot JSON
// response with `status_code`. A value glaze cannot represent is reported as
// invalid_argument and leaves the response untouched.
template <typename T> capy::task<Error> async_write_json(Response &response, const T &value, int status_code) {
    auto json = glz::write_json(value);
    if (!json) {
        co_return make_error_code(std::errc::invalid_argument);
    }
    response.status(status_code);
    if (!response.headers().contains(field::content_type)) {
        response.content_type(mime::app_json);
    }
    co_return co_await response.send(std::move(*json));
}

template <typename T> capy::task<Error> async_write_json(Response &response, const T &value) {
    co_return co_await async_write_json(response, value, status::ok);
}

// ADL customization for auto-wrapped route handlers returning JsonResult<T>:
// serialize the value as application/json or render the HttpError envelope.
template <class T> capy::task<void> write_adapted_handler_result(Response &res, JsonResult<T> result) {
    HttpError error = std::move(result.error);
    if (!error.failed() && !result.value.has_value()) {
        error = HttpError{.status = status::internal_server_error,
                          .code = "missing_result_value",
                          .message = "handler produced no value"};
    }
    if (error.failed()) {
        if (res.started()) {
            res.sink().close_after();
            co_return;
        }
        (void)co_await render_http_error(res, std::move(error));
        co_return;
    }
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    auto json = glz::write_json(*result.value);
    if (!json) {
        (void)co_await render_http_error(res, HttpError{.status = status::internal_server_error,
                                                        .code = "serialization_failed",
                                                        .message = "failed to serialize response body"});
        co_return;
    }
    res.status(detail::normalize_json_result_status(result.status, status::ok));
    // Preserve any Content-Type the handler chose (for example a charset
    // parameter) instead of appending a duplicate header.
    if (!res.headers().contains(field::content_type)) {
        res.content_type("application/json");
    }
    (void)co_await res.send(std::move(*json));
    co_return;
}

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE
