#pragma once

// multipart/form-data (RFC 7578): split a buffered body into parts by the
// boundary carried in its Content-Type, each part carrying its
// Content-Disposition name/filename and its own Content-Type. Also provides
// MultipartForm, the in-memory encoder used by the client streaming builder.
//
// Framing is strict (a missing boundary or an unterminated body is rejected);
// per-part fields are bounded by max_part_bytes / max_parts so a peer cannot
// make the parser buffer without limit. Parameters containing CR/LF/NUL are
// rejected: they would splice a part header or a body delimiter.

#include <cctype>
#include <cstddef>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "simple_http/core/http_field.h" // trim_ows
#include "simple_http/core/mime.h"       // MultipartForm::file() defaults content type by extension
#include "simple_http/core/types.h"      // iequals_ci / contains_ctl

namespace simple_http {

// One parsed part. A plain text field has an empty `filename`; a file upload
// has `filename` set. `is_file` distinguishes a file part with filename=""
// from a plain field.
struct MultipartPart {
    std::string name;         // Content-Disposition: form-data; name="..."
    std::string filename;     // ...; filename="..." — empty for a plain field
    std::string content_type; // the part's own Content-Type, "" = none
    std::string data;         // the decoded part body
    bool is_file = false;     // a filename parameter was present
};

// The value type yielded by the UploadFile<"field"> extractor.
using UploadedFile = MultipartPart;

inline constexpr std::size_t kDefaultMultipartMaxPartBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kDefaultMultipartMaxParts = 100;

// All parts of one multipart/form-data body, as produced by the Multipart
// extractor. Accessors return views into the owned parts.
class MultipartData {
  public:
    MultipartData() = default;
    explicit MultipartData(std::vector<MultipartPart> parts) : m_parts(std::move(parts)) {}

    [[nodiscard]] const std::vector<MultipartPart> &parts() const noexcept { return m_parts; }
    [[nodiscard]] bool empty() const noexcept { return m_parts.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return m_parts.size(); }
    [[nodiscard]] auto begin() const noexcept { return m_parts.begin(); }
    [[nodiscard]] auto end() const noexcept { return m_parts.end(); }

    // First plain text field with `name` (file parts are skipped).
    [[nodiscard]] std::optional<std::string_view> field(std::string_view name) const noexcept {
        for (const auto &part : m_parts) {
            if (!part.is_file && part.name == name) {
                return std::string_view{part.data};
            }
        }
        return std::nullopt;
    }
    // Every plain text field with `name`, in wire order.
    [[nodiscard]] std::vector<std::string_view> fields(std::string_view name) const {
        std::vector<std::string_view> out;
        for (const auto &part : m_parts) {
            if (!part.is_file && part.name == name) {
                out.emplace_back(part.data);
            }
        }
        return out;
    }
    // First file part with `name`, or nullptr.
    [[nodiscard]] const UploadedFile *file(std::string_view name) const noexcept {
        for (const auto &part : m_parts) {
            if (part.is_file && part.name == name) {
                return &part;
            }
        }
        return nullptr;
    }
    // Every file part with `name`, in wire order.
    [[nodiscard]] std::vector<const UploadedFile *> files(std::string_view name) const {
        std::vector<const UploadedFile *> out;
        for (const auto &part : m_parts) {
            if (part.is_file && part.name == name) {
                out.push_back(&part);
            }
        }
        return out;
    }

