#pragma once

// CSRF protection for the coroutine-native backend: the double-submit-cookie
// pattern.
//
// On a safe request (GET/HEAD/OPTIONS/TRACE) the middleware makes sure a random
// CSRF cookie exists and publishes its value on the request. The page/API reads
// it with csrf_token(req) (or reads the non-HttpOnly cookie directly) and sends
// it back in the configured header, a urlencoded form field (gorilla/csrf
// style; the body is buffered and replayed to the handler) or an optional query
// parameter on unsafe requests. The middleware compares cookie and token in
// constant time; a mismatch is 403.
//
//     router.use(simple_http::middleware::csrf({
//         .cookie_name = "__Host-csrf",
//         .header_name = "x-csrf-token",
//     }));
//
// Double-submit is stateless and does not require a server-side session. It is
// weaker than a synchronizer token when subdomains are untrusted, so use
// `__Host-` cookies, keep the application on one origin, and combine it with
// SameSite cookies. Form lookups only parse application/x-www-form-urlencoded
// bodies up to max_form_bytes; multipart forms should copy the token into the
// configured header.
//
// Exempt paths are for signature-verified webhooks. Do not exempt /login or any
// route that changes state just because it is unauthenticated: login CSRF is a
// real attack.

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"     // constant_time_equal
#include "simple_http/core/url_parse.h" // parse_url
#include "simple_http/core/url_path.h"
#include "simple_http/detail/auth.h" // form/query token extraction
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/session.h" // random_token / detail::format_cookie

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
    // Additional accepted Origin/Referer hosts (host[:port]), like gorilla's
    // TrustedOrigins. Same-origin requests always pass.
    std::vector<std::string> trusted_origins;
    // Token lookup order on unsafe requests: header first, then the urlencoded
    // form field (gorilla/csrf checks headers then the form body), then an
    // optional query parameter. Form lookups buffer the body (bounded by
    // max_form_bytes) and install a replay reader so handlers still see it.
    std::string form_field{"_csrf"};
    std::string query_param{};
    std::size_t max_form_bytes{64 * 1024};
};

namespace detail {

[[nodiscard]] inline bool is_trusted_origin(std::string_view authority,
                                            const std::vector<std::string> &trusted) noexcept {
    for (const auto &entry : trusted) {
        if (iequals_ci(entry, authority)) {
            return true;
        }
    }
    return false;
}

// gorilla/csrf's defense in depth for unsafe methods: an Origin, when present,
// must be same-origin (or trusted); without an Origin a TLS request must carry
// a Referer from the same host. Plaintext requests opt out of the Referer rule,
// as gorilla's PlaintextHTTPRequest does. Returns nullopt on success, otherwise
// gorilla's failure reason.
[[nodiscard]] inline std::optional<std::string_view> csrf_origin_failure(const Request &req,
                                                                         const std::vector<std::string> &trusted) {
    const auto host = req.header(field::host);
    const std::string_view request_host = host ? *host : std::string_view{};
    const std::string_view request_scheme = req.secure() ? "https" : "http";

    if (const auto origin = req.header(field::origin); origin && !origin->empty()) {
        const auto parsed = parse_url(*origin);
        if (!parsed) {
            return std::string_view{"origin invalid"};
        }
        if (!(parsed->scheme == request_scheme && iequals_ci(parsed->authority, request_host)) &&
            !is_trusted_origin(parsed->authority, trusted)) {
            return std::string_view{"origin invalid"};
        }
        return std::nullopt;
    }

    if (!req.secure()) {
        return std::nullopt;
    }
    const auto referer = req.header(field::referer);
    if (!referer || referer->empty()) {
        return std::string_view{"referer not supplied"};
    }
    const auto parsed = parse_url(*referer);
    if (!parsed) {
        // A network-path reference ("//host/path") carries an authority even
        // without a scheme; it must still match the request host.
        if (referer->starts_with("//")) {
            const std::string_view rest = referer->substr(2);
            const std::size_t end = rest.find_first_of("/?#");
            const std::string_view authority = rest.substr(0, end);
            if (authority.empty() || (authority.find('@') != std::string_view::npos)) {
                return std::string_view{"referer invalid"};
            }
            if (!iequals_ci(authority, request_host) && !is_trusted_origin(authority, trusted)) {
                return std::string_view{"referer invalid"};
            }
            return std::nullopt;
        }
        // A relative reference has no host to compare (Go's url.Parse leaves
        // Scheme/Host empty); only a malformed absolute URL is invalid.
        if (referer->find("://") == std::string_view::npos) {
            return std::nullopt;
        }
        return std::string_view{"referer invalid"};
    }
    if (parsed->scheme != "https") {
        return std::string_view{"referer invalid"};
    }
    if (!parsed->authority.empty() && !iequals_ci(parsed->authority, request_host) &&
        !is_trusted_origin(parsed->authority, trusted)) {
        return std::string_view{"referer invalid"};
    }
    return std::nullopt;
}

} // namespace detail

