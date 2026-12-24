#pragma once

#include <exception>

#include "simple_http/core/async_types.h"
#include "simple_http/core/logging.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/http/router.h"
#include "simple_http/middleware/detail/chain.h"

namespace simple_http {
namespace middleware {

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

} // namespace middleware
} // namespace simple_http
