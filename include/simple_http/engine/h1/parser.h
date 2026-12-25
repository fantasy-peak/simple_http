#pragma once

// HTTP/1.x head parsers — beast-free, incremental, byte-level.
//
// The parsing approach: scan the start line for its tokens, then split each
// header line on the first ':' with leading-whitespace folding and a lowercased
// field name. The parsers stay minimal and framework-free — they fill a small
// struct and leave body framing (and the query string) to the caller. They
// depend only on the standard library and simple_http core types (no Asio, no
// Beast).
//
// Two parsers share the line/field scanning below:
//   * H1Parser         — the request head (method / target / version), used by
//                        the server's HTTP/1.x engine.
//   * H1ResponseParser — the status line + headers of a response, used by the
//                        client (client/h1_client.h).
//
// Usage: append received bytes with feed(); call parse_head(). While it returns
// NeedMore, keep reading and feeding. On Done, head() holds the parsed head and
// consumed() bytes have been taken from the buffer (the remainder is the start
// of the body). On Error the line was malformed.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/http_method.h"
#include "simple_http/core/types.h"
#include "simple_http/proto/headers.h"

namespace simple_http {
namespace h1 {

// Shared line/field scanning for both head parsers. Kept free of parser state
// so the request and response sides cannot drift apart.
namespace detail {

// Where a header block ends and which line endings it used.
struct HeadEnd {
    std::size_t pos{std::string::npos};
    std::size_t sep{0};
    bool crlf{false};
    bool lf{false};
};

// Finds the earliest of the four possible blank-line terminators (CRLFCRLF,
// CRLF+LF, LF+CRLF, LFLF) at or after `scan_from`. Scanning only the new bytes
// keeps a head dribbled in one byte per read linear instead of quadratic.
inline bool locate_head_end(std::string_view bytes, std::size_t scan_from, HeadEnd &term) {
    const std::array<std::pair<std::string_view, HeadEnd>, 4> terminators{{
        {"\r\n\r\n", {std::string::npos, 4, true, false}},
        {"\r\n\n", {std::string::npos, 3, true, true}},
        {"\n\r\n", {std::string::npos, 3, true, true}},
        {"\n\n", {std::string::npos, 2, false, true}},
    }};
    for (auto [pattern, candidate] : terminators) {
        candidate.pos = bytes.find(pattern, scan_from);
        if (candidate.pos == std::string::npos)
            continue;
        if (term.pos == std::string::npos || candidate.pos < term.pos)
            term = candidate;
    }
    return term.pos != std::string::npos;
}

// Rejects a header block that mixes CRLF and bare LF, or that carries a bare CR
// (which would be smuggled into the next field). `first_lf` and the request
// line are excluded by the caller when the start line has its own byte rules.
inline bool line_endings_are_consistent(std::string_view bytes, const HeadEnd &term, std::size_t first_lf) {
    bool saw_crlf = term.crlf;
    bool saw_lf = term.lf;
    for (std::size_t i = 0; i < term.pos; ++i) {
        if (bytes[i] != '\n')
            continue;
        if (i > 0 && bytes[i - 1] == '\r')
            saw_crlf = true;
        else
            saw_lf = true;
    }
    if (saw_crlf && saw_lf)
        return false; // mixed CRLF/LF: two readers could disagree where the head ends
    const std::size_t fields_from = (first_lf == std::string::npos || first_lf >= term.pos) ? term.pos : first_lf + 1;
    for (std::size_t i = fields_from; i < term.pos; ++i) {
        if (bytes[i] == '\r' && (i + 1 == term.pos || bytes[i + 1] != '\n'))
            return false;
    }
    return true;
}

// Returns the next CRLF/LF-delimited line of `block` and advances `pos` past
// its terminator (a trailing CR is stripped).
inline std::string_view next_line(std::string_view block, std::size_t &pos) {
    std::size_t nl = block.find('\n', pos);
    std::size_t line_end = (nl == std::string_view::npos) ? block.size() : nl;
    std::size_t raw_end = line_end;
    if (raw_end > pos && block[raw_end - 1] == '\r') {
        raw_end -= 1; // strip trailing CR
    }
    std::string_view line = block.substr(pos, raw_end - pos);
    pos = (nl == std::string_view::npos) ? block.size() : nl + 1;
    return line;
}

// Why a header line was rejected (the callers report it differently).
enum class FieldLine { Ok, Malformed, NameTooLong };

// RFC 9112 §3.2.2 / Go's httpguts.ValidHostHeader: a lenient byte set, because
// the Host field historically carries zone ids and sub-delims.
inline bool valid_host_bytes(std::string_view value) {
    for (const unsigned char c : value) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum) {
            continue;
        }
        switch (c) {
        case '!':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '(':
        case ')':
        case '*':
        case '+':
        case ',':
        case '-':
        case '.':
        case ':':
        case ';':
        case '=':
        case '[':
        case ']':
        case '_':
        case '~':
            break;
        default:
            return false;
        }
    }
    return true;
}

// RFC 9112 §3.2.3 authority-form = uri-host ":" port, used only by CONNECT.
// Userinfo, an empty port and an unbracketed IPv6 host are host-confusion
// vectors for a tunnel target; reject them before routing.
inline bool valid_authority_form(std::string_view target) {
    if (target.empty() || target.find_first_of("/?#@\\") != std::string_view::npos) {
        return false;
    }
    const auto colon = target.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 == target.size()) {
        return false;
    }
    const std::string_view host = target.substr(0, colon);
    const std::string_view port = target.substr(colon + 1);
    if (host.empty() || !valid_host_bytes(host)) {
        return false;
    }
    if (host.front() == '[') {
        if (host.back() != ']') {
            return false;
        }
    } else if (host.find(':') != std::string_view::npos) {
        return false; // IPv6 literals must be bracketed
    }
    for (char ch : port) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

// RFC 9112 §2.3: a server must treat HTTP/1.x (x > 1) as its highest supported
// minor version (1.1); HTTP/1.0 stays 1.0. Anything else is malformed.
inline bool parse_http_version(std::string_view version, Version &out) noexcept {
    if (version.size() != 8 || version.substr(0, 7) != "HTTP/1." || version[7] < '0' || version[7] > '9') {
        return false;
    }
    out = version[7] == '0' ? Version::Http1 : Version::Http11;
    return true;
}

// Whether a field value carries a byte it may not (RFC 9110 §5.5): a control
// character other than HTAB, or DEL. obs-text (0x80-0xFF) stays legal. Letting
// one through would put it into whatever the handler or the reverse proxy
// builds downstream, where it means something the sender never said.
inline bool has_forbidden_field_value_byte(std::string_view value) {
    // Fast path: skip clean 8-byte words with a SWAR existence test, then fall
    // through to the exact per-byte scan for anything flagged. The SWAR only
    // ever over-approximates (bytes == HTAB count as suspicious too, and the
    // classic lane masks are "exists" checks, not per-lane exact): when it stays
    // silent the word has no byte < 0x20 and no 0x7F, so nothing to report;
    // when it flags we confirm byte-exactly. Correctness never depends on the
    // masks.
    const auto *p = reinterpret_cast<const unsigned char *>(value.data());
    const std::size_t n = value.size();
    constexpr std::uint64_t k01 = 0x0101010101010101ULL;
    constexpr std::uint64_t k80 = 0x8080808080808080ULL;
    std::size_t i = 0;
    while (i + 8 <= n) {
        std::uint64_t w{};
        std::memcpy(&w, p + i, 8);
        const std::uint64_t lo = (w - k01 * 0x20) & ~w & k80;                             // any lane < 0x20
        const std::uint64_t del = ((w ^ (k01 * 0x7F)) - k01) & ~(w ^ (k01 * 0x7F)) & k80; // any lane == 0x7F
        if (((lo | del) != 0)) {
            break; // suspicious word: confirm byte-exactly below
        }
        i += 8;
    }
    for (; i < n; ++i) {
        const auto c = p[i];
        if (c == '\t')
            continue;
        if (c < 0x20 || c == 0x7F)
            return true;
    }
    return false;
}

// Parses one "name: value" field line into `out`: split on the first ':', skip
// leading whitespace in the value, trim trailing OWS, lowercase the name (done
// by Headers::add).
inline FieldLine parse_field_line(std::string_view line, Headers &out) {
    std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return FieldLine::Malformed;
    }
    std::string_view key = line.substr(0, colon);
    for (char ch : key) {
        if (!::simple_http::is_token_char(static_cast<unsigned char>(ch))) {
            return FieldLine::Malformed;
        }
    }
    std::size_t vstart = colon + 1;
    while (vstart < line.size() && (line[vstart] == ' ' || line[vstart] == '\t')) {
        ++vstart;
    }
    std::string_view value = line.substr(vstart);
    std::size_t vend = value.size();
    while (vend > 0 && (value[vend - 1] == ' ' || value[vend - 1] == '\t')) {
        --vend;
    }
    value = value.substr(0, vend);

