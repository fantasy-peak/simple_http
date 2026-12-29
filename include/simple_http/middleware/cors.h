#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

// ---------------------------------------------------------------------------
// CORS
// ---------------------------------------------------------------------------

// A CORS policy modelled on rs/cors (github.com/rs/cors): defaults, origin
// matching, preflight validation and echoed fields follow that handler.
//
//   router.use(middleware::cors(
//       CorsConfig{.allow_origins = {"https://app.example"}}));
//
// Installing one is what turns CORS on: there is no `enabled` flag.
struct CorsConfig {
    // Origins the policy accepts: serialized "scheme://host[:port]" with no
    // trailing slash, compared case-insensitively. A single "*" may stand in
    // for any characters ("https://*.example.com", "https://*example.com");
    // an entry that is exactly "*" accepts every origin. Empty means any
    // origin (rs/cors' default).
    std::vector<std::string> allow_origins{};

    // A custom allow/deny decision. Like rs/cors' AllowOriginFunc, setting it
    // replaces allow_origins entirely.
    std::function<bool(std::string_view origin)> allow_origin_fn{};

    // Send Access-Control-Allow-Credentials: true. Combining it with a
    // match-all origin policy (empty allow_origins or "*") fails closed:
    // mirroring an arbitrary origin would grant every site credentialed
    // access, while rs/cors' "*" is rejected by browsers.
    bool allow_credentials{false};

    // Methods a cross-origin request may use, and the only values a preflight's
    // Access-Control-Request-Method may take (OPTIONS is always accepted).
    // Empty defaults to GET, POST, HEAD (rs/cors' default).
    std::vector<std::string> allow_methods{};

    // Request header names a browser may send. Empty defaults to accept,
    // content-type, x-requested-with (rs/cors' default); "*" accepts any name.
    // A preflight is granted only when every requested name is accepted, and
    // the request list must be sorted and unique (the Fetch standard's form).
    std::vector<std::string> allow_headers{};

    // Response headers a browser may read from an actual response. Names are
    // canonicalized ("x-total" -> "X-Total") as rs/cors does.
    std::vector<std::string> expose_headers{};

    // Access-Control-Max-Age on a preflight: positive sends the value, negative
    // sends "0", zero omits the field (rs/cors' mapping).
    std::chrono::seconds max_age{0};

    // Let the route handle a preflight after the grant headers are attached,
    // instead of answering it here (rs/cors' OptionsPassthrough).
    bool options_passthrough{false};

    // Status for a consumed preflight. rs/cors' default is 204.
    int options_success_status{status::no_content};

    // Accept private-network preflights: adds the request header to Vary's
    // preflight list and answers Access-Control-Allow-Private-Network (rs/cors'
    // AllowPrivateNetwork).
    bool allow_private_network{false};

    // Safety cap, in bytes, on each echoed Access-Control-Request-Headers
    // value. rs/cors echoes without a bound; a value over this cap is dropped
    // (the preflight then fails in the browser).
    std::size_t max_echoed_request_headers{1024};
};

