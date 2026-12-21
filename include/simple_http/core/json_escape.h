#pragma once

// JSON string escaping shared by the error envelope, validation details and
// anything else that renders JSON by hand. Invalid UTF-8 becomes U+FFFD.

#include <cstddef>
#include <string>
#include <string_view>

namespace simple_http {
namespace detail {

inline void json_escape_into(std::string &out, std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    static constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0x0f]);
                    out.push_back(hex[c & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
            }
            ++i;
            continue;
        }

        std::size_t len = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
        }
        bool valid = len != 0 && i + len <= text.size();
        if (valid) {
            for (std::size_t j = 1; j < len; ++j) {
                valid = valid && (static_cast<unsigned char>(text[i + j]) & 0xC0) == 0x80;
            }
            if (valid) {
                const auto c1 = static_cast<unsigned char>(text[i + 1]);
                valid = !((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 > 0x9F) || (c == 0xF0 && c1 < 0x90) ||
                          (c == 0xF4 && c1 > 0x8F));
            }
        }
        if (valid) {
            out.append(text.data() + i, len);
            i += len;
        } else {
            out += "\xEF\xBF\xBD"; // U+FFFD
            ++i;
        }
    }
}

} // namespace detail
} // namespace simple_http