    if (has_forbidden_field_value_byte(value)) {
        return FieldLine::Malformed;
    }
    out.add(std::string{key}, std::string{value});
    return FieldLine::Ok;
}

} // namespace detail

struct ParsedHead {
    Method method = Method::Unknown;
    std::string method_token; // raw token, so unknown/extension methods survive
    std::string target;       // always origin-form (or CONNECT's authority-form)
    // For an absolute-form request-target: the authority from the request line,
    // which RFC 9112 §3.2.2 says overrides the Host field. For CONNECT it holds
    // the authority-form target, which likewise overrides Host. Empty otherwise.
    std::string authority;
    bool absolute_form{false};
    Version version = Version::Http11;
    Headers headers;
};

class H1Parser {
  public:
    H1Parser() { m_head.headers.reserve(8); }

    enum class State { NeedMore, Done, Error };

    // Appends freshly-read bytes to the internal buffer.
    void feed(std::string_view bytes) { m_buf.append(bytes); }

    // Attempts to parse a complete request head (up to and including the blank
    // line CRLFCRLF) out of the internal buffer filled by feed(). Idempotent
    // while NeedMore.
    State parse_head() { return parse_head_from(m_buf); }

    // Same, parsing a caller-owned buffer instead of the internal one: the
    // server keeps every unread byte in its own buffer and consumes consumed()
    // itself, so neither the head nor the bytes after it are copied. The buffer
    // may only grow between calls (bytes appended at the end); the rescan
    // cursor is an offset into it. Do not mix this overload with feed() on one
    // parser.
    State parse_head(std::string_view bytes) { return parse_head_from(bytes); }

