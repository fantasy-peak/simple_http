#pragma once

// Buffered HTTP reverse proxy (not a CONNECT tunnel).

#include <algorithm>
#include <charconv>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/client.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {

inline constexpr std::size_t http_reverse_proxy_max_request_body = 64u * 1024 * 1024;
inline constexpr std::size_t http_reverse_proxy_max_response_body = 64u * 1024 * 1024;

namespace detail {

inline bool proxy_drops_request_field(std::string_view name) {
    return is_hop_by_hop_field(name) || name == field::forwarded || name == field::x_forwarded_for ||
           name == field::x_forwarded_host || name == field::x_forwarded_proto || name == field::host;
}

inline bool proxy_drops_response_field(std::string_view name) {
    return is_hop_by_hop_field(name) || name == field::content_length || name == field::transfer_encoding;
}

inline bool drops_by_token(std::string_view name, const std::vector<std::string> &tokens) {
    return std::find(tokens.begin(), tokens.end(), name) != tokens.end();
}

inline capy::task<void> forward_http_request(Request &req, Response &res, const HttpReverseProxyTarget &target) {
    const auto fail = [&req, &res, &target](int code, Error ec, std::string_view text) -> capy::task<void> {
        if (res.started()) {
            co_return;
        }
        if (target.hooks.error_handler) {
            co_await target.hooks.error_handler(res, req, ec);
            co_return;
        }
        res.status(code).content_type("text/plain");
        co_await res.send(std::string(text));
    };

    if (req.method() == Method::Connect) {
        co_await fail(status::method_not_allowed, make_error_code(std::errc::operation_not_supported),
                      "method not allowed");
        co_return;
    }
    if (req.io_context() == nullptr) {
        co_await fail(status::internal_server_error, make_error_code(std::errc::invalid_argument),
                      "proxy requires a server context");
        co_return;
    }

    std::string forwarded = target.rewrite_path.empty() ? std::string(req.target()) : target.rewrite_path;
    if (!target.rewrite_path.empty() && forwarded.find('?') == std::string::npos && !req.query().empty()) {
        forwarded.push_back('?');
        forwarded.append(req.query());
    }
    if (contains_ctl(req.method_token()) || contains_ctl(forwarded)) {
        co_await fail(status::bad_request, make_error_code(std::errc::invalid_argument), "bad request");
        co_return;
    }

    const auto inbound_tokens = connection_tokens(req.headers());
    Headers out_headers;
    for (const auto &[name, value] : req.headers()) {
        if (proxy_drops_request_field(name) || drops_by_token(name, inbound_tokens)) {
            continue;
        }
        out_headers.add(name, value);
    }
    std::string xff;
    if (target.preserve_inbound_forwarding) {
        for (const auto inbound : req.headers().get_all(field::x_forwarded_for)) {
            if (inbound.empty()) {
                continue;
            }
            if (!xff.empty()) {
                xff.append(", ");
            }
            xff.append(inbound);
        }
    }
    if (!req.peer_address().empty()) {
        const std::string_view peer_host = detail::split_host_port(req.peer_address()).host;
        if (!peer_host.empty()) {
            if (!xff.empty()) {
                xff.append(", ");
            }
            xff.append(peer_host);
        }
    }
    if (!xff.empty()) {
        out_headers.add_lower(field::x_forwarded_for, std::move(xff));
    }
    out_headers.add_lower(field::x_forwarded_proto, req.secure() ? "https" : "http");
    if (const auto host = req.header(field::host)) {
        out_headers.add_lower(field::x_forwarded_host, std::string(*host));
    }
    if (!target.host_header.empty()) {
        if (contains_ctl(target.host_header)) {
            co_await fail(status::bad_request, make_error_code(std::errc::invalid_argument), "bad request");
            co_return;
        }
        out_headers.add_lower(field::host, target.host_header);
    } else if (target.preserve_host) {
        if (const auto host = req.header(field::host)) {
            out_headers.add_lower(field::host, std::string(*host));
        }
    } else {
        out_headers.add_lower(field::host,
                              target.port == 0 ? target.host : target.host + ":" + std::to_string(target.port));
    }

    Request outbound(req.method(), std::string(req.method_token()), Version::Http11, forwarded, std::move(out_headers),
                     Body(Body::Reader{}), std::string(req.peer_address()), true, req.secure(), req.io_context());
    if (target.hooks.rewrite) {
        target.hooks.rewrite(req, outbound);
    }

    auto [body_ec, body] = co_await req.body().read_all(http_reverse_proxy_max_request_body);
    if (body_ec) {
        const int code = body_ec == std::errc::message_size ? status::payload_too_large : status::bad_request;
        co_await fail(code, body_ec, reason_phrase(code));
        co_return;
    }

    ClientConfig config;
    config.verify_peer = target.verify_peer;
    config.ca_file = target.ca_file;
    config.resolve = target.resolve;
    config.auto_decompress = false;
    config.cookies = false;
    config.max_redirects = 0;
    config.max_body_bytes = http_reverse_proxy_max_response_body;
    config.request_timeout = target.request_timeout;

    const std::uint16_t port = target.port == 0 ? (target.tls ? https_port : http_port) : target.port;
    std::string url = target.tls ? "https://" : "http://";
    url.append(target.host);
    url.push_back(':');
    url.append(std::to_string(port));
    url.append(outbound.target());

    Client client{*req.io_context(), std::move(config)};
    RequestOptions send_options;
    send_options.method_token = outbound.method_token();
    auto [ec, upstream] = co_await client.send(outbound.method(), std::move(url), std::move(outbound.headers()),
                                               std::move(body), std::move(send_options));
    if (ec) {
        const bool timeout = ec == std::errc::timed_out || ec == capy::cond::timeout ||
                             is_client_error(ec, ClientErrc::response_head_timeout) ||
                             is_client_error(ec, ClientErrc::body_idle_timeout);
        const int code = timeout ? status::gateway_timeout : status::bad_gateway;
        co_await fail(code, ec, reason_phrase(code));
        co_return;
    }

    int code = upstream.status;
    Headers headers = std::move(upstream.headers);
    if (target.hooks.modify_response) {
        if (const auto hook_ec = target.hooks.modify_response(code, headers, req)) {
            co_await fail(status::bad_gateway, hook_ec, reason_phrase(status::bad_gateway));
            co_return;
        }
    }
    if (code < 100 || code > 599) {
        co_await fail(status::bad_gateway, make_error_code(std::errc::protocol_error), "bad gateway");
        co_return;
    }

    const auto outbound_tokens = connection_tokens(headers);
    std::set<std::pair<std::string_view, std::string_view>> seen;
    for (const auto &[name, value] : headers.fields()) {
        if (proxy_drops_response_field(name) || drops_by_token(name, outbound_tokens)) {
            continue;
        }
        // Two identical Set-Cookie fields are still two cookies to a browser;
        // deduplicating them would silently drop one. Dedupe only the rest (a
        // duplicated singleton field from upstream is not worth forwarding).
        if (name != field::set_cookie && !seen.emplace(name, value).second) {
            continue;
        }
        res.header(name, value);
    }
    res.status(code);
    if (req.method() == Method::Head) {
        std::optional<std::size_t> length;
        if (const auto cl = headers.get(field::content_length); cl.has_value()) {
            std::size_t parsed = 0;
            const auto [ptr, parse_ec] = std::from_chars(cl->data(), cl->data() + cl->size(), parsed);
            if (parse_ec == std::errc{} && ptr == cl->data() + cl->size()) {
                length = parsed;
            }
        }
        co_await res.send_head_only(length);
        co_return;
    }
    co_await res.send(std::move(upstream.body));
}

} // namespace detail

// Handler factory for composing an HTTP reverse proxy with other routes, the
// symmetric counterpart of make_websocket_reverse_proxy().
inline Handler make_http_reverse_proxy(HttpReverseProxyTarget target) {
    return [target = std::move(target)](Request &req, Response &res) -> capy::task<void> {
        co_await detail::forward_http_request(req, res, target);
    };
}

} // namespace simple_http
