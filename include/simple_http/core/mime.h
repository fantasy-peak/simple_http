#pragma once

// Commonly used MIME type constants, plus the extension mapping that turns a
// file name into one of them.
//
// The constants let a handler write `res.content_type(mime::text_html)` instead
// of a literal. by_extension is here because "what type is this file" is a
// question every static-content path has to answer, and getting it wrong is
// silent: a missing charset makes the browser guess, and the wrong type on a
// module makes it refuse to execute.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace simple_http::mime {

inline constexpr std::string_view text_plain = "text/plain";
inline constexpr std::string_view text_html = "text/html";
inline constexpr std::string_view app_json = "application/json";
inline constexpr std::string_view app_xml = "application/xml";
inline constexpr std::string_view app_octet_stream = "application/octet-stream";
inline constexpr std::string_view text_css = "text/css";
inline constexpr std::string_view text_javascript = "text/javascript";
inline constexpr std::string_view image_gif = "image/gif";

// Infers a Content-Type from a path's last extension, falling back to
// application/octet-stream when there is nothing to go on.
//
// Textual types carry `; charset=utf-8` rather than a bare essence. That is
// part of the contract, not decoration: a text response without a charset
// leaves the decoding to the browser, and callers branch on the prefix (for
// example a cache policy that checks `starts_with("text/html")`). Returning
// the bare essence would silently change that policy.
inline std::string_view by_extension(std::string_view path) {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos)
        return app_octet_stream;
    std::string_view ext = path.substr(dot);

    char lower[16] = {0};
    if (ext.size() >= sizeof(lower))
        return app_octet_stream;
    for (std::size_t i = 0; i < ext.size(); ++i) {
        char c = ext[i];
        lower[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    const std::string_view e{lower, ext.size()};

    if (e == ".html" || e == ".htm")
        return "text/html; charset=utf-8";
    if (e == ".js" || e == ".mjs")
        return "text/javascript; charset=utf-8";
    if (e == ".css")
        return "text/css; charset=utf-8";
    if (e == ".json" || e == ".map")
        return "application/json; charset=utf-8";
    if (e == ".xml")
        return "application/xml; charset=utf-8";
    if (e == ".svg")
        return "image/svg+xml";
    if (e == ".png")
        return "image/png";
    if (e == ".jpg" || e == ".jpeg")
        return "image/jpeg";
    if (e == ".gif")
        return "image/gif";
    if (e == ".webp")
        return "image/webp";
    if (e == ".avif")
        return "image/avif";
    if (e == ".ico")
        return "image/x-icon";
    if (e == ".woff2")
        return "font/woff2";
    if (e == ".woff")
        return "font/woff";
    if (e == ".ttf")
        return "font/ttf";
    if (e == ".otf")
        return "font/otf";
    if (e == ".wasm")
        return "application/wasm";
    if (e == ".txt")
        return "text/plain; charset=utf-8";
    if (e == ".md")
        return "text/markdown; charset=utf-8";
    if (e == ".webmanifest")
        return "application/manifest+json";
    if (e == ".pdf")
        return "application/pdf";
    return app_octet_stream;
}

// Go net/http DetectContentType-compatible sniff for responses that did not
// set Content-Type. `data` is the first at most 512 bytes of the body.
namespace detail {

template <std::size_t N> constexpr std::string_view sv_lit(const char (&s)[N]) noexcept {
    return std::string_view{s, N - 1};
}

inline bool sniff_is_ws(unsigned char c) noexcept {
    return c == '\t' || c == '\n' || c == '\x0c' || c == '\r' || c == ' ';
}

inline bool sniff_is_tt(unsigned char c) noexcept { return c == ' ' || c == '>'; }

inline bool sniff_ieq_upper(std::string_view data, std::string_view upper) noexcept {
    if (data.size() < upper.size()) {
        return false;
    }
    for (std::size_t i = 0; i < upper.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c >= 'a' && c <= 'z') {
            c = static_cast<unsigned char>(c - 'a' + 'A');
        }
        if (c != static_cast<unsigned char>(upper[i])) {
            return false;
        }
    }
    return true;
}

} // namespace detail

