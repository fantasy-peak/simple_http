#pragma once

// Client-side failures that need a distinct, stable identity across the
// convenience client and the streaming layer. Transport/wire errors stay
// std::error_code; these are the client policy decisions (redirect budget,
// expectation, per-operation timeouts, proxy) a caller must tell apart.

#include <string>
#include <system_error>

namespace simple_http {

enum class ClientErrc {
    too_many_redirects = 1,
    expectation_failed,
    response_head_timeout,
    body_idle_timeout,
    proxy_error,
    bad_url,
    zero_rtt_rejected,
    websocket_handshake_timeout,
};

class ClientErrorCategory final : public std::error_category {
  public:
    const char *name() const noexcept override { return "simple_http.client"; }
    std::string message(int value) const override {
        switch (static_cast<ClientErrc>(value)) {
        case ClientErrc::too_many_redirects:
            return "too many redirects";
        case ClientErrc::expectation_failed:
            return "expectation failed";
        case ClientErrc::response_head_timeout:
            return "response head timeout";
        case ClientErrc::body_idle_timeout:
            return "body idle timeout";
        case ClientErrc::proxy_error:
            return "proxy error";
        case ClientErrc::bad_url:
            return "bad url";
        case ClientErrc::zero_rtt_rejected:
            return "the server rejected the early data";
        case ClientErrc::websocket_handshake_timeout:
            return "websocket handshake timeout";
        }
        return "client error";
    }
};

inline const std::error_category &client_category() noexcept {
    static ClientErrorCategory category;
    return category;
}

inline std::error_code make_client_error(ClientErrc err) noexcept { return {static_cast<int>(err), client_category()}; }

inline bool is_client_error(std::error_code ec, ClientErrc err) noexcept {
    return ec.category() == client_category() && ec.value() == static_cast<int>(err);
}

} // namespace simple_http
