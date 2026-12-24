#pragma once

// Runs a client operation with explicit CancelToken and Deadline options
// combined with the awaiting coroutine's own stop token. Cancellation of either
// returns operation_canceled; expiry of the deadline returns timed_out. The
// owner-thread/executor contract remains the caller's.

#include <chrono>
#include <stop_token>
#include <system_error>
#include <tuple>
#include <utility>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/core/async_types.h"
#include "simple_http/core/cancel_token.h"
#include "simple_http/core/deadline.h"
#include "simple_http/detail/linked_stop.h"

namespace simple_http::detail {

template <typename ResultT> ResultT make_error_result(Error ec) {
    ResultT result{};
    std::get<0>(result) = ec;
    return result;
}

template <typename ResultT> ResultT normalize_cancel_errors(ResultT result) {
    Error &ec = std::get<0>(result);
    if (ec == capy::cond::canceled) {
        ec = make_error_code(std::errc::operation_canceled);
    } else if (ec == capy::cond::timeout) {
        ec = make_error_code(std::errc::timed_out);
    }
    return result;
}

template <typename ResultT, typename Fn>
capy::task<ResultT> run_with_cancel(CancelToken token, Deadline deadline, Fn fn) {
    const std::stop_token parent_token = co_await capy::this_coro::stop_token;
    if ((token.valid() && token.cancelled()) || parent_token.stop_requested()) {
        co_return make_error_result<ResultT>(make_error_code(std::errc::operation_canceled));
    }
    if (deadline.has_value() && *deadline <= std::chrono::steady_clock::now()) {
        co_return make_error_result<ResultT>(make_error_code(std::errc::timed_out));
    }
    if (!token.valid()) {
        if (deadline.has_value()) {
            co_return normalize_cancel_errors(co_await corosio::timeout(fn(), *deadline));
        }
        co_return co_await fn();
    }
    LinkedStopSource linked{parent_token, token.stop_token()};
    auto run_inner = [&]() -> capy::task<ResultT> {
        if (deadline.has_value()) {
            co_return co_await corosio::timeout(fn(), *deadline);
        }
        co_return co_await fn();
    };
    co_return normalize_cancel_errors(co_await capy::run(linked.get_token())(run_inner()));
}

} // namespace simple_http::detail
