#pragma once

// HTTP Basic Authentication (RFC 7617), aligned with the Go framework
// middleware surface (Gin Accounts/realm, Echo Validator/Skipper, Fiber
// hashed Users/Charset/authorization hook):
//
//   * a static username/password map (plaintext or `{SHA256}` / `{SHA512}`
//     base64 digests, compared in constant time);
//   * an optional async Validator(req, user, password) for database / LDAP /
//     bcrypt lookups;
//   * configurable realm / charset / proxy mode (407 + Proxy-Authenticate);
//   * a Skip predicate and an ErrorHandler hook for custom failure bodies.
//
// On success the authenticated username is published on the request:
//
//     const auto *user = simple_http::basic_auth_user(req);
//     std::string who = user ? user->username : "";
//
// The single-pair `basic_auth(user, pass)` overload keeps its original
// behaviour (realm "restricted").

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#include <openssl/evp.h>

#include "simple_http/core/async_types.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/detail/auth.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {

// The authenticated identity published by basic_auth().
struct BasicAuthIdentity {
    std::string username;
};

inline const BasicAuthIdentity *basic_auth_user(const Request &req) {
    auto state = req.get_request_state<BasicAuthIdentity>();
    return state ? state.get() : nullptr;
}

namespace middleware_detail {

inline bool basic_digest(std::string_view text, const EVP_MD *md, std::string &out) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    if (EVP_Digest(text.data(), text.size(), digest, &length, md, nullptr) != 1) {
        return false;
    }
    out.assign(reinterpret_cast<const char *>(digest), length);
    return true;
}

// Verifies one configured credential value. Accepted formats mirror Fiber's
// BasicAuth (without bundling bcrypt): `{SHA256}<base64>` and
// `{SHA512}<base64>` compare a digest in constant time; anything else is a
// plaintext password compared in constant time. Invalid hash encodings fail
// closed rather than falling back to plaintext.
inline bool verify_basic_secret(std::string_view configured, std::string_view supplied) {
    const auto hashed = [&](std::string_view prefix, const EVP_MD *md,
                            std::size_t expected_len) -> std::optional<bool> {
        if (configured.size() < prefix.size() || !iequals_ci(configured.substr(0, prefix.size()), prefix)) {
            return std::nullopt;
        }
        const auto decoded = base64_decode_strict(configured.substr(prefix.size()));
        if (!decoded || decoded->size() != expected_len) {
            return false;
        }
        std::string digest;
        if (!basic_digest(supplied, md, digest)) {
            return false;
        }
        return constant_time_equal(*decoded, digest);
    };
    if (const auto result = hashed("{SHA256}", EVP_sha256(), 32); result.has_value()) {
        return *result;
    }
    if (const auto result = hashed("{SHA512}", EVP_sha512(), 64); result.has_value()) {
        return *result;
    }
    return constant_time_equal(configured, supplied);
}

inline bool check_basic_users(const std::unordered_map<std::string, std::string> &users, std::string_view username,
                              std::string_view password, std::string &matched_user) {
    bool ok = false;
    for (const auto &[name, secret] : users) {
        // Always verify every entry so an unknown username costs roughly the
        // same as a known one.
        const bool name_match = constant_time_equal(name, username);
        const bool secret_match = verify_basic_secret(secret, password);
        if (name_match && secret_match) {
            ok = true;
            matched_user = name;
        }
    }
    return ok;
}

} // namespace middleware_detail

struct BasicAuthConfig {
    // Realm in the challenge. Empty uses the default "Restricted".
    std::string realm{"Restricted"};
    // Optional charset parameter (e.g. "UTF-8"). Empty omits it.
    std::string charset{};
    // Static credentials. Values may be plaintext or `{SHA256}` / `{SHA512}`
    // base64 digests.
    std::unordered_map<std::string, std::string> users;
    // Custom credential check. When set, `users` is ignored. Runs on the
    // request executor and may suspend (database lookup).
    std::function<capy::task<bool>(const Request &, std::string_view username, std::string_view password)> validator;
    // Per-request bypass (Echo Skipper / Fiber Next), e.g. health checks.
    detail::SkipPredicate skip;
    // Custom failure response. Return true if the hook wrote the response.
    AuthErrorHandler error_handler;
    // Authenticate Proxy-Authorization and answer 407 when true (Gin's
    // BasicAuthForProxy).
    bool proxy{false};
};

