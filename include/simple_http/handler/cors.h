#pragma once

// Built-in CORS: a policy in, a Middleware out.
//
// The problem this solves is the preflight. Nothing in the engines
// special-cases OPTIONS, so an OPTIONS carrying Access-Control-Request-Method
// reaches the route table like any other request and comes back 404 — which a
// browser reads as a failed preflight, whatever the actual route offers. The
// middleware built here answers that OPTIONS itself (204, no body, no framing)
// and never calls next(), so a preflight never reaches a route at all.
//
// Router::cors takes a policy and stores the middleware it compiles to
// (make_cors_middleware), always positioned at the head of the dispatch chain,
// so dispatch() needs no branch of its own: a middleware that does not call
// next() was already its short-circuit signal. A policy this config cannot
// express belongs in use() instead — which can start from
// make_cors_middleware() when it only wants to narrow the behaviour below.
//
// Two boundaries worth knowing:
//   * Only requests carrying an Origin are filtered (that gate lives inside the
//     middleware). Browsers send Origin on both the preflight and the actual
//     cross-origin request, so this is invisible in practice.
//   * WebSocket upgrades do not go through dispatch — they are looked up ahead
//   of
//     it — so ws_route/ws_proxy connections get no CORS handling from here.

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../core/http_field.h" // trim_ows
#include "../core/http_method.h"
#include "../core/http_status.h"
#include "../core/logging.h"
#include "../core/types.h" // iequals_ci, is_http_token
#include "../proto/request.h"
#include "../proto/response.h"
#include "handler.h" // Middleware, Next

namespace simple_http {

// A CORS policy. Every member is a plain aggregate field — no user-declared
// constructor, snake_case, default-initialized — so a policy reads as
// designated initializers, like StaticFilesConfig and HttpProxyTarget:
//
//   server.cors(CorsConfig{.allow_origins = {"https://app.example"}});
//
// Installing one is what turns CORS on: there is no `enabled` flag, and an
// empty config is not a no-op (it allows any origin).
struct CorsConfig {
    // Origins the policy accepts: serialized "scheme://host[:port]" with no
    // trailing slash (an Origin never carries one, so a slash here would never
    // match), compared whole and case-insensitively — or a subdomain wildcard
    // "https://*.example.com" / "*.example.com" (the gin/rs-cors form): `*` in
    // the host matches one or more leading labels, so "https://*.example.com"
    // accepts "https://app.example.com" and "https://a.b.example.com" but not
    // "https://example.com" or a different scheme. Empty means any origin, and
    // a literal "*" entry means the same.
    std::vector<std::string> allow_origins{};

    // A custom allow/deny decision, consulted after allow_origins — an origin
    // accepted by either is allowed (rs/cors AllowedOriginValidator, tower-http
    // AllowOrigin::predicate). Returns true to allow the origin. This is the
    // escape hatch for what a string list cannot express: a per-tenant lookup,
    // a config-backed table, a suffix rule.
    std::function<bool(std::string_view origin)> allow_origin_fn{};

    // Send Access-Control-Allow-Credentials: true. "*" is illegal alongside it,
    // so with this on the request's own origin is mirrored even under an
    // any-origin policy.
    bool allow_credentials{false};

    // Methods advertised on a preflight. Empty echoes the preflight's own
    // Access-Control-Request-Method — the permissive default matching an empty
    // allow_origins, and the only default that does not silently break a PUT or
    // DELETE API.
    std::vector<std::string> allow_methods{};

    // Request header names a browser may send. Empty echoes the preflight's
    // Access-Control-Request-Headers, up to max_echoed_request_headers bytes.
    // Non-empty is enforced: the requested list is echoed only when every name on
    // it is on this one.
    std::vector<std::string> allow_headers{};

    // Response headers a browser may read from an actual response. Empty exposes
    // none beyond the CORS-safelisted ones.
    std::vector<std::string> expose_headers{};

