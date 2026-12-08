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
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/response.h"

namespace simple_http {

// The common application error envelope. `details` is optional and omitted when
// empty; a client can rely on `code` being stable and machine-readable.
struct JsonError {
    std::string code;
    std::string message;
    std::optional<std::string> details;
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

namespace detail {

inline void json_escape_into(std::string &out, std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    static constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0x0f]);
                    out.push_back(hex[c & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
            }
            ++i;
            continue;
        }

        std::size_t len = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
        }
        bool valid = len != 0 && i + len <= text.size();
        if (valid) {
            for (std::size_t j = 1; j < len; ++j) {
                valid = valid && (static_cast<unsigned char>(text[i + j]) & 0xC0) == 0x80;
            }
            if (valid) {
                const auto c1 = static_cast<unsigned char>(text[i + 1]);
                valid = !((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 > 0x9F) || (c == 0xF0 && c1 < 0x90) ||
                          (c == 0xF4 && c1 > 0x8F));
            }
        }
        if (valid) {
            out.append(text.data() + i, len);
            i += len;
        } else {
            out += "\xEF\xBF\xBD"; // U+FFFD
            ++i;
        }
    }
}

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
    if (body.details) {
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

// Serializes `body` as JSON with `status_code`.
inline capy::task<Error> async_write_error(Response &res, int status_code, JsonError body) {
    res.status(status_code).content_type("application/json");
    co_return co_await res.send(render_json_error(body));
}

// Serializes RFC 9457 problem details as application/problem+json. The `status`
// member always mirrors `status_code`, as the RFC requires.
inline capy::task<Error> async_write_problem(Response &res, int status_code, ProblemDetails problem) {
    problem.status = status_code;
    res.status(status_code).content_type("application/problem+json");
    co_return co_await res.send(render_problem_details(problem));
}

} // namespace simple_http
