#pragma once

// Incremental multipart/form-data parser. Unlike parse_multipart (whole body),
// this delivers part bytes as they arrive, so a file part can be written
// straight to disk and a large upload never sits in memory.
//
//   MultipartStreamCallbacks cb;
//   cb.on_part_begin = [&](const MultipartPart &p) { ...; return true; };
//   cb.on_part_data  = [&](std::string_view d) { ...; return true; };
//   cb.on_part_end   = [&] { ...; };
//   auto ec = co_await read_multipart_stream(req.body(), boundary, std::move(cb));
//
// Boundaries split across reads are handled; only the tail that could be the
// start of a boundary is kept. Part size/count and parameter validation match
// the whole-body parser.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/multipart.h"

namespace simple_http {

struct MultipartStreamCallbacks {
    // Called once per part, after its head was parsed. Return false to abort.
    std::function<bool(const MultipartPart &part)> on_part_begin;
    // Called zero or more times with body bytes. Return false to abort.
    std::function<bool(std::string_view data)> on_part_data;
    // Called when the part's body ends.
    std::function<void()> on_part_end;
};

class MultipartStreamParser {
  public:
    MultipartStreamParser(std::string boundary, std::size_t max_part_bytes = 16 * 1024 * 1024,
                          std::size_t max_parts = 100)
        : m_max_part_bytes(max_part_bytes), m_max_parts(max_parts) {
        if (boundary.empty() || !multipart_detail::valid_param(boundary)) {
            m_phase = Phase::Error;
            return;
        }
        m_delim = "--" + std::move(boundary);
        m_break = "\r\n" + m_delim;
    }

    // Feeds bytes; invokes callbacks. Returns false on malformed input or when
    // a callback aborts.
    bool feed(std::string_view bytes, MultipartStreamCallbacks &cb) {
        m_buf.append(bytes);
        return pump(cb, /*eof=*/false);
    }

    // Finalizes at end-of-body. Returns false if the closing delimiter was
    // never seen (a truncated upload) or the input was malformed.
    bool finish(MultipartStreamCallbacks &cb) {
        if (!pump(cb, /*eof=*/true)) {
            return false;
        }
        return m_phase == Phase::Done;
    }

    [[nodiscard]] std::size_t parts() const noexcept { return m_parts; }

  private:
    enum class Phase { Start, Headers, Body, AfterBody, Done, Error };

    bool pump(MultipartStreamCallbacks &cb, bool eof) {
        for (;;) {
            const std::size_t before = m_buf.size();
            switch (m_phase) {
            case Phase::Start:
                if (!pump_start()) {
                    return m_phase != Phase::Error;
                }
                break;
            case Phase::Headers:
                if (!pump_headers(cb)) {
                    return m_phase != Phase::Error;
                }
                break;
            case Phase::Body:
                if (!pump_body(cb, eof)) {
                    return m_phase != Phase::Error;
                }
                break;
            case Phase::AfterBody:
                if (!pump_after_body(eof)) {
                    return m_phase != Phase::Error;
                }
                break;
            case Phase::Done:
                m_buf.clear(); // ignore epilogue
                return true;
            case Phase::Error:
                return false;
            }
            if (m_phase == Phase::Error) {
                return false;
            }
            if (m_buf.size() == before) {
                break; // need more bytes (or truncated at EOF; finish() checks Done)
            }
        }
        return m_phase != Phase::Error;
    }

