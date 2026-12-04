#pragma once

// Built-in middleware for the coroutine-native backend, ported from the Asio
// tree's handler/{secure_headers,cors,builtin_middleware,conditionals}.h and
// proto/compressing_writer.h. Only the execution model changed: each factory
// returns a `Middleware` coroutine which either answers the request itself
// (auth failure, CORS preflight, redirect, 400) or `co_await next()` to run the
// rest of the chain.
//
// compress installs a CompressingSink on the Response for the duration of the
// chain, so it also covers streaming responses. conditionals is not a
// middleware: the handler owns the validators, so it calls maybe_not_modified()
// before writing the body.
//
//   server.router().use(simple_http::middleware::secure_headers());
//   server.router().use(simple_http::middleware::basic_auth("svc", "s3cret"));

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arpa/inet.h> // inet_pton: trusted-proxy address matching
#include <boost/capy/error.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/config.h"
#include "simple_http/core/accept_encoding.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/compression.h"
#include "simple_http/core/content_encoding.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/types.h"
#include "simple_http/core/validators.h"
#include "simple_http/detail/compressing_sink.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h" // Middleware, Next
#include <boost/capy/cond.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http {

// Conditional-response helper (RFC 9110 §13). Stages the response validators,
// then answers 304 bodyless when the request's own validators match. Returns
// true when 304 was sent, so the handler can skip the body.
inline capy::task<bool> maybe_not_modified(Request &req, Response &res, std::string etag,
                                           std::int64_t last_modified_unix) {
    if (!etag.empty()) {
        res.header(std::string{field::etag}, etag);
    }
    if (last_modified_unix > 0) {
        res.header(std::string{field::last_modified}, http_date(last_modified_unix));
    }

    const bool get_or_head = req.method() == Method::Get || req.method() == Method::Head;
    if (!get_or_head) {
        co_return false;
    }

    bool not_modified = false;
    if (const auto inm = req.header(field::if_none_match)) {
        not_modified = etag_matches(*inm, etag);
    } else if (const auto ims = req.header(field::if_modified_since); ims && last_modified_unix > 0) {
        const auto since = parse_http_date(*ims);
        not_modified = since.has_value() && last_modified_unix <= *since;
    }
    if (!not_modified) {
        co_return false;
    }
    res.status(status::not_modified);
    co_await res.send({});
    co_return true;
}

