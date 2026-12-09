#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/middleware/detail/path.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {
namespace middleware {

// ---------------------------------------------------------------------------
// CORS
// ---------------------------------------------------------------------------

// A CORS policy. Every member is a plain aggregate field, so a policy reads as
// designated initializers:
//
//   router.use(middleware::cors(
//       CorsConfig{.allow_origins = {"https://app.example"}}));
//
// Installing one is what turns CORS on: there is no `enabled` flag, and an
// empty config is not a no-op (it allows any origin when no credentials are
// requested).
struct CorsConfig {
    // Origins the policy accepts: serialized "scheme://host[:port]" with no
    // trailing slash, compared whole and case-insensitively, or a subdomain
    // wildcard "https://*.example.com" / "*.example.com". Empty means any
    // origin, and a literal "*" entry means the same.
    std::vector<std::string> allow_origins{};

    // A custom allow/deny decision, consulted after allow_origins — an origin
    // accepted by either is allowed.
    std::function<bool(std::string_view origin)> allow_origin_fn{};

    // Send Access-Control-Allow-Credentials: true. "*" is illegal alongside it,
    // so with this on the request's own origin is mirrored even under an
    // any-origin policy.
    bool allow_credentials{false};

    // Methods advertised on a preflight. Empty echoes the preflight's own
    // Access-Control-Request-Method.
    std::vector<std::string> allow_methods{};

    // Request header names a browser may send. Empty echoes the preflight's
    // Access-Control-Request-Headers, up to max_echoed_request_headers bytes.
    // Non-empty is enforced: the requested list is echoed only when every name
    // on it is on this one.
    std::vector<std::string> allow_headers{};

    // Response headers a browser may read from an actual response. Empty
    // exposes none beyond the CORS-safelisted ones.
    std::vector<std::string> expose_headers{};

    // Access-Control-Max-Age on a preflight. Zero omits the field.
    std::chrono::seconds max_age{0};

