#pragma once

// Unified JSON error responses and RFC 9457 "problem details" for the
// coroutine-native backend.
//
//     res.status(status::not_found);
//     co_await async_write_error(res, status::not_found, {"not_found", "no such pet"});
//     // {"code":"not_found","message":"no such pet"}
//
//     co_await async_write_problem(res, status::unprocessable_content, problem);
//     // Content-Type: application/problem+json
//
// The two envelopes have a fixed shape, so the JSON is rendered by hand; no
// JSON library is required for them.

#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/json_escape.h"
#include "simple_http/http/response.h"

namespace simple_http {

// The common application error envelope. `details` is optional and omitted when
// empty; a client can rely on `code` being stable and machine-readable.
struct JsonError {
    std::string code;
    std::string message;
    // Escaped as a JSON string.
    std::optional<std::string> details;
    // Emitted verbatim as a JSON value (an array/object, already serialized).
    // Takes precedence over `details`.
    std::optional<std::string> details_json;
};

// RFC 9457 §3 members. `type` defaults to "about:blank" as the RFC specifies for
// errors with no more specific URI; `status` is filled from the HTTP status by
// async_write_problem().
struct ProblemDetails {
    std::string type{"about:blank"};
    std::string title;
    int status{};
    std::string detail;
    std::string instance;
};

// Shared error value for handlers and extractors. status == 0 marks success
// (the handler already answered); any other status is rendered as a JSON
// error unless the caller installs a custom mapper. `details` is either an
// escaped string or, when details_is_json is true, an already-serialized JSON
// value emitted verbatim.
struct HttpError {
    int status{0};
    std::string code;
    std::string message;
    std::string details;
    bool details_is_json{false};

    [[nodiscard]] bool failed() const noexcept { return status != 0; }
    explicit operator bool() const noexcept { return failed(); }
};

namespace detail {

inline void json_string_into(std::string &out, std::string_view text) {
    out.push_back('"');
    json_escape_into(out, text);
    out.push_back('"');
}

} // namespace detail

inline std::string render_json_error(const JsonError &body) {
    std::string out = "{\"code\":";
    detail::json_string_into(out, body.code);
    out += ",\"message\":";
    detail::json_string_into(out, body.message);
    // Omit an absent details member instead of emitting null: clients treat the
    // field as optional, and the differential harness compares field by field.
    if (body.details_json && !body.details_json->empty()) {
        out += ",\"details\":";
        out += *body.details_json;
    } else if (body.details) {
        out += ",\"details\":";
        detail::json_string_into(out, *body.details);
    }
    out.push_back('}');
    return out;
}

inline std::string render_problem_details(const ProblemDetails &problem) {
    std::string out = "{\"type\":";
    detail::json_string_into(out, problem.type);
    out += ",\"title\":";
    detail::json_string_into(out, problem.title);
    out += ",\"status\":";
    out += std::to_string(problem.status);
    out += ",\"detail\":";
    detail::json_string_into(out, problem.detail);
    out += ",\"instance\":";
    detail::json_string_into(out, problem.instance);
    out.push_back('}');
    return out;
}

// Serializes `body` as JSON with `status_code`. Other headers set on the
// response by the handler/middleware are preserved; Content-Type is replaced
// (not appended) so the envelope never emits a duplicate field.
inline capy::task<Error> async_write_error(Response &res, int status_code, JsonError body) {
    res.status(status_code).replace_header(field::content_type, "application/json");
    co_return co_await res.send(render_json_error(body));
}

// Serializes RFC 9457 problem details as application/problem+json. The `status`
// member always mirrors `status_code`, as the RFC requires.
inline capy::task<Error> async_write_problem(Response &res, int status_code, ProblemDetails problem) {
    problem.status = status_code;
    res.status(status_code).replace_header(field::content_type, "application/problem+json");
    co_return co_await res.send(render_problem_details(problem));
}

// Maps a transport/domain error code onto an HttpError. invalid_argument and
// argument_out_of_domain map to 400, message_size to 413, and everything else
// to 500; code stays empty so the default renderer supplies "error".
inline HttpError http_error_from(std::error_code ec, std::string message = {}) {
    if (!ec) {
        return HttpError{};
    }
    int status_code = status::internal_server_error;
    if (ec == std::errc::invalid_argument || ec == std::errc::argument_out_of_domain) {
        status_code = status::bad_request;
    } else if (ec == std::errc::message_size) {
        status_code = status::payload_too_large;
    }
    if (message.empty()) {
        message = ec.message();
    }
    return HttpError{.status = status_code, .message = std::move(message)};
}

// Renders HttpError with the standard application/json error envelope. Takes
// the error by value so a lazily-started task never captures a reference to a
// caller's temporary.
inline capy::task<Error> render_http_error(Response &res, HttpError error) {
    const int status_code = is_valid_http_status(error.status) ? error.status : status::internal_server_error;
    JsonError body;
    body.code = error.code.empty() ? std::string{"error"} : std::move(error.code);
    body.message = error.message.empty() ? std::string{"request failed"} : std::move(error.message);
    if (!error.details.empty()) {
        if (error.details_is_json) {
            body.details_json = std::move(error.details);
        } else {
            body.details = std::move(error.details);
        }
    }
    co_return co_await async_write_error(res, status_code, std::move(body));
}

} // namespace simple_http
