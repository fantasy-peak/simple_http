#pragma once

// API-key authentication, aligned with Echo's KeyAuth and Fiber's KeyAuth:
//
//   * TokenLookup syntax (`<source>:<name>[:<prefix>]`, comma-separated) over
//     headers, query parameters, cookies and urlencoded form fields;
//   * static keys compared in constant time, or an async Validator
//     (including the lookup source) for database-backed keys;
//   * RFC 6750-style 401 challenge, optional anonymous pass-through, custom
//     error handler and per-request Skip predicate.
//
//     router.use(simple_http::middleware::key_auth(KeyAuthConfig{
//         .key_lookup = "header:X-API-Key,query:api_key",
//         .keys = {"service-key-1", "service-key-2"},
//     }));
//     // handler:
//     const auto *key = simple_http::api_key(req);
//
// Form lookups consume the request body (bounded by max_form_bytes) and
// install a replay reader, so the handler still sees the complete payload.
// Note that keys in query strings tend to end up in access logs; prefer the
// header or cookie sources unless the API contract requires otherwise.

#include <cstddef>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/detail/auth.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

// The validated API key published by key_auth().
struct ApiKeyIdentity {
    std::string key;
    std::string source; // header/query/cookie/form
    std::string name;   // configured field name
};

inline const ApiKeyIdentity *api_key(const Request &req) {
    auto state = req.get_request_state<ApiKeyIdentity>();
    return state ? state.get() : nullptr;
}

using KeyAuthValidator =
    std::function<capy::task<bool>(const Request &, std::string_view key, std::string_view source)>;

struct KeyAuthConfig {
    // Echo-compatible lookup spec. Sources: header, query, cookie, form.
    // Default: `Authorization: Bearer <key>`.
    std::string key_lookup{"header:Authorization:Bearer "};
    // Static valid keys. Constant-time matched.
    std::vector<std::string> keys;
    // Custom check; replaces `keys` when set. `source` is `"source:name"`
    // (e.g. "header:X-API-Key"). Runs on the request executor and may suspend.
    KeyAuthValidator validator;
    // Per-request bypass (Echo Skipper / Fiber Next).
    AuthSkip skip;
    // Custom failure response. Return true if the hook wrote the response.
    AuthErrorHandler error_handler;
    // Realm used in the default WWW-Authenticate challenge.
    std::string realm{"Restricted"};
    // Raw challenge override. Empty derives Bearer/ApiKey from the lookups.
    std::string challenge;
    // Missing credentials call next() anonymously instead of 401. An invalid
    // key supplied by the client is still rejected.
    bool optional{false};
    // Largest urlencoded form body buffered for a `form:` lookup.
    std::size_t max_form_bytes{64 * 1024};
};

namespace middleware {

inline Middleware key_auth(KeyAuthConfig config) {
    if (!config.validator && config.keys.empty()) {
        throw std::invalid_argument("key_auth requires keys or a validator");
    }
    auto lookups = simple_http::detail::parse_auth_lookups(config.key_lookup);
    if (lookups.empty()) {
        throw std::invalid_argument("key_auth requires at least one lookup");
    }

    // Derive the default challenge from the configured lookups: a Bearer
    // Authorization scheme produces an RFC 6750 challenge; anything else gets
    // an ApiKey scheme so the response still names the credential type.
    bool bearer = false;
    for (const auto &lookup : lookups) {
        if (lookup.source == simple_http::detail::AuthSource::Header && iequals_ci(lookup.name, field::authorization)) {
            if (lookup.prefix.empty() || iequals_ci(lookup.prefix, "Bearer ")) {
                bearer = true;
            }
        }
    }
    const std::string base_challenge =
        !config.challenge.empty()
            ? config.challenge
            : (std::string{bearer ? "Bearer" : "ApiKey"} + " realm=" +
               simple_http::detail::quote_auth_param(config.realm.empty() ? std::string_view{"Restricted"}
                                                                          : std::string_view{config.realm}));
    const std::string missing_challenge = base_challenge;
    const std::string invalid_challenge =
        config.challenge.empty() && bearer ? base_challenge + ", error=\"invalid_token\"" : base_challenge;

    auto keys = std::move(config.keys);
    auto validator = std::move(config.validator);
    auto skip = std::move(config.skip);
    auto error_handler = std::move(config.error_handler);
    const bool optional = config.optional;
    const std::size_t max_form_bytes = config.max_form_bytes;

    return [lookups = std::move(lookups), keys = std::move(keys), validator = std::move(validator),
            skip = std::move(skip), error_handler = std::move(error_handler), missing_challenge, invalid_challenge,
            optional, max_form_bytes](Request &req, Response &res, Next next) -> capy::task<void> {
        if (skip && skip(req)) {
            co_await next();
            co_return;
        }
        const auto fail = [&](const Error &ec, std::string_view message,
                              std::string_view challenge) -> capy::task<void> {
            if (error_handler) {
                if (co_await error_handler(req, res, ec)) {
                    co_return;
                }
            }
            co_return co_await simple_http::detail::send_auth_reject(res, status::unauthorized, "unauthorized", message,
                                                                     challenge);
        };

        auto [ec, found] = co_await simple_http::detail::find_credential(req, lookups, max_form_bytes);
        if (ec) {
            co_await fail(make_error_code(AuthErrc::malformed_credentials), "invalid api key lookup",
                          invalid_challenge);
            co_return;
        }
        if (found.status == simple_http::detail::LookupResult::Status::Missing) {
            if (optional) {
                co_await next();
                co_return;
            }
            co_await fail(make_error_code(AuthErrc::missing_credentials), "missing api key", missing_challenge);
            co_return;
        }
        if (found.status == simple_http::detail::LookupResult::Status::Malformed || found.value.empty()) {
            co_await fail(make_error_code(AuthErrc::malformed_credentials), "invalid api key", invalid_challenge);
            co_return;
        }

        bool ok = false;
        if (validator) {
            const std::string source = found.source + ":" + found.name;
            ok = co_await validator(req, found.value, source);
        } else {
            // Check every key so timing does not reveal which prefix matched.
            for (const auto &candidate : keys) {
                const bool equal = constant_time_equal(candidate, found.value);
                ok = ok || equal;
            }
        }
        if (!ok) {
            co_await fail(make_error_code(AuthErrc::invalid_credentials), "invalid api key", invalid_challenge);
            co_return;
        }
        req.set_request_state(std::make_shared<ApiKeyIdentity>(ApiKeyIdentity{found.value, found.source, found.name}));
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