    // Access-Control-Max-Age on a preflight. Zero omits the field and leaves the
    // browser its own (very short) default — the conservative choice, since a
    // long max-age decides how stale the policy is allowed to become.
    std::chrono::seconds max_age{0};

    // Cap, in bytes, on an echoed Access-Control-Request-Headers value. A real
    // preflight lists a handful of short names; the engine accepts request heads
    // up to 64 KiB, so without a cap one request could dictate a 64 KiB response
    // head. Past the cap the field is omitted, which fails the preflight exactly
    // as an unlisted header name would.
    std::size_t max_echoed_request_headers{1024};
};

namespace cors_detail {

// Case-insensitive membership over a configured list. The codebase has no
// generic helper for this; StaticFiles::reserved is the precedent for a plain
// scan.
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

// Splits "scheme://rest" into (scheme, rest); when there is no "://" the whole
// string is the rest with an empty scheme. Origin values always carry a scheme;
// a wildcard pattern may omit it ("*.example.com" = any scheme).
inline std::pair<std::string_view, std::string_view> split_scheme(std::string_view s) {
    const auto pos = s.find("://");
    if (pos == std::string_view::npos) {
        return {{}, s};
    }
    return {s.substr(0, pos), s.substr(pos + 3)};
}

// A subdomain wildcard in the gin-contrib/cors / rs/cors form: a leading "*."
// label matches one or more leading domain labels of the origin's host.
// "https://*.example.com" accepts "https://app.example.com" and
// "https://a.b.example.com" but not "https://example.com" (no label) nor a
// different scheme; "*.example.com" (no scheme) accepts any scheme.
inline bool wildcard_match(std::string_view pattern, std::string_view origin) {
    const auto [pattern_scheme, pattern_rest] = split_scheme(pattern);
    const auto [origin_scheme, origin_rest] = split_scheme(origin);
    if (!pattern_scheme.empty() && !iequals_ci(pattern_scheme, origin_scheme)) {
        return false;
    }
    // Only a leading "*." segment is a wildcard here.
    if (pattern_rest.size() < 3 || pattern_rest[0] != '*' || pattern_rest[1] != '.') {
        return false;
    }
    const std::string_view suffix = pattern_rest.substr(2); // "example.com"
    if (suffix.size() >= origin_rest.size()) {
        return false; // nothing left for the wildcard label
    }
    if (!iequals_ci(origin_rest.substr(origin_rest.size() - suffix.size()), suffix)) {
        return false;
    }
    // One or more non-empty labels must precede the suffix: "app.example.com"
    // passes, "example.com" (nothing before) and ".example.com" (empty label)
    // do not. The character immediately before the suffix must be the label
    // separator: the remainder ends in a dot (the wildcard matched whole
    // labels), so a look-alike like "evil-example.com" — which merely ends in
    // "example.com" — is rejected instead of being mirrored as an allowed
    // origin.
    const std::string_view lead = origin_rest.substr(0, origin_rest.size() - suffix.size());
    return !lead.empty() && lead.back() == '.' && lead.front() != '.';
}

// Whether the policy accepts `origin`: the configured list (empty = any, "*" =
// any, exact entries whole+case-insensitive, wildcard entries by subdomain), or
// the custom allow_origin_fn — either accepting suffices (rs/cors
// AllowedOriginValidator / tower-http AllowOrigin::predicate semantics).
inline bool origin_allowed(const CorsConfig &cfg, std::string_view origin) {
    const auto &allowed = cfg.allow_origins;
    if (allowed.empty()) {
        // An empty list means "any origin" only when no predicate was supplied.
        // With a predicate, the caller asked for a decision to be made; returning
        // true here ran the predicate never and turned a deny-everything policy
        // into allow-everything (the fail-open shape).
        if (cfg.allow_origin_fn)
            return cfg.allow_origin_fn(origin);
        // Reflecting an arbitrary Origin together with credentials is the
        // classic "any site can read authenticated responses" misconfiguration.
        // An empty allowlist cannot express a safe credential policy.
        return !cfg.allow_credentials;
    }
    for (const auto &entry : allowed) {
        if (entry == "*" || iequals_ci(entry, origin) ||
            (entry.find('*') != std::string::npos && wildcard_match(entry, origin))) {
            return true;
        }
    }
    if (cfg.allow_origin_fn && cfg.allow_origin_fn(origin)) {
        return true;
    }
    return false;
}

// Every name in the request's comma-separated list must be on the configured
// list: a preflight is all-or-nothing, so one unknown name fails it without
// forbidding the rest. Same split-and-trim shape as header_has_token, opposite
// direction.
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

// Fills in the preflight-only fields: the advertised methods and headers, and
// max-age. Allow-Origin and Vary are the caller's, since they depend on the
// origin check the caller already made.
inline void apply_preflight(const CorsConfig &cfg, std::string_view allow_methods_value,
                            std::string_view allow_headers_value, std::optional<std::string_view> requested_method,
                            const RequestPtr &req, const ResponsePtr &res) {
    // A configured list wins — "whatever the routes support" is not knowable from
    // here. Empty echoes the requested method, so a PUT/DELETE API is not broken
    // by the permissive default. A value that is not a token, or is oversized, is
    // omitted: that fails the preflight, the same answer as a method the policy
    // does not allow, and keeps a malformed value out of the response head.
    if (!cfg.allow_methods.empty()) {
        res->header(field::access_control_allow_methods, std::string{allow_methods_value});
    } else if (requested_method) {
        const auto method = trim_ows(*requested_method);
        if (is_http_token(method) && method.size() <= kMaxEchoedMethodBytes) {
            res->header(field::access_control_allow_methods, std::string{method});
        }
    }

    // Configured means enforced; unconfigured means echo, bounded.
    if (auto requested = req->header(field::access_control_request_headers)) {
        const auto value = trim_ows(*requested);
        if (value.empty()) {
            if (!cfg.allow_headers.empty()) {
                res->header(field::access_control_allow_headers, std::string{allow_headers_value});
            }
        } else if (!cfg.allow_headers.empty()) {
            if (all_headers_allowed(cfg.allow_headers, value)) {
                res->header(field::access_control_allow_headers, std::string{value});
            }
        } else if (value.size() <= cfg.max_echoed_request_headers) {
            res->header(field::access_control_allow_headers, std::string{value});
        } else {
            SIMPLE_HTTP_WARN_LOG("cors: not echoing a {}-byte Access-Control-Request-Headers", value.size());
        }
    } else if (!cfg.allow_headers.empty()) {
        // The client asked for nothing; still tell it what it may ask for.
        res->header(field::access_control_allow_headers, std::string{allow_headers_value});
    }

    if (cfg.max_age.count() > 0) {
        res->header(field::access_control_max_age, std::to_string(cfg.max_age.count()));
    }
}

} // namespace cors_detail

// Builds the middleware that implements `cfg`. The config is captured by value,
// so the returned middleware owns its policy and can outlive the caller's. The
// preflight rule needs no branch of its own outside this function: a preflight
// is answered here (204, bodyless) and next() is never called, so it never
// reaches any other middleware or a route.
//
// One caveat when using the middleware outside Router (a custom chain): it
// appends `Vary: Origin` rather than merging, which is correct only when it runs
// before any handler or static site writes a header. Called later, merge
// instead.
inline Middleware make_cors_middleware(CorsConfig cfg) {
    // The policy is immutable after this point; join the list-valued headers
    // once instead of on every preflight or cross-origin response.
    std::string allow_methods_value = cors_detail::join(cfg.allow_methods, ", ");
    std::string allow_headers_value = cors_detail::join(cfg.allow_headers, ", ");
    std::string expose_headers_value = cors_detail::join(cfg.expose_headers, ", ");
    return [cfg = std::move(cfg), allow_methods_value = std::move(allow_methods_value),
            allow_headers_value = std::move(allow_headers_value),
            expose_headers_value = std::move(expose_headers_value)](RequestPtr req, ResponsePtr res, SslHandle ssl,
                                                                    Next next, HandlerCompletion done) {
        // A missing or empty Origin is a pass-through rather than a dereference:
        // only cross-origin requests are CORS-filtered.
        const auto origin = req->header(field::origin);
        if (!origin || origin->empty()) {
            next(std::move(req), std::move(res), ssl, std::move(done));
            return;
        }

        // A preflight is exactly "OPTIONS + Access-Control-Request-Method". A plain
        // OPTIONS is an ordinary cross-origin request: headers are added and the
        // route still runs.
        const auto requested_method = req->header(field::access_control_request_method);
        const bool preflight = req->method() == Method::Options && requested_method.has_value();

        if (cors_detail::origin_allowed(cfg, *origin)) {
            // "*" is illegal next to credentials, and wrong under an explicit
            // allowlist — the answer would not be origin-independent after all — so
            // those cases mirror the request's own origin instead.
            // A predicate-only policy is per-origin by definition: emitting "*"
            // would turn "ask the predicate" into "allow every origin without
            // even consulting it", and without Vary: Origin a cache could hand
            // one origin's answer to another.
            const bool any_origin = cors_detail::list_contains(cfg.allow_origins, "*") ||
                                    (cfg.allow_origins.empty() && !cfg.allow_origin_fn);
            const bool mirror = cfg.allow_credentials || !any_origin;

            res->header(field::access_control_allow_origin, mirror ? std::string{*origin} : std::string{"*"});
            if (cfg.allow_credentials) {
                res->header(field::access_control_allow_credentials, "true");
            }
            if (mirror) {
                // The reply depends on Origin exactly when the origin is mirrored,
                // so a cache keyed on the URL alone must not hand one origin's
                // answer to another. Appending is right from this position: this
                // middleware runs before any handler or static site writes, so it
                // is the first Vary, and compressing_writer's merge_vary folds
                // Accept-Encoding into it afterwards.
                res->header(field::vary, "Origin");
            }

            if (preflight) {
                // The preflight answer is a function of the requested method
                // and headers (they are echoed when unconfigured), so a shared
                // cache must key on them too, not just on Origin.
                std::string vary = "Access-Control-Request-Method, Access-Control-Request-Headers";
                if (mirror)
                    vary.insert(0, "Origin, ");
                res->replace_header(field::vary, std::move(vary));
                cors_detail::apply_preflight(cfg, allow_methods_value, allow_headers_value, requested_method, req, res);
                // Bodyless: no body, no Content-Length, no chunked terminator. A
                // framed empty body on a keep-alive connection desynchronizes the
                // peer.
                res->status(status::no_content);
                res->async_send_bodyless(finish_with(std::move(done)));
                return; // answered here — a preflight never reaches a route
            }

            if (!expose_headers_value.empty()) {
                res->header(field::access_control_expose_headers, expose_headers_value);
            }
            // CORS is a browser gate, not authorization: the route still runs.
            next(std::move(req), std::move(res), ssl, std::move(done));
            return;
        }

        // An origin the policy does not allow: not one CORS header, so the browser
        // rejects the reply. A preflight is still answered here rather than handed
        // to the routes — a 404/405 for an OPTIONS the browser made on purpose
        // reads as a broken server, and a route that happens to handle OPTIONS
        // would run its handler for a request that was never going to be followed
        // by the real one. Answering every path alike also leaks nothing about
        // which paths exist.
        if (preflight) {
            // A refused-origin preflight carries no CORS headers, but the
            // answer still depends on Origin: a shared cache must not replay it
            // for an allowed origin.
            res->replace_header(field::vary, "Origin");
            res->status(status::no_content);
            res->async_send_bodyless(finish_with(std::move(done)));
            return;
        }
        next(std::move(req), std::move(res), ssl, std::move(done));
    };
}

} // namespace simple_http
