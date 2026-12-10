#pragma once

// Cache validators and byte ranges: the two halves of RFC 9110 §13, which HTTP
// conditional and partial responses are built from.
//
// They travel together because they share one input: a conditional or range
// request names the representation it saw, and both answers must describe the
// same bytes. Splitting them would put the two halves of one decision in two
// files.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "simple_http/core/http_field.h" // trim_ows

namespace simple_http {

// nginx's shape: `"<mtime-hex>-<size-hex>"`, plus a representation suffix so
// the brotli, gzip and identity encodings of one file never share a validator —
// without it, a client that saw the gzip form would revalidate the identity one
// as unchanged.
//
// Strong (no W/) on purpose: the stat-derived tag is exact, and a weak
// validator could never be used for range resumption.
//
// Built from stat metadata rather than a content hash: that keeps startup free
// of file reads and lets a 304 be answered without opening anything. The cost
// is that a rewrite with the same size and mtime keeps the old validator, which
// is why the odd in-place-edit-same-second case cannot be detected.
inline std::string make_etag(std::int64_t mtime_unix, std::uint64_t size, std::string_view suffix) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "\"%llx-%llx", static_cast<unsigned long long>(mtime_unix),
                  static_cast<unsigned long long>(size));
    std::string out{buf};
    if (!suffix.empty()) {
        out.push_back('-');
        out += suffix;
    }
    out.push_back('"');
    return out;
}

// Weak comparison (RFC 9110 §8.8.3.2): the W/ prefix is ignored, because two
// semantically equivalent representations may carry different validator forms.
// Accepts a comma-separated list and the "*" wildcard.
inline bool etag_matches(std::string_view header_value, std::string_view etag) {
    auto strip = [](std::string_view v) {
        v = trim_ows(v);
        if (v.starts_with("W/"))
            v.remove_prefix(2);
        return v;
    };
    const auto expected = strip(etag);
    std::size_t pos = 0;
    while (pos <= header_value.size()) {
        // Split on commas outside a quoted opaque-tag: an ETag may legally be
        // `"a,b"`, and a plain find(',') would cut it in half and miss a 304.
        std::size_t comma = pos;
        bool quoted = false;
        for (; comma < header_value.size(); ++comma) {
            if (header_value[comma] == '"')
                quoted = !quoted;
            else if (header_value[comma] == ',' && !quoted)
                break;
        }
        if (comma == header_value.size())
            comma = std::string_view::npos;
        auto item = header_value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        auto trimmed = strip(item);
        if (trimmed == "*")
            return true;
        if (!trimmed.empty() && trimmed == expected)
            return true;
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return false;
}

// Strong comparison (RFC 9110 §8.8.3.2): both tags must be strong (no W/) and
// byte-identical. `*` matches any existing representation. Used for If-Match,
// which unlike If-None-Match may not use the weak comparison.
[[nodiscard]] inline bool etag_strong_matches(std::string_view header_value, std::string_view etag) {
    std::size_t pos = 0;
    while (pos <= header_value.size()) {
        std::size_t comma = pos;
        bool quoted = false;
        for (; comma < header_value.size(); ++comma) {
            if (header_value[comma] == '"')
                quoted = !quoted;
            else if (header_value[comma] == ',' && !quoted)
                break;
        }
        if (comma == header_value.size())
            comma = std::string_view::npos;
        auto item = header_value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        item = trim_ows(item);
        if (item == "*")
            return true;
        if (!item.empty() && item.front() == '"' && !etag.empty() && etag.front() == '"' && item == etag)
            return true;
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return false;
}

// An inclusive byte range.
struct ByteRange {
    std::uint64_t first{0};
    std::uint64_t last{0};
    std::uint64_t length() const { return last - first + 1; }
};

// Parses a single-range `bytes=` header against a representation of `size`.
//
// Multi-range and non-bytes units report "no range" (nullopt with
// `unsatisfiable` left false), and the caller falls back to a full 200 — which
// RFC 9110 explicitly permits, and which avoids `multipart/byteranges`, a
// response shape that is framed differently on HTTP/1.1 and HTTP/2 for no gain.
//
// A syntactically valid range lying entirely past the end sets `unsatisfiable`
// (a 416), which is a different answer from "could not parse this".
inline std::optional<ByteRange> parse_range(std::string_view header, std::uint64_t size, bool &unsatisfiable) {
    unsatisfiable = false;
    constexpr std::string_view kPrefix = "bytes=";
    if (!header.starts_with(kPrefix))
        return std::nullopt;
    std::string_view spec = header.substr(kPrefix.size());

    spec = trim_ows(spec);

    if (spec.find(',') != std::string_view::npos)
        return std::nullopt; // multi-range: not supported

    auto dash = spec.find('-');
    if (dash == std::string_view::npos)
        return std::nullopt;

    auto to_u64 = [](std::string_view v) -> std::optional<std::uint64_t> {
        if (v.empty() || v.size() > 20)
            return std::nullopt;
        std::uint64_t out = 0;
        for (char c : v) {
            if (c < '0' || c > '9')
                return std::nullopt;
            const auto d = static_cast<std::uint64_t>(c - '0');
            // 20 digits can exceed uint64_t (max 18446744073709551615).
            // Wrapping would turn a nonsense number into a small valid one.
            if (out > (std::numeric_limits<std::uint64_t>::max() - d) / 10)
                return std::nullopt;
            out = out * 10 + d;
        }
        return out;
    };

    std::string_view first_s = spec.substr(0, dash);
    std::string_view last_s = spec.substr(dash + 1);

    if (first_s.empty()) {
        // "-N": the last N bytes.
        auto n = to_u64(last_s);
        if (!n || *n == 0)
            return std::nullopt;
        if (size == 0) {
            unsatisfiable = true;
            return std::nullopt;
        }
        const std::uint64_t take = std::min<std::uint64_t>(*n, size);
        return ByteRange{size - take, size - 1};
    }

    auto first = to_u64(first_s);
    if (!first)
        return std::nullopt;
    if (*first >= size) {
        unsatisfiable = true;
        return std::nullopt;
    }
    std::uint64_t last = size - 1;
    if (!last_s.empty()) {
        auto l = to_u64(last_s);
        if (!l)
            return std::nullopt;
        if (*l < *first)
            return std::nullopt; // syntactically invalid: ignore
        last = std::min<std::uint64_t>(*l, size - 1);
    }
    return ByteRange{*first, last};
}

} // namespace simple_http
