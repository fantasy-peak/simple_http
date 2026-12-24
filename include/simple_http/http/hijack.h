#pragma once

// Go net/http Hijacker equivalent for HTTP/1.x handlers. Returns a raw,
// byte-transparent stream over the connection, replaying any bytes already
// buffered after the request head. The handler speaks the protocol directly
// (including any response bytes); no HTTP response is generated.
//
// Hijack may be called before or after the response starts: buffered response
// bytes (including a compression sink) are flushed first, mirroring Go's
// flush-then-hijack. After a successful takeover req.body() is invalidated
// (reads return operation_not_permitted) and res must not be written again.
// The returned stream is owned by the handler call: use it before the handler
// returns. HTTP/2 and HTTP/3 do not support Hijacker and report
// operation_not_supported.

#include <memory>

#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/websocket/upgrade.h"

namespace simple_http {

using HijackedStream = TunnelStream;

class Hijacker {
  public:
    static capy::task<Result<std::unique_ptr<HijackedStream>>> hijack(Request &req, Response &res) {
        UpgradeCapability *capability = res.sink().upgrade_capability();
        if (capability == nullptr) {
            co_return Result<std::unique_ptr<HijackedStream>>{make_error_code(std::errc::operation_not_supported),
                                                              nullptr};
        }
        co_return co_await capability->hijack(req, res);
    }
};

inline capy::task<Result<std::unique_ptr<HijackedStream>>> hijack(Request &req, Response &res) {
    co_return co_await Hijacker::hijack(req, res);
}

} // namespace simple_http
