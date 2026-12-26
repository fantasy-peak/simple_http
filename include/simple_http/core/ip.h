#pragma once

// Allocation-free IP literal parsing and CIDR matching shared by the client
// proxy matchers, cookie host checks and the real_ip middleware.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string_view>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "simple_http/core/types.h" // iequals_ci

namespace simple_http {
namespace detail {

// `inet_pton` needs a NUL-terminated string; copy into a stack buffer so an
// address check does not allocate on every call.
inline bool inet_pton_view(int family, std::string_view text, void *out) noexcept {
    if (text.empty() || text.find('\0') != std::string_view::npos) {
        return false;
    }
    std::array<char, INET6_ADDRSTRLEN> buffer{};
    if (text.size() >= buffer.size()) {
        return false;
    }
    std::memcpy(buffer.data(), text.data(), text.size());
    return ::inet_pton(family, buffer.data(), out) == 1;
}

// One parsed IP literal: 4 or 16 significant bytes.
struct IpAddress {
    std::array<unsigned char, 16> bytes{};
    unsigned size = 0; // 4 (IPv4) or 16 (IPv6)
};

inline std::optional<IpAddress> parse_ip(std::string_view text) noexcept {
    if (text.empty() || text.size() > 45) { // 45 = longest textual IPv6 address
        return std::nullopt;
    }
    IpAddress out;
    if (inet_pton_view(AF_INET, text, out.bytes.data())) {
        out.size = 4;
        return out;
    }
    if (inet_pton_view(AF_INET6, text, out.bytes.data())) {
        out.size = 16;
        return out;
    }
    return std::nullopt;
}

inline bool is_ip_literal(std::string_view text) noexcept {
    std::array<unsigned char, 16> buffer{};
    return inet_pton_view(AF_INET, text, buffer.data()) || inet_pton_view(AF_INET6, text, buffer.data());
}

inline bool is_loopback(std::string_view text) noexcept {
    in_addr v4{};
    if (inet_pton_view(AF_INET, text, &v4)) {
        return (ntohl(v4.s_addr) >> 24) == 127;
    }
    in6_addr v6{};
    if (inet_pton_view(AF_INET6, text, &v6)) {
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            return v6.s6_addr[12] == 127;
        }
        return IN6_IS_ADDR_LOOPBACK(&v6);
    }
    return false;
}

// Whether `ip` — the already-parsed form of `peer` — falls inside `entry`. A
// non-CIDR entry is compared as text.
inline bool cidr_contains(std::string_view entry, std::string_view peer, const IpAddress &ip) noexcept {
    const std::size_t slash = entry.find('/');
    if (slash == std::string_view::npos) {
        return iequals_ci(entry, peer);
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
    const auto network = parse_ip(entry.substr(0, slash));
    if (!network || network->size != ip.size) {
        return false;
    }
    const unsigned max_bits = ip.size == 4 ? 32 : 128;
    if (prefix > max_bits) {
        return false;
    }
    unsigned bits = prefix;
    for (std::size_t i = 0; i < ip.size && bits > 0; ++i) {
        const unsigned take = std::min(bits, 8u);
        const auto mask = static_cast<unsigned char>(0xFFu << (8 - take));
        if ((network->bytes[i] & mask) != (ip.bytes[i] & mask)) {
            return false;
        }
        bits -= take;
    }
    return true;
}

} // namespace detail
} // namespace simple_http
