#pragma once

// WebSocket reverse proxy, byte level -- the same shape as Go's
// net/http/httputil.ReverseProxy: forward the Upgrade request to the backend,
// relay its refusal as an ordinary HTTP response, and after a 101 splice the two
// byte streams without decoding a single frame.
//
// The message-level relay this replaces re-parsed every frame, imposed a message
// size cap and re-negotiated extensions/compression on both legs. A transparent
// tunnel preserves everything: frame boundaries, fragmentation, masking,
// permessage-deflate, reserved bits and protocol extensions the library does not
// know about. It is also the only shape that can relay a backend's non-101
// response (401/403/302) to the browser.
//
// Frontends:
//   * HTTP/1.1 Upgrade -- the upgrade capability writes the 101 and then
//     splices the raw connection.
//   * HTTP/2 RFC 8441 extended CONNECT -- the capability answers 200 (the
//     CONNECT equivalent of 101) and splices the DATA-frame stream.
// Both use the same upstream handshake here; only the frontend framing differs.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/openssl_init.h"

#include <openssl/rand.h>

#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/when_any.hpp>
#include <boost/corosio/connect.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/timeout.hpp>
#include <boost/corosio/tls_context.hpp>

#include "simple_http/client/client.h" // detail::read_body (chunked refusal bodies)
#include "simple_http/core/base64.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/resolve.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h" // http_port / https_port
#include "simple_http/detail/deadline.h"
#include "simple_http/detail/stream_util.h"
#include "simple_http/engine/h1/parser.h"
#include "simple_http/proto/headers.h"
#include "simple_http/proxy/websocket_target.h"
#include "simple_http/websocket/frame.h"

namespace simple_http::detail {

inline constexpr std::size_t kMaxWebSocketTunnelHeaderBytes = 64 * 1024;
inline constexpr std::size_t kMaxWebSocketTunnelRefusalBody = 4 * 1024 * 1024;

inline std::uint16_t websocket_tunnel_port(const WebSocketReverseProxyTarget &target) noexcept {
    return target.port != 0 ? target.port : (target.tls ? https_port : http_port);
}

inline std::string websocket_tunnel_authority(const WebSocketReverseProxyTarget &target) {
    std::string out;
    if (target.host.find(':') != std::string::npos && (target.host.empty() || target.host.front() != '[')) {
        out.push_back('[');
        out.append(target.host);
        out.push_back(']');
    } else {
        out.append(target.host);
    }
    out.push_back(':');
    out.append(std::to_string(websocket_tunnel_port(target)));
    return out;
}

// Synthesized for the extended-CONNECT leg, which carries no key of its own.
inline std::string websocket_tunnel_client_key() {
    std::array<unsigned char, 16> nonce{};
    simple_http::detail::ensure_openssl_initialized();
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        return {};
    }
    return base64_encode(std::string_view{reinterpret_cast<const char *>(nonce.data()), nonce.size()});
}

inline std::optional<std::string> websocket_tunnel_request_target(const Request &req,
                                                                  const WebSocketReverseProxyTarget &target) {
    // Default: forward the original encoded request-target, like HTTP reverse
    // proxy does. `req.path()` is the normalized/decoded form and would turn
    // %20 into a raw space (400) or %3F into a query delimiter.
    std::string out = target.rewrite_target
                          ? target.rewrite_target(req)
                          : (target.rewrite_path.empty() ? std::string(req.target()) : target.rewrite_path);
    if (out.empty()) {
        out = "/";
    }
    if (target.rewrite_target == nullptr && !target.rewrite_path.empty() && out.find('?') == std::string::npos &&
        !req.query().empty()) {
        out.push_back('?');
        out.append(req.query());
    }
    if (contains_invalid_url_byte(out) || out.find('#') != std::string::npos) {
        return std::nullopt;
    }
    return out;
}

