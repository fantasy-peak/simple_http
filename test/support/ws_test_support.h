#pragma once

// Test helper: route + upgrade with the old router.ws convenience semantics.

#include <functional>
#include <string>
#include <utility>

#include <simple_http/http/router.h>
#include <simple_http/websocket/upgrade.h>

namespace simple_http::ws_test {

using MessageHandler = std::function<capy::task<void>(Request &, WebSocket &)>;

inline Handler upgrade_handler(MessageHandler handler, std::function<bool(const Request &)> check_origin = {}) {
    return [handler = std::move(handler), check_origin = std::move(check_origin)](Request &req,
                                                                                  Response &res) -> capy::task<void> {
        if (!req.is_websocket()) {
            // A CONNECT with an unknown :protocol is not a WebSocket request;
            // leave the path unclaimed, like the Go reference.
            if (req.method() == Method::Connect) {
                res.status(status::not_found);
                co_await res.send("not found\n");
                co_return;
            }
            res.status(status::upgrade_required).header("upgrade", "websocket");
            co_await res.send("expected websocket upgrade\n");
            co_return;
        }
        WebSocketUpgradeOptions options;
        if (check_origin) {
            options.check_origin = check_origin;
        }
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res, options);
        if (ec) {
            if (!res.started()) {
                const bool forbidden = ec == WebSocketErrc::origin_denied;
                res.status(forbidden ? status::forbidden : status::bad_request)
                    .content_type("text/plain; charset=utf-8");
                co_await res.send(forbidden ? "forbidden\n" : "bad request\n");
            }
            co_return;
        }
        bool threw = false;
        try {
            co_await handler(req, *ws);
        } catch (...) {
            threw = true;
        }
        if (threw) {
            (void)co_await ws->close(websocket_close::internal_error);
        } else if (ws->is_open()) {
            (void)co_await ws->close(websocket_close::normal);
        }
    };
}

inline void ws(Router &router, std::string pattern, MessageHandler handler,
               std::function<bool(const Request &)> check_origin = {}) {
    router.route({Method::Get, Method::Connect}, std::move(pattern),
                 upgrade_handler(std::move(handler), std::move(check_origin)));
}

inline void ws_regex(Router &router, std::string pattern, MessageHandler handler) {
    router.route_regex({Method::Get, Method::Connect}, std::move(pattern), upgrade_handler(std::move(handler)));
}

} // namespace simple_http::ws_test
