#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/url_path.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {
namespace middleware {

namespace detail {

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
        PathError err = PathError::None;
        auto normalized = decode_and_normalize(path, err);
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
    return [prefix = std::move(prefix)](Request &req, Response &, Next next) -> capy::task<void> {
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

} // namespace middleware
} // namespace simple_http