// Go's ReverseProxy header policy: hop-by-hop and Connection-nominated fields
// are dropped, Host follows the route, and X-Forwarded-* are authored here.
// Sec-WebSocket-Protocol / -Extensions and the client's other fields pass
// through untouched, so extension negotiation stays end to end.
inline std::string build_websocket_tunnel_head(const Request &req, const WebSocketReverseProxyTarget &target,
                                               std::string_view request_target, std::string_view key,
                                               std::string_view protocol = "websocket", bool headers_prepared = false) {
    const auto &in = req.headers();
    const auto inbound_host = req.header(field::host);
    const auto tokens = connection_tokens(in);

    std::string host = target.host_header;
    if (headers_prepared && inbound_host.has_value() && !contains_ctl(*inbound_host)) {
        host.assign(*inbound_host);
    }
    if (host.empty() && target.preserve_host && inbound_host.has_value()) {
        host.assign(*inbound_host);
    }
    if (host.empty() || contains_ctl(host)) {
        host = websocket_tunnel_authority(target);
    }

    const bool websocket = iequals_ci(protocol, "websocket");
    std::string out;
    out.reserve(512 + request_target.size());
    std::string method = req.method_token().empty() ? std::string{"GET"} : std::string(req.method_token());
    if (websocket) {
        // An HTTP/2 frontend uses extended CONNECT; an HTTP/1.1 upstream
        // WebSocket upgrade must still be sent as GET.
        method = "GET";
    }
    if (!is_http_token(method)) {
        method = "GET";
    }
    out.append(method);
    out.append(" ");
    out.append(request_target);
    out.append(" HTTP/1.1\r\nhost: ");
    out.append(host);
    out.append("\r\nupgrade: ");
    out.append(protocol);
    out.append("\r\nconnection: Upgrade\r\n");
    if (websocket) {
        out.append("sec-websocket-key: ");
        out.append(key.empty() ? websocket_tunnel_client_key() : std::string{key});
        out.append("\r\n");
        if (const auto version = in.get(field::sec_websocket_version); version.has_value() && !contains_ctl(*version)) {
            out.append("sec-websocket-version: ");
            out.append(*version);
            out.append("\r\n");
        } else {
            out.append("sec-websocket-version: 13\r\n");
        }
    }
    if (headers_prepared) {
        const auto blocked = [](std::string_view name) {
            return name == field::host || name == field::content_length || name == field::expect ||
                   name == field::transfer_encoding || name == field::connection || name == field::upgrade ||
                   name == field::sec_websocket_key || name == field::sec_websocket_version || name == field::x_real_ip;
        };
        for (const auto &[name, value] : in.fields()) {
            if (blocked(name) || is_hop_by_hop_field(name) || contains_ctl(name) || contains_ctl(value) ||
                !is_http_token(name)) {
                continue;
            }
            out.append(name);
            out.append(": ");
            out.append(value);
            out.append("\r\n");
        }
        out.append("\r\n");
        return out;
    }

    // Fields the tunnel owns; a duplicated Host/Content-Length is a smuggling
    // vector, so both inbound and configured headers go through this filter.
    const auto blocked = [](std::string_view name) {
        return name == field::host || name == field::content_length || name == field::expect ||
               name == field::sec_websocket_key || name == field::sec_websocket_version || name == field::forwarded ||
               name == field::x_forwarded_for || name == field::x_forwarded_host || name == field::x_forwarded_proto ||
               name == field::x_real_ip;
    };
    for (const auto &[name, value] : in) {
        if (is_hop_by_hop_field(name) || contains_ctl(name) || contains_ctl(value) || blocked(name)) {
            continue;
        }
        if (std::find(tokens.begin(), tokens.end(), name) != tokens.end()) {
            continue;
        }
        out.append(name);
        out.append(": ");
        out.append(value);
        out.append("\r\n");
    }
    for (const auto &[name, value] : target.headers) {
        if (is_hop_by_hop_field(name) || contains_ctl(name) || contains_ctl(value) || !is_http_token(name) ||
            blocked(name)) {
            continue;
        }
        out.append(name);
        out.append(": ");
        out.append(value);
        out.append("\r\n");
    }

    std::string xff;
    if (target.preserve_inbound_forwarding) {
        for (const auto prior : in.get_all(field::x_forwarded_for)) {
            if (!xff.empty()) {
                xff.append(", ");
            }
            xff.append(prior);
        }
    }
    if (!req.peer_address().empty()) {
        const std::string_view peer_host = split_host_port(req.peer_address()).host;
        if (!peer_host.empty()) {
            if (!xff.empty()) {
                xff.append(", ");
            }
            xff.append(peer_host);
        }
    }
    if (!xff.empty()) {
        out.append("x-forwarded-for: ");
        out.append(xff);
        out.append("\r\n");
    }
    out.append("x-forwarded-proto: ");
    out.append(req.secure() ? "https" : "http");
    out.append("\r\n");
    if (inbound_host.has_value() && !contains_ctl(*inbound_host)) {
        out.append("x-forwarded-host: ");
        out.append(*inbound_host);
        out.append("\r\n");
    }
    out.append("\r\n");
    return out;
}

