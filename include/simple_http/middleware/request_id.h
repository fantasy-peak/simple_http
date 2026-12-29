#pragma once

// Request-id middleware: adopts X-Request-Id or generates one, echoes it, and publishes RequestId.

#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <utility>

#include "simple_http/core/http_field.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/middleware/detail/context.h"

namespace simple_http {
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
