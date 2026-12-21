#pragma once

// base64url (RFC 4648 §5, URL/filename-safe alphabet, no padding) codec.
// Used to decode the HTTP2-Settings header carried by an h2c upgrade request.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace simple_http {

inline constexpr char base64_url_alphabet[] = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V',
    'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r',
    's', 't', 'u', 'v', 'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '-', '_'};

// Standard base64 alphabet (RFC 4648 §4). Used for the WebSocket handshake
// Sec-WebSocket-Accept value (SHA1 digest -> base64 with padding).
inline constexpr char base64_std_alphabet[] = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V',
    'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r',
    's', 't', 'u', 'v', 'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '+', '/'};

namespace detail {

// Shared encoder core: both public alphabets emit 4 characters per 3 input
// bytes and differ only in the alphabet and whether the tail is '='-padded.
inline std::string base64_encode_alphabet(const char *alphabet, std::string_view in, bool padded) {
    std::string out;
    out.reserve(padded ? ((in.size() + 2) / 3) * 4 : (in.size() * 4 + 2) / 3);
    std::size_t i = 0;
    for (; i + 3 <= in.size(); i += 3) {
        std::uint32_t n = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8) |
                          static_cast<unsigned char>(in[i + 2]);
        out.push_back(alphabet[(n >> 18) & 0x3F]);
        out.push_back(alphabet[(n >> 12) & 0x3F]);
        out.push_back(alphabet[(n >> 6) & 0x3F]);
        out.push_back(alphabet[n & 0x3F]);
    }
    const std::size_t rem = in.size() - i;
    if (rem == 1) {
        std::uint32_t n = static_cast<unsigned char>(in[i]) << 16;
        out.push_back(alphabet[(n >> 18) & 0x3F]);
        out.push_back(alphabet[(n >> 12) & 0x3F]);
        if (padded) {
            out.push_back('=');
            out.push_back('=');
        }
    } else if (rem == 2) {
        std::uint32_t n = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8);
        out.push_back(alphabet[(n >> 18) & 0x3F]);
        out.push_back(alphabet[(n >> 12) & 0x3F]);
        out.push_back(alphabet[(n >> 6) & 0x3F]);
        if (padded) {
            out.push_back('=');
        }
    }
    return out;
}

} // namespace detail

inline std::string base64_url_encode(std::string_view in) {
    return detail::base64_encode_alphabet(base64_url_alphabet, in, false);
}

// Standard base64 encode with '=' padding (RFC 4648 §4). Accepts arbitrary
// bytes (e.g. a SHA1 digest), so the input is a byte view.
inline std::string base64_encode(std::string_view in) {
    return detail::base64_encode_alphabet(base64_std_alphabet, in, true);
}

namespace detail {

// Shared decoder core. Both alphabets are 64 characters with no '=' entry, so
// the first character outside the table (including padding) ends the payload;
// the two public decoders differ only in the reverse table they pass.
inline std::string base64_decode_alphabet(const std::array<int, 256> &rev, std::string_view in) {
    std::string out;
    out.reserve(in.size() * 3 / 4);
    // Masked to the bits not yet emitted, exactly as in the encoder: left
    // unmasked, `val << 6` walks into the sign bit and the shift becomes
    // undefined behaviour rather than merely wrong output.
    std::uint32_t val = 0;
    int bits = -8;
    for (unsigned char c : in) {
        const int mapped = rev[c];
        if (mapped == -1)
            break;
        val = ((val << 6) | static_cast<std::uint32_t>(mapped)) & 0xFFFFFFu;
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

// One reverse table per alphabet. Building it is identical except for the
// 64-character alphabet, so the loop lives in one place.
template <std::size_t N> constexpr std::array<int, 256> make_base64_reverse(const char (&alphabet)[N]) {
    std::array<int, 256> table{};
    for (auto &entry : table)
        entry = -1;
    for (int i = 0; i < 64; ++i)
        table[static_cast<unsigned char>(alphabet[i])] = i;
    return table;
}

inline const std::array<int, 256> &base64_std_reverse() {
    static constexpr auto rev = make_base64_reverse(base64_std_alphabet);
    return rev;
}

inline const std::array<int, 256> &base64_url_reverse() {
    static constexpr auto rev = make_base64_reverse(base64_url_alphabet);
    return rev;
}

} // namespace detail

// Decodes standard base64 (RFC 4648 §4): '=' padding is accepted and ignored,
// and decoding stops at the first character outside the alphabet, exactly like
// the base64url decoder below.
inline std::string base64_decode(std::string_view in) {
    return detail::base64_decode_alphabet(detail::base64_std_reverse(), in);
}

// Decodes standard base64url, stopping at the first character outside the
// alphabet (see the test that pins that: a stray '=' or space ends the
// payload).
inline std::string base64_url_decode(std::string_view in) {
    return detail::base64_decode_alphabet(detail::base64_url_reverse(), in);
}

namespace detail {

// Strict counterpart of base64_decode_alphabet: every byte must belong to the
// alphabet or be trailing '=' padding. The lenient decoder stops at the first
// stray byte, which lets `token + "!"` verify as the token here while another
// service reads it as a different string.
inline std::optional<std::string> base64_decode_strict_alphabet(const std::array<int, 256> &rev, std::string_view in,
                                                                bool allow_padding, bool require_padding) {
    std::size_t padding = 0;
    std::size_t chars = 0;
    int last_symbol = 0;
    bool padding_seen = false;
    for (const unsigned char c : in) {
        if (c == '=') {
            if (!allow_padding) {
                return std::nullopt;
            }
            padding_seen = true;
            if (++padding > 2) {
                return std::nullopt;
            }
            continue;
        }
        if (padding_seen || rev[c] == -1) {
            return std::nullopt;
        }
        last_symbol = rev[c];
        ++chars;
    }
    // A single leftover symbol cannot encode a byte (RFC 4648 §3.2).
    if (chars % 4 == 1) {
        return std::nullopt;
    }
    if (allow_padding) {
        if (padding != 0) {
            if (in.size() % 4 != 0 || chars % 4 == 0 || padding != 4 - (chars % 4)) {
                return std::nullopt;
            }
        } else if (require_padding && chars % 4 != 0) {
            return std::nullopt;
        }
    } else if (padding != 0) {
        return std::nullopt;
    }
    // Unused trailing bits must be zero (Go's Strict decoders / RFC 4648 §3.5):
    // otherwise several spellings decode to the same bytes.
    if (chars % 4 == 2 && (last_symbol & 0x0F) != 0) {
        return std::nullopt;
    }
    if (chars % 4 == 3 && (last_symbol & 0x03) != 0) {
        return std::nullopt;
    }
    return base64_decode_alphabet(rev, in);
}

} // namespace detail

// Strict decoders: nullopt when the input is not entirely canonical
// base64/base64url (trailing junk, data after padding, non-zero unused bits, or
// a stray character). The standard form requires canonical '=' padding; the
// URL form is the unpadded base64url used by JWS/JWK. Use these where the value
// is a credential or a signature.
inline std::optional<std::string> base64_decode_strict(std::string_view in) {
    return detail::base64_decode_strict_alphabet(detail::base64_std_reverse(), in, /*allow_padding=*/true,
                                                 /*require_padding=*/true);
}

inline std::optional<std::string> base64_url_decode_strict(std::string_view in) {
    return detail::base64_decode_strict_alphabet(detail::base64_url_reverse(), in, /*allow_padding=*/false,
                                                 /*require_padding=*/false);
}

} // namespace simple_http