    bool pump_start() {
        std::size_t delim_at = std::string::npos;
        if (!m_preamble_trimmed && m_buf.size() >= m_delim.size() && m_buf.compare(0, m_delim.size(), m_delim) == 0) {
            delim_at = 0;
        }
        std::size_t scan = 0;
        for (;;) {
            if (delim_at == std::string::npos) {
                const std::size_t brk = m_buf.find(m_break, scan);
                if (brk == std::string::npos) {
                    // Discard preamble while retaining the tail that could
                    // still complete a split "\r\n--boundary".
                    const std::size_t keep = m_break.size();
                    if (m_buf.size() > keep) {
                        m_buf.erase(0, m_buf.size() - keep);
                        m_preamble_trimmed = true;
                    }
                    return false;
                }
                delim_at = brk + 2; // m_break = "\r\n" + m_delim
                scan = brk + 1;
            }
            const std::size_t marker_begin = delim_at + m_delim.size();
            std::size_t marker = marker_begin;
            while (marker < m_buf.size() && (m_buf[marker] == ' ' || m_buf[marker] == '\t')) {
                ++marker;
            }
            if (marker - marker_begin > kMaxBoundaryPadding) {
                m_phase = Phase::Error;
                return false;
            }
            if (m_buf.size() - marker < 2) {
                // Need more bytes to classify this candidate. Keep from its
                // break prefix (or the start delimiter) so a split feed can
                // resume from the same candidate.
                const std::size_t cut = delim_at >= 2 ? delim_at - 2 : 0;
                if (cut > 0) {
                    m_buf.erase(0, cut);
                    m_preamble_trimmed = true;
                }
                return false;
            }
            const char c0 = m_buf[marker];
            const char c1 = m_buf[marker + 1];
            if ((c0 == '-' && c1 == '-') || (c0 == '\r' && c1 == '\n')) {
                m_buf.erase(0, marker_begin);
                m_phase = Phase::AfterBody; // shared delimiter-tail handling
                return true;
            }
            // Not a real delimiter: it belongs to the ignored preamble. Keep
            // scanning in place; erasing per candidate would make a repeated
            // preamble quadratic.
            m_preamble_trimmed = true;
            delim_at = std::string::npos;
        }
    }

    bool pump_headers(MultipartStreamCallbacks &cb) {
        std::size_t head_end = 0;
        std::size_t consume = 0;
        if (m_buf.size() >= 2 && m_buf[0] == '\r' && m_buf[1] == '\n') {
            // Empty header section: boundary CRLF followed by the blank line.
            consume = 2;
        } else {
            head_end = m_buf.find("\r\n\r\n");
            if (head_end == std::string::npos) {
                if (m_buf.size() > kMaxPartHeaderBytes) {
                    m_phase = Phase::Error;
                }
                return false;
            }
            consume = head_end + 4;
        }
        if (head_end > kMaxPartHeaderBytes) {
            m_phase = Phase::Error;
            return false;
        }
        MultipartPart part;
        bool head_error = false;
        multipart_detail::parse_part_head(std::string_view{m_buf}.substr(0, head_end), part, &head_error);
        m_buf.erase(0, consume);
        if (head_error || !multipart_detail::valid_param(part.name) || !multipart_detail::valid_param(part.filename) ||
            !multipart_detail::valid_param(part.content_type)) {
            m_phase = Phase::Error;
            return false;
        }
        if (m_parts >= m_max_parts) {
            m_phase = Phase::Error;
            return false;
        }
        ++m_parts;
        m_part_bytes = 0;
        if (cb.on_part_begin && !cb.on_part_begin(part)) {
            m_phase = Phase::Error;
            return false;
        }
        m_phase = Phase::Body;
        return true;
    }

