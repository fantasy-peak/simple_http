#pragma once

// Two-phase WebSocket upgrade: validate without touching the wire, then accept
// (message-level) or accept_tunnel (byte-transparent). The engine supplies the
// capability; protocols without one report `WebSocketErrc::unsupported`.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"
#include "simple_http/proto/headers.h"
#include "simple_http/websocket/deflate.h"
#include "simple_http/websocket/websocket.h"

namespace simple_http {

enum class WebSocketErrc : std::uint8_t {
    not_websocket = 1,
    unsupported_version,
    missing_key,
    origin_denied,
    already_started,
    unsupported,
};

namespace detail {

class WebSocketErrorCategory final : public std::error_category {
  public:
    [[nodiscard]] const char *name() const noexcept override { return "simple_http.websocket"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<WebSocketErrc>(value)) {
        case WebSocketErrc::not_websocket:
            return "request is not a WebSocket upgrade";
        case WebSocketErrc::unsupported_version:
            return "unsupported WebSocket version";
        case WebSocketErrc::missing_key:
            return "missing or malformed Sec-WebSocket-Key";
        case WebSocketErrc::origin_denied:
            return "Origin not allowed";
        case WebSocketErrc::already_started:
            return "response already started";
        case WebSocketErrc::unsupported:
            return "protocol does not support WebSocket upgrades";
        }
        return "unknown websocket error";
    }
};

} // namespace detail

inline const std::error_category &websocket_category() noexcept {
    static const detail::WebSocketErrorCategory instance;
    return instance;
}

inline std::error_code make_error_code(WebSocketErrc value) noexcept {
    return {static_cast<int>(value), websocket_category()};
}

// gorilla's default CheckOrigin: an absent Origin is allowed (non-browser
// client); otherwise the Origin's host[:port] must equal the request's Host.
inline bool websocket_default_origin_allowed(const Request &req) {
    const auto origin = req.header(field::origin);
    if (!origin.has_value()) {
        return true;
    }
    const std::size_t scheme = origin->find("://");
    if (scheme == std::string_view::npos) {
        return false;
    }
    std::string_view host = *origin;
    host.remove_prefix(scheme + 3);
    if (const std::size_t slash = host.find('/'); slash != std::string_view::npos) {
        host = host.substr(0, slash);
    }
    const auto request_host = req.header(field::host);
    return request_host.has_value() && iequals_ci(host, *request_host);
}

struct WebSocketUpgradeOptions {
    // Default: gorilla's same-origin rule (an absent Origin is allowed).
    std::function<bool(const Request &)> check_origin = websocket_default_origin_allowed;
    // Picks one of the client's offered subprotocols; empty declines all.
    std::function<std::string(const Request &, std::span<const std::string>)> select_protocol;
    // nullopt follows the listener's H1Limits/H2Limits::websocket_compression.
    std::optional<bool> compression;
};

struct TunnelOptions {
    std::chrono::milliseconds idle_timeout{0};
};

// Byte-transparent upgrade stream (a raw tunnel, not WebSocket messages).
class TunnelStream {
  public:
    virtual ~TunnelStream() = default;
    virtual capy::task<capy::results<std::size_t>> read_some(capy::mutable_buffer buffer) = 0;
    virtual capy::task<capy::results<std::size_t>> write_some(capy::const_buffer buffer) = 0;
    // Protocol-specific end of the accepted side (h2 sends END_STREAM).
    virtual capy::task<Error> finish() { co_return Error{}; }
    // Raw-connection controls (net.Conn-like) for Hijack callers; protocols
    // without a raw socket keep the defaults.
    virtual void close() noexcept {}
    virtual capy::task<Error> shutdown(bool send = true, bool receive = true) {
        (void)send;
        (void)receive;
        co_return make_error_code(std::errc::operation_not_supported);
    }
    virtual Error set_read_deadline(Deadline deadline) {
        (void)deadline;
        return make_error_code(std::errc::operation_not_supported);
    }
    virtual Error set_write_deadline(Deadline deadline) {
        (void)deadline;
        return make_error_code(std::errc::operation_not_supported);
    }
    Error set_deadline(Deadline deadline) {
        const Error read_ec = set_read_deadline(deadline);
        const Error write_ec = set_write_deadline(deadline);
        return read_ec ? read_ec : write_ec;
    }
};

class PreparedUpgrade {
  public:
    virtual ~PreparedUpgrade() = default;
    virtual capy::task<Result<std::unique_ptr<WebSocket>>> accept() = 0;
    virtual capy::task<Result<std::unique_ptr<TunnelStream>>> accept_tunnel(Headers response_headers = {},
                                                                            TunnelOptions options = {}) = 0;
};

