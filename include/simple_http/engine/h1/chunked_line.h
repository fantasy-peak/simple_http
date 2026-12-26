#pragma once

// RFC 9112 §7.1 chunk-size line grammar shared by the HTTP/1 server body pump
// and the client response-body reader. Both sides must reject the same
// malformed lines so a proxy cannot frame a different chunk boundary.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "simple_http/core/types.h"

namespace simple_http::detail {

// A line that has not yet seen its CRLF may keep one trailing '\r' as the
// first half of the terminator; it is not line content for the size bound.
inline bool chunk_line_over_limit(std::string_view pending, std::size_t max_line_bytes) noexcept {
    if (pending.empty()) {
        return false;
    }
    const std::size_t content = pending.back() == '\r' ? pending.size() - 1 : pending.size();
    return content > max_line_bytes;
}

inline bool parse_chunk_size_line(std::string_view line, std::uint64_t &size) noexcept {
    // Chunk lines are strictly CRLF-terminated, and no control byte may appear
    // inside them (including a bare CR/LF that survived the line split).
    for (const unsigned char c : line) {
        if ((c < 0x20 && c != '\t') || c == 0x7f) {
            return false;
        }
    }

    std::size_t pos = 0;
    std::uint64_t value = 0;
    bool any = false;
    while (pos < line.size()) {
        const int digit = hex_digit_value(line[pos]);
        if (digit < 0) {
            break;
        }
        if (value > (std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(digit)) / 16) {
            return false;
        }
        value = value * 16 + static_cast<std::uint64_t>(digit);
        any = true;
        ++pos;
    }
    if (!any) {
        return false;
    }

    const auto skip_ows = [&line, &pos]() noexcept {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
    };
    const auto consume_token = [&line, &pos]() noexcept {
        const std::size_t start = pos;
        while (pos < line.size() && is_token_char(static_cast<unsigned char>(line[pos]))) {
            ++pos;
        }
        return pos != start;
    };

    skip_ows();
    while (pos < line.size()) {
        if (line[pos] != ';') {
            return false;
        }
        ++pos;
        skip_ows();
        if (!consume_token()) { // chunk-ext-name
            return false;
        }
        skip_ows();
        if (pos < line.size() && line[pos] == '=') {
            ++pos;
            skip_ows();
            if (pos < line.size() && line[pos] == '"') {
                ++pos;
                bool closed = false;
                while (pos < line.size()) {
                    const unsigned char c = static_cast<unsigned char>(line[pos++]);
                    if (c == '"') {
                        closed = true;
                        break;
                    }
                    if (c == '\\') {
                        if (pos == line.size()) {
                            return false;
                        }
                        const unsigned char escaped = static_cast<unsigned char>(line[pos++]);
                        if ((escaped < 0x20 && escaped != '\t') || escaped == 0x7f) {
                            return false;
                        }
                        continue;
                    }
                    if ((c < 0x20 && c != '\t') || c == 0x7f) {
                        return false;
                    }
                }
                if (!closed) {
                    return false;
                }
            } else if (!consume_token()) { // token value
                return false;
            }
            skip_ows();
        }
    }

    size = value;
    return true;
}

} // namespace simple_http::detail
