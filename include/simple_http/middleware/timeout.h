#pragma once

#include <chrono>

#include <boost/capy/cond.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/middleware/detail/chain.h"

namespace simple_http {
namespace middleware {

// Bounds the downstream chain. On expiry an unanswered request becomes 504 (the
// Asio tree's status) and a started one is closed.
inline Middleware timeout(std::chrono::milliseconds deadline) {
    return [deadline](Request &, Response &res, Next next) -> capy::task<void> {
        auto [ec] = co_await corosio::timeout(detail::chain_result(std::move(next)), deadline);
        if (ec != capy::cond::timeout) {
            co_return;
        }
        SIMPLE_HTTP_WARN_LOG("middleware chain exceeded {} ms", deadline.count());
        if (res.started()) {
            res.sink().close_after();
            co_return;
        }
        res.remove_header(field::content_type);
        res.remove_header(field::content_encoding);
        res.remove_header(field::content_length);
        res.remove_header(field::content_range);
        res.remove_header(field::content_language);
        res.remove_header(field::content_disposition);
        res.remove_header(field::location);
        res.remove_header(field::etag);
        res.remove_header(field::last_modified);
        res.remove_header(field::trailer);
        res.clear_trailers();
        res.clear_bad_status();
        res.status(status::gateway_timeout).content_type("text/plain");
        co_await res.send("Gateway Timeout");
    };
}

} // namespace middleware
} // namespace simple_http