namespace middleware {

inline Middleware csrf(CsrfConfig config = {}) {
    return [config = std::move(config)](Request &req, Response &res, Next next) -> capy::task<void> {
        const Method method = req.method();
        const bool safe =
            method == Method::Get || method == Method::Head || method == Method::Options || method == Method::Trace;

        bool exempt = false;
        if (!safe && !config.exempt_paths.empty()) {
            // Canonicalize so `..` and encoded segments cannot bypass an exemption.
            // A path that cannot be normalized (traversal, bad escape) is never
            // exempt: falling back to the raw path would let `/hook/../admin`
            // inherit the `/hook/` exemption.
            const std::string_view raw_path = req.path();
            PathError path_error = PathError::None;
            auto normalized = decode_and_normalize(raw_path, path_error);
            if (!normalized.has_value() && path_error == PathError::Malformed && !raw_path.empty() &&
                raw_path.front() == '/') {
                // Router has already decoded req.path(); decoded spaces or '%'
                // make re-decoding Malformed. Accept that canonical shape only
                // if it carries no dot-segment traversal.
                bool traversal = false;
                std::size_t pos = 1;
                for (;;) {
                    const std::size_t slash = raw_path.find('/', pos);
                    const std::string_view segment =
                        raw_path.substr(pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos);
                    if (segment == "." || segment == "..") {
                        traversal = true;
                        break;
                    }
                    if (slash == std::string_view::npos) {
                        break;
                    }
                    pos = slash + 1;
                }
                if (!traversal) {
                    normalized = std::string{raw_path};
                }
            }
            if (normalized.has_value()) {
                for (const auto &prefix : config.exempt_paths) {
                    if (prefix.empty()) {
                        continue;
                    }
                    std::string_view boundary{prefix};
                    while (boundary.size() > 1 && boundary.back() == '/') {
                        boundary.remove_suffix(1);
                    }
                    if (boundary == "/" || *normalized == boundary ||
                        (normalized->size() > boundary.size() && normalized->starts_with(boundary) &&
                         (*normalized)[boundary.size()] == '/')) {
                        exempt = true;
                        break;
                    }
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
            // Defense in depth before the token check, matching gorilla/csrf.
            if (const auto reason = simple_http::detail::csrf_origin_failure(req, config.trusted_origins); reason) {
                res.status(status::forbidden);
                res.content_type("text/plain; charset=utf-8");
                res.header(field::x_content_type_options, "nosniff");
                std::string body{"Forbidden - "};
                body.append(*reason);
                body.push_back('\n');
                co_await res.send(std::move(body));
                co_return;
            }
            const auto state = req.get_request_state<CsrfToken>();
            std::string supplied_value;
            bool supplied_present = false;
            if (const auto header = req.header(config.header_name); header && !header->empty()) {
                supplied_value.assign(*header);
                supplied_present = true;
            }
            if (!supplied_present && !config.form_field.empty() &&
                simple_http::detail::is_urlencoded_content_type(req)) {
                auto [form_ec, form] =
                    co_await simple_http::detail::read_urlencoded_form_body(req, config.max_form_bytes);
                if (form_ec) {
                    // The body has been (partially) consumed and cannot be
                    // replayed; reject rather than letting a query token pass
                    // through with a damaged request body.
                    const bool too_large = form_ec == make_error_code(std::errc::message_size);
                    res.status(too_large ? status::payload_too_large : status::forbidden);
                    res.content_type("text/plain; charset=utf-8");
                    res.header(field::x_content_type_options, "nosniff");
                    co_await res.send(too_large ? "Forbidden - CSRF form body too large\n"
                                                : "Forbidden - CSRF token invalid\n");
                    co_return;
                }
                if (const auto value = simple_http::detail::form_first(form.fields, config.form_field)) {
                    supplied_value = *value;
                    supplied_present = true;
                }
            }
            if (!supplied_present && !config.query_param.empty()) {
                const auto fields = simple_http::detail::parse_urlencoded(req.query());
                if (const auto value = simple_http::detail::form_first(fields, config.query_param)) {
                    supplied_value = *value;
                    supplied_present = true;
                }
            }
            if (!state || !supplied_present || supplied_value.empty() ||
                !constant_time_equal(state->value, supplied_value)) {
                // Same rejection shape as gorilla/csrf's default ErrorHandler.
                const bool missing = !supplied_present || supplied_value.empty();
                res.status(status::forbidden);
                res.content_type("text/plain; charset=utf-8");
                res.header(field::x_content_type_options, "nosniff");
                co_await res.send(missing ? "Forbidden - CSRF token not found in request\n"
                                          : "Forbidden - CSRF token invalid\n");
                co_return;
            }
        }

        // The response depends on the CSRF cookie, so shared caches must key on
        // it (gorilla/csrf adds the same hint after validation succeeds).
        if (!exempt) {
            res.header(std::string{field::vary}, "Cookie");
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