namespace detail {

inline std::string basic_challenge(const std::string &realm, const std::string &charset) {
    std::string out = "Basic realm=";
    out += quote_auth_param(realm.empty() ? std::string_view{"Restricted"} : std::string_view{realm});
    if (!charset.empty()) {
        out += ", charset=";
        out += quote_auth_param(charset);
    }
    return out;
}

} // namespace detail

namespace middleware {

namespace detail_basic {
inline capy::task<void> reject_basic(Request &req, Response &res, bool proxy, const AuthErrorHandler &error_handler,
                                     const Error &ec, std::string_view challenge) {
    if (error_handler) {
        if (co_await error_handler(req, res, ec)) {
            co_return;
        }
    }
    if (proxy) {
        res.header(std::string{field::proxy_authenticate}, std::string{challenge});
    } else {
        res.header(std::string{field::www_authenticate}, std::string{challenge});
    }
    res.header(std::string{field::cache_control}, "no-store");
    res.status(proxy ? status::proxy_authentication_required : status::unauthorized);
    res.content_type("text/plain");
    co_await res.send("unauthorized");
}
} // namespace detail_basic

// RFC 7617 middleware with the full configuration surface.
inline Middleware basic_auth(BasicAuthConfig config) {
    if (!config.validator && config.users.empty()) {
        throw std::invalid_argument("basic_auth requires users or a validator");
    }
    // Build the challenge once at construction.
    const std::string challenge = simple_http::detail::basic_challenge(config.realm, config.charset);
    const bool proxy = config.proxy;
    auto users = std::move(config.users);
    auto validator = std::move(config.validator);
    auto skip = std::move(config.skip);
    auto error_handler = std::move(config.error_handler);

    return [users = std::move(users), validator = std::move(validator), skip = std::move(skip),
            error_handler = std::move(error_handler), challenge,
            proxy](Request &req, Response &res, Next next) -> capy::task<void> {
        if (skip && skip(req)) {
            co_await next();
            co_return;
        }
        const auto reject = [&](const Error &ec) -> capy::task<void> {
            co_return co_await detail_basic::reject_basic(req, res, proxy, error_handler, ec, challenge);
        };

        const std::string_view header_name = proxy ? field::proxy_authorization : field::authorization;
        const auto header = req.header(header_name);
        if (!header || header->empty()) {
            co_await reject(make_error_code(AuthErrc::missing_credentials));
            co_return;
        }
        constexpr std::string_view scheme = "Basic ";
        if (header->size() <= scheme.size() || !iequals_ci(header->substr(0, scheme.size()), scheme)) {
            co_await reject(make_error_code(AuthErrc::malformed_credentials));
            co_return;
        }
        const auto decoded = base64_decode_strict(header->substr(scheme.size()));
        if (!decoded) {
            co_await reject(make_error_code(AuthErrc::malformed_credentials));
            co_return;
        }
        const std::size_t colon = decoded->find(':');
        if (colon == std::string::npos) {
            co_await reject(make_error_code(AuthErrc::malformed_credentials));
            co_return;
        }
        const std::string_view username{decoded->data(), colon};
        const std::string_view password{decoded->data() + colon + 1, decoded->size() - colon - 1};

        bool ok = false;
        std::string matched_user;
        if (validator) {
            ok = co_await validator(req, username, password);
            matched_user.assign(username);
        } else {
            ok = middleware_detail::check_basic_users(users, username, password, matched_user);
        }
        if (!ok) {
            co_await reject(make_error_code(AuthErrc::invalid_credentials));
            co_return;
        }
        req.set_request_state(std::make_shared<BasicAuthIdentity>(BasicAuthIdentity{std::move(matched_user)}));
        co_await next();
    };
}

// Convenience overload matching Gin's Accounts map.
inline Middleware basic_auth(std::unordered_map<std::string, std::string> users, std::string realm = "Restricted") {
    BasicAuthConfig config;
    config.users = std::move(users);
    config.realm = std::move(realm);
    return basic_auth(std::move(config));
}

// Original single-pair overload: realm "restricted" and the historical
// plaintext response body are kept verbatim for compatibility.
inline Middleware basic_auth(std::string username, std::string password) {
    const std::string expected = username + ":" + password;
    std::string user = std::move(username);
    return [expected, user = std::move(user)](Request &req, Response &res, Next next) -> capy::task<void> {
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
        req.set_request_state(std::make_shared<BasicAuthIdentity>(BasicAuthIdentity{user}));
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