template <ByteStream Stream>
capy::task<Error> tunnel_write_all(Stream &stream, std::string_view data, detail::Deadline deadline = {},
                                   const std::function<void()> &on_progress = {}) {
    while (!data.empty()) {
        if (deadline.has_value() && detail::expired(deadline)) {
            co_return make_error_code(std::errc::timed_out);
        }
        Error ec;
        std::size_t written = 0;
        if (!deadline.has_value()) {
            auto [write_ec, n] = co_await stream.write_some(capy::const_buffer(data.data(), data.size()));
            ec = write_ec;
            written = n;
        } else {
            auto [write_ec, n] =
                co_await corosio::timeout(stream.write_some(capy::const_buffer(data.data(), data.size())), *deadline);
            if (write_ec == capy::cond::timeout) {
                co_return make_error_code(std::errc::timed_out);
            }
            ec = write_ec;
            written = n;
        }
        if (ec) {
            co_return ec;
        }
        if (written == 0) {
            co_return make_error_code(std::errc::broken_pipe);
        }
        data.remove_prefix(written);
        if (on_progress) {
            on_progress();
        }
    }
    co_return Error{};
}

template <ByteStream Stream>
capy::task<capy::results<std::size_t>> tunnel_read_some(Stream &stream, char *data, std::size_t size,
                                                        std::chrono::milliseconds idle) {
    if (idle.count() > 0) {
        co_return co_await corosio::timeout(stream.read_some(capy::mutable_buffer(data, size)), idle);
    }
    co_return co_await stream.read_some(capy::mutable_buffer(data, size));
}

template <ByteStream Stream>
capy::task<capy::results<std::size_t>> tunnel_read_some_deadline(Stream &stream, char *data, std::size_t size,
                                                                 detail::Deadline deadline,
                                                                 std::chrono::milliseconds fallback_idle) {
    if (!deadline.has_value()) {
        co_return co_await tunnel_read_some(stream, data, size, fallback_idle);
    }
    if (detail::expired(deadline)) {
        co_return capy::results<std::size_t>{make_error_code(std::errc::timed_out), 0};
    }
    auto [ec, n] = co_await corosio::timeout(stream.read_some(capy::mutable_buffer(data, size)),
                                             detail::remaining_budget(deadline));
    if (ec == capy::cond::timeout) {
        co_return capy::results<std::size_t>{make_error_code(std::errc::timed_out), 0};
    }
    co_return capy::results<std::size_t>{ec, n};
}

// One upstream leg: connected stream, or the backend's refusal to relay.
struct WebSocketTunnel {
    Error ec;
    std::unique_ptr<capy::any_stream> backend;
    int status{0};
    Headers headers;     // parsed response fields (refusal / negotiation)
    std::string body;    // refusal body (status != 101)
    std::string initial; // tunnel bytes the backend sent after a 101 head
};

