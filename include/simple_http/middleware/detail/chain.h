#pragma once

// Chain helpers shared by timeout() and recovery().

#include <system_error>

#include <boost/capy/error.hpp>
#include <boost/capy/ex/this_coro.hpp>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/http/handler.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {
namespace detail {

// Wraps the chain in a results-shaped awaitable so corosio::timeout (which
// races results-returning awaitables) can bound it. A chain that finishes after
// its stop token was requested reports cancellation, which is how the racer
// tells "the deadline won" from "the chain completed".
inline capy::task<capy::results<>> chain_result(Next next) {
    const auto token = co_await capy::this_coro::stop_token;
    if (token.stop_requested()) {
        co_return capy::results<>{make_error_code(capy::error::canceled)};
    }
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
    res.clear_bad_status();
    res.status(status::internal_server_error);
    co_await res.send({});
}

} // namespace detail
} // namespace middleware
} // namespace simple_http
