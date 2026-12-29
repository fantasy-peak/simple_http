#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "simple_http/core/http_field.h"
#include "simple_http/core/ip.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/http/handler_types.h"
#include "simple_http/http/request.h"
#include "simple_http/http/response.h"

namespace simple_http {
namespace middleware {

namespace detail {

inline bool peer_is_trusted(std::string_view peer, const std::vector<std::string> &trusted) {
    // Parse the peer at most once instead of once per trusted entry.
    bool have_peer = false;
    std::optional<simple_http::detail::IpAddress> peer_addr;
    for (const auto &entry : trusted) {
        if (entry.find('/') == std::string_view::npos) {
            if (iequals_ci(entry, peer)) {
                return true;
            }
            continue;
        }
        if (!have_peer) {
            peer_addr = simple_http::detail::parse_ip(peer);
            have_peer = true;
        }
        if (peer_addr && simple_http::detail::cidr_contains(entry, peer, *peer_addr)) {
            return true;
        }
    }
    return false;
}

} // namespace detail

// real_ip: resolves the client's real address behind a trusted proxy. The
// forwarded fields are consulted only when the direct peer is trusted. The
// resolved address is written back into Request::peer(), which is how the
// coroutine Request exposes a client identity (there is no state map here).
inline Middleware real_ip(std::vector<std::string> trusted_proxies = {}) {
    return [trusted = std::move(trusted_proxies)](Request &req, Response &, Next next) -> capy::task<void> {
        const std::string_view peer = simple_http::detail::split_host_port(req.peer_address()).host;
        if (detail::peer_is_trusted(peer, trusted)) {
            bool have_real = false;
            if (const auto x_real = req.header(field::x_real_ip); x_real && !x_real->empty()) {
                if (simple_http::detail::parse_ip(*x_real)) {
                    req.set_peer(std::string{*x_real});
                    have_real = true;
                }
            }
            if (!have_real) {
                std::vector<std::string_view> hops;
                const auto xff_values = req.headers().get_all(field::x_forwarded_for);
                for (const std::string_view xff : xff_values) {
                    std::size_t pos = 0;
                    while (pos <= xff.size()) {
                        const std::size_t comma = xff.find(',', pos);
                        std::string_view hop =
                            xff.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
                        hop = trim_ows(hop);
                        if (!hop.empty()) {
                            hops.push_back(hop);
                        }
                        if (comma == std::string_view::npos) {
                            break;
                        }
                        pos = comma + 1;
                    }
                }
                if (!hops.empty()) {
                    // Walk right to left over trusted hops; the first
                    // untrusted one is the client the proxy chain saw.
                    std::string_view chosen = hops.front();
                    for (auto it = hops.rbegin(); it != hops.rend(); ++it) {
                        if (!detail::peer_is_trusted(*it, trusted)) {
                            chosen = *it;
                            break;
                        }
                    }
                    if (simple_http::detail::parse_ip(chosen)) {
                        req.set_peer(std::string{chosen});
                    }
                }
            }
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
