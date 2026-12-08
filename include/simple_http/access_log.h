#pragma once

// Structured access logging and request ids for the coroutine backend.

#include <chrono>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/logging.h"
#include "simple_http/core/source_location.h"
#include "simple_http/core/span.h"
#include "simple_http/core/types.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {

struct RequestId {
    std::string value;
};

struct ClientIp {
    std::string value;
};

namespace middleware {
namespace access_detail {

inline std::string random_hex(std::size_t bytes) {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (std::size_t i = 0; i < bytes; ++i) {
        const auto byte = static_cast<std::uint8_t>(rng() & 0xFFU);
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 0x0FU]);
    }
    return out;
}

} // namespace access_detail

// Emits one structured "access" record after the handler chain completes.
inline Middleware access_log() {
    return [](Request &req, Response &res, Next next) -> Task {
#if SIMPLE_HTTP_ENABLE_LOG
        const auto start = std::chrono::steady_clock::now();
#endif
        co_await next();
#if SIMPLE_HTTP_ENABLE_LOG
        const auto elapsed_us =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        const int status = res.status_code();

        std::vector<Attr> attrs;
        attrs.reserve(12);
        attrs.emplace_back("method", req.method_token());
        attrs.emplace_back("path", req.path());
        if (!req.query().empty()) {
            attrs.emplace_back("query", req.query());
        }
        attrs.emplace_back("status", static_cast<std::int64_t>(status));
        attrs.emplace_back("duration_ms", static_cast<double>(elapsed_us) / 1000.0);
        attrs.emplace_back("peer", req.peer_address());
        attrs.emplace_back("http_version", to_string(req.version()));
        if (const auto id = req.get_request_state<RequestId>()) {
            attrs.emplace_back("request_id", id->value);
        }
        if (const auto ip = req.get_request_state<ClientIp>()) {
            attrs.emplace_back("client_ip", ip->value);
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
    };
}

// Adopts X-Request-Id or generates one, echoes it, and publishes RequestId.
inline Middleware request_id() {
    return [](Request &req, Response &res, Next next) -> Task {
        std::string id;
        if (const auto existing = req.header(field::x_request_id); existing.has_value() && !existing->empty()) {
            id.assign(*existing);
        } else {
            id = access_detail::random_hex(16);
        }
        res.header(std::string(field::x_request_id), id);
        req.set_request_state(std::make_shared<RequestId>(RequestId{std::move(id)}));
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
