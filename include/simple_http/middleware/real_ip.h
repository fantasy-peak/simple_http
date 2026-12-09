#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <arpa/inet.h>

#include "simple_http/core/http_field.h"
#include "simple_http/core/types.h"
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {
namespace middleware {

namespace detail {

// One parsed IP literal: 4 or 16 significant bytes.
struct IpAddress {
    std::array<unsigned char, 16> bytes{};
    unsigned size = 0; // 4 (IPv4) or 16 (IPv6)
};

inline bool parse_ip(std::string_view text, IpAddress &out) {
    // 45 bytes is the longest textual IPv6 address.
    if (text.empty() || text.size() > 45) {
        return false;
    }
    const std::string owned{text};
    std::array<unsigned char, 16> buffer{};
    if (::inet_pton(AF_INET, owned.c_str(), buffer.data()) == 1) {
        out.bytes = buffer;
        out.size = 4;
        return true;
    }
    if (::inet_pton(AF_INET6, owned.c_str(), buffer.data()) == 1) {
        out.bytes = buffer;
        out.size = 16;
        return true;
    }
    return false;
}

// Drops a ":port" suffix from a peer string such as "127.0.0.1:54321" or
// "[::1]:54321". A bare IPv6 literal (two or more colons, no brackets) is left
// intact.
inline std::string_view host_part(std::string_view peer) {
    if (!peer.empty() && peer.front() == '[') {
        const auto close = peer.find(']');
        if (close != std::string_view::npos) {
            return peer.substr(1, close - 1);
        }
        return peer;
    }
    const auto colon = peer.rfind(':');
    if (colon != std::string_view::npos && peer.find(':') == colon) {
        return peer.substr(0, colon);
    }
    return peer;
}

// Whether `host` — the already-parsed form of `ip` — falls inside `entry`. A
// non-CIDR entry is compared as text.
inline bool ip_covered_with_host(std::string_view entry, std::string_view ip, const IpAddress &host) {
    const std::size_t slash = entry.find('/');
    if (slash == std::string_view::npos) {
        return iequals_ci(entry, ip);
    }
    if (slash + 1 == entry.size()) {
        // An empty prefix ("10.0.0.0/") would otherwise silently trust every
        // IPv4 peer; an explicit "/0" is still honoured.
        return false;
    }
    unsigned prefix = 0;
    for (std::size_t i = slash + 1; i < entry.size(); ++i) {
        const char digit = entry[i];
        if (digit < '0' || digit > '9') {
            return false;
        }
        if (prefix > 128) {
            return false; // keep the accumulate from wrapping a huge value to /0
        }
        prefix = prefix * 10 + static_cast<unsigned>(digit - '0');
    }
    if (prefix > 128) {
        return false;
    }
    IpAddress network;
    if (!parse_ip(entry.substr(0, slash), network)) {
        return false;
    }
    if (network.size != host.size) {
        return false;
    }
    const unsigned max_bits = network.size == 4 ? 32 : 128;
    if (prefix > max_bits) {
        return false;
    }
    unsigned bits = prefix;
    for (std::size_t i = 0; i < network.size && bits > 0; ++i) {
        const unsigned take = std::min(bits, 8u);
        const auto mask = static_cast<unsigned char>(0xFFu << (8 - take));
        if ((network.bytes[i] & mask) != (host.bytes[i] & mask)) {
            return false;
        }
        bits -= take;
    }
    return true;
}

inline bool peer_is_trusted(std::string_view peer, const std::vector<std::string> &trusted) {
    // Parse the peer at most once instead of once per trusted entry.
    bool have_peer = false;
    bool peer_valid = false;
    IpAddress peer_addr;
    for (const auto &entry : trusted) {
        if (entry.find('/') == std::string_view::npos) {
            if (iequals_ci(entry, peer)) {
                return true;
            }
            continue;
        }
        if (!have_peer) {
            peer_addr = IpAddress{};
            peer_valid = parse_ip(peer, peer_addr);
            have_peer = true;
        }
        if (peer_valid && ip_covered_with_host(entry, peer, peer_addr)) {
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
        const std::string_view peer = detail::host_part(req.peer_address());
        if (detail::peer_is_trusted(peer, trusted)) {
            bool have_real = false;
            if (const auto x_real = req.header("x-real-ip"); x_real && !x_real->empty()) {
                detail::IpAddress parsed;
                if (detail::parse_ip(*x_real, parsed)) {
                    req.set_peer(std::string{*x_real});
                    have_real = true;
                }
            }
            if (!have_real) {
                if (const auto xff = req.header("x-forwarded-for")) {
                    std::vector<std::string_view> hops;
                    std::size_t pos = 0;
                    while (pos <= xff->size()) {
                        const std::size_t comma = xff->find(',', pos);
                        std::string_view hop =
                            xff->substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
                        hop = trim_ows(hop);
                        if (!hop.empty()) {
                            hops.push_back(hop);
                        }
                        if (comma == std::string_view::npos) {
                            break;
                        }
                        pos = comma + 1;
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
                        detail::IpAddress parsed;
                        if (detail::parse_ip(chosen, parsed)) {
                            req.set_peer(std::string{chosen});
                        }
                    }
                }
            }
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
