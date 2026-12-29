#pragma once

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <stop_token>
#include <utility>

#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/linked_stop.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/detail/chain.h"

namespace simple_http {
namespace middleware {
namespace detail {

struct TimeoutTimerState {
    bool finished = false;
    bool fired = false;
};

// Named coroutine: a lambda coroutine would keep a pointer to its closure in
// the outer timeout frame, which can be destroyed before this detached timer
// resumes.
inline capy::task<> timeout_timer_task(CancelToken child, std::shared_ptr<TimeoutTimerState> state,
                                       std::shared_ptr<capy::async_event> done, std::stop_source chain_stop,
                                       std::chrono::steady_clock::time_point deadline) {
    auto [ec] = co_await corosio::delay(deadline);
    if (!ec && !state->finished) {
        state->fired = true;
        child.cancel(CancelReason::RequestTimeout);
        chain_stop.request_stop();
    }
    done->set();
}

} // namespace detail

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
        const Deadline budget_deadline =
            budget.count() > 0 ? simple_http::detail::deadline_from(now, budget) : Deadline{now};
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
        if (timed_out) {
            child.cancel(CancelReason::RequestTimeout);
        } else {
            // Arm the timer before the chain can suspend and cancel the child
            // token from inside the timer itself. Cancelling the token after
            // corosio::timeout returned would be too late: the handler has
            // already resumed once with the cancellation.
            auto timer_state = std::make_shared<detail::TimeoutTimerState>();
            auto timer_done = std::make_shared<capy::async_event>();
            std::stop_source timer_stop;
            std::stop_source chain_stop;
            // Stop and release the detached timer if the enclosing coroutine is
            // destroyed (for example when a server stops a worker context)
            // before the normal cleanup path runs.
            struct TimerCleanup {
                std::shared_ptr<detail::TimeoutTimerState> state;
                std::stop_source *stop;
                ~TimerCleanup() {
                    if (state) {
                        state->finished = true;
                    }
                    if (stop != nullptr) {
                        stop->request_stop();
                    }
                }
            } timer_cleanup{timer_state, &timer_stop};
            const auto parent_stop = co_await capy::this_coro::stop_token;
            if (corosio::io_context *context = req.io_context(); context != nullptr) {
                // A concrete executor copy stays valid for the lifetime of the
                // request's io_context; the borrowed this_coro::executor ref
                // must not outlive this coroutine frame.
                capy::run_async(context->get_executor(), timer_stop.get_token())(
                    detail::timeout_timer_task(child, timer_state, timer_done, chain_stop, *effective));
            } else {
                const auto borrowed = co_await capy::this_coro::executor;
                if (auto *concrete = borrowed.template target<corosio::io_context::executor_type>()) {
                    corosio::io_context::executor_type executor = *concrete;
                    capy::run_async(executor, timer_stop.get_token())(
                        detail::timeout_timer_task(child, timer_state, timer_done, chain_stop, *effective));
                } else {
                    capy::run_async(borrowed, timer_stop.get_token())(
                        detail::timeout_timer_task(child, timer_state, timer_done, chain_stop, *effective));
                }
            }
            simple_http::detail::LinkedStopSource linked{parent_stop, chain_stop.get_token()};
            auto run_chain = [&]() -> capy::task<capy::results<>> {
                co_return co_await capy::run(linked.get_token())(detail::chain_result(std::move(next)));
            };
            std::exception_ptr failure;
            try {
                (void)co_await run_chain();
            } catch (...) {
                failure = std::current_exception();
            }
            timer_state->finished = true;
            timer_stop.request_stop();
            auto wait_timer = [timer_done]() -> capy::task<> { (void)co_await timer_done->wait(); };
            co_await capy::run(std::stop_token{})(wait_timer());
            if (failure) {
                std::rethrow_exception(failure);
            }
            timed_out = timer_state->fired;
        }
        if (!timed_out) {
            co_return;
        }
        SIMPLE_HTTP_WARN_LOG("middleware chain exceeded {} ms", budget.count());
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