    bool pump_body(MultipartStreamCallbacks &cb, bool eof) {
        // A boundary token inside part data is only framing when the delimiter
        // is followed by CRLF or "--" (RFC 2046 §5.1.1). `\r\n--Xworld` is data;
        // treating it as a delimiter rejected a legal upload.
        std::size_t search = 0;
        std::size_t delimiter = std::string::npos;
        std::size_t safe_end = m_buf.size();
        for (;;) {
            const std::size_t at = m_buf.find(m_break, search);
            if (at == std::string::npos) {
                break;
            }
            const std::size_t marker_begin = at + m_break.size();
            std::size_t marker = marker_begin;
            while (marker < m_buf.size() && (m_buf[marker] == ' ' || m_buf[marker] == '\t')) {
                ++marker; // RFC 2046 transport padding
            }
            if (marker - marker_begin > kMaxBoundaryPadding) {
                // Bound the undecided lookahead: otherwise endless padding
                // after a boundary candidate grows m_buf without limit and is
                // rescanned on every feed.
                m_phase = Phase::Error;
                return false;
            }
            if (m_buf.size() - marker < 2) {
                safe_end = at; // not enough lookahead to classify this occurrence
                break;
            }
            const char c0 = m_buf[marker];
            const char c1 = m_buf[marker + 1];
            if ((c0 == '-' && c1 == '-') || (c0 == '\r' && c1 == '\n')) {
                delimiter = at;
                safe_end = at;
                break;
            }
            search = at + 1;
        }

        if (delimiter == std::string::npos) {
            // No delimiter: emit everything that cannot begin one, and keep the
            // tail that may be a split break or a pending candidate.
            if (safe_end == m_buf.size()) {
                const std::size_t keep = m_break.size() - 1;
                safe_end = m_buf.size() > keep ? m_buf.size() - keep : 0;
            }
            if (safe_end > 0) {
                m_part_bytes += safe_end;
                if (m_part_bytes > m_max_part_bytes) {
                    m_phase = Phase::Error;
                    return false;
                }
                if (cb.on_part_data && !cb.on_part_data(std::string_view{m_buf}.substr(0, safe_end))) {
                    m_phase = Phase::Error;
                    return false;
                }
                m_buf.erase(0, safe_end);
                return true;
            }
            if (eof) {
                m_phase = Phase::Error; // truncated part
            }
            return false;
        }

        if (delimiter > 0) {
            m_part_bytes += delimiter;
            if (m_part_bytes > m_max_part_bytes) {
                m_phase = Phase::Error;
                return false;
            }
            if (cb.on_part_data && !cb.on_part_data(std::string_view{m_buf}.substr(0, delimiter))) {
                m_phase = Phase::Error;
                return false;
            }
        }
        m_buf.erase(0, delimiter + m_break.size());
        if (cb.on_part_end) {
            cb.on_part_end();
        }
        m_phase = Phase::AfterBody;
        return true;
    }

    bool pump_after_body(bool eof) {
        // RFC 2046 §5.1.1: the boundary delimiter may be followed by transport
        // padding (LWSP) before CRLF or the closing "--".
        std::size_t pad = 0;
        while (pad < m_buf.size() && (m_buf[pad] == ' ' || m_buf[pad] == '\t')) {
            ++pad;
        }
        if (pad > kMaxBoundaryPadding) {
            m_phase = Phase::Error;
            return false;
        }
        if (m_buf.size() - pad < 2) {
            if (eof) {
                m_phase = Phase::Error;
            }
            return false;
        }
        if (m_buf.compare(pad, 2, "--") == 0) {
            m_buf.erase(0, pad + 2);
            m_phase = Phase::Done;
            return true;
        }
        if (m_buf.compare(pad, 2, "\r\n") == 0) {
            m_buf.erase(0, pad + 2);
            m_phase = Phase::Headers;
            return true;
        }
        m_phase = Phase::Error;
        return false;
    }

    // RFC 2046 allows LWSP transport padding on a boundary line; cap what we
    // hold undecided so a peer cannot grow the buffer without bound.
    static constexpr std::size_t kMaxBoundaryPadding = 1024;
    static constexpr std::size_t kMaxPartHeaderBytes = 64 * 1024;

    std::string m_delim; // "--boundary"
    std::string m_break; // "\r\n--boundary"
    std::string m_buf;
    bool m_preamble_trimmed{false};
    std::size_t m_max_part_bytes;
    std::size_t m_max_parts;
    std::size_t m_parts{0};
    std::size_t m_part_bytes{0};
    Phase m_phase{Phase::Start};
};

// Pulls `body` to EOF through the parser. Returns std::errc::invalid_argument
// when the framing is malformed or a callback aborts.
inline capy::task<Error> read_multipart_stream(Body &body, std::string boundary, MultipartStreamCallbacks callbacks,
                                               std::size_t max_part_bytes = 16 * 1024 * 1024,
                                               std::size_t max_parts = 100) {
    MultipartStreamParser parser(std::move(boundary), max_part_bytes, max_parts);
    for (;;) {
        auto [ec, chunk] = co_await body.read();
        if (ec) {
            co_return ec;
        }
        if (chunk.eof) {
            co_return parser.finish(callbacks) ? Error{} : make_error_code(std::errc::invalid_argument);
        }
        if (!parser.feed(chunk.data, callbacks)) {
            co_return make_error_code(std::errc::invalid_argument);
        }
    }
}

} // namespace simple_http