    const ParsedHead &head() const { return m_head; }
    // Mutable access so the engine can move the parsed head (target, header
    // fields) straight into the Request it builds, instead of copying each
    // string. Safe because all the search/semantics reads happen before this
    // point and the parser is reset before the next head is parsed.
    ParsedHead &head() { return m_head; }
    std::size_t consumed() const { return m_consumed; }
    unsigned int error() const { return m_error; }

    // Bytes currently buffered while still parsing the head — used by the engine
    // to bound the request head size (Slowloris / oversized-header defense).
    std::size_t buffered() const { return m_buf.size(); }

    // The bytes remaining after the parsed head (the beginning of the body).
    // Only meaningful for the feed() style: with parse_head(string_view) the
    // caller owns the bytes and consumes consumed() itself, so this is empty.
    std::string_view remainder() const {
        const std::size_t pos = std::min(m_consumed, m_buf.size());
        return std::string_view{m_buf}.substr(pos);
    }

    // Resets so the same parser can serve the next pipelined request from the
    // internal buffer. Drops the consumed head and keeps any leftover bytes.
    void reset_after_head() {
        m_buf.erase(0, m_consumed);
        reset_for_next_head();
    }

    // The same reset for the parse_head(string_view) style, where the caller
    // owns the bytes and has already consumed them: only parser state is
    // cleared.
    void reset_for_next_head() {
        m_consumed = 0;
        m_scan_from = 0;
        m_head = ParsedHead{};
        m_error = 0;
    }