namespace detail {

// rs/cors' canonical MIME header key ("x-total" -> "X-Total").
inline std::string canonical_header_key(std::string_view name) {
    std::string out{name};
    bool upper = true;
    for (char &ch : out) {
        if (ch == '-') {
            upper = true;
            continue;
        }
        const auto byte = static_cast<unsigned char>(ch);
        if (upper && byte >= 'a' && byte <= 'z') {
            ch = static_cast<char>(byte - 'a' + 'A');
        } else if (!upper && byte >= 'A' && byte <= 'Z') {
            ch = static_cast<char>(byte - 'A' + 'a');
        }
        upper = false;
    }
    return out;
}

// The normalized policy, built once when the middleware is created.
struct CorsPolicy {
    bool any_origin{false};
    // A match-all allowlist (empty or "*") with credentials cannot express a
    // safe policy (rs/cors would answer "*" + credentials); fail closed.
    bool fail_closed_credentials{false};
    std::vector<std::string> exact_origins; // lowercased
    std::vector<std::pair<std::string, std::string>> wildcard_origins;
    std::function<bool(std::string_view)> origin_fn;
    bool any_header{false};
    std::vector<std::string> allowed_headers; // lowercased, sorted, unique
    std::vector<std::string> allowed_methods;
    std::string expose_headers;
    std::string max_age;
    bool allow_credentials{false};
    bool options_passthrough{false};
    int options_success_status{status::no_content};
    bool allow_private_network{false};
    std::size_t max_echoed_request_headers{1024};
};

inline CorsPolicy make_policy(CorsConfig cfg) {
    CorsPolicy policy;
    policy.allow_credentials = cfg.allow_credentials;
    policy.options_passthrough = cfg.options_passthrough;
    // rs/cors treats 0 as "unset" and answers 204.
    policy.options_success_status = cfg.options_success_status == 0 ? status::no_content : cfg.options_success_status;
    policy.allow_private_network = cfg.allow_private_network;
    policy.max_echoed_request_headers = cfg.max_echoed_request_headers;
    policy.origin_fn = std::move(cfg.allow_origin_fn);

    // rs/cors: a predicate replaces the list; an empty list means any origin;
    // a "*" entry turns the whole list into match-all.
    if (!policy.origin_fn) {
        if (cfg.allow_origins.empty()) {
            policy.any_origin = true;
        } else {
            bool star = false;
            for (const auto &entry : cfg.allow_origins) {
                std::string lower = ascii_lower_copy(entry);
                if (lower == "*") {
                    star = true;
                    break;
                }
                const auto pos = lower.find('*');
                if (pos == std::string::npos) {
                    policy.exact_origins.push_back(std::move(lower));
                } else {
                    policy.wildcard_origins.emplace_back(lower.substr(0, pos), lower.substr(pos + 1));
                }
            }
            if (star) {
                policy.any_origin = true;
                policy.exact_origins.clear();
                policy.wildcard_origins.clear();
            }
        }
        // A match-all policy (empty list or "*") next to credentials cannot
        // express a safe rule: rs/cors answers "*" (which browsers reject for
        // credentialed requests), while reflecting the origin would grant every
        // site credentialed access. Fail closed instead.
        policy.fail_closed_credentials = cfg.allow_credentials && policy.any_origin;
    }

    if (cfg.allow_headers.empty()) {
        policy.allowed_headers = {std::string{field::accept}, std::string{field::content_type}, "x-requested-with"};
    } else {
        for (const auto &header : cfg.allow_headers) {
            if (header == "*") {
                policy.any_header = true;
                break;
            }
            policy.allowed_headers.push_back(ascii_lower_copy(header));
        }
        if (!policy.any_header) {
            std::sort(policy.allowed_headers.begin(), policy.allowed_headers.end());
            policy.allowed_headers.erase(std::unique(policy.allowed_headers.begin(), policy.allowed_headers.end()),
                                         policy.allowed_headers.end());
        }
    }

    policy.allowed_methods =
        cfg.allow_methods.empty() ? std::vector<std::string>{"GET", "POST", "HEAD"} : std::move(cfg.allow_methods);

    for (const auto &name : cfg.expose_headers) {
        if (!policy.expose_headers.empty()) {
            policy.expose_headers += ", ";
        }
        policy.expose_headers += canonical_header_key(name);
    }

    if (cfg.max_age.count() > 0) {
        policy.max_age = std::to_string(cfg.max_age.count());
    } else if (cfg.max_age.count() < 0) {
        policy.max_age = "0";
    }
    return policy;
}

inline bool origin_matches(const CorsPolicy &policy, std::string_view origin) {
    if (policy.fail_closed_credentials) {
        return false;
    }
    if (policy.origin_fn) {
        return policy.origin_fn(origin);
    }
    if (policy.any_origin) {
        return true;
    }
    const std::string lower = ascii_lower_copy(origin);
    for (const auto &entry : policy.exact_origins) {
        if (lower == entry) {
            return true;
        }
    }
    for (const auto &[prefix, suffix] : policy.wildcard_origins) {
        if (lower.size() >= prefix.size() + suffix.size() && lower.starts_with(prefix) && lower.ends_with(suffix)) {
            return true;
        }
    }
    return false;
}

// OPTIONS is always allowed, matching rs/cors' isMethodAllowed.
inline bool method_matches(const CorsPolicy &policy, std::string_view method) {
    if (method == "OPTIONS") {
        return true;
    }
    for (const auto &allowed : policy.allowed_methods) {
        if (method == allowed) {
            return true;
        }
    }
    return false;
}

// RFC 9110 permits a reasonable number of empty list elements.
inline constexpr std::size_t kMaxEmptyListElements = 16;

// rs/cors' SortedSet.Accepts: every requested name must be in the configured
// set, and the names must be strictly increasing — the sorted, unique form the
// Fetch standard promises. OWS around a name is trimmed without a bound here;
// rs/cors tolerates only one byte per side, but RFC 9110 §5.6.1 requires a
// recipient to accept OWS around list elements.
inline bool headers_accepted(const CorsPolicy &policy, const std::vector<std::string_view> &values) {
    if (policy.any_header) {
        return true;
    }
    std::size_t last = 0;
    bool have_last = false;
    std::size_t empty_elements = 0;
    for (const std::string_view raw : values) {
        std::size_t pos = 0;
        for (;;) {
            const auto comma = raw.find(',', pos);
            const auto length = comma == std::string_view::npos ? std::string_view::npos : comma - pos;
            const std::string_view name = trim_ows(raw.substr(pos, length));
            if (name.empty()) {
                if (++empty_elements > kMaxEmptyListElements) {
                    return false;
                }
            } else {
                const std::string lowered = ascii_lower_copy(name);
                const auto it =
                    std::lower_bound(policy.allowed_headers.begin(), policy.allowed_headers.end(), lowered,
                                     [](const std::string &entry, std::string_view value) { return entry < value; });
                if (it == policy.allowed_headers.end() || *it != lowered) {
                    return false;
                }
                const auto index = static_cast<std::size_t>(it - policy.allowed_headers.begin());
                if (have_last && index <= last) {
                    return false;
                }
                last = index;
                have_last = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    }
    return true;
}

} // namespace detail

// Builds the middleware that implements `cfg`. The config is captured by value,
// so the returned middleware owns its policy. A preflight is answered here
// (204, bodyless) unless options_passthrough is set, in which case the route
// writes the response after the grant headers are attached.
inline Middleware cors(CorsConfig cfg) {
    return [policy = detail::make_policy(std::move(cfg))](Request &req, Response &res, Next next) -> capy::task<void> {
        const auto origin = req.header(field::origin);
        // rs/cors: Vary is emitted for every request, and only an OPTIONS that
        // carries a non-empty Access-Control-Request-Method is a preflight.
        // Anything else (including a bare OPTIONS) is an actual request.
        const auto requested_method = req.header(field::access_control_request_method);
        const bool preflight =
            req.method() == Method::Options && requested_method.has_value() && !requested_method->empty();

        const auto grant = [&] {
            // rs/cors emits "*" whenever the origin policy is match-all. "*" is
            // invalid next to credentials, so that case mirrors the origin.
            const bool any_origin = policy.any_origin && !policy.origin_fn;
            const bool mirror = policy.allow_credentials || !any_origin;
            res.header(std::string{field::access_control_allow_origin},
                       mirror ? std::string{*origin} : std::string{"*"});
            if (policy.allow_credentials) {
                res.header(std::string{field::access_control_allow_credentials}, "true");
            }
        };

        if (preflight) {
            // The answer depends on the requested method and headers, so a
            // shared cache must key on them too, not just on Origin.
            res.header(std::string{field::vary},
                       policy.allow_private_network
                           ? "Origin, Access-Control-Request-Method, Access-Control-Request-Headers, "
                             "Access-Control-Request-Private-Network"
                           : "Origin, Access-Control-Request-Method, Access-Control-Request-Headers");
            const std::string_view method = *requested_method;
            const auto requested_headers = req.headers().get_all(field::access_control_request_headers);
            // Every check must pass; a failure still answers the preflight, with
            // Vary but no grant headers (rs/cors' preflight abort).
            if (origin && !origin->empty() && detail::origin_matches(policy, *origin) &&
                detail::method_matches(policy, method) && detail::headers_accepted(policy, requested_headers)) {
                grant();
                // rs/cors echoes the requested method and headers rather than
                // advertising the configured lists.
                res.header(std::string{field::access_control_allow_methods}, std::string{method});
                if (!requested_headers.empty() && !requested_headers.front().empty()) {
                    const bool bounded = std::all_of(requested_headers.begin(), requested_headers.end(),
                                                     [&policy](std::string_view value) {
                                                         return value.size() <= policy.max_echoed_request_headers;
                                                     });
                    if (bounded) {
                        for (const auto value : requested_headers) {
                            res.header(std::string{field::access_control_allow_headers}, std::string{value});
                        }
                    }
                }
                const auto private_network = req.header(field::access_control_request_private_network);
                if (policy.allow_private_network && private_network.has_value() && *private_network == "true") {
                    res.header(std::string{field::access_control_allow_private_network}, "true");
                }
                if (!policy.max_age.empty()) {
                    res.header(std::string{field::access_control_max_age}, policy.max_age);
                }
            }
            if (policy.options_passthrough) {
                co_await next();
                co_return;
            }
            res.status(policy.options_success_status);
            co_await res.send({}); // bodyless: no body, no Content-Length
            co_return;
        }

        res.header(std::string{field::vary}, "Origin");
        // Compare the raw method token: extension methods are Method::Unknown,
        // and to_string() would erase "PURGE" and never match a configured list.
        if (origin && !origin->empty() && detail::origin_matches(policy, *origin) &&
            detail::method_matches(policy, req.method_token())) {
            grant();
            if (!policy.expose_headers.empty()) {
                res.header(std::string{field::access_control_expose_headers}, policy.expose_headers);
            }
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
