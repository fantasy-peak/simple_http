#pragma once

// JWT bearer middleware (token extraction, Skip/ErrorHandler hooks, scope/role
// gates). Verification/signing primitives and JwtConfig live in auth/jwt.h and
// stay usable without HTTP middleware.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/auth/jwt.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/json_escape.h"
#include "simple_http/detail/auth.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

// The auth scheme used by the jwt() middleware on this request, so
// require_scope/require_role can emit a matching challenge when configured
// with a custom scheme.
struct JwtAuthScheme {
    std::string scheme;
};

// HTTP middleware configuration: verification settings plus token extraction
// and request-policy hooks.
struct JwtMiddlewareConfig {
    // Verification/signing configuration (algorithms, keys, issuer, audience,
    // leeway, remote JWKS, ...).
    JwtConfig verification;
    // Where the compact JWS arrives, and the scheme to strip. Used when
    // token_lookup is empty.
    std::string header_name{field::authorization};
    std::string scheme{"Bearer"};
    // When true, a request without credentials passes through anonymously;
    // require_scope/require_role can still reject it later. An invalid token
    // is always 401.
    bool optional{false};
    // Echo-style lookup spec; when non-empty overrides header_name/scheme.
    // Example: "header:Authorization:Bearer ,cookie:jwt,query:token".
    std::string token_lookup;
    // Per-request bypass (Echo Skipper / Fiber Next).
    AuthSkip skip;
    // Custom failure response. Return true if the hook wrote the response.
    AuthErrorHandler error_handler;
};

// The verified identity published by the jwt() middleware.
inline const JwtClaims *claims(const Request &req) {
    auto state = req.get_request_state<JwtClaims>();
    return state ? state.get() : nullptr;
}

inline const JwtClaims *principal(const Request &req) { return claims(req); }

namespace middleware {

// Writes the 401/403 JSON body and the RFC 6750 challenge. `challenge` is the
// WWW-Authenticate value: a plain "Bearer" when credentials were absent
// (RFC 6750 §3.1 says not to include an error code then), otherwise the
// matching error code. The message comes from the fixed library error
// category, so it needs no JSON escaping.
inline capy::task<void> jwt_reject(Response &res, int code, std::string_view message, std::string_view challenge) {
    if (!challenge.empty()) {
        res.header(std::string{field::www_authenticate}, std::string{challenge});
    }
    res.status(code).content_type("application/json");
    std::string body = "{\"code\":\"";
    body += code == status::unauthorized ? "unauthorized" : "forbidden";
    body += "\",\"message\":\"";
    simple_http::detail::json_escape_into(body, message);
    body += "\"}";
    co_await res.send(std::move(body));
}

// Verifies the bearer token and publishes JwtClaims on the request. The
// verifier (PEM key import, JWKS parse) is built once, when the middleware is
// constructed.
inline Middleware jwt(JwtMiddlewareConfig config = {}) {
    std::vector<simple_http::detail::AuthLookup> lookups;
    if (!config.token_lookup.empty()) {
        lookups = simple_http::detail::parse_auth_lookups(config.token_lookup);
        if (lookups.empty()) {
            throw std::invalid_argument("jwt token_lookup is empty");
        }
    } else {
        std::string prefix;
        if (!config.scheme.empty()) {
            prefix = config.scheme;
            prefix.push_back(' ');
        }
        lookups.push_back(simple_http::detail::AuthLookup{simple_http::detail::AuthSource::Header, config.header_name,
                                                          std::move(prefix)});
    }
    const std::string challenge_scheme = config.scheme.empty() ? std::string{"Bearer"} : config.scheme;
    const bool optional = config.optional;
    auto skip = std::move(config.skip);
    auto error_handler = std::move(config.error_handler);
    auto verifier = std::make_shared<JwtVerifier>(std::move(config.verification));

    return [verifier = std::move(verifier), lookups = std::move(lookups), challenge_scheme, optional,
            skip = std::move(skip),
            error_handler = std::move(error_handler)](Request &req, Response &res, Next next) -> capy::task<void> {
        req.set_request_state(std::make_shared<JwtAuthScheme>(JwtAuthScheme{challenge_scheme}));
        if (skip && skip(req)) {
            co_await next();
            co_return;
        }
        const auto reject = [&](const Error &ec, int code, std::string_view message,
                                std::string_view challenge) -> capy::task<void> {
            if (error_handler) {
                if (co_await error_handler(req, res, ec)) {
                    co_return;
                }
            }
            co_return co_await jwt_reject(res, code, message, challenge);
        };

        auto [lookup_ec, found] = co_await simple_http::detail::find_credential(req, lookups, 64 * 1024);
        if (lookup_ec) {
            co_await reject(make_error_code(JwtErrc::malformed), status::unauthorized, "invalid bearer token",
                            challenge_scheme);
            co_return;
        }
        if (found.status == simple_http::detail::LookupResult::Status::Missing) {
            if (optional) {
                co_await next();
                co_return;
            }
            co_await reject(make_error_code(AuthErrc::missing_credentials), status::unauthorized,
                            "missing bearer token", challenge_scheme);
            co_return;
        }
        if (found.status == simple_http::detail::LookupResult::Status::Malformed) {
            co_await reject(make_error_code(AuthErrc::malformed_credentials), status::unauthorized,
                            "invalid authorization scheme", challenge_scheme);
            co_return;
        }

        Result<JwtClaims> result{Error{}, JwtClaims{}};
        if (req.io_context() != nullptr) {
            result = co_await verifier->verify_async(*req.io_context(), found.value, now_unix());
        } else {
            result = verifier->verify(found.value, now_unix());
        }
        auto &[ec, verified] = result;
        if (ec) {
            std::string challenge = challenge_scheme;
            challenge += " error=\"invalid_token\"";
            co_await reject(ec, status::unauthorized, ec.message(), challenge);
            co_return;
        }
        req.set_request_state(std::make_shared<JwtClaims>(std::move(verified)));
        co_await next();
    };
}

inline std::string jwt_challenge_scheme(const Request &req) {
    if (auto state = req.get_request_state<JwtAuthScheme>(); state && !state->scheme.empty()) {
        return state->scheme;
    }
    return "Bearer";
}

inline Middleware require_scope(std::string scope) {
    return [scope = std::move(scope)](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string scheme = jwt_challenge_scheme(req);
        const JwtClaims *identity = claims(req);
        if (!identity) {
            co_await jwt_reject(res, status::unauthorized, "authentication required", scheme);
            co_return;
        }
        if (!jwt_detail::has_scope(*identity, scope)) {
            co_await jwt_reject(res, status::forbidden, "insufficient scope", scheme + " error=\"insufficient_scope\"");
            co_return;
        }
        co_await next();
    };
}

inline Middleware require_role(std::string role) {
    return [role = std::move(role)](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string scheme = jwt_challenge_scheme(req);
        const JwtClaims *identity = claims(req);
        if (!identity) {
            co_await jwt_reject(res, status::unauthorized, "authentication required", scheme);
            co_return;
        }
        if (!jwt_detail::has_role(*identity, role)) {
            co_await jwt_reject(res, status::forbidden, "insufficient role", scheme + " error=\"insufficient_scope\"");
            co_return;
        }
        co_await next();
    };
}

} // namespace middleware

} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE
