#pragma once

// CSRF protection for the coroutine-native backend: the double-submit-cookie
// pattern.
//
// On a safe request (GET/HEAD/OPTIONS/TRACE) the middleware makes sure a random
// CSRF cookie exists and publishes its value on the request. The page/API reads
// it with csrf_token(req) (or reads the non-HttpOnly cookie directly) and sends
// it back in the configured header on unsafe requests. The middleware compares
// cookie and header in constant time; a mismatch is 403.
//
//     router.use(simple_http::middleware::csrf({
//         .cookie_name = "__Host-csrf",
//         .header_name = "x-csrf-token",
//     }));
//
// Double-submit is stateless and does not require a server-side session. It is
// weaker than a synchronizer token when subdomains are untrusted, so use
// `__Host-` cookies, keep the application on one origin, and combine it with
// SameSite cookies. The middleware only inspects a header (reading the body
// would consume it), so form submissions should use an adapter that copies the
// hidden field into the header.
//
// Exempt paths are for signature-verified webhooks. Do not exempt /login or any
// route that changes state just because it is unauthenticated: login CSRF is a
// real attack.

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"         // constant_time_equal
#include "simple_http/middleware/session.h" // random_token / detail::format_cookie
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {

struct CsrfToken {
    std::string value;
};

// The token for the current request, or empty when the middleware is not
// mounted. On a safe request it is the value of the CSRF cookie.
inline std::string_view csrf_token(const Request &req) {
    const auto token = req.get_request_state<CsrfToken>();
    return token ? std::string_view{token->value} : std::string_view{};
}

struct CsrfConfig {
    std::string cookie_name{"csrf"};
    std::string header_name{"x-csrf-token"};
    std::string path{"/"};
    std::string same_site{"Lax"};
    std::chrono::seconds max_age{0}; // 0 = session cookie
    bool secure{true};
    // Exact paths, or prefixes ending in '/', that skip the check (webhooks).
    std::vector<std::string> exempt_paths;
};

namespace middleware {

inline Middleware csrf(CsrfConfig config = {}) {
    return [config = std::move(config)](Request &req, Response &res, Next next) -> capy::task<void> {
        const Method method = req.method();
        const bool safe =
            method == Method::Get || method == Method::Head || method == Method::Options || method == Method::Trace;

        bool exempt = false;
        if (!safe && !config.exempt_paths.empty()) {
            // Canonicalize so `..` and encoded segments cannot bypass an exemption.
            PathError path_error = PathError::None;
            const auto normalized = decode_and_normalize(req.path(), path_error);
            const std::string_view check_path = normalized ? std::string_view{*normalized} : req.path();
            for (const auto &prefix : config.exempt_paths) {
                if (check_path == prefix || (prefix.ends_with('/') && check_path.starts_with(prefix))) {
                    exempt = true;
                    break;
                }
            }
        }

        std::string token;
        if (const auto cookie = req.cookie(config.cookie_name); cookie && !cookie->empty()) {
            token.assign(*cookie);
        } else if (safe) {
            token = random_token();
            if (auto field_value =
                    simple_http::detail::format_cookie(config.cookie_name, token, config.max_age, config.path,
                                                       config.secure, /*http_only=*/false, config.same_site)) {
                res.header(std::string{field::set_cookie}, std::move(*field_value));
            }
        }

        if (!token.empty()) {
            req.set_request_state(std::make_shared<CsrfToken>(CsrfToken{std::move(token)}));
        }

        if (!safe && !exempt) {
            const auto state = req.get_request_state<CsrfToken>();
            const auto supplied = req.header(config.header_name);
            if (!state || !supplied || !constant_time_equal(state->value, *supplied)) {
                res.status(status::forbidden);
                res.content_type("text/plain; charset=utf-8");
                co_await res.send("CSRF token invalid");
                co_return;
            }
        }

        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
