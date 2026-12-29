#pragma once

// Byte-transparent WebSocket reverse proxy as a normal Handler: prepare the
// frontend, dial and handshake the backend, then either relay its refusal as an
// ordinary HTTP response or splice both byte streams.

#include <algorithm>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/this_coro.hpp>

#include "simple_http/core/http_status.h"
#include "simple_http/core/logging.h"
#include "simple_http/detail/linked_stop.h"
#include "simple_http/detail/stop_cancel.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/proxy/websocket_target.h"
#include "simple_http/proxy/websocket_tunnel.h"
#include "simple_http/websocket/upgrade.h"

namespace simple_http {

namespace detail {

inline capy::task<void> websocket_reverse_proxy_error(Response &res, int code, std::string_view text) {
    if (res.started()) {
        co_return;
    }
    res.status(code).content_type("text/plain; charset=utf-8");
    co_await res.send(std::string(text));
}

// Shared WebSocket exchange. `default_origin_check` preserves the standalone
// make_websocket_reverse_proxy contract; the unified HTTP proxy leaves Origin
// enforcement to the backend (or an explicit guard).
inline capy::task<void> forward_websocket_request(Request &req, Response &res, WebSocketReverseProxyTarget target,
                                                  bool default_origin_check = true,
                                                  const Request *upstream_request = nullptr) {
    WebSocketUpgradeOptions options;
    options.compression = false; // the tunnel relays frames verbatim
    if (default_origin_check) {
        if (target.guard) {
            options.check_origin = [guard = target.guard](const Request &request) {
                return websocket_default_origin_allowed(request) && guard(request);
            };
        }
    } else {
        options.check_origin = target.guard;
    }

    auto [upgrade_ec, prepared] = co_await WebSocketUpgrade::prepare(req, res, options);
    if (upgrade_ec) {
        if (upgrade_ec == WebSocketErrc::already_started) {
            co_return;
        }
        int code = status::bad_request;
        if (upgrade_ec == WebSocketErrc::not_websocket) {
            code = status::upgrade_required;
            res.header(field::upgrade, "websocket");
        } else if (upgrade_ec == WebSocketErrc::origin_denied) {
            code = status::forbidden;
        } else if (upgrade_ec == WebSocketErrc::unsupported_version) {
            code = status::upgrade_required;
            res.header(field::upgrade, "websocket");
            res.header(field::sec_websocket_version, "13");
        } else if (upgrade_ec == WebSocketErrc::unsupported) {
            code = status::not_implemented;
        }
        co_await detail::websocket_reverse_proxy_error(res, code, reason_phrase(code));
        co_return;
    }
    if (req.io_context() == nullptr) {
        co_await detail::websocket_reverse_proxy_error(res, status::internal_server_error,
                                                       "proxy requires a server context\n");
        co_return;
    }

    const std::stop_token downstream = req.cancel_token().stop_token();
    if (downstream.stop_requested()) {
        co_return;
    }
    const auto parent_stop = co_await capy::this_coro::stop_token;
    detail::LinkedStopSource linked{parent_stop, downstream};
    auto open_tunnel = [&]() -> capy::task<detail::WebSocketTunnel> {
        co_return co_await detail::open_websocket_tunnel(*req.io_context(),
                                                         upstream_request != nullptr ? *upstream_request : req, target,
                                                         "websocket", upstream_request != nullptr);
    };
    auto tunnel = co_await capy::run(linked.get_token())(open_tunnel());
    if (tunnel.ec) {
        SIMPLE_HTTP_ERROR_LOG("websocket reverse proxy {} -> {}:{} failed: {}", req.path(), target.host, target.port,
                              tunnel.ec.message());
        if (downstream.stop_requested()) {
            co_return;
        }
        const bool bad_request = tunnel.ec == std::errc::invalid_argument;
        co_await detail::websocket_reverse_proxy_error(res, bad_request ? status::bad_request : status::bad_gateway,
                                                       bad_request ? "bad request\n" : "bad gateway\n");
        co_return;
    }

    // The backend refused the upgrade: answer with its status and body
    // before any protocol switch.
    if (tunnel.status != status::switching_protocols) {
        const int code = tunnel.status >= 200 && tunnel.status <= 599 ? tunnel.status : status::bad_gateway;
        res.status(code);
        // An upgrade attempt that ends in a final HTTP response does not share
        // the connection with a subsequent request; close after the refusal.
        res.header(field::connection, "close");
        const auto nominated = connection_tokens(tunnel.headers);
        for (const auto &[name, value] : tunnel.headers.fields()) {
            if (std::find(nominated.begin(), nominated.end(), name) != nominated.end()) {
                continue;
            }
            if (detail::websocket_tunnel_header_allowed(name, value)) {
                res.header(name, value);
            }
        }
        co_await res.send(std::move(tunnel.body));
        co_return;
    }

    // The tunnel-level watchdog in splice_websocket_tunnel owns idle_timeout;
    // a per-direction read timeout on the frontend TunnelStream would tear
    // down a one-way-active tunnel.
    auto accept_tunnel = [&]() -> capy::task<Result<std::unique_ptr<TunnelStream>>> {
        co_return co_await prepared->accept_tunnel(tunnel.headers, TunnelOptions{});
    };
    auto [accept_ec, front] = co_await capy::run(linked.get_token())(accept_tunnel());
    if (accept_ec) {
        co_return;
    }
    if (target.on_upgraded) {
        target.on_upgraded("websocket");
    }
    std::shared_ptr<detail::StopCancelState> stop_state;
    std::shared_ptr<detail::StopTokenBinding> stop_binding;
    if (downstream.stop_possible()) {
        stop_state = std::make_shared<detail::StopCancelState>();
        stop_state->set([raw = front.get()] { raw->close(); });
        stop_binding = std::make_shared<detail::StopTokenBinding>(downstream, *req.io_context(), stop_state);
    }
    struct StopStateCleanup {
        std::shared_ptr<detail::StopCancelState> state;
        ~StopStateCleanup() {
            if (state) {
                state->clear();
            }
        }
    } stop_state_cleanup{stop_state};
    co_await detail::splice_websocket_tunnel(*front, *tunnel.backend, {}, std::move(tunnel.initial),
                                             target.idle_timeout);
    if (stop_state) {
        stop_state->clear();
    }
    stop_binding.reset();
    (void)co_await front->finish();
}

} // namespace detail

inline Handler make_websocket_reverse_proxy(WebSocketReverseProxyTarget target) {
    return [target = std::move(target)](Request &req, Response &res) -> capy::task<void> {
        co_await detail::forward_websocket_request(req, res, target, true);
    };
}

} // namespace simple_http