inline capy::task<WebSocketTunnel> open_websocket_tunnel(corosio::io_context &context, const Request &req,
                                                         const WebSocketReverseProxyTarget &target,
                                                         std::string_view protocol = "websocket",
                                                         bool headers_prepared = false) {
    WebSocketTunnel out;

    auto request_target = headers_prepared ? std::optional<std::string>{std::string(req.target())}
                                           : websocket_tunnel_request_target(req, target);
    if (request_target.has_value() && request_target->empty()) {
        *request_target = "/";
    }
    if (request_target.has_value() &&
        (contains_invalid_url_byte(*request_target) || request_target->find('#') != std::string::npos)) {
        request_target.reset();
    }
    if (!request_target.has_value()) {
        out.ec = make_error_code(std::errc::invalid_argument);
        co_return out;
    }
    std::string key;
    if (iequals_ci(protocol, "websocket")) {
        if (const auto inbound_key = req.header(field::sec_websocket_key); inbound_key.has_value()) {
            key.assign(*inbound_key);
        }
        if (key.empty()) {
            key = websocket_tunnel_client_key();
            if (key.empty()) {
                out.ec = make_error_code(std::errc::io_error);
                co_return out;
            }
        }
    }

    ClientByteStream raw;
    if (target.dial_context) {
        const std::string address = websocket_tunnel_authority(target);
        auto [dial_ec, stream] = co_await target.dial_context(std::string_view{"tcp"}, std::string_view{address});
        if (dial_ec) {
            out.ec = dial_ec;
            co_return out;
        }
        if (!stream) {
            out.ec = make_error_code(std::errc::connection_reset);
            co_return out;
        }
        raw = std::move(stream);
    } else {
        auto [resolve_ec, endpoints] =
            co_await resolve_endpoints(context, target.resolve, target.host, websocket_tunnel_port(target));
        if (resolve_ec) {
            out.ec = resolve_ec;
            co_return out;
        }
        if (endpoints.empty()) {
            out.ec = make_error_code(std::errc::host_unreachable);
            co_return out;
        }

        corosio::tcp_socket socket(context);
        (void)socket.set_option(corosio::socket_option::no_delay{true});
        if (target.connect_timeout.count() > 0) {
            auto [connect_ec, endpoint] =
                co_await corosio::timeout(corosio::connect(socket, std::move(endpoints)), target.connect_timeout);
            (void)endpoint;
            if (connect_ec) {
                out.ec = connect_ec;
                co_return out;
            }
        } else {
            auto [connect_ec, endpoint] = co_await corosio::connect(socket, std::move(endpoints));
            (void)endpoint;
            if (connect_ec) {
                out.ec = connect_ec;
                co_return out;
            }
        }
        raw = ClientByteStream(std::move(socket));
    }

    const Deadline handshake_deadline = deadline_after(target.handshake_timeout);
    Deadline tls_deadline = handshake_deadline;
    if (const Deadline configured = deadline_after(target.tls_handshake_timeout);
        configured.has_value() && (!tls_deadline.has_value() || *configured < *tls_deadline)) {
        tls_deadline = configured;
    }

    std::unique_ptr<capy::any_stream> backend;
    if (target.tls) {
        corosio::tls_context tls;
        (void)tls.set_min_protocol_version(corosio::tls_version::tls_1_2);
        (void)tls.set_verify_mode(target.verify_peer ? corosio::tls_verify_mode::peer : corosio::tls_verify_mode::none);
        if (target.verify_peer) {
            if (!target.ca_file.empty()) {
                (void)tls.load_verify_file(target.ca_file);
            } else {
                (void)tls.set_default_verify_paths();
            }
        }
        if (!target.certificate_chain_file.empty()) {
            (void)tls.use_certificate_chain_file(target.certificate_chain_file);
        }
        if (!target.private_key_file.empty()) {
            (void)tls.use_private_key_file(target.private_key_file, corosio::tls_file_format::pem);
        }
        (void)tls.set_alpn({"http/1.1"});
        std::unique_ptr<corosio::openssl_stream> tls_stream;
        if (auto *socket_stream = raw.socket()) {
            tls_stream = std::make_unique<corosio::openssl_stream>(std::move(*socket_stream), tls);
        } else if (auto *erased_stream = raw.erased()) {
            tls_stream = std::make_unique<corosio::openssl_stream>(std::move(*erased_stream), tls);
        } else {
            out.ec = make_error_code(std::errc::connection_reset);
            co_return out;
        }
        tls_stream->set_hostname(target.host);
        Error handshake_ec{};
        if (tls_deadline.has_value()) {
            if (expired(tls_deadline)) {
                out.ec = make_error_code(std::errc::timed_out);
                co_return out;
            }
            auto [ec] = co_await corosio::timeout(tls_stream->handshake(corosio::tls_role::client), *tls_deadline);
            handshake_ec = ec == capy::cond::timeout ? make_error_code(std::errc::timed_out) : ec;
        } else {
            auto [ec] = co_await tls_stream->handshake(corosio::tls_role::client);
            handshake_ec = ec;
        }
        if (handshake_ec) {
            out.ec = handshake_ec;
            co_return out;
        }
        backend = std::make_unique<capy::any_stream>(std::move(*tls_stream));
    } else {
        if (!raw) {
            out.ec = make_error_code(std::errc::connection_reset);
            co_return out;
        }
        backend = std::make_unique<capy::any_stream>(std::move(raw).into_any());
    }

    const std::string head = build_websocket_tunnel_head(req, target, *request_target, key, protocol, headers_prepared);
    if (auto ec = co_await tunnel_write_all(*backend, head, handshake_deadline); ec) {
        out.ec = ec;
        co_return out;
    }

    h1::H1ResponseParser parser(true);
    const std::size_t max_header_bytes = target.max_response_header_bytes;
    std::size_t prior_header_bytes = 0;
    for (;;) {
        const auto state = parser.parse_head();
        if (state == h1::H1ResponseParser::State::Done) {
            const int parsed_status = parser.head().status;
            if (parsed_status >= 100 && parsed_status < 200 && parsed_status != 101) {
                prior_header_bytes += parser.consumed();
                if (max_header_bytes != 0 && prior_header_bytes > max_header_bytes) {
                    out.ec = make_error_code(std::errc::message_size);
                    co_return out;
                }
                parser.reset_after_head();
                continue;
            }
            if (max_header_bytes != 0 &&
                (prior_header_bytes > max_header_bytes || parser.consumed() > max_header_bytes - prior_header_bytes)) {
                out.ec = make_error_code(std::errc::message_size);
                co_return out;
            }
            break;
        }
        if (state == h1::H1ResponseParser::State::Error) {
            out.ec = make_error_code(std::errc::protocol_error);
            co_return out;
        }
        if (max_header_bytes != 0 && (parser.buffered() > max_header_bytes || prior_header_bytes > max_header_bytes)) {
            out.ec = make_error_code(std::errc::message_size);
            co_return out;
        }
        std::array<char, 4096> buffer{};
        auto [read_ec, n] = co_await tunnel_read_some_deadline(*backend, buffer.data(), buffer.size(),
                                                               handshake_deadline, std::chrono::milliseconds{0});
        if (read_ec || n == 0) {
            out.ec = read_ec ? read_ec : make_error_code(std::errc::connection_reset);
            co_return out;
        }
        parser.feed(std::string_view(buffer.data(), n));
    }

    out.status = parser.head().status;
    out.headers = parser.head().headers;
    std::string after{parser.remainder()};

    if (out.status == status::switching_protocols) {
        bool connection_upgrade = false;
        out.headers.for_each(field::connection, [&connection_upgrade](std::string_view value) {
            connection_upgrade = connection_upgrade || value_has_token(value, "upgrade");
        });
        bool upgrade_match = false;
        out.headers.for_each(field::upgrade, [&upgrade_match, protocol](std::string_view value) {
            upgrade_match = upgrade_match || value_has_token(value, protocol);
        });
        bool accept_ok = true;
        if (iequals_ci(protocol, "websocket")) {
            const auto accept = out.headers.get(field::sec_websocket_accept);
            const auto expected_accept = websocket_accept_key(key);
            accept_ok = accept.has_value() && expected_accept.has_value() && *accept == *expected_accept;
        }
        if (!accept_ok || !connection_upgrade || !upgrade_match) {
            out.ec = make_error_code(std::errc::protocol_error);
            co_return out;
        }
        out.initial = std::move(after);
        out.backend = std::move(backend);
        co_return out;
    }

    // A refusal. 204/304 are bodyless; otherwise decode a chunked body, read a
    // Content-Length body up to a cap, or read a close-delimited body to EOF.
    if (out.status == status::no_content || out.status == status::not_modified) {
        out.body.clear();
        co_return out;
    }
    out.body = std::move(after);
    if (out.headers.contains(field::transfer_encoding)) {
        if (out.headers.contains(field::content_length) || out.headers.count(field::transfer_encoding) != 1) {
            out.ec = make_error_code(std::errc::protocol_error);
            co_return out;
        }
        const auto te = out.headers.get(field::transfer_encoding);
        if (!te.has_value() || !iequals_ci(trim_ows(*te), "chunked")) {
            out.ec = make_error_code(std::errc::protocol_error);
            co_return out;
        }
        auto run = [&]() {
            return read_body(*backend, std::move(out.body), 0, true, kMaxWebSocketTunnelRefusalBody,
                             std::chrono::milliseconds{0}, max_header_bytes);
        };
        if (handshake_deadline.has_value()) {
            if (expired(handshake_deadline)) {
                out.ec = make_error_code(std::errc::timed_out);
                co_return out;
            }
            auto [body_ec, body] = co_await corosio::timeout(run(), remaining_budget(handshake_deadline));
            if (body_ec == capy::cond::timeout) {
                out.ec = make_error_code(std::errc::timed_out);
                co_return out;
            }
            if (body_ec) {
                out.ec = body_ec;
                co_return out;
            }
            out.body = std::move(body);
            co_return out;
        }
        auto [body_ec, body] = co_await run();
        if (body_ec) {
            out.ec = body_ec;
            co_return out;
        }
        out.body = std::move(body);
        co_return out;
    }
    if (!out.headers.contains(field::content_length)) {
        for (;;) {
            std::array<char, 4096> buffer{};
            auto [read_ec, n] = co_await tunnel_read_some_deadline(*backend, buffer.data(), buffer.size(),
                                                                   handshake_deadline, std::chrono::milliseconds{0});
            if (read_ec == capy::cond::eof) {
                co_return out;
            }
            if (read_ec) {
                out.ec = read_ec;
                co_return out;
            }
            if (n == 0) {
                co_return out;
            }
            const std::size_t room = kMaxWebSocketTunnelRefusalBody - out.body.size();
            if (n > room) {
                out.ec = make_error_code(std::errc::message_size);
                co_return out;
            }
            out.body.append(buffer.data(), n);
        }
    }
    if (out.headers.count(field::content_length) != 1) {
        out.ec = make_error_code(std::errc::protocol_error);
        co_return out;
    }
    std::size_t want = 0;
    if (const auto length = out.headers.get(field::content_length); length.has_value()) {
        if (length->empty()) {
            out.ec = make_error_code(std::errc::protocol_error);
            co_return out;
        }
        for (const char c : *length) {
            if (c < '0' || c > '9') {
                out.ec = make_error_code(std::errc::protocol_error);
                co_return out;
            }
            const std::size_t digit = static_cast<std::size_t>(c - '0');
            if (want > (std::numeric_limits<std::size_t>::max() - digit) / 10) {
                out.ec = make_error_code(std::errc::protocol_error);
                co_return out;
            }
            want = want * 10 + digit;
            if (want > kMaxWebSocketTunnelRefusalBody) {
                out.ec = make_error_code(std::errc::message_size);
                co_return out;
            }
        }
    }
    if (out.body.size() > want) {
        out.body.resize(want);
    }
    while (out.body.size() < want) {
        std::array<char, 4096> buffer{};
        auto [read_ec, n] = co_await tunnel_read_some_deadline(*backend, buffer.data(), buffer.size(),
                                                               handshake_deadline, std::chrono::milliseconds{0});
        if (read_ec == capy::cond::eof) {
            out.ec = make_error_code(std::errc::connection_reset);
            co_return out;
        }
        if (read_ec) {
            out.ec = read_ec;
            co_return out;
        }
        if (n == 0) {
            out.ec = make_error_code(std::errc::connection_reset);
            co_return out;
        }
        const std::size_t room = want - out.body.size();
        out.body.append(buffer.data(), std::min(n, room));
    }
    co_return out;
}

