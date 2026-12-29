#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/http_field.h"
#include "simple_http/core/http_method.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/url_encoding.h"
#include "simple_http/core/url_path.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

namespace detail {

// Re-encodes the bytes that would otherwise change the meaning of the
// request-target (or split the request line).
inline std::string reencode_clean_path(std::string_view normalized) {
    return simple_http::detail::percent_encode_bytes(normalized, "%?# ");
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
        PathError err = PathError::None;
        auto normalized = decode_and_normalize(path, err);
        if (!normalized) {
            res.status(status::bad_request);
            co_await res.send({});
            co_return;
        }
        // decode_and_normalize drops a trailing slash; preserve it so
        // redirect_slashes and exact "/path/" routes see the original shape.
        if (path.size() > 1 && path.back() == '/' && normalized->size() > 1 && normalized->back() != '/') {
            normalized->push_back('/');
        }
        if (*normalized != req.path()) {
            req.set_normalized_path(std::move(*normalized));
        }
        co_await next();
    };
}

// Removes `prefix` from the front of the path, re-mounting a sub-application at
// its root. Only a whole-segment prefix matches. As with clean_path(), the
// rewrite affects what the handler sees, not route selection.
inline Middleware strip_prefix(std::string prefix) {
    while (prefix.size() > 1 && prefix.back() == '/') {
        prefix.pop_back();
    }
    return [prefix = std::move(prefix)](Request &req, Response &, Next next) -> capy::task<void> {
        std::string target_path;
        const std::string_view path = req.path();
        if (path == prefix) {
            target_path = "/";
        } else if (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/') {
            target_path.assign(path.substr(prefix.size()));
        } else {
            co_await next();
            co_return;
        }
        req.set_normalized_path(std::move(target_path));
        co_await next();
    };
}

// ---------------------------------------------------------------------------
// redirect_slashes
// ---------------------------------------------------------------------------

inline Middleware redirect_slashes() {
    return [](Request &req, Response &res, Next next) -> capy::task<void> {
        // The target carries the wire-encoded path; using it avoids turning a
        // decoded '?'/'#' back into a query/fragment delimiter in Location.
        const std::string_view target = req.target();
        const std::string_view raw_path = target.substr(0, target.find('?'));
        // A target beginning with "//" (or "/\", which WHATWG URL parsers treat
        // as "//") would shorten to a scheme-relative Location: never redirect
        // those.
        if (raw_path.size() > 1 && raw_path.back() == '/' && raw_path[1] != '/' && raw_path[1] != '\\') {
            std::string location{raw_path.substr(0, raw_path.size() - 1)};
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
