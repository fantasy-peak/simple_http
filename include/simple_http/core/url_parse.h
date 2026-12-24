#pragma once

// Minimal absolute-URL parsing for the client and cookie jar. No normalization
// beyond what the client needs: scheme, authority, host, port, path+query.

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "simple_http/core/types.h" // ascii_lower_copy

namespace simple_http {

inline constexpr std::uint16_t http_port = 80;
inline constexpr std::uint16_t https_port = 443;

namespace detail {

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string authority; // host[:port]
    std::string path_query;
    std::uint16_t port = 0;
    bool tls = false;
};

inline std::optional<std::uint16_t> parse_port(std::string_view text) {
    std::uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0 || value > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

inline std::optional<int> parse_int(std::string_view text) {
    int value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

// The two halves of "host", "host:port", "[v6]" or "[v6]:port"; brackets are
// removed from the host.
struct HostPort {
    std::string_view host;
    std::string_view port;
};

inline HostPort split_host_port(std::string_view input) noexcept {
    HostPort out{input, {}};
    if (!input.empty() && input.front() == '[') {
        const auto close = input.find(']');
        if (close == std::string_view::npos) {
            return out;
        }
        out.host = input.substr(1, close - 1);
        if (close + 1 < input.size() && input[close + 1] == ':') {
            out.port = input.substr(close + 2);
        }
        return out;
    }
    const auto colon = input.rfind(':');
    if (colon != std::string_view::npos && input.find(':') == colon) {
        out.host = input.substr(0, colon);
        out.port = input.substr(colon + 1);
    }
    return out;
}

inline std::optional<std::size_t> parse_hex_size(std::string_view text) {
    std::size_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

inline std::optional<ParsedUrl> parse_url(std::string_view url) {
    // The fragment is never sent (RFC 9112 §3.2); strip it before validating.
    if (const auto fragment = url.find('#'); fragment != std::string_view::npos) {
        url = url.substr(0, fragment);
    }
    // SP, CTL and DEL are not URI bytes (RFC 3986 §2), and a raw backslash is
    // not a path separator. Accepting them also produces a malformed request
    // line, so reject the whole URL before it reaches the wire.
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F || c == '\\') {
            return std::nullopt;
        }
    }
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) {
        return std::nullopt;
    }
    ParsedUrl out;
    out.scheme = ascii_lower_copy(url.substr(0, scheme_end)); // RFC 3986 §3.1
    if (out.scheme == "https" || out.scheme == "wss") {
        out.tls = true;
        out.port = https_port;
    } else if (out.scheme == "http" || out.scheme == "ws") {
        out.port = http_port;
    } else {
        return std::nullopt;
    }
    const std::string_view rest = url.substr(scheme_end + 3);
    const std::size_t slash = rest.find_first_of("/?");
    const std::string_view authority = rest.substr(0, slash);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        // RFC 9110 §4.2.4: userinfo must not be generated in http(s) targets.
        return std::nullopt;
    }
    out.authority = std::string(authority);
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        out.host = std::string(authority.substr(1, close - 1));
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                return std::nullopt; // junk after the IP literal
            }
            const auto port = parse_port(authority.substr(close + 2));
            if (!port.has_value()) {
                return std::nullopt;
            }
            out.port = *port;
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            if (authority.find(':') != colon) {
                return std::nullopt; // unbracketed IPv6 or multiple colons
            }
            out.host = std::string(authority.substr(0, colon));
            const auto port = parse_port(authority.substr(colon + 1));
            if (!port.has_value()) {
                return std::nullopt;
            }
            out.port = *port;
        } else {
            out.host = std::string(authority);
        }
    }
    if (out.host.empty() || out.port == 0) {
        return std::nullopt;
    }
    if (slash == std::string_view::npos) {
        out.path_query = "/";
    } else {
        out.path_query = std::string(rest.substr(slash));
        if (out.path_query.front() != '/') {
            out.path_query.insert(0, "/");
        }
    }
    return out;
}

} // namespace detail
} // namespace simple_http