// Splices the two sides until either direction ends (Go's switchProtocolCopier
// semantics: the first finished copy tears the tunnel down). Errors and EOF are
// deliberately reported as success so the sibling is cancelled either way.
template <ByteStream Frontend, ByteStream Backend>
capy::task<void> splice_websocket_tunnel(Frontend &frontend, Backend &backend, std::string to_backend,
                                         std::string to_frontend, std::chrono::milliseconds idle) {
    std::chrono::steady_clock::time_point last_activity = std::chrono::steady_clock::now();
    const auto touch = [&last_activity] { last_activity = std::chrono::steady_clock::now(); };
    auto up = [&]() -> capy::task<capy::results<>> {
        if (!to_backend.empty()) {
            if (auto ec = co_await tunnel_write_all(backend, to_backend, {}, touch); ec) {
                co_return capy::results<>{};
            }
            touch();
        }
        std::array<char, 32 * 1024> buffer{};
        for (;;) {
            auto [ec, n] =
                co_await tunnel_read_some(frontend, buffer.data(), buffer.size(), std::chrono::milliseconds{0});
            if (ec || n == 0) {
                break;
            }
            touch();
            if (auto write_ec = co_await tunnel_write_all(backend, std::string_view(buffer.data(), n), {}, touch);
                write_ec) {
                break;
            }
            touch();
        }
        co_return capy::results<>{};
    };

    auto down = [&]() -> capy::task<capy::results<>> {
        if (!to_frontend.empty()) {
            if (auto ec = co_await tunnel_write_all(frontend, to_frontend, {}, touch); ec) {
                co_return capy::results<>{};
            }
            touch();
        }
        std::array<char, 32 * 1024> buffer{};
        for (;;) {
            auto [ec, n] =
                co_await tunnel_read_some(backend, buffer.data(), buffer.size(), std::chrono::milliseconds{0});
            if (ec || n == 0) {
                break;
            }
            touch();
            if (auto write_ec = co_await tunnel_write_all(frontend, std::string_view(buffer.data(), n), {}, touch);
                write_ec) {
                break;
            }
            touch();
        }
        co_return capy::results<>{};
    };

    if (idle.count() <= 0) {
        (void)co_await capy::when_any(up(), down());
        co_return;
    }
    auto watchdog = [&]() -> capy::task<capy::results<>> {
        for (;;) {
            const auto elapsed = std::chrono::steady_clock::now() - last_activity;
            if (elapsed >= idle) {
                co_return capy::results<>{};
            }
            auto [ec] = co_await corosio::delay(idle - elapsed);
            if (ec) {
                co_return capy::results<>{};
            }
        }
    };
    (void)co_await capy::when_any(up(), down(), watchdog());
    co_return;
}

} // namespace simple_http::detail