  private:
    State parse_head_from(std::string_view bytes) {
        // Locate the end of the header block, resuming where the previous call
        // stopped. The buffer only grows (feed appends; the engine appends to
        // its read buffer), so a terminator that was absent before cannot begin
        // earlier than (old_size - 3): a 4-byte CRLFCRLF may straddle the old
        // end. Without this cursor a peer dribbling a head byte-by-byte made
        // every parse call re-scan the whole buffer (O(n^2), up to
        // max_header_bytes — a Slowloris amplifier).
        // The head ends at the first blank line, and a blank line is two
        // consecutive line endings: CRLF or LF in either position. Tolerating
        // bare LF is deliberate (minimal clients and tests use it), but the two
        // forms must not be *mixed*: a front end that splits the head on one
        // form while this parser picks the other is a request-smuggling
        // differential (a header after the earlier blank line is body to the
        // front end and a header here). So find the earliest of the four
        // forms, then reject a head that mixes the two line-ending styles.
        detail::HeadEnd term;
        if (!detail::locate_head_end(bytes, m_scan_from, term)) {
            m_scan_from = bytes.size() >= 3 ? bytes.size() - 3 : 0;
            return State::NeedMore;
        }

        // Classify every line ending inside the block, then fold in the two the
        // terminator itself contributes (the last field line's ending is the
        // terminator's first half). Any CRLF alongside any bare LF is refused:
        // the pair of interpretations must not disagree about where the head
        // ended. The request line is excluded from the bare-CR scan: a bare CR
        // in the target is a control byte there and is reported by
        // parse_request_line (40006), not as a line-ending error.
        const std::size_t first_lf = bytes.find('\n');
        if (!detail::line_endings_are_consistent(bytes, term, first_lf)) {
            m_error = 40007; // mixed CRLF/LF line endings or a bare CR
            return State::Error;
        }

        const std::size_t end = term.pos;
        const std::size_t sep = term.sep;
        std::string_view block{bytes.data(), end};
        // A block ending in a bare CR means the first line carried an extra CR
        // before the real line ending (e.g. "\r\r\n"); next_line() would strip
        // it and accept a malformed request line.
        if (!block.empty() && block.back() == '\r') {
            m_error = 40007;
            return State::Error;
        }
        if (!parse_block(block)) {
            return State::Error;
        }
        m_consumed = end + sep;
        m_scan_from = 0;
        return State::Done;
    }

    bool parse_block(std::string_view block) {
        // RFC 9112 §2.2: ignore at most one empty line before the request line.
        if (block.starts_with("\r\n")) {
            block.remove_prefix(2);
        } else if (block.starts_with('\n')) {
            block.remove_prefix(1);
        }
        std::size_t pos = 0;
        // --- request line ---
        std::string_view line = next_line(block, pos);
        if (!parse_request_line(line)) {
            return false;
        }
        // --- header fields ---
        while (pos < block.size()) {
            std::string_view hline = next_line(block, pos);
            // The block ends at the earliest blank line, so an empty line here
            // means the line endings disagreed about where the head ended.
            // Skipping it is what let a field after a blank line be adopted.
            if (hline.empty()) {
                m_error = 40007;
                return false;
            }
            if (!parse_header_line(hline)) {
                return false;
            }
        }
        return true;
    }

    // Returns the next CRLF/LF-delimited line and advances pos past the newline.
    static std::string_view next_line(std::string_view block, std::size_t &pos) {
        return detail::next_line(block, pos);
    }

    bool parse_request_line(std::string_view line) {
        // METHOD SP request-target SP HTTP-version
        std::size_t sp1 = line.find(' ');
        if (sp1 == std::string_view::npos) {
            m_error = 40001;
            return false;
        }
        std::size_t sp2 = line.find(' ', sp1 + 1);
        if (sp2 == std::string_view::npos) {
            m_error = 40001;
            return false;
        }
        std::string_view method_tok = line.substr(0, sp1);
        std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string_view version = line.substr(sp2 + 1);

        if (method_tok.empty() || target.empty()) {
            m_error = 40002;
            return false;
        }
        // The request line is LF-delimited, so a bare CR inside the target
        // survives the line-ending strip. A target is later replayed verbatim by
        // the reverse proxy into a synthesized HTTP/1.1 request line, where that
        // CR would start an attacker-authored field. NUL is equally unusable.
        // Reject the rest of C0/DEL too: a backend that splits the request line
        // on any whitespace (or treats VT/FF as a delimiter) would disagree with
        // this parser about method/target boundaries.
        if (contains_ctl(method_tok) || contains_ctl(target) || contains_ctl(version)) {
            m_error = 40006;
            return false;
        }
        for (char ch : method_tok) {
            if (!::simple_http::is_token_char(static_cast<unsigned char>(ch))) {
                m_error = 40006; // method must be a token (RFC 9110 §5.6.2)
                return false;
            }
        }
        for (char ch : target) {
            const auto c = static_cast<unsigned char>(ch);
            if (c <= 0x20 || c == 0x7F || c == '\\') { // SP is the delimiter; C0/DEL/backslash invalid
                m_error = 40006;
                return false;
            }
        }

        m_head.method_token.assign(method_tok);
        m_head.method = method_from_string(method_tok);
        if (!normalize_target(target)) {
            return false;
        }

        if (!detail::parse_http_version(version, m_head.version)) {
            // A version this server does not speak, or no version at all — both are
            // malformed request lines and a 400 says so. A listener that serves
            // HTTP/2 only never reaches here: it does not sniff, so its peer's
            // octets are judged as an HTTP/2 preface instead (see
            // PlaintextProtocols in net/connection.h).
            m_error = 40005;
            return false;
        }
        return true;
    }

    // RFC 9112 §3.2 request-target forms:
    //   origin-form    "/path?query"             (ordinary requests)
    //   absolute-form  "scheme://authority/path" (proxies; an origin server must accept)
    //   authority-form "host:port"               (CONNECT only)
    //   asterisk-form  "*"                       (OPTIONS only)
    // Absolute-form is reduced to origin-form here, so routing, logging and the
    // reverse proxy only ever see one shape; the authority is kept separately for
    // the Host-override rule (§3.2.2).
    bool normalize_target(std::string_view target) {
        if (m_head.method == Method::Connect) {
            if (!detail::valid_authority_form(target)) {
                m_error = 40002;
                return false;
            }
            m_head.target.assign(target);
            m_head.authority.assign(target);
            return true;
        }
        if (target == "*") {
            if (m_head.method != Method::Options) {
                m_error = 40002;
                return false;
            }
            m_head.target.assign(target);
            return true;
        }
        const auto scheme_end = target.find("://");
        if (scheme_end != std::string_view::npos && is_http_scheme(target.substr(0, scheme_end))) {
            const auto auth_begin = scheme_end + 3;
            auto auth_end = target.find_first_of("/?#", auth_begin);
            if (auth_end == std::string_view::npos) {
                auth_end = target.size();
            }
            const std::string_view authority = target.substr(auth_begin, auth_end - auth_begin);
            // Userinfo is not meaningful to an origin server and is a host
            // confusion vector; refuse it.
            if (authority.empty() || authority.find('@') != std::string_view::npos) {
                m_error = 40002;
                return false;
            }
            if (auth_end == target.size() || target[auth_end] != '/') {
                // No path: origin-form is "/" plus any query. A fragment is
                // never part of a request target, even when the path is absent
                // (the branch below already rejects it).
                const std::string_view tail = target.substr(auth_end);
                if (tail.find('#') != std::string_view::npos) {
                    m_error = 40002;
                    return false;
                }
                std::string normalized{"/"};
                normalized.append(tail);
                m_head.authority.assign(authority);
                m_head.absolute_form = true;
                m_head.target.assign(std::move(normalized));
                return true;
            }
            const std::string_view path = target.substr(auth_end);
            if (path.find('#') != std::string_view::npos) {
                m_error = 40002;
                return false;
            }
            m_head.authority.assign(authority);
            m_head.absolute_form = true;
            m_head.target.assign(path);
            return true;
        }
        if (target.empty() || target.front() != '/' || target.find('#') != std::string_view::npos) {
            m_error = 40002;
            return false;
        }
        m_head.target.assign(target);
        return true;
    }

    static bool is_http_scheme(std::string_view scheme) {
        return iequals_ci(scheme, "http") || iequals_ci(scheme, "https");
    }

    // Header field parsing: split on the first ':', skip leading spaces in the
    // value, lowercase the field name.
    bool parse_header_line(std::string_view line) {
        switch (detail::parse_field_line(line, m_head.headers)) {
        case detail::FieldLine::Ok:
            return true;
        case detail::FieldLine::Malformed:
            m_error = 40003;
            return false;
        case detail::FieldLine::NameTooLong:
            m_error = 40004;
            return false;
        }
        m_error = 40003;
        return false;
    }

    std::string m_buf;
    std::size_t m_consumed = 0;
    std::size_t m_scan_from = 0; // where parse_head resumes its terminator search
    ParsedHead m_head;
    unsigned int m_error = 0;
};

// Parsed status line + headers of an HTTP/1.x response.
struct ParsedResponseHead {
    int status = 0;
    Version version = Version::Http11;
    Headers headers;
};

// Incremental parser for a response head (status line + header block up to
// CRLFCRLF), the mirror image of H1Parser. Body framing (Content-Length /
// chunked / EOF-delimited) is left to the caller: the client's h1 session
// decides it from these fields plus the request method.
class H1ResponseParser {
  public:
    enum class State { NeedMore, Done, Error };

    // `accept_any_status` widens the status-code range from RFC 9112's
    // 100..599 to any 3-digit code. The client uses it: Go's net/http (and the
    // reference server's /status/600 route) surfaces an out-of-range code
    // verbatim, while the server-side parser keeps the strict range.
    explicit H1ResponseParser(bool accept_any_status = false) : m_accept_any_status(accept_any_status) {}

