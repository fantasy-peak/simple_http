#pragma once

// Structured access logging for the coroutine-native backend.

#include <chrono>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/source_location.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/detail/context.h"

namespace simple_http {
namespace middleware {

// Emits one structured "access" record after the handler chain completes.
inline Middleware access_log() {
    return [](Request &req, Response &res, Next next) -> Task {
#if SIMPLE_HTTP_ENABLE_LOG
        const auto start = std::chrono::steady_clock::now();
        // Snapshot the original request target before downstream middleware rewrites it.
        std::string method{req.method_token()};
        std::string path{req.path()};
        std::string query{req.query()};
#endif
        std::exception_ptr thrown;
        try {
            co_await next();
        } catch (...) {
            thrown = std::current_exception();
        }
#if SIMPLE_HTTP_ENABLE_LOG
        const auto elapsed_us =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        // A handler that wrote no response is turned into a 500 by the router;
        // an escaping exception also becomes a 500 (or closes a started one).
        const int status = (!res.started() || thrown) ? status::internal_server_error : res.status_code();

        std::vector<Attr> attrs;
        attrs.reserve(12);
        attrs.emplace_back("method", method);
        attrs.emplace_back("path", path);
        if (!query.empty()) {
            attrs.emplace_back("query", query);
        }
        attrs.emplace_back("status", static_cast<std::int64_t>(status));
        attrs.emplace_back("duration_ms", static_cast<double>(elapsed_us) / 1000.0);
        attrs.emplace_back("peer", req.peer_address());
        attrs.emplace_back("http_version", to_string(req.version()));
        if (const auto id = req.get_request_state<RequestId>()) {
            attrs.emplace_back("request_id", id->value);
        }
        if (const auto fields = req.get_request_state<LogFields>()) {
            for (const auto &[key, value] : fields->kv) {
                attrs.emplace_back(key, value);
            }
        }
        const LogLevel level = status >= 500 ? LogLevel::Error : (status >= 400 ? LogLevel::Warn : LogLevel::Info);
        log_with_attrs(level, "access", source_location::current(), "request",
                       span<const Attr>{attrs.data(), attrs.size()});
#endif
        if (thrown) {
            std::rethrow_exception(thrown);
        }
    };
}

} // namespace middleware
} // namespace simple_http
