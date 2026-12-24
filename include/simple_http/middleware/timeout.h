#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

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

// Bounds the downstream chain. On expiry an unanswered request becomes 504 and
// a started one is closed. The inner chain receives a child CancelToken and an
// absolute deadline (min of any existing deadline and now + budget); expiry
// cancels only the child token with RequestTimeout, leaving the transport
// untouched so the 504/close can be committed. The previous token/deadline are
// restored on scope exit.
inline Middleware timeout(std::chrono::milliseconds budget) {
    return [budget](Request &req, Response &res, Next next) -> capy::task<void> {
        const auto now = std::chrono::steady_clock::now();
        const CancelToken previous_token = req.cancel_token();
        const Deadline previous_deadline = req.deadline();
        CancelToken child = previous_token.valid() ? previous_token.child() : CancelToken::root();
        const auto budget_deadline = now + std::max(budget, std::chrono::milliseconds{0});
        Deadline effective = previous_deadline.has_value() && *previous_deadline < budget_deadline
                                 ? previous_deadline
                                 : Deadline{budget_deadline};
        struct ScopeRestore {
            Request &req;
            CancelToken token;
            Deadline deadline;
            ~ScopeRestore() {
                req.set_cancel_token(std::move(token));
                req.set_deadline(deadline);
            }
        } restore{req, previous_token, previous_deadline};
        req.set_cancel_token(child);
        req.set_deadline(effective);

        bool timed_out = *effective <= now;
        if (!timed_out) {
            auto [ec] = co_await corosio::timeout(detail::chain_result(std::move(next)), *effective - now);
            timed_out = ec == capy::cond::timeout;
        }
        if (!timed_out) {
            co_return;
        }
        SIMPLE_HTTP_WARN_LOG("middleware chain exceeded {} ms", budget.count());
        // Cancel the handler/proxy token (not the transport token): the
        // ResponseWriter/sink can still commit the 504, exactly like Go.
        child.cancel(CancelReason::RequestTimeout);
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