namespace middleware {

// ---------------------------------------------------------------------------
// secure_headers
// ---------------------------------------------------------------------------

// The policy. Empty string = "do not emit this header at all" for the string
// fields; no_sniff turns the nosniff header off.
struct SecureHeadersConfig {
    // Content-Security-Policy value ("default-src 'self'; ..."). Empty = off.
    // CSP is a per-site policy, not a baseline — it must be configured, not
    // guessed.
    std::string content_security_policy{};
    // X-Frame-Options: "DENY" / "SAMEORIGIN". Empty = off.
    std::string frame_options{"DENY"};
    // X-Content-Type-Options: nosniff.
    bool no_sniff{true};
    // Referrer-Policy.
    std::string referrer_policy{"strict-origin-when-cross-origin"};
    // X-XSS-Protection. Empty = off (the header is deprecated).
    std::string x_xss_protection{};
    // Permissions-Policy. Empty = off.
    std::string permissions_policy{};
    // Strict-Transport-Security. max_age == 0 = off; emitted only on TLS
    // requests (Request::secure()).
    std::chrono::seconds hsts_max_age{0};
    bool hsts_include_subdomains{false};
    bool hsts_preload{false};
};

// Headers are written before the chain runs so the handler's send() carries
// them (a one-shot send moves the headers away; writing after next() would be
// too late).
inline Middleware secure_headers(SecureHeadersConfig cfg = {}) {
    return [cfg = std::move(cfg)](Request &req, Response &res, Next next) -> capy::task<void> {
        if (!cfg.content_security_policy.empty()) {
            res.header(std::string{field::content_security_policy}, cfg.content_security_policy);
        }
        if (!cfg.frame_options.empty()) {
            res.header(std::string{field::x_frame_options}, cfg.frame_options);
        }
        if (cfg.no_sniff) {
            res.header(std::string{field::x_content_type_options}, "nosniff");
        }
        if (!cfg.referrer_policy.empty()) {
            res.header(std::string{field::referrer_policy}, cfg.referrer_policy);
        }
        if (!cfg.x_xss_protection.empty()) {
            res.header(std::string{field::x_xss_protection}, cfg.x_xss_protection);
        }
        if (!cfg.permissions_policy.empty()) {
            res.header(std::string{field::permissions_policy}, cfg.permissions_policy);
        }
        if (cfg.hsts_max_age.count() > 0 && req.secure()) {
            std::string value = "max-age=" + std::to_string(cfg.hsts_max_age.count());
            if (cfg.hsts_include_subdomains) {
                value += "; includeSubDomains";
            }
            if (cfg.hsts_preload) {
                value += "; preload";
            }
            res.header(std::string{field::strict_transport_security}, std::move(value));
        }
        co_await next();
    };
}

// ---------------------------------------------------------------------------
// CORS
// ---------------------------------------------------------------------------

// A CORS policy. Every member is a plain aggregate field, so a policy reads as
// designated initializers:
//
//   router.use(middleware::make_cors_middleware(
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

// Whether `path` matches an excluded entry. A trailing '/' marks a subtree:
// "/assets/" excludes "/assets/app.js" but not "/assetsx".
inline bool path_is_excluded(const std::vector<std::string> &excluded, std::string_view path) {
    for (const auto &entry : excluded) {
        if (entry.empty()) {
            continue;
        }
        if (entry.back() == '/') {
            const std::string_view prefix{entry.data(), entry.size() - 1};
            if (path == prefix || (path.size() > entry.size() && path.substr(0, entry.size()) == entry)) {
                return true;
            }
        } else if (path == entry) {
            return true;
        }
    }
    return false;
}

// Wraps the chain in a results-shaped awaitable so corosio::timeout (which
// races results-returning awaitables) can bound it. A chain that finishes after
// its stop token was requested reports cancellation, which is how the racer
// tells "the deadline won" from "the chain completed".
inline capy::task<capy::results<>> chain_result(Next next) {
    const auto token = co_await capy::this_coro::stop_token;
    co_await next();
    if (token.stop_requested()) {
        co_return capy::results<>{make_error_code(capy::error::canceled)};
    }
    co_return capy::results<>{};
}

// A thrown chain is answered here: 500 when nothing was sent, connection close
// otherwise (a partial response cannot be turned into an error response).
inline capy::task<void> answer_after_throw(Response &res) {
    if (res.started()) {
        res.sink().close_after();
        co_return;
    }
    res.status(status::internal_server_error);
    co_await res.send({});
}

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
inline Middleware make_cors_middleware(CorsConfig cfg) {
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

// ---------------------------------------------------------------------------
// real_ip
// ---------------------------------------------------------------------------

namespace detail {

// One parsed IP literal: 4 or 16 significant bytes.
struct IpAddress {
    std::array<unsigned char, 16> bytes{};
    unsigned size = 0; // 4 (IPv4) or 16 (IPv6)
};

inline bool parse_ip(std::string_view text, IpAddress &out) {
    // 45 bytes is the longest textual IPv6 address.
    if (text.empty() || text.size() > 45) {
        return false;
    }
    const std::string owned{text};
    std::array<unsigned char, 16> buffer{};
    if (::inet_pton(AF_INET, owned.c_str(), buffer.data()) == 1) {
        out.bytes = buffer;
        out.size = 4;
        return true;
    }
    if (::inet_pton(AF_INET6, owned.c_str(), buffer.data()) == 1) {
        out.bytes = buffer;
        out.size = 16;
        return true;
    }
    return false;
}

// Drops a ":port" suffix from a peer string such as "127.0.0.1:54321" or
// "[::1]:54321". A bare IPv6 literal (two or more colons, no brackets) is left
// intact.
inline std::string_view host_part(std::string_view peer) {
    if (!peer.empty() && peer.front() == '[') {
        const auto close = peer.find(']');
        if (close != std::string_view::npos) {
            return peer.substr(1, close - 1);
        }
        return peer;
    }
    const auto colon = peer.rfind(':');
    if (colon != std::string_view::npos && peer.find(':') == colon) {
        return peer.substr(0, colon);
    }
    return peer;
}

// Whether `host` — the already-parsed form of `ip` — falls inside `entry`. A
// non-CIDR entry is compared as text.
inline bool ip_covered_with_host(std::string_view entry, std::string_view ip, const IpAddress &host) {
    const std::size_t slash = entry.find('/');
    if (slash == std::string_view::npos) {
        return iequals_ci(entry, ip);
    }
    if (slash + 1 == entry.size()) {
        // An empty prefix ("10.0.0.0/") would otherwise silently trust every
        // IPv4 peer; an explicit "/0" is still honoured.
        return false;
    }
    unsigned prefix = 0;
    for (std::size_t i = slash + 1; i < entry.size(); ++i) {
        const char digit = entry[i];
        if (digit < '0' || digit > '9') {
            return false;
        }
        if (prefix > 128) {
            return false; // keep the accumulate from wrapping a huge value to /0
        }
        prefix = prefix * 10 + static_cast<unsigned>(digit - '0');
    }
    if (prefix > 128) {
        return false;
    }
    IpAddress network;
    if (!parse_ip(entry.substr(0, slash), network)) {
        return false;
    }
    if (network.size != host.size) {
        return false;
    }
    const unsigned max_bits = network.size == 4 ? 32 : 128;
    if (prefix > max_bits) {
        return false;
    }
    unsigned bits = prefix;
    for (std::size_t i = 0; i < network.size && bits > 0; ++i) {
        const unsigned take = std::min(bits, 8u);
        const auto mask = static_cast<unsigned char>(0xFFu << (8 - take));
        if ((network.bytes[i] & mask) != (host.bytes[i] & mask)) {
            return false;
        }
        bits -= take;
    }
    return true;
}

inline bool ip_covered(std::string_view entry, std::string_view ip) {
    if (entry.find('/') == std::string_view::npos) {
        return iequals_ci(entry, ip);
    }
    IpAddress host;
    if (!parse_ip(ip, host)) {
        return false;
    }
    return ip_covered_with_host(entry, ip, host);
}

inline bool peer_is_trusted(std::string_view peer, const std::vector<std::string> &trusted) {
    // Parse the peer at most once instead of once per trusted entry.
    bool have_peer = false;
    bool peer_valid = false;
    IpAddress peer_addr;
    for (const auto &entry : trusted) {
        if (entry.find('/') == std::string_view::npos) {
            if (iequals_ci(entry, peer)) {
                return true;
            }
            continue;
        }
        if (!have_peer) {
            peer_addr = IpAddress{};
            peer_valid = parse_ip(peer, peer_addr);
            have_peer = true;
        }
        if (peer_valid && ip_covered_with_host(entry, peer, peer_addr)) {
            return true;
        }
    }
    return false;
}

} // namespace detail

// real_ip: resolves the client's real address behind a trusted proxy. The
// forwarded fields are consulted only when the direct peer is trusted. The
// resolved address is written back into Request::peer(), which is how the
// coroutine Request exposes a client identity (there is no state map here).
inline Middleware real_ip(std::vector<std::string> trusted_proxies = {}) {
    return [trusted = std::move(trusted_proxies)](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string_view peer = detail::host_part(req.peer());
        if (detail::peer_is_trusted(peer, trusted)) {
            bool have_real = false;
            if (const auto x_real = req.header("x-real-ip"); x_real && !x_real->empty()) {
                detail::IpAddress parsed;
                if (detail::parse_ip(*x_real, parsed)) {
                    req.set_peer(std::string{*x_real});
                    have_real = true;
                }
            }
            if (!have_real) {
                if (const auto xff = req.header("x-forwarded-for")) {
                    std::vector<std::string_view> hops;
                    std::size_t pos = 0;
                    while (pos <= xff->size()) {
                        const std::size_t comma = xff->find(',', pos);
                        std::string_view hop =
                            xff->substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
                        hop = trim_ows(hop);
                        if (!hop.empty()) {
                            hops.push_back(hop);
                        }
                        if (comma == std::string_view::npos) {
                            break;
                        }
                        pos = comma + 1;
                    }
                    if (!hops.empty()) {
                        // Walk right to left over trusted hops; the first
                        // untrusted one is the client the proxy chain saw.
                        std::string_view chosen = hops.front();
                        for (auto it = hops.rbegin(); it != hops.rend(); ++it) {
                            if (!detail::peer_is_trusted(*it, trusted)) {
                                chosen = *it;
                                break;
                            }
                        }
                        detail::IpAddress parsed;
                        if (detail::parse_ip(chosen, parsed)) {
                            req.set_peer(std::string{chosen});
                        }
                    }
                }
            }
        }
        co_await next();
    };
}

// ---------------------------------------------------------------------------
// clean_path
// ---------------------------------------------------------------------------

namespace detail {

// Why a path was refused.
enum class PathError {
    None,
    Malformed, // not an origin-form path, a control byte, or a bad escape
    Traversal, // a ".." segment survived decoding
    TooLong,   // length/segment-count bound exceeded
};

// Bounds, deliberately independent of any header-size budget: an HPACK-decoded
// `:path` is not subject to the header block limit.
inline constexpr std::size_t kMaxPathBytes = 2048;
inline constexpr std::size_t kMaxSegmentBytes = 255;
inline constexpr std::size_t kMaxSegments = 32;

// Decodes a request path and reduces it to a canonical lookup key: always
// starts with '/', never ends with '/' except for the root, and carries no
// empty, "." or ".." segments. Percent-encoded separators are refused outright
// so no escape can create a segment boundary after the ".." test.
inline std::optional<std::string> decode_and_normalize(std::string_view raw, PathError &err) {
    err = PathError::None;

    if (raw.empty() || raw.front() != '/') {
        err = PathError::Malformed;
        return std::nullopt;
    }
    if (raw.size() > kMaxPathBytes) {
        err = PathError::TooLong;
        return std::nullopt;
    }

    std::vector<std::string> segments;
    std::string cur;
    cur.reserve(64);

    auto push_segment = [&]() -> bool {
        if (cur.empty() || cur == ".") {
            cur.clear();
            return true; // collapse "//" and "/./"
        }
        if (cur == "..") {
            err = PathError::Traversal;
            return false;
        }
        if (cur.size() > kMaxSegmentBytes || segments.size() >= kMaxSegments) {
            err = PathError::TooLong;
            return false;
        }
        segments.push_back(cur);
        cur.clear();
        return true;
    };

    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);

        // Space and every control byte, plus DEL, must arrive escaped.
        if (c <= 0x20 || c == 0x7F) {
            err = PathError::Malformed;
            return std::nullopt;
        }
        if (c == '\\') {
            err = PathError::Malformed; // backslash confusion
            return std::nullopt;
        }

        if (c != '%') {
            if (c == '/') {
                if (!push_segment()) {
                    return std::nullopt;
                }
            } else {
                cur.push_back(static_cast<char>(c));
            }
            continue;
        }

        if (i + 2 >= raw.size()) {
            err = PathError::Malformed;
            return std::nullopt;
        }
        const int hi = hex_digit_value(raw[i + 1]);
        const int lo = hex_digit_value(raw[i + 2]);
        if (hi < 0 || lo < 0) {
            err = PathError::Malformed;
            return std::nullopt;
        }
        i += 2;
        const unsigned char decoded = static_cast<unsigned char>((hi << 4) | lo);

        // An escaped separator would let one segment become two after the ".."
        // check has already run on the raw text.
        if (decoded == '/' || decoded == '\\' || decoded == 0x00 || decoded < 0x20 || decoded == 0x7F) {
            err = PathError::Malformed;
            return std::nullopt;
        }
        cur.push_back(static_cast<char>(decoded));
    }
    if (!push_segment()) {
        return std::nullopt;
    }

    std::string out{"/"};
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i != 0) {
            out.push_back('/');
        }
        out += segments[i];
    }
    return out;
}

