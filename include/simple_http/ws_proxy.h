#pragma once

// WebSocket reverse proxy helpers.
//
// The server's ws proxy routes now use the byte-level tunnel in
// detail/ws_tunnel.h, the same shape as Go's httputil.ReverseProxy: forward the
// upgrade handshake, relay a non-101 response verbatim, and after 101 splice the
// two byte streams without decoding a single frame. Fragmentation, masking,
// permessage-deflate and protocol extensions therefore pass through untouched.
//
// The message-level helpers below remain public API for callers that need to
// re-frame each leg independently (for example to translate extensions);
// open_ws_upstream and relay_ws_proxy open the upstream leg with
// Client::open_websocket and relay whole messages.

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/when_all.hpp>
#include <boost/corosio/timeout.hpp>

#include "simple_http/client.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/types.h"
#include "simple_http/router.h"
#include "simple_http/websocket.h"
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/timeout.hpp>

namespace simple_http {
namespace detail {

inline std::string ws_proxy_authority(const WsProxyTarget &target) {
    std::string out;
    if (target.host.find(':') != std::string::npos) {
        out.push_back('[');
        out.append(target.host);
        out.push_back(']');
    } else {
        out.append(target.host);
    }
    out.push_back(':');
    out.append(std::to_string(target.port));
    return out;
}

// The path the backend sees: the route's rewrite path (or the frontend path),
// with the frontend query replayed verbatim. A target is refused when it would
// inject a control byte or cannot survive URL parsing.
inline std::string ws_proxy_request_target(const Request &req, const WsProxyTarget &target) {
    if (target.rewrite_target) {
        return target.rewrite_target(req);
    }
    std::string out = target.rewrite_path.empty() ? std::string(req.path()) : target.rewrite_path;
    if (out.empty()) {
        out = "/";
    }
    if (req.target().find('?') != std::string_view::npos) {
        out.push_back('?');
        out.append(req.query());
    }
    return out;
}

inline bool ws_proxy_valid_target(std::string_view target) {
    for (const unsigned char c : target) {
        if (c <= 0x20 || c == 0x7F || c == '\\') {
            return false;
        }
    }
    return true;
}

// Same field policy as the HTTP proxy: hop-by-hop and Connection-nominated
// fields are dropped, Forwarded/X-Forwarded-* are re-authored, and the target's
// static headers are appended.
inline Headers ws_proxy_upstream_headers(const Request &req, const WsProxyTarget &target) {
    Headers out;
    out.reserve(req.headers().size() + target.headers.size() + 3);
    const auto nominated = connection_tokens(req.headers());
    for (const auto &[name, value] : req.headers()) {
        // Extensions are negotiated per leg: the upstream client leg does not
        // implement permessage-deflate, so forwarding the frontend's offer
        // would make the upstream compress frames this leg rejects.
        if (is_hop_by_hop_field(name) || name == "host" || name == "content-length" || name == "expect" ||
            name == "sec-websocket-key" || name == "sec-websocket-version" || name == "sec-websocket-extensions" ||
            name == "forwarded" || name == "x-forwarded-for" || name == "x-forwarded-host" ||
            name == "x-forwarded-proto") {
            continue;
        }
        if (contains_ctl(name) || contains_ctl(value)) {
            continue;
        }
        const bool connection_nominated = std::any_of(
            nominated.begin(), nominated.end(), [&name](const std::string &token) { return iequals_ci(name, token); });
        if (connection_nominated) {
            continue;
        }
        out.add(name, value);
    }
    for (const auto &[name, value] : target.headers) {
        if (!contains_ctl(name) && !contains_ctl(value)) {
            out.add(name, value);
        }
    }

    std::string xff;
    if (target.preserve_inbound_forwarding) {
        for (const auto prior : req.headers().get_all("x-forwarded-for")) {
            if (!xff.empty()) {
                xff.append(", ");
            }
            xff.append(prior);
        }
    }
    if (!req.peer().empty()) {
        if (!xff.empty()) {
            xff.append(", ");
        }
        xff.append(req.peer());
    }
    if (!xff.empty()) {
        out.add("x-forwarded-for", std::move(xff));
    }
    out.add("x-forwarded-proto", req.secure() ? "https" : "http");
    if (const auto host = req.header("host"); host && !contains_ctl(*host)) {
        out.add("x-forwarded-host", std::string(*host));
    }
    return out;
}

inline capy::task<Result<std::unique_ptr<WebSocket>>> open_ws_upstream(corosio::io_context &context, const Request &req,
                                                                       const WsProxyTarget &target) {
    using WsResult = Result<std::unique_ptr<WebSocket>>;
    const std::string request_target = ws_proxy_request_target(req, target);
    if (!ws_proxy_valid_target(request_target)) {
        co_return WsResult{make_error_code(std::errc::invalid_argument), nullptr};
    }

    std::string url = target.tls ? "wss://" : "ws://";
    url += ws_proxy_authority(target);
    url += request_target;

    ClientConfig config;
    config.verify_peer = target.verify_peer;
    config.ca_file = target.ca_file;
    config.resolve = target.resolve;
    Client client{context, std::move(config)};
    Headers headers = ws_proxy_upstream_headers(req, target);

    if (target.connect_timeout.count() > 0) {
        co_return co_await corosio::timeout(client.open_websocket(std::move(url), std::move(headers)),
                                            target.connect_timeout);
    }
    co_return co_await client.open_websocket(std::move(url), std::move(headers));
}

// One tunnel direction. `closed` is shared with the sibling direction on the
// same executor: the first side to finish closes the other so both reads end.
inline capy::task<Result<>> relay_ws_direction(WebSocket &from, WebSocket &to, std::chrono::milliseconds idle,
                                               bool &closed) {
    for (;;) {
        Result<std::optional<WsMessage>> read;
        if (idle.count() > 0) {
            read = co_await corosio::timeout(from.read(), idle);
        } else {
            read = co_await from.read();
        }
        auto [ec, message] = std::move(read);
        if (ec || !message.has_value()) {
            if (!closed) {
                closed = true;
                (void)co_await to.close(ws_close::normal);
            }
            co_return Result<>{ec};
        }
        const Error write_ec = message->text ? co_await to.write_text(std::move(message->data))
                                             : co_await to.write_binary(std::move(message->data));
        if (write_ec) {
            if (!closed) {
                closed = true;
                (void)co_await from.close(ws_close::normal);
            }
            co_return Result<>{write_ec};
        }
    }
}

inline capy::task<void> run_ws_proxy_relay(WebSocket &client, WebSocket &upstream, std::chrono::milliseconds idle) {
    bool closed = false;
    std::array<capy::task<Result<>>, 2> directions{relay_ws_direction(client, upstream, idle, closed),
                                                   relay_ws_direction(upstream, client, idle, closed)};
    co_await capy::when_all(std::move(directions));
}

} // namespace detail

// Opens the upstream WebSocket for a proxy route whose backend is `target`.
// A failed handshake is reported through the result; the caller answers 502
// (or 400 for an invalid request target) before the frontend 101.
inline capy::task<Result<std::unique_ptr<WebSocket>>>
open_ws_proxy_upstream(corosio::io_context &context, const Request &req, const WsProxyTarget &target) {
    co_return co_await detail::open_ws_upstream(context, req, target);
}

// Relays messages between an already-upgraded frontend and upstream.
inline capy::task<void> relay_ws_proxy(WebSocket &client, WebSocket &upstream, std::chrono::milliseconds idle) {
    co_await detail::run_ws_proxy_relay(client, upstream, idle);
}

} // namespace simple_http