inline std::string_view detect_content_type(std::string_view data) noexcept {
    if (data.size() > 512) {
        data = data.substr(0, 512);
    }
    std::size_t first_non_ws = 0;
    while (first_non_ws < data.size() && detail::sniff_is_ws(static_cast<unsigned char>(data[first_non_ws]))) {
        ++first_non_ws;
    }
    const std::string_view trimmed = data.substr(first_non_ws);

    // HTML signatures run first; Go requires a tag-terminating byte after them.
    static constexpr std::string_view kHtmlTags[] = {
        "<!DOCTYPE HTML", "<HTML",  "<HEAD", "<SCRIPT", "<IFRAME", "<H1", "<DIV", "<FONT", "<TABLE", "<A",
        "<STYLE",         "<TITLE", "<B",    "<BODY",   "<BR",     "<P",  "<!--"};
    for (const auto tag : kHtmlTags) {
        if (trimmed.size() >= tag.size() + 1 && detail::sniff_ieq_upper(trimmed, tag) &&
            detail::sniff_is_tt(static_cast<unsigned char>(trimmed[tag.size()]))) {
            return "text/html; charset=utf-8";
        }
    }

    const auto masked = [&](std::string_view mask, std::string_view pat, bool skip_ws,
                            std::string_view type) -> std::string_view {
        if (mask.size() != pat.size()) {
            return {};
        }
        const std::string_view d = skip_ws ? trimmed : data;
        if (d.size() < pat.size()) {
            return {};
        }
        for (std::size_t i = 0; i < pat.size(); ++i) {
            if ((static_cast<unsigned char>(d[i]) & static_cast<unsigned char>(mask[i])) !=
                static_cast<unsigned char>(pat[i])) {
                return {};
            }
        }
        return type;
    };
    const auto exact = [&](std::string_view sig, std::string_view type) -> std::string_view {
        return data.starts_with(sig) ? type : std::string_view{};
    };

    using detail::sv_lit;
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\xFF"), sv_lit("<?xml"), true, "text/xml; charset=utf-8");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("%PDF-"), "application/pdf"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("%!PS-Adobe-"), "application/postscript"); !ct.empty()) {
        return ct;
    }

    // UTF BOMs.
    if (const auto ct =
            masked(sv_lit("\xFF\xFF\x00\x00"), sv_lit("\xFE\xFF\x00\x00"), false, "text/plain; charset=utf-16be");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct =
            masked(sv_lit("\xFF\xFF\x00\x00"), sv_lit("\xFF\xFE\x00\x00"), false, "text/plain; charset=utf-16le");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct =
            masked(sv_lit("\xFF\xFF\xFF\x00"), sv_lit("\xEF\xBB\xBF\x00"), false, "text/plain; charset=utf-8");
        !ct.empty()) {
        return ct;
    }

    // Images.
    if (const auto ct = exact(sv_lit("\x00\x00\x01\x00"), "image/x-icon"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("\x00\x00\x02\x00"), "image/x-icon"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("BM"), "image/bmp"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("GIF87a"), "image/gif"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("GIF89a"), "image/gif"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\x00\x00\x00\x00\xFF\xFF\xFF\xFF\xFF\xFF"),
                               sv_lit("RIFF\x00\x00\x00\x00WEBPVP"), false, "image/webp");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("\x89PNG\x0D\x0A\x1A\x0A"), "image/png"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("\xFF\xD8\xFF"), "image/jpeg"); !ct.empty()) {
        return ct;
    }

    // Audio and video.
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\x00\x00\x00\x00\xFF\xFF\xFF\xFF"),
                               sv_lit("FORM\x00\x00\x00\x00"
                                      "AIFF"),
                               false, "audio/aiff");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF"), sv_lit("ID3"), false, "audio/mpeg"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\xFF"), sv_lit("OggS\x00"), false, "application/ogg");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct =
            masked(sv_lit("\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF"), sv_lit("MThd\x00\x00\x00\x06"), false, "audio/midi");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\x00\x00\x00\x00\xFF\xFF\xFF\xFF"),
                               sv_lit("RIFF\x00\x00\x00\x00"
                                      "AVI "),
                               false, "video/avi");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = masked(sv_lit("\xFF\xFF\xFF\xFF\x00\x00\x00\x00\xFF\xFF\xFF\xFF"),
                               sv_lit("RIFF\x00\x00\x00\x00WAVE"), false, "audio/wave");
        !ct.empty()) {
        return ct;
    }
    if (data.size() >= 12) {
        const std::uint32_t box_size = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[0])) << 24) |
                                       (static_cast<std::uint32_t>(static_cast<unsigned char>(data[1])) << 16) |
                                       (static_cast<std::uint32_t>(static_cast<unsigned char>(data[2])) << 8) |
                                       static_cast<std::uint32_t>(static_cast<unsigned char>(data[3]));
        if (box_size <= data.size() && box_size % 4 == 0 && data.substr(4, 4) == "ftyp") {
            for (std::size_t st = 8; st < box_size; st += 4) {
                if (st == 12) {
                    continue;
                }
                if (st + 3 <= data.size() && data.substr(st, 3) == "mp4") {
                    return "video/mp4";
                }
            }
        }
    }
    if (const auto ct = exact(sv_lit("\x1A\x45\xDF\xA3"), "video/webm"); !ct.empty()) {
        return ct;
    }

    // Fonts.
    if (const auto ct = masked(sv_lit("\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
                                      "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xFF\xFF"),
                               sv_lit("\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
                                      "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00LP"),
                               false, "application/vnd.ms-fontobject");
        !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("\x00\x01\x00\x00"), "font/ttf"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("OTTO"), "font/otf"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("ttcf"), "font/collection"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("wOFF"), "font/woff"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("wOF2"), "font/woff2"); !ct.empty()) {
        return ct;
    }

    // Archives.
    if (const auto ct = exact(sv_lit("\x1F\x8B\x08"), "application/x-gzip"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("PK\x03\x04"), "application/zip"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("Rar!\x1A\x07\x00"), "application/x-rar-compressed"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("Rar!\x1A\x07\x01\x00"), "application/x-rar-compressed"); !ct.empty()) {
        return ct;
    }
    if (const auto ct = exact(sv_lit("\x00\x61\x73\x6D"), "application/wasm"); !ct.empty()) {
        return ct;
    }

    // Text or binary, matching Go's textSig: high bytes are allowed, only the
    // listed control bytes force the binary fallback. Most bodies are plain
    // text; skip eight clean ASCII bytes at a time before the exact scan.
    std::size_t i = first_non_ws;
    for (; i + 8 <= data.size(); i += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, data.data() + i, sizeof(word));
        // Flags any byte < 0x20; a false positive just falls back to the
        // byte-wise check below, so no forbidden byte can be missed.
        constexpr std::uint64_t kSpaces = 0x2020202020202020ULL;
        constexpr std::uint64_t kHighBits = 0x8080808080808080ULL;
        if (((word - kSpaces) & ~word & kHighBits) != 0) {
            break;
        }
    }
    for (; i < data.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c <= 0x08 || c == 0x0B || (c >= 0x0E && c <= 0x1A) || (c >= 0x1C && c <= 0x1F)) {
            return "application/octet-stream";
        }
    }
    return "text/plain; charset=utf-8";
}

} // namespace simple_http::mime