// Re-encodes the bytes that would otherwise change the meaning of the
// request-target (or split the request line).
inline std::string reencode_clean_path(std::string_view normalized) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(normalized.size());
    for (const unsigned char c : normalized) {
        if (c == '%' || c == '?' || c == '#' || c == ' ' || c < 0x21 || c == 0x7F) {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

} // namespace detail

// Normalizes the request path; a traversal attempt is refused with 400. The
// Router has already selected the route by the time middleware runs, so the
// rewrite is visible to the handler (Request::path) rather than to route lookup.
inline Middleware clean_path() {
    return [](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string_view raw = req.target();
        const std::size_t qmark = raw.find('?');
        const std::string_view path = raw.substr(0, qmark);
        const std::string_view query = qmark == std::string_view::npos ? std::string_view{} : raw.substr(qmark);
        detail::PathError err = detail::PathError::None;
        auto normalized = detail::decode_and_normalize(path, err);
        if (!normalized) {
            res.status(status::bad_request);
            co_await res.send({});
            co_return;
        }
        if (*normalized != path) {
            req.set_target(detail::reencode_clean_path(*normalized) + std::string{query});
        }
        co_await next();
    };
}

// Removes `prefix` from the front of the path, re-mounting a sub-application at
// its root. Only a whole-segment prefix matches. As with clean_path(), the
// rewrite affects what the handler sees, not route selection.
inline Middleware strip_prefix(std::string prefix) {
    return [prefix = std::move(prefix)](Request &req, Response &res, Next next) -> capy::task<void> {
        std::string target;
        const std::string_view path = req.path();
        if (path == prefix) {
            target = "/";
        } else if (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/') {
            target.assign(path.substr(prefix.size()));
        } else {
            co_await next();
            co_return;
        }
        if (!req.query().empty()) {
            target.push_back('?');
            target.append(req.query());
        }
        req.set_target(std::move(target));
        co_await next();
    };
}

// ---------------------------------------------------------------------------
// redirect_slashes
// ---------------------------------------------------------------------------

inline Middleware redirect_slashes() {
    return [](Request &req, Response &res, Next next) -> capy::task<void> {
        const std::string_view path = req.path();
        // A target beginning with "//" (or "/\", which WHATWG URL parsers treat
        // as "//") would shorten to a scheme-relative Location: never redirect
        // those.
        if (path.size() > 1 && path.back() == '/' && path[1] != '/' && path[1] != '\\') {
            std::string location{path.substr(0, path.size() - 1)};
            if (!req.query().empty()) {
                location.push_back('?');
                location.append(req.query());
            }
            // 301 lets a user agent rewrite a non-idempotent method to GET and
            // drop the body; preserve the method for everything but GET/HEAD.
            const int code = (req.method() == Method::Get || req.method() == Method::Head) ? status::moved_permanently
                                                                                           : status::permanent_redirect;
            res.status(code).header(std::string{field::location}, std::move(location));
            co_await res.send({});
            co_return;
        }
        co_await next();
    };
}

// ---------------------------------------------------------------------------
// recovery / timeout
// ---------------------------------------------------------------------------

// Catches an exception thrown by the rest of the chain and answers 500 (or
// closes a started response), matching the Asio tree's recovery().
inline Middleware recovery() {
    return [](Request &, Response &res, Next next) -> capy::task<void> {
        bool threw = false;
        try {
            co_await next();
        } catch (const std::exception &e) {
            SIMPLE_HTTP_ERROR_LOG("middleware chain threw: {}", e.what());
            threw = true;
        } catch (...) {
            SIMPLE_HTTP_ERROR_LOG("middleware chain threw: non-std exception");
            threw = true;
        }
        if (threw) {
            co_await detail::answer_after_throw(res);
        }
    };
}

// Bounds the downstream chain. On expiry an unanswered request becomes 504 (the
// Asio tree's status) and a started one is closed. WebSocket upgrades are
// long-lived and are left alone.
inline Middleware timeout(std::chrono::milliseconds deadline) {
    return [deadline](Request &req, Response &res, Next next) -> capy::task<void> {
        if (req.header(field::upgrade) && header_has_token(req.headers(), field::upgrade, "websocket")) {
            co_await next();
            co_return;
        }
        auto [ec] = co_await corosio::timeout(detail::chain_result(std::move(next)), deadline);
        if (ec != capy::cond::timeout) {
            co_return;
        }
        SIMPLE_HTTP_WARN_LOG("middleware chain exceeded {} ms", deadline.count());
        if (res.started()) {
            res.sink().close_after();
            co_return;
        }
        res.status(status::gateway_timeout).content_type("text/plain");
        co_await res.send("Gateway Timeout");
    };
}

// ---------------------------------------------------------------------------
// decompress_request / compress
// ---------------------------------------------------------------------------

// Decodes a single gzip/br request body before the handler runs and removes the
// now-stale encoding fields. A coding list is refused with 415: guessing the
// layer order would corrupt bytes. The decoded body is buffered and replaces
// the request's Body, bounded by config.max_decoded_bytes (413).
inline Middleware decompress_request(RequestDecompressionConfig config = {},
                                     std::function<bool(const Request &)> skip = {}) {
    return [config = std::move(config), skip = std::move(skip)](Request &req, Response &res,
                                                                Next next) -> capy::task<void> {
        bool covered = !detail::path_is_excluded(config.excluded_paths, req.path());
        if (covered && skip && skip(req)) {
            covered = false;
        }
        if (!covered) {
            co_await next();
            co_return;
        }

        const auto values = req.headers().get_all(field::content_encoding);
        if (values.empty()) {
            co_await next();
            co_return;
        }
        const ContentCoding coding =
            values.size() == 1 ? parse_content_coding(values.front()) : ContentCoding::Unsupported;
        if (coding == ContentCoding::Identity) {
            co_await next();
            co_return;
        }

        const bool allowed =
            (coding == ContentCoding::Gzip && config.gzip) || (coding == ContentCoding::Brotli && config.brotli);
        if (!allowed) {
            std::string accept;
            if (config.gzip) {
                accept = "gzip";
            }
            if (config.brotli) {
                if (!accept.empty()) {
                    accept += ", ";
                }
                accept += "br";
            }
            res.status(status::unsupported_media_type);
            if (!accept.empty()) {
                res.header(std::string{field::accept_encoding}, std::move(accept));
            }
            co_await res.send("unsupported content-encoding");
            co_return;
        }

        auto [read_ec, wire] = co_await req.body().read_all();
        if (read_ec) {
            res.status(status::bad_request);
            co_await res.send("could not read request body");
            co_return;
        }

        auto decoder = make_decoder(coding == ContentCoding::Gzip ? kEncodingGzip : kEncodingBrotli);
        if (!decoder) {
            res.status(status::unsupported_media_type);
            co_await res.send("unsupported content-encoding");
            co_return;
        }
        const std::size_t cap =
            config.max_decoded_bytes == 0 ? std::numeric_limits<std::size_t>::max() : config.max_decoded_bytes;
        bool exceeded = false;
        std::string decoded = decoder->write_bounded(wire, cap, exceeded);
        if (!exceeded) {
            decoded += decoder->finish_bounded(cap - decoded.size(), exceeded);
        }
        if (exceeded) {
            res.status(status::payload_too_large);
            co_await res.send("decoded body too large");
            co_return;
        }
        if (decoder->failed()) {
            res.status(status::bad_request);
            co_await res.send("malformed content-encoding");
            co_return;
        }

        // Replace the body with the decoded bytes. Trailers decoded while the
        // wire body was consumed are carried over.
        auto payload = std::make_shared<std::string>(std::move(decoded));
        auto consumed = std::make_shared<bool>(false);
        auto trailers = std::make_shared<Headers>(req.body().trailers());
        req.body() = Body(
            [payload, consumed]() -> capy::task<Result<ReadResult>> {
                if (*consumed) {
                    co_return Result<ReadResult>{Error{}, ReadResult::end()};
                }
                *consumed = true;
                co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(*payload))};
            },
            trailers);

        req.headers().erase(field::content_encoding);
        req.headers().erase(field::content_length);
        req.headers().erase("content-md5");
        req.headers().erase("content-digest");
        co_await next();
    };
}

// Compresses the response when the client's Accept-Encoding negotiates a codec
// this build produces. The decorator is installed on the Response for the
// duration of the chain, so streaming responses compress too.
inline Middleware compress(CompressionConfig config = {}, std::function<bool(const Request &)> skip = {}) {
    config.enabled = true;
    return [config = std::move(config), skip = std::move(skip)](Request &req, Response &res,
                                                                Next next) -> capy::task<void> {
        bool covered = !detail::path_is_excluded(config.excluded_paths, req.path());
        if (covered && skip && skip(req)) {
            covered = false;
        }
        if (!covered) {
            co_await next();
            co_return;
        }

        const auto accept = req.header(field::accept_encoding);
        auto encoding = accept ? negotiate_encoding(parse_accept_encoding(*accept), config) : std::nullopt;
        if (!encoding || req.method() == Method::Head || res.sink().head_request()) {
            co_await next();
            co_return;
        }

        CompressingSink sink{res.sink(), config, std::move(*encoding)};
        res.set_sink(sink);
        struct Restore {
            Response &res;
            ~Restore() { res.reset_sink(); }
        } restore{res};
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
