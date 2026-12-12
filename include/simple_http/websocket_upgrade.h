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
#include "simple_http/proto/headers.h"
#include "simple_http/proto/websocket_deflate.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/websocket.h"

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
};

namespace detail {

inline std::vector<std::string> websocket_offered_protocols(const Request &req) {
    std::vector<std::string> protocols;
    req.headers().for_each("sec-websocket-protocol", [&protocols](std::string_view value) {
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
    req.headers().for_each("sec-websocket-extensions", [&result](std::string_view value) {
        if (!result.has_value()) {
            result = websocket_parse_deflate_offer(value);
        }
    });
    return result;
}

// Response headers a tunnel may relay to the frontend; hop-by-hop and framing
// fields are dropped because the frontend cap writes its own.
inline bool websocket_tunnel_header_allowed(std::string_view name, std::string_view value) {
    return !is_hop_by_hop_field(name) && !iequals_ci(name, "content-length") &&
           !iequals_ci(name, "transfer-encoding") && !iequals_ci(name, "sec-websocket-accept") &&
           !iequals_ci(name, "date") && !iequals_ci(name, "server") && !contains_ctl(name) && !contains_ctl(value);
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
