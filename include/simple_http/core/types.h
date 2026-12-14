#pragma once

#include <array>

// Core protocol-agnostic value types. Only the standard library is required.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace simple_http {

using error_code = std::error_code;
using error_category = std::error_category;

inline error_code make_errc_code(std::errc condition) noexcept { return std::make_error_code(condition); }

// Whether a string carries a byte that must never appear in an HTTP field name,
// value or request target (CR, LF, NUL). HTTP/2 does not delimit fields itself,
// so a peer can put any byte there; anything that later synthesizes an HTTP/1.1
// message (a handler, or the reverse proxy) would splice it into a request line
// or a header and split the message in two.
inline bool contains_ctl(std::string_view s) noexcept {
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    }
    return false;
}

// RFC 3986: a request-target or authority contains no SP, no control byte,
// and no raw backslash. Backslash matters because several intermediaries
// (and WHATWG URL parsing) normalise it to '/', so `http://trusted.com\.evil/`
// and `GET /\evil` can mean different hosts/paths to different parsers.
// Percent-encode such bytes instead.
inline bool contains_invalid_url_byte(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c <= 0x20 || c == 0x7f || c == '\\')
            return true;
    }
    return false;
}

// RFC 9113 §8.2.1 (required minimal validation for HTTP/2, applied to HTTP/3
// as well): a field value MUST NOT start or end with SP or HTAB. Internal
// whitespace is part of the value; leading/trailing whitespace is not, and
// forwarding it to HTTP/1.1 lets different parsers disagree about the value.
inline bool has_leading_or_trailing_ws(std::string_view s) noexcept {
    if (s.empty())
        return false;
    const auto is_ws = [](char c) noexcept { return c == ' ' || c == '\t'; };
    return is_ws(s.front()) || is_ws(s.back());
}

// RFC 9113 §8.3.1 / RFC 9114 §4.3.1: `:path` is origin-form ("/...") or the
// asterisk-form ("*") an OPTIONS request may use. It never carries a fragment,
// and a raw SP/DEL/backslash (or other control) would not survive as a URL
// path or could split an HTTP/1.1 request line when replayed downstream.
inline bool valid_pseudo_path(std::string_view p) noexcept {
    if (p.empty())
        return false;
    if (p == "*")
        return true;
    if (p.front() != '/')
        return false;
    return !contains_invalid_url_byte(p) && p.find('#') == std::string_view::npos;
}

// RFC 3986 §3.1: scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
// HTTP/2 and HTTP/3 carry the target URI's scheme verbatim; a space, CTL or
// digit-first value would not survive a replay over HTTP/1.1. Non-http(s)
// schemes remain valid (RFC 9113 §8.3.1 allows gateways to translate them).
inline bool valid_scheme(std::string_view s) noexcept {
    const auto is_alpha = [](char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    if (s.empty() || !is_alpha(s.front()))
        return false;
    for (const char c : s) {
        if (!is_alpha(c) && !(c >= '0' && c <= '9') && c != '+' && c != '-' && c != '.')
            return false;
    }
    return true;
}

// RFC 9110 §5.5: a field value is *( HTAB / SP / VCHAR / obs-text ). Other
// control characters, including DEL, cannot be serialized into an HTTP/1.1
// field line and are not something HPACK peers expect either.
inline bool contains_invalid_field_value(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return true;
    }
    return false;
}

// RFC 9110 §5.6.2's tchar — the bytes an HTTP token (a method name, a field
// name) may contain. The single definition: the HTTP/1 parser and the response
// serializers all use it, so a peer-supplied token is checked the same way
// everywhere.
inline bool is_token_char(unsigned char c) noexcept {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

// Whether `s` is a non-empty run of tchars. Checked before a peer-supplied
// token (a preflight's Access-Control-Request-Method) is echoed into a response
// head, so what goes out is always a string that would re-parse as the same
// thing.
inline bool is_http_token(std::string_view s) noexcept {
    if (s.empty())
        return false;
    for (char c : s) {
        if (!is_token_char(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

// RFC 9113 §8.2.1 / RFC 9114 §4.2: HTTP/2 and HTTP/3 field names must also be
// lowercase.
inline bool is_lowercase_http_token(std::string_view s) noexcept {
    if (!is_http_token(s)) {
        return false;
    }
    for (const char c : s) {
        if (c >= 'A' && c <= 'Z') {
            return false;
        }
    }
    return true;
}

// Appends `value` as lowercase hexadecimal. Shared by the chunked framing and
// the hex helpers.
inline void append_hex(std::string &out, std::size_t value) {
    std::array<char, 2 * sizeof(std::size_t)> digits{};
    std::size_t count = 0;
    do {
        const unsigned digit = static_cast<unsigned>(value & 0x0FU);
        digits[count++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
        value >>= 4;
    } while (value != 0);
    while (count != 0) {
        out.push_back(digits[--count]);
    }
}

// ASCII case folding and comparison. They live here, in the layer that depends
// on nothing but the standard library, because both the field-name layer and
// the content-encoding layer need them — and the alternative was a copy in
// each.
inline char ascii_lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

// A lowercased copy, for callers that need to keep the folded spelling (field
// token lists, header-name comparisons against a stored value).
inline std::string ascii_lower_copy(std::string_view s) {
    std::string out{s};
    for (auto &c : out)
        c = ascii_lower(c);
    return out;
}

// Value of one hexadecimal digit, or -1 when `c` is not one. Shared by the
// percent-decoders and by the chunked/HPACK scanners so every layer spells the
// same digit the same way.
inline int hex_digit_value(char c) noexcept {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Symmetric: either side may be mixed case. (proto/headers.h has a
// lower-`rhs`-only variant that is faster, but it is only valid where the other
// side is a stored, already-folded name — which is why it is private there.)
inline bool iequals_ci(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

// Constant-time equality for cookie/header tokens (and anything else where a
// timing side channel would leak the expected value). Shared by the session,
// CSRF, JWT and basic-auth code.
inline bool constant_time_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

// Transparent string hashing, so a lookup by std::string_view never has to
// build a std::string key. Used by the router and the static-file table.
struct StringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};

namespace detail {

// Heterogeneous lookup; the map must have a transparent hash/equal.
template <typename Map, typename Key> inline auto unordered_find(Map &map, const Key &key) { return map.find(key); }

} // namespace detail

// The wire protocol a request/response is being served over.
enum class Version : std::uint8_t {
    Http1 = 0,  // HTTP/1.0
    Http11 = 1, // HTTP/1.1
    Http2 = 2,  // HTTP/2 (h2 / h2c)
    Http3 = 3,  // HTTP/3 (QUIC) — reserved; enabled via SIMPLE_HTTP_ENABLE_HTTP3
};

inline constexpr std::string_view to_string(Version v) noexcept {
    switch (v) {
    case Version::Http1:
        return "HTTP/1.0";
    case Version::Http11:
        return "HTTP/1.1";
    case Version::Http2:
        return "HTTP/2";
    case Version::Http3:
        return "HTTP/3";
    default:
        return "Unknown";
    }
}

} // namespace simple_http
