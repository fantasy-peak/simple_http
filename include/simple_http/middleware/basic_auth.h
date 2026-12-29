#pragma once

#include <string>
#include <string_view>

#include "simple_http/core/base64.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

// ---------------------------------------------------------------------------
// basic_auth (RFC 7617)
// ---------------------------------------------------------------------------

inline Middleware basic_auth(std::string username, std::string password) {
    const std::string expected = username + ":" + password;
    return [expected](Request &req, Response &res, Next next) -> capy::task<void> {
        bool ok = false;
        if (const auto auth = req.header(field::authorization)) {
            constexpr std::string_view scheme = "Basic ";
            if (auth->size() > scheme.size() && iequals_ci(auth->substr(0, scheme.size()), scheme)) {
                // Strict: trailing junk must not decode to the same credential.
                const auto decoded = base64_decode_strict(auth->substr(scheme.size()));
                ok = decoded.has_value() && constant_time_equal(*decoded, expected);
            }
        }
        if (!ok) {
            res.header(std::string{field::www_authenticate}, "Basic realm=\"restricted\"");
            res.status(status::unauthorized);
            res.content_type("text/plain");
            co_await res.send("unauthorized");
            co_return;
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