    // Cap, in bytes, on an echoed Access-Control-Request-Headers value.
    std::size_t max_echoed_request_headers{1024};
};

namespace detail {

// Case-insensitive membership over a configured list.
inline bool list_contains(const std::vector<std::string> &list, std::string_view value) {
    for (const auto &item : list) {
        if (iequals_ci(item, value)) {
            return true;
        }
    }
    return false;
}

inline std::string join(const std::vector<std::string> &list, std::string_view sep) {
    std::string out;
    for (const auto &item : list) {
        if (!out.empty()) {
            out.append(sep);
        }
        out.append(item);
    }
    return out;
}

// Splits "scheme://rest" into (scheme, rest); without "://" the whole string is
// the rest with an empty scheme.
inline std::pair<std::string_view, std::string_view> split_scheme(std::string_view s) {
    const auto pos = s.find("://");
    if (pos == std::string_view::npos) {
        return {{}, s};
    }
    return {s.substr(0, pos), s.substr(pos + 3)};
}

// A subdomain wildcard in the gin-contrib/cors / rs/cors form: a leading "*."
// label matches one or more leading domain labels of the origin's host.
inline bool wildcard_match(std::string_view pattern, std::string_view origin) {
    const auto [pattern_scheme, pattern_rest] = split_scheme(pattern);
    const auto [origin_scheme, origin_rest] = split_scheme(origin);
    if (!pattern_scheme.empty() && !iequals_ci(pattern_scheme, origin_scheme)) {
        return false;
    }
    if (pattern_rest.size() < 3 || pattern_rest[0] != '*' || pattern_rest[1] != '.') {
        return false;
    }
    const std::string_view suffix = pattern_rest.substr(2);
    if (suffix.size() >= origin_rest.size()) {
        return false;
    }
    if (!iequals_ci(origin_rest.substr(origin_rest.size() - suffix.size()), suffix)) {
        return false;
    }
    const std::string_view lead = origin_rest.substr(0, origin_rest.size() - suffix.size());
    return !lead.empty() && lead.back() == '.' && lead.front() != '.';
}

// Whether the policy accepts `origin`: the configured list (empty = any, "*" =
// any, exact entries whole+case-insensitive, wildcard entries by subdomain), or
// the custom allow_origin_fn — either accepting suffices.
inline bool origin_allowed(const CorsConfig &cfg, std::string_view origin) {
    const auto &allowed = cfg.allow_origins;
    if (allowed.empty()) {
        if (cfg.allow_origin_fn) {
            return cfg.allow_origin_fn(origin);
        }
        // An empty allowlist combined with credentials cannot express a safe
        // policy: reflecting any origin would let every site read authenticated
        // responses. Fail closed.
        return !cfg.allow_credentials;
    }
    for (const auto &entry : allowed) {
        if (entry == "*" || iequals_ci(entry, origin) ||
            (entry.find('*') != std::string::npos && wildcard_match(entry, origin))) {
            return true;
        }
    }
    return cfg.allow_origin_fn && cfg.allow_origin_fn(origin);
}

// Every name in the request's comma-separated list must be on the configured
// list: a preflight is all-or-nothing.
inline bool all_headers_allowed(const std::vector<std::string> &allowed, std::string_view requested) {
    std::size_t pos = 0;
    for (;;) {
        const auto comma = requested.find(',', pos);
        const auto len = comma == std::string_view::npos ? std::string_view::npos : comma - pos;
        const std::string_view name = trim_ows(requested.substr(pos, len));
        if (!name.empty() && !list_contains(allowed, name)) {
            return false;
        }
        if (comma == std::string_view::npos) {
            return true;
        }
        pos = comma + 1;
    }
}

// A method echoed into Access-Control-Allow-Methods has to be valid by grammar
// and short enough that the response head stays the server's to size.
inline constexpr std::size_t kMaxEchoedMethodBytes = 32;

inline void apply_preflight(const CorsConfig &cfg, std::string_view allow_methods_value,
                            std::string_view allow_headers_value, std::optional<std::string_view> requested_method,
                            const Request &req, Response &res) {
    if (!cfg.allow_methods.empty()) {
        res.header(std::string{field::access_control_allow_methods}, std::string{allow_methods_value});
    } else if (requested_method) {
        const auto method = trim_ows(*requested_method);
        if (is_http_token(method) && method.size() <= kMaxEchoedMethodBytes) {
            res.header(std::string{field::access_control_allow_methods}, std::string{method});
        }
    }

    // Configured means enforced; unconfigured means echo, bounded.
    if (auto requested = req.header(field::access_control_request_headers)) {
        const auto value = trim_ows(*requested);
        if (value.empty()) {
            if (!cfg.allow_headers.empty()) {
                res.header(std::string{field::access_control_allow_headers}, std::string{allow_headers_value});
            }
        } else if (!cfg.allow_headers.empty()) {
            if (all_headers_allowed(cfg.allow_headers, value)) {
                res.header(std::string{field::access_control_allow_headers}, std::string{value});
            }
        } else if (value.size() <= cfg.max_echoed_request_headers) {
            res.header(std::string{field::access_control_allow_headers}, std::string{value});
        }
    } else if (!cfg.allow_headers.empty()) {
        res.header(std::string{field::access_control_allow_headers}, std::string{allow_headers_value});
    }

    if (cfg.max_age.count() > 0) {
        res.header(std::string{field::access_control_max_age}, std::to_string(cfg.max_age.count()));
    }
}

} // namespace detail

// Builds the middleware that implements `cfg`. The config is captured by value,
// so the returned middleware owns its policy. A preflight is answered here
// (204, bodyless) and next() is never called, so it never reaches a route.
//
// Note: the current Router runs middleware only after it has matched a route,
// so an OPTIONS preflight reaches this code only when an OPTIONS route exists;
// without one the Router answers 405 first.
inline Middleware cors(CorsConfig cfg) {
    std::string allow_methods_value = detail::join(cfg.allow_methods, ", ");
    std::string allow_headers_value = detail::join(cfg.allow_headers, ", ");
    std::string expose_headers_value = detail::join(cfg.expose_headers, ", ");
    return [cfg = std::move(cfg), allow_methods_value = std::move(allow_methods_value),
            allow_headers_value = std::move(allow_headers_value),
            expose_headers_value = std::move(expose_headers_value)](Request &req, Response &res,
                                                                    Next next) -> capy::task<void> {
        // Only cross-origin requests are filtered; a missing/empty Origin passes
        // through.
        const auto origin = req.header(field::origin);
        if (!origin || origin->empty()) {
            co_await next();
            co_return;
        }

        // A preflight is exactly "OPTIONS + Access-Control-Request-Method".
        const auto requested_method = req.header(field::access_control_request_method);
        const bool preflight = req.method() == Method::Options && requested_method.has_value();

        if (detail::origin_allowed(cfg, *origin)) {
            // "*" is illegal next to credentials and wrong under an explicit
            // allowlist, so those cases mirror the request's own origin.
            const bool any_origin =
                detail::list_contains(cfg.allow_origins, "*") || (cfg.allow_origins.empty() && !cfg.allow_origin_fn);
            const bool mirror = cfg.allow_credentials || !any_origin;

            res.header(std::string{field::access_control_allow_origin},
                       mirror ? std::string{*origin} : std::string{"*"});
            if (cfg.allow_credentials) {
                res.header(std::string{field::access_control_allow_credentials}, "true");
            }

            if (preflight) {
                // The answer depends on the requested method and headers, so a
                // shared cache must key on them too, not just on Origin.
                std::string vary = "Access-Control-Request-Method, Access-Control-Request-Headers";
                if (mirror) {
                    vary.insert(0, "Origin, ");
                }
                res.header(std::string{field::vary}, std::move(vary));
                detail::apply_preflight(cfg, allow_methods_value, allow_headers_value, requested_method, req, res);
                res.status(status::no_content);
                co_await res.send({}); // bodyless: no body, no Content-Length
                co_return;
            }

            if (mirror) {
                res.header(std::string{field::vary}, "Origin");
            }
            if (!expose_headers_value.empty()) {
                res.header(std::string{field::access_control_expose_headers}, expose_headers_value);
            }
            co_await next();
            co_return;
        }

        // An origin the policy does not allow: emit no CORS header. A preflight
        // is still answered here rather than handed to the routes.
        if (preflight) {
            res.header(std::string{field::vary}, "Origin");
            res.status(status::no_content);
            co_await res.send({});
            co_return;
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
