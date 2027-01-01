#pragma once

// Response cookie model and Set-Cookie serialization (RFC 6265 / RFC 6265bis).
// Request parsing lives on Request::cookie(); this header covers response
// cookies and is used by Response::set_cookie()/clear_cookie() as well as the
// session/CSRF middleware.

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "simple_http/core/http_date.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/types.h"

namespace simple_http {

// Unset omits the SameSite attribute (browser default). None emits
// "SameSite=None"; modern browsers require Secure with it, which is the
// caller's responsibility.
enum class SameSite : std::uint8_t { Unset, Lax, Strict, None };

struct ResponseCookie {
    std::string name;
    std::string value;
    std::string path;
    std::string domain;
    // 0 omits Max-Age (and the derived Expires); positive emits Max-Age and an
    // Expires of now + max_age; negative expires the cookie immediately
    // (Max-Age=0 and the epoch Expires).
    std::chrono::seconds max_age{0};
    // Explicit Expires attribute (Unix seconds). Takes precedence over the
    // Expires derived from max_age; Max-Age is still emitted when max_age != 0.
    std::optional<std::int64_t> expires_unix;
    bool secure{false};
    bool http_only{false};
    SameSite same_site{SameSite::Unset};
    bool partitioned{false};
};

namespace detail {

// A Path allows SP; a Domain/host does not. Both exclude ';', ',' and control
// bytes, which would inject another cookie attribute.
inline bool valid_cookie_attribute(std::string_view value, bool allow_space) noexcept {
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7F || c == ';' || c == ',') {
            return false;
        }
        if (!allow_space && c == ' ') {
            return false;
        }
    }
    return true;
}

} // namespace detail

// Serializes a Set-Cookie field value, or nullopt when the name is not an HTTP
// token or a value/attribute could inject another attribute. Callers skip the
// header on nullopt: failing closed beats emitting a split cookie.
inline std::optional<std::string> format_set_cookie(const ResponseCookie &cookie) {
    if (!is_http_token(cookie.name) || !valid_cookie_value(cookie.value, /*allow_quoted=*/false) ||
        !detail::valid_cookie_attribute(cookie.path, true) || !detail::valid_cookie_attribute(cookie.domain, false)) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(cookie.name.size() + cookie.value.size() + 64);
    out.append(cookie.name);
    out.push_back('=');
    out.append(cookie.value);
    if (!cookie.path.empty()) {
        out += "; Path=";
        out.append(cookie.path);
    }
    if (!cookie.domain.empty()) {
        out += "; Domain=";
        out.append(cookie.domain);
    }
    // Match Go's Cookie.String order: Expires before Max-Age, then
    // HttpOnly/Secure/SameSite.
    if (cookie.expires_unix) {
        out += "; Expires=";
        out += http_date(*cookie.expires_unix);
    } else if (cookie.max_age.count() < 0) {
        out += "; Expires=";
        out += http_date(1);
    } else if (cookie.max_age.count() > 0) {
        constexpr std::int64_t kMaxUnix = std::numeric_limits<std::int64_t>::max();
        const std::int64_t now = now_unix();
        const std::int64_t delta = cookie.max_age.count();
        const std::int64_t expires = delta > kMaxUnix - now ? kMaxUnix : now + delta;
        out += "; Expires=";
        out += http_date(expires);
    }
    if (cookie.max_age.count() < 0) {
        out += "; Max-Age=0";
    } else if (cookie.max_age.count() > 0) {
        out += "; Max-Age=";
        out += std::to_string(cookie.max_age.count());
    }
    if (cookie.http_only) {
        out += "; HttpOnly";
    }
    if (cookie.secure) {
        out += "; Secure";
    }
    switch (cookie.same_site) {
    case SameSite::Unset:
        break;
    case SameSite::Lax:
        out += "; SameSite=Lax";
        break;
    case SameSite::Strict:
        out += "; SameSite=Strict";
        break;
    case SameSite::None:
        out += "; SameSite=None";
        break;
    }
    if (cookie.partitioned) {
        out += "; Partitioned";
    }
    return out;
}

} // namespace simple_http