    // Appends freshly-read bytes to the internal buffer.
    void feed(std::string_view bytes) { m_buf.append(bytes); }

    // Attempts to parse a complete head. Idempotent while NeedMore.
    State parse_head() {
        // Same scanner as H1Parser: the *earliest* blank line wins, so a bare
        // LF blank line cannot be stepped over in favour of a later CRLFCRLF.
        // Searching CRLFCRLF first (the old shape) let a peer place a blank
        // line early and a field after it: a strict reader ended the head at
        // the blank line, while this one adopted the field — the response
        // smuggling differential. Mixed line endings are refused for the same
        // reason.
        std::string_view bytes{m_buf};
        detail::HeadEnd term;
        if (!detail::locate_head_end(bytes, m_scan_from, term)) {
            m_scan_from = bytes.size() >= 3 ? bytes.size() - 3 : 0;
            return State::NeedMore;
        }
        const std::size_t first_lf = bytes.find('\n');
        if (!detail::line_endings_are_consistent(bytes, term, first_lf)) {
            return State::Error;
        }
        std::string_view block{bytes.data(), term.pos};
        if (!block.empty() && block.back() == '\r') {
            return State::Error;
        }
        if (!parse_block(block))
            return State::Error;
        m_consumed = term.pos + term.sep;
        m_scan_from = 0;
        return State::Done;
    }

    const ParsedResponseHead &head() const { return m_head; }
    std::size_t consumed() const { return m_consumed; }

    // Bytes currently buffered while still parsing the head — the caller bounds
    // the head size with this (an endless head must not grow the buffer).
    std::size_t buffered() const { return m_buf.size(); }

    // Bytes remaining after the parsed head: the start of the body (or, for a
    // bodyless response, the start of whatever the peer sent next).
    std::string_view remainder() const { return std::string_view{m_buf}.substr(m_consumed); }

    // Drops the consumed head and keeps any leftover bytes, so the same parser
    // can read the next response on a keep-alive connection (or skip an
    // informational response and parse the final head that follows it).
    void reset_after_head() {
        m_buf.erase(0, m_consumed);
        m_consumed = 0;
        m_scan_from = 0;
        m_head = ParsedResponseHead{};
    }

  private:
    bool parse_block(std::string_view block) {
        std::size_t pos = 0;
        std::string_view line = detail::next_line(block, pos);
        if (!parse_status_line(line))
            return false;
        while (pos < block.size()) {
            std::string_view hline = detail::next_line(block, pos);
            // A blank line means the block-end scan and this line scan disagree;
            // refuse rather than let a field after it be adopted.
            if (hline.empty())
                return false;
            if (detail::parse_field_line(hline, m_head.headers) != detail::FieldLine::Ok)
                return false;
        }
        return true;
    }

    bool parse_status_line(std::string_view line) {
        // HTTP-version SP status-code SP reason-phrase
        std::size_t sp1 = line.find(' ');
        if (sp1 == std::string_view::npos)
            return false;
        std::size_t sp2 = line.find(' ', sp1 + 1);
        std::string_view version = line.substr(0, sp1);
        std::string_view code =
            (sp2 == std::string_view::npos) ? line.substr(sp1 + 1) : line.substr(sp1 + 1, sp2 - sp1 - 1);

        if (!detail::parse_http_version(version, m_head.version)) {
            return false;
        }

        if (code.size() != 3)
            return false;
        int status = 0;
        for (char c : code) {
            if (c < '0' || c > '9')
                return false;
            status = status * 10 + (c - '0');
        }
        if (!m_accept_any_status && (status < 100 || status > 599)) {
            return false;
        }
        // RFC 9112 §4.1 reason-phrase: only HTAB/SP/VCHAR/obs-text; a bare CR
        // or other control byte lets a front end split the head elsewhere.
        if (sp2 != std::string_view::npos) {
            for (char c : line.substr(sp2 + 1)) {
                const auto u = static_cast<unsigned char>(c);
                if ((u < 0x20 && c != '\t') || u == 0x7F) {
                    return false;
                }
            }
        }
        m_head.status = status;
        return true;
    }

    std::string m_buf;
    std::size_t m_consumed = 0;
    std::size_t m_scan_from = 0; // where parse_head resumes its terminator search
    ParsedResponseHead m_head;
    bool m_accept_any_status = false;
};

} // namespace h1
} // namespace simple_http
