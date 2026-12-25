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
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/mime.h"
#include "simple_http/http/body.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

// Reads the whole request body and parses it as JSON into T (glaze reflection).
// A body read failure surfaces as the underlying error; an unparseable or
// type-mismatched body is invalid_argument, leaving the caller to answer 400.
// `max_bytes == 0` means "no extra limit" (the engine's framing limits apply).
template <typename T> capy::task<Result<T>> async_read_json_body(Request &request, std::size_t max_bytes = 0) {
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

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE
