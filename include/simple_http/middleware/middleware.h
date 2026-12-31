#pragma once

// Built-in middleware for the coroutine-native backend.
//
// Each middleware has its own header under simple_http/middleware/ (auth
// middlewares under middleware/auth/); include that header directly to keep a
// translation unit narrow. This aggregate is the "all non-glaze middleware"
// entry point. The glaze-gated JWT/OIDC middleware live in middleware/auth/
// and are intentionally not included here, so this header stays usable from
// <simple_http/no_glaze.h>.
//
// It also keeps maybe_not_modified(), the conditional-request helper that is
// not a middleware (the handler owns the validators).

#include <cstdint>
#include <string>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/http/conditional.h"
#include "simple_http/http/header_util.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/access_log.h"
#include "simple_http/middleware/auth/basic_auth.h"
#include "simple_http/middleware/auth/key_auth.h"
#include "simple_http/middleware/body_limit.h"
#include "simple_http/middleware/compression.h"
#include "simple_http/middleware/cookie_session.h"
#include "simple_http/middleware/cors.h"
#include "simple_http/middleware/csrf.h"
#include "simple_http/middleware/etag.h"
#include "simple_http/middleware/path.h"
#include "simple_http/middleware/rate_limit.h"
#include "simple_http/middleware/real_ip.h"
#include "simple_http/middleware/recovery.h"
#include "simple_http/middleware/request_decompression.h"
#include "simple_http/middleware/request_id.h"
#include "simple_http/middleware/secure_headers.h"
#include "simple_http/middleware/session.h"
#include "simple_http/middleware/timeout.h"

namespace simple_http {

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
    if (const auto inm = simple_http::detail::combined_header_value(req.headers(), field::if_none_match);
        inm && !inm->empty()) {
        not_modified = etag_matches(*inm, etag);
    } else if (const auto ims = req.header(field::if_modified_since); ims && last_modified_unix > 0) {
        const auto since = parse_http_date(*ims);
        not_modified = since.has_value() && last_modified_unix <= *since;
    }
    if (!not_modified) {
        co_return false;
    }
    // Go's writeNotModified: a 304 carries no representation metadata, and
    // Last-Modified is dropped once an ETag is present.
    res.remove_header(field::content_type);
    res.remove_header(field::content_length);
    res.remove_header(field::content_encoding);
    if (!etag.empty()) {
        res.remove_header(field::last_modified);
    }
    res.status(status::not_modified);
    co_await res.send({});
    co_return true;
}

} // namespace simple_http
