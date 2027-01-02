#pragma once

// Per-request body read limit. Route middleware sets the limit before the
// extract handler runs; Body::read()/read_all() fail with message_size once
// the cumulative bytes read exceed it, and body extractors map that error to
// 413 payload_too_large. max_bytes == 0 disables the extra limit for the
// route (protocol-level max_body_bytes still applies).
//
// The limit counts bytes as read by the handler, i.e. after
// request_decompression if that middleware wraps the body. The previous limit
// is restored when the downstream chain returns.

#include <cstddef>
#include <optional>

#include "simple_http/core/async_types.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http::middleware {

inline Middleware body_limit(std::size_t max_bytes) {
    const std::optional<std::size_t> limit = max_bytes == 0 ? std::nullopt : std::optional<std::size_t>{max_bytes};
    return [limit](Request &req, Response &, Next next) -> capy::task<void> {
        struct RestoreBodyLimit {
            Request &req;
            std::optional<std::size_t> previous;
            ~RestoreBodyLimit() { req.set_body_limit(previous); }
        };
        const auto previous = req.body_limit();
        RestoreBodyLimit restore{req, previous};
        req.set_body_limit(limit);
        co_await next();
    };
}

} // namespace simple_http::middleware