  private:
    std::vector<MultipartPart> m_parts;
};

namespace multipart_detail {

// CR/LF would splice a part header; NUL makes receivers that use c_str() see a
// shorter name (the classic "evil.php\0.jpg" filter bypass).
inline bool valid_param(std::string_view value) noexcept { return !contains_ctl(value); }

// The bcharsnospace subset that content_type() can emit unquoted. A boundary
// containing ';', SP or a DQUOTE would split or change the parameter when the
// header is parsed, so a caller-supplied one is refused rather than emitted.
inline bool valid_boundary_token(std::string_view value) noexcept {
    constexpr std::string_view kAllowedPunctuation = "'()+_,-./:=?";
    if (value.empty() || value.size() > 70) {
        return false;
    }
    for (const unsigned char c : value) {
        if (std::isalnum(c) != 0 || kAllowedPunctuation.find(static_cast<char>(c)) != std::string_view::npos) {
            continue;
        }
        return false;
    }
    return true;
}

// RFC 2045 §5.1: a boundary containing MIME tspecials (e.g. '=', '/', '(')
// must be emitted as a quoted-string parameter value.
inline std::string multipart_content_type(std::string_view boundary) {
    if (is_http_token(boundary)) {
        return "multipart/form-data; boundary=" + std::string{boundary};
    }
    return "multipart/form-data; boundary=\"" + std::string{boundary} + "\"";
}

// A quoted boundary may hold interior SP (RFC 2046 bchars) but still not
// end in one or exceed the 70-character limit.
inline bool valid_quoted_boundary(std::string_view value) noexcept {
    constexpr std::string_view kAllowedPunctuation = "'()+_,-./:=?";
    if (value.empty() || value.size() > 70 || value.back() == ' ') {
        return false;
    }
    for (const unsigned char c : value) {
        if (std::isalnum(c) != 0 || c == ' ' ||
            kAllowedPunctuation.find(static_cast<char>(c)) != std::string_view::npos) {
            continue;
        }
        return false;
    }
    return true;
}

inline std::string unquote(std::string_view s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        // A quoted-string may escape the quote and the backslash itself.
        std::string out;
        out.reserve(s.size() - 2);
        for (std::size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) {
                ++i;
                out.push_back(s[i]);
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }
    return std::string{s};
}

// Fills `part` from the header block of one part. Lines are separated by CRLF.
// Duplicate Content-Disposition fields or duplicate parameters are rejected
// (written to `error`) rather than resolved last-wins, matching Go's parser
// differential expectations.
inline void parse_part_head(std::string_view head, MultipartPart &part, bool *error = nullptr) {
    std::size_t pos = 0;
    bool saw_disposition = false;
    auto fail = [error]() noexcept {
        if (error != nullptr) {
            *error = true;
        }
    };
    for (;;) {
        const std::size_t nl = head.find('\n', pos);
        std::string_view line = head.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view name = trim_ows(line.substr(0, colon));
            std::string_view value = trim_ows(line.substr(colon + 1));
            if (iequals_ci(name, field::content_disposition)) {
                if (saw_disposition) {
                    fail();
                    return;
                }
                saw_disposition = true;
                bool saw_name = false;
                bool saw_filename = false;
                // form-data; name="field"; filename="f.txt" — split on
                // semicolons *outside* quoted strings, since a legal filename
                // may contain ';'.
                std::size_t p = 0;
                while (p < value.size()) {
                    while (p < value.size() && (value[p] == ';' || value[p] == ' ' || value[p] == '\t')) {
                        ++p;
                    }
                    if (p >= value.size()) {
                        break;
                    }
                    const std::size_t start = p;
                    bool quoted = false;
                    for (; p < value.size(); ++p) {
                        const char c = value[p];
                        if (quoted) {
                            if (c == '\\' && p + 1 < value.size()) {
                                ++p;
                            } else if (c == '"') {
                                quoted = false;
                            }
                        } else if (c == '"') {
                            quoted = true;
                        } else if (c == ';') {
                            break;
                        }
                    }
                    const std::string_view param = trim_ows(value.substr(start, p - start));
                    const std::size_t peq = param.find('=');
                    if (!param.empty() && peq != std::string_view::npos) {
                        std::string pvalue = unquote(trim_ows(param.substr(peq + 1)));
                        const std::string_view pname = trim_ows(param.substr(0, peq));
                        if (iequals_ci(pname, "name")) {
                            if (saw_name) {
                                fail();
                                return;
                            }
                            saw_name = true;
                            part.name = std::move(pvalue);
                        } else if (iequals_ci(pname, "filename")) {
                            if (saw_filename) {
                                fail();
                                return;
                            }
                            saw_filename = true;
                            // Match Go's Part.FileName: drop directory components.
                            const std::size_t slash = pvalue.find_last_of("/\\");
                            if (slash != std::string::npos) {
                                pvalue.erase(0, slash + 1);
                            }
                            part.filename = std::move(pvalue);
                            part.is_file = true;
                        }
                    }
                }
            } else if (iequals_ci(name, field::content_type)) {
                part.content_type = std::string{trim_ows(value)};
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
}

} // namespace multipart_detail

// Extracts `boundary="..."` from "multipart/form-data; boundary=...". A missing,
// empty or control-byte-containing boundary is rejected (RFC 7578 §4.1).
inline std::optional<std::string> multipart_boundary(std::string_view content_type) {
    const std::size_t first_semi = content_type.find(';');
    if (first_semi == std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t pos = first_semi + 1;
    while (pos < content_type.size()) {
        while (pos < content_type.size() &&
               (content_type[pos] == ';' || content_type[pos] == ' ' || content_type[pos] == '\t')) {
            ++pos;
        }
        if (pos >= content_type.size()) {
            break;
        }
        const std::size_t name_start = pos;
        while (pos < content_type.size() && content_type[pos] != '=' && content_type[pos] != ';') {
            ++pos;
        }
        const std::string_view name = trim_ows(content_type.substr(name_start, pos - name_start));
        if (pos >= content_type.size() || content_type[pos] == ';') {
            continue;
        }
        ++pos; // consume '='
        while (pos < content_type.size() && (content_type[pos] == ' ' || content_type[pos] == '\t')) {
            ++pos;
        }
        std::string value;
        const bool quoted = pos < content_type.size() && content_type[pos] == '"';
        if (quoted) {
            ++pos;
            bool closed = false;
            while (pos < content_type.size()) {
                const char c = content_type[pos++];
                if (c == '\\' && pos < content_type.size()) {
                    value.push_back(content_type[pos++]);
                    continue;
                }
                if (c == '"') {
                    closed = true;
                    break;
                }
                value.push_back(c);
            }
            if (!closed) {
                return std::nullopt;
            }
            while (pos < content_type.size() && content_type[pos] != ';') {
                if (content_type[pos] != ' ' && content_type[pos] != '\t') {
                    return std::nullopt;
                }
                ++pos;
            }
        } else {
            const std::size_t value_start = pos;
            while (pos < content_type.size() && content_type[pos] != ';') {
                ++pos;
            }
            const std::string_view trimmed = trim_ows(content_type.substr(value_start, pos - value_start));
            value.assign(trimmed);
        }
        if (iequals_ci(name, "boundary")) {
            const bool valid =
                quoted ? multipart_detail::valid_quoted_boundary(value) : multipart_detail::valid_boundary_token(value);
            if (!valid) {
                return std::nullopt;
            }
            return value;
        }
    }
    return std::nullopt;
}

// Parses `body` as multipart/form-data with `boundary` (raw token, no leading
// "--"). Returns nullopt for malformed framing, a parameter containing
// CR/LF/NUL, or a part/count exceeding the caps. When `error` is non-null it is
// set to std::errc::message_size for a cap violation and
// std::errc::invalid_argument for malformed input (cleared on success).
inline std::optional<std::vector<MultipartPart>>
parse_multipart(std::string_view body, std::string_view boundary,
                std::size_t max_part_bytes = kDefaultMultipartMaxPartBytes,
                std::size_t max_parts = kDefaultMultipartMaxParts, std::error_code *error = nullptr) {
    const auto fail = [error](std::errc code) -> std::optional<std::vector<MultipartPart>> {
        if (error != nullptr) {
            *error = make_error_code(code);
        }
        return std::nullopt;
    };
    if (boundary.empty() || !multipart_detail::valid_param(boundary)) {
        return fail(std::errc::invalid_argument);
    }
    const std::string delim = "--" + std::string{boundary};
    std::vector<MultipartPart> parts;
    std::size_t pos = 0;
    // RFC 7578 §4.1: an optional CRLF precedes the first boundary.
    if (body.substr(0, 2) == "\r\n") {
        pos = 2;
    }
    const std::string break_delim = "\r\n" + delim;
    const auto valid_delim_at = [&](std::size_t at) {
        if (at + delim.size() > body.size() || body.substr(at, delim.size()) != delim) {
            return false;
        }
        std::size_t tail = at + delim.size();
        while (tail < body.size() && (body[tail] == ' ' || body[tail] == '\t')) {
            ++tail;
        }
        return body.substr(tail, 2) == "\r\n" || body.substr(tail, 2) == "--";
    };
    // RFC 2046 §5.1.1: an optional preamble may precede the first delimiter.
    if (!valid_delim_at(pos)) {
        std::size_t search = pos;
        bool found = false;
        while (search < body.size()) {
            const std::size_t first = body.find(break_delim, search);
            if (first == std::string_view::npos) {
                break;
            }
            if (valid_delim_at(first + 2)) {
                pos = first + 2;
                found = true;
                break;
            }
            search = first + 1;
        }
        if (!found) {
            return fail(std::errc::invalid_argument);
        }
    }

    for (;;) {
        if (body.substr(pos, delim.size()) != delim) {
            return fail(std::errc::invalid_argument);
        }
        pos += delim.size();
        while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t')) {
            ++pos;
        }
        if (body.substr(pos, 2) == "--") {
            break; // closing delimiter
        }
        if (body.substr(pos, 2) != "\r\n") {
            return fail(std::errc::invalid_argument);
        }
        pos += 2;

        std::string_view head;
        if (body.substr(pos, 2) == "\r\n") {
            // RFC 2046 allows a part with no header fields: the boundary line's
            // CRLF is followed immediately by the blank line's CRLF.
            pos += 2;
        } else {
            const std::size_t head_end = body.find("\r\n\r\n", pos);
            if (head_end == std::string_view::npos) {
                return fail(std::errc::invalid_argument);
            }
            head = body.substr(pos, head_end - pos);
            pos = head_end + 4;
        }

        // The break prefix is shared with the closing delimiter. RFC 2046
        // §5.1.1: only a delimiter followed by CRLF or "--" is framing.
        std::size_t body_end = pos;
        std::size_t next_pos = 0;
        for (;;) {
            body_end = body.find(break_delim, body_end);
            if (body_end == std::string_view::npos) {
                return fail(std::errc::invalid_argument);
            }
            std::size_t tail = body_end + break_delim.size();
            while (tail < body.size() && (body[tail] == ' ' || body[tail] == '\t')) {
                ++tail;
            }
            const std::string_view marker = body.substr(tail, 2);
            if (marker == "\r\n" || marker == "--") {
                next_pos = body_end + 2;
                break;
            }
            ++body_end;
        }
        const std::string_view data = body.substr(pos, body_end - pos);
        if (data.size() > max_part_bytes) {
            return fail(std::errc::message_size);
        }

        MultipartPart part;
        bool head_error = false;
        multipart_detail::parse_part_head(head, part, &head_error);
        if (head_error || !multipart_detail::valid_param(part.name) || !multipart_detail::valid_param(part.filename) ||
            !multipart_detail::valid_param(part.content_type)) {
            return fail(std::errc::invalid_argument);
        }
        part.data.assign(data);
        parts.push_back(std::move(part));
        if (parts.size() > max_parts) {
            return fail(std::errc::message_size);
        }
        // `next_pos` points at "--boundary" of the next part.
        pos = next_pos;
    }
    if (error != nullptr) {
        *error = std::error_code{};
    }
    return parts;
}

// --- in-memory encoder -------------------------------------------------------
//
// MultipartForm turns padding-free fields/files into a Content-Length-known
// multipart/form-data body (Go's mime/multipart.Writer shape). Names and
// filenames are backslash-escaped on the wire, and a parameter containing
// CR/LF/NUL is a programming error (throws std::invalid_argument).
class MultipartForm {
  public:
    MultipartForm() : m_boundary(make_boundary()) {}

    explicit MultipartForm(std::string boundary) : m_boundary(std::move(boundary)) {
        validate_param(m_boundary, "boundary");
        if (!multipart_detail::valid_boundary_token(m_boundary)) {
            throw std::invalid_argument("multipart boundary contains characters that cannot be emitted unquoted");
        }
    }

    MultipartForm &field(std::string name, std::string value) {
        validate_param(name, "field name");
        m_parts.push_back(Part{std::move(name), {}, {}, std::move(value), false});
        m_built = false;
        return *this;
    }

    MultipartForm &file(std::string name, std::string filename, std::string data) {
        validate_param(name, "field name");
        validate_param(filename, "filename");
        std::string content_type{mime::by_extension(filename)};
        m_parts.push_back(Part{std::move(name), std::move(filename), std::move(content_type), std::move(data), true});
        m_built = false;
        return *this;
    }

    MultipartForm &file(std::string name, std::string filename, std::string content_type, std::string data) {
        validate_param(name, "field name");
        validate_param(filename, "filename");
        validate_param(content_type, "content type");
        m_parts.push_back(Part{std::move(name), std::move(filename), std::move(content_type), std::move(data), true});
        m_built = false;
        return *this;
    }

    [[nodiscard]] bool empty() const { return m_parts.empty(); }
    [[nodiscard]] std::size_t part_count() const { return m_parts.size(); }
    [[nodiscard]] const std::string &boundary() const { return m_boundary; }

    [[nodiscard]] std::string content_type() const { return multipart_detail::multipart_content_type(m_boundary); }

    const std::string &body() const {
        if (!m_built) {
            m_body = build();
            m_built = true;
        }
        return m_body;
    }

    std::string release_body() {
        body();
        std::string out = std::move(m_body);
        m_built = false;
        return out;
    }

    [[nodiscard]] std::size_t content_length() const { return body().size(); }

  private:
    static void validate_param(std::string_view value, const char *what) {
        if (!multipart_detail::valid_param(value)) {
            throw std::invalid_argument(std::string{"multipart "} + what + " contains CR/LF/NUL");
        }
    }

    struct Part {
        std::string name;
        std::string filename;
        std::string content_type; // "" => no per-part Content-Type header
        std::string data;
        bool is_file{false};
    };

    static std::string make_boundary() {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<int> pick(0, 15);
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out = "----simple_http_";
        for (int i = 0; i < 16; ++i) {
            out.push_back(kHex[pick(gen)]);
        }
        return out;
    }

    // Go's escapeQuotes: backslash-escape `"` and `\` (RFC 7578 §4.2).
    static std::string quote(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (const char c : s) {
            if (c == '\\' || c == '"') {
                out.push_back('\\');
            }
            out.push_back(c);
        }
        return out;
    }

    std::string build() const {
        std::string out;
        const std::string delim = "--" + m_boundary;
        std::size_t expected = delim.size() + 4;
        for (const Part &p : m_parts) {
            expected += p.data.size() + p.name.size() + p.filename.size() + p.content_type.size() + 64;
        }
        out.reserve(expected);
        for (const Part &p : m_parts) {
            out += delim;
            out += "\r\nContent-Disposition: form-data; name=\"";
            out += quote(p.name);
            out.push_back('"');
            if (p.is_file) {
                out += "; filename=\"";
                out += quote(p.filename);
                out.push_back('"');
            }
            out += "\r\n";
            if (!p.content_type.empty()) {
                out += "Content-Type: ";
                out += p.content_type;
                out += "\r\n";
            }
            out += "\r\n";
            out += p.data;
            out += "\r\n";
        }
        out += delim + "--\r\n";
        return out;
    }

    std::string m_boundary;
    std::vector<Part> m_parts;
    mutable std::string m_body;
    mutable bool m_built{false};
};

} // namespace simple_http