class UpgradeCapability {
  public:
    virtual ~UpgradeCapability() = default;
    virtual capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &req, Response &res,
                                                                         const WebSocketUpgradeOptions &options) = 0;
    // Go net/http Hijacker: HTTP/1.x takes over the raw byte stream; other
    // protocols (HTTP/2 has no Hijacker) report operation_not_supported.
    virtual capy::task<Result<std::unique_ptr<TunnelStream>>> hijack(Request &req, Response &res) {
        (void)req;
        (void)res;
        co_return Result<std::unique_ptr<TunnelStream>>{make_error_code(std::errc::operation_not_supported), nullptr};
    }
};

namespace detail {

inline std::vector<std::string> websocket_offered_protocols(const Request &req) {
    std::vector<std::string> protocols;
    req.headers().for_each(field::sec_websocket_protocol, [&protocols](std::string_view value) {
        std::size_t pos = 0;
        while (pos <= value.size()) {
            const std::size_t comma = value.find(',', pos);
            const std::string_view item =
                trim_ows(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
            if (!item.empty()) {
                protocols.emplace_back(item);
            }
            pos = comma == std::string_view::npos ? value.size() + 1 : comma + 1;
        }
    });
    return protocols;
}

inline bool websocket_protocol_offered(const std::vector<std::string> &offered, std::string_view selected) {
    for (const auto &item : offered) {
        if (item == selected) {
            return true;
        }
    }
    return false;
}

inline std::optional<WebSocketDeflateConfig> websocket_negotiate_deflate(const Request &req, bool enabled) {
    if (!enabled) {
        return std::nullopt;
    }
    // RFC 7692 §5 allows the extension list to span several header fields.
    std::optional<WebSocketDeflateConfig> result;
    req.headers().for_each(field::sec_websocket_extensions, [&result](std::string_view value) {
        if (!result.has_value()) {
            result = websocket_parse_deflate_offer(value);
        }
    });
    return result;
}

// The protocol-independent part of an upgrade: version, Origin, compression
// and subprotocol negotiation. Engines add their transport-specific checks
// (the HTTP/1.1 key, the HTTP/2 :protocol pseudo-header).
struct WebSocketNegotiation {
    WebSocketDeflateConfig deflate;
    std::string protocol;
    Error error;
};

inline WebSocketNegotiation websocket_negotiate(const Request &req, const WebSocketUpgradeOptions &options,
                                                bool compression) {
    WebSocketNegotiation out;
    const auto version = req.header(field::sec_websocket_version);
    if (!version.has_value() || trim_ows(*version) != "13") {
        out.error = make_error_code(WebSocketErrc::unsupported_version);
        return out;
    }
    if (options.check_origin && !options.check_origin(req)) {
        out.error = make_error_code(WebSocketErrc::origin_denied);
        return out;
    }
    if (const auto negotiated = websocket_negotiate_deflate(req, compression)) {
        out.deflate = *negotiated;
    }
    if (options.select_protocol) {
        const auto offered = websocket_offered_protocols(req);
        out.protocol = options.select_protocol(req, offered);
        if (!websocket_protocol_offered(offered, out.protocol) || !is_http_token(out.protocol)) {
            out.protocol.clear();
        }
    }
    return out;
}

// Response headers a tunnel may relay to the frontend; hop-by-hop and framing
// fields are dropped because the frontend cap writes its own.
inline bool websocket_tunnel_header_allowed(std::string_view name, std::string_view value) {
    return !is_hop_by_hop_field(name) && !iequals_ci(name, field::content_length) &&
           !iequals_ci(name, field::transfer_encoding) && !iequals_ci(name, field::sec_websocket_accept) &&
           !iequals_ci(name, field::date) && !iequals_ci(name, field::server) && is_http_token(name) &&
           !contains_invalid_field_value(value);
}

} // namespace detail

class WebSocketUpgrade {
  public:
    static capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(Request &req, Response &res,
                                                                        WebSocketUpgradeOptions options = {}) {
        if (res.started()) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::already_started),
                                                               nullptr};
        }
        UpgradeCapability *capability = res.sink().upgrade_capability();
        if (capability == nullptr) {
            co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::unsupported), nullptr};
        }
        co_return co_await capability->prepare(req, res, options);
    }

    // prepare + accept; the response is marked upgraded before the wire switch.
    static capy::task<Result<std::unique_ptr<WebSocket>>> accept(Request &req, Response &res,
                                                                 WebSocketUpgradeOptions options = {}) {
        auto [ec, prepared] = co_await prepare(req, res, std::move(options));
        if (ec) {
            co_return Result<std::unique_ptr<WebSocket>>{ec, nullptr};
        }
        co_return co_await prepared->accept();
    }
};

} // namespace simple_http

namespace std {
template <> struct is_error_code_enum<simple_http::WebSocketErrc> : true_type {};
} // namespace std
