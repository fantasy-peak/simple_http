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
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/http/body.h"
#include "simple_http/http/multipart.h"
#include "simple_http/http/validation.h"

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
    MultipartStreamParser(std::string boundary, std::size_t max_part_bytes = kDefaultMultipartMaxPartBytes,
                          std::size_t max_parts = kDefaultMultipartMaxParts)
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
    std::uint64_t m_generation{0};
    Phase m_phase{Phase::Start};
};

class MultipartStream;

// One multipart part in the pull API (axum Field shape). next_field() returns
// it; read chunks with co_await field.chunk() until nullopt, or collect the
// rest with field.bytes() / field.text(). A field is only valid until the next
// next_field() call (later chunk()/bytes()/text() calls return invalid_argument).
class MultipartField {
  public:
    MultipartField() = default;

    [[nodiscard]] std::string_view name() const noexcept { return m_name; }
    [[nodiscard]] std::string_view filename() const noexcept { return m_filename; }
    [[nodiscard]] std::string_view content_type() const noexcept { return m_content_type; }
    [[nodiscard]] bool is_file() const noexcept { return m_is_file; }

    // Next chunk of this part; nullopt marks the end of the part.
    [[nodiscard]] capy::task<Result<std::optional<std::string>>> chunk();
    // Reads the rest of this part into one string (in-memory; use chunk() for
    // large files).
    [[nodiscard]] capy::task<Result<std::string>> bytes();
    // bytes() plus UTF-8 validation; invalid UTF-8 fails with
    // std::errc::illegal_byte_sequence.
    [[nodiscard]] capy::task<Result<std::string>> text();

  private:
    friend class MultipartStream;
    MultipartField(MultipartStream *stream, std::uint64_t generation, std::string name, std::string filename,
                   std::string content_type, bool is_file)
        : m_stream(stream), m_generation(generation), m_name(std::move(name)), m_filename(std::move(filename)),
          m_content_type(std::move(content_type)), m_is_file(is_file) {}

    MultipartStream *m_stream{};
    std::uint64_t m_generation{};
    std::string m_name;
    std::string m_filename;
    std::string m_content_type;
    bool m_is_file{false};
};

// Pull-style multipart reader (axum Multipart shape). The StreamingMultipart
// extractor yields one of these; the handler calls next_field() and then reads
// the returned MultipartField with chunk()/bytes()/text(). next_field() skips
// any unread bytes of the previous part and invalidates the previous field.
//
// Errors: malformed framing or invalid part headers yield
// std::errc::invalid_argument; configured per-part/part-count/header caps
// (max_part_bytes/max_parts, 0 = disabled) yield std::errc::message_size
// (body_limit and protocol limits surface through Body::read errors, e.g.
// message_size). Use body_error_status() from extract.h to map them to 400/413.
class MultipartStream {
  public:
    MultipartStream() = default;
    // 0 disables the corresponding cap (the protocol body limit / body_limit
    // middleware still bound the total request body).
    MultipartStream(Body &body, std::string boundary, std::size_t max_part_bytes = 0, std::size_t max_parts = 0)
        : m_body(&body), m_max_part_bytes(max_part_bytes), m_max_parts(max_parts) {
        if (boundary.empty() || !multipart_detail::valid_param(boundary)) {
            m_phase = Phase::Error;
            return;
        }
        m_delim = "--" + boundary;
        m_break = "\r\n" + m_delim;
    }
    MultipartStream(const MultipartStream &) = delete;
    MultipartStream &operator=(const MultipartStream &) = delete;
    MultipartStream(MultipartStream &&) noexcept = default;
    MultipartStream &operator=(MultipartStream &&) noexcept = default;

    // Advances to the next part, skipping the remainder of the current one.
    // nullopt means the closing boundary was reached.
    [[nodiscard]] capy::task<Result<std::optional<MultipartField>>> next_field() {
        if (m_body == nullptr) {
            co_return Result<std::optional<MultipartField>>{make_error_code(std::errc::invalid_argument), std::nullopt};
        }
        ++m_generation;
        if (m_phase == Phase::Error) {
            co_return Result<std::optional<MultipartField>>{make_error_code(std::errc::invalid_argument), std::nullopt};
        }
        if (m_phase == Phase::Done) {
            co_return Result<std::optional<MultipartField>>{Error{}, std::nullopt};
        }
        for (;;) {
            if (m_phase == Phase::Body) {
                for (;;) {
                    auto [ec, chunk] = co_await read_chunk_raw();
                    if (ec) {
                        m_phase = Phase::Error;
                        co_return Result<std::optional<MultipartField>>{ec, std::nullopt};
                    }
                    if (!chunk) {
                        break;
                    }
                }
            }
            if (m_phase == Phase::Start) {
                if (const auto ec = co_await run_start(); ec) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<MultipartField>>{ec, std::nullopt};
                }
                continue;
            }
            if (m_phase == Phase::AfterBody) {
                if (const auto ec = co_await run_after_body(); ec) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<MultipartField>>{ec, std::nullopt};
                }
                continue;
            }
            if (m_phase == Phase::Headers) {
                if (const auto ec = co_await run_headers(); ec) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<MultipartField>>{ec, std::nullopt};
                }
                if (m_phase == Phase::Body) {
                    std::optional<MultipartField> out = std::move(m_current);
                    m_current = {};
                    co_return Result<std::optional<MultipartField>>{Error{}, std::move(out)};
                }
                continue;
            }
            if (m_phase == Phase::Done) {
                co_return Result<std::optional<MultipartField>>{Error{}, std::nullopt};
            }
            co_return Result<std::optional<MultipartField>>{make_error_code(std::errc::invalid_argument), std::nullopt};
        }
    }

  private:
    // Reads the next chunk of the current part's body. nullopt marks the end of
    // the current part (or no active part); the next_field() call then starts
    // the next part.
    [[nodiscard]] capy::task<Result<std::optional<std::string>>> read_chunk_raw() {
        if (m_body == nullptr || m_phase == Phase::Error) {
            co_return Result<std::optional<std::string>>{make_error_code(std::errc::invalid_argument), std::nullopt};
        }
        if (m_phase != Phase::Body) {
            co_return Result<std::optional<std::string>>{Error{}, std::nullopt};
        }
        for (;;) {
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
                    ++marker;
                }
                if (marker - marker_begin > kMaxBoundaryPadding) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<std::string>>{make_error_code(std::errc::invalid_argument),
                                                                 std::nullopt};
                }
                if (m_buf.size() - marker < 2) {
                    safe_end = at;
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

            const auto emit = [&](std::size_t n) -> Result<std::optional<std::string>> {
                m_part_bytes += n;
                if (m_max_part_bytes != 0 && m_part_bytes > m_max_part_bytes) {
                    m_phase = Phase::Error;
                    return Result<std::optional<std::string>>{make_error_code(std::errc::message_size), std::nullopt};
                }
                std::string out = m_buf.substr(0, n);
                m_buf.erase(0, n);
                return Result<std::optional<std::string>>{Error{}, std::move(out)};
            };

            if (delimiter == std::string::npos) {
                if (safe_end == m_buf.size()) {
                    const std::size_t keep = m_break.size() - 1;
                    safe_end = m_buf.size() > keep ? m_buf.size() - keep : 0;
                }
                if (safe_end > 0) {
                    co_return emit(safe_end);
                }
                if (m_eof) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<std::string>>{make_error_code(std::errc::invalid_argument),
                                                                 std::nullopt};
                }
                if (const auto ec = co_await fill(); ec) {
                    m_phase = Phase::Error;
                    co_return Result<std::optional<std::string>>{ec, std::nullopt};
                }
                continue;
            }
            if (delimiter > 0) {
                co_return emit(delimiter);
            }
            // The break prefix starts at offset 0: the part body ended.
            m_buf.erase(0, m_break.size());
            m_phase = Phase::AfterBody;
            co_return Result<std::optional<std::string>>{Error{}, std::nullopt};
        }
    }

  public:
    [[nodiscard]] bool done() const noexcept { return m_phase == Phase::Done; }
    [[nodiscard]] std::size_t part_count() const noexcept { return m_parts; }

  private:
    friend class MultipartField;
    enum class Phase { Start, Headers, Body, AfterBody, Done, Error };

    // Appends the next body chunk to m_buf, setting m_eof at end of body.
    capy::task<Error> fill() {
        if (m_eof) {
            co_return Error{};
        }
        auto [ec, chunk] = co_await m_body->read();
        if (ec) {
            co_return ec;
        }
        if (!chunk.data.empty()) {
            m_buf.append(chunk.data);
        }
        if (chunk.eof) {
            m_eof = true;
        }
        co_return Error{};
    }

    capy::task<Error> run_start() {
        for (;;) {
            std::size_t delim_at = std::string::npos;
            if (!m_preamble_trimmed && m_buf.size() >= m_delim.size() &&
                m_buf.compare(0, m_delim.size(), m_delim) == 0) {
                delim_at = 0;
            }
            std::size_t scan = 0;
            for (;;) {
                if (delim_at == std::string::npos) {
                    const std::size_t brk = m_buf.find(m_break, scan);
                    if (brk == std::string::npos) {
                        const std::size_t keep = m_break.size();
                        if (m_buf.size() > keep) {
                            m_buf.erase(0, m_buf.size() - keep);
                            m_preamble_trimmed = true;
                        }
                        break;
                    }
                    delim_at = brk + 2;
                    scan = brk + 1;
                }
                const std::size_t marker_begin = delim_at + m_delim.size();
                std::size_t marker = marker_begin;
                while (marker < m_buf.size() && (m_buf[marker] == ' ' || m_buf[marker] == '\t')) {
                    ++marker;
                }
                if (marker - marker_begin > kMaxBoundaryPadding) {
                    co_return make_error_code(std::errc::invalid_argument);
                }
                if (m_buf.size() - marker < 2) {
                    const std::size_t cut = delim_at >= 2 ? delim_at - 2 : 0;
                    if (cut > 0) {
                        m_buf.erase(0, cut);
                        m_preamble_trimmed = true;
                    }
                    break;
                }
                const char c0 = m_buf[marker];
                const char c1 = m_buf[marker + 1];
                if ((c0 == '-' && c1 == '-') || (c0 == '\r' && c1 == '\n')) {
                    m_buf.erase(0, marker_begin);
                    m_phase = Phase::AfterBody;
                    co_return Error{};
                }
                m_preamble_trimmed = true;
                delim_at = std::string::npos;
            }
            if (m_eof) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            if (const auto ec = co_await fill(); ec) {
                co_return ec;
            }
        }
    }

    capy::task<Error> run_after_body() {
        for (;;) {
            std::size_t pad = 0;
            while (pad < m_buf.size() && (m_buf[pad] == ' ' || m_buf[pad] == '\t')) {
                ++pad;
            }
            if (pad > kMaxBoundaryPadding) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            if (m_buf.size() - pad < 2) {
                if (m_eof) {
                    co_return make_error_code(std::errc::invalid_argument);
                }
                if (const auto ec = co_await fill(); ec) {
                    co_return ec;
                }
                continue;
            }
            if (m_buf.compare(pad, 2, "--") == 0) {
                m_buf.erase(0, pad + 2);
                m_phase = Phase::Done;
                co_return Error{};
            }
            if (m_buf.compare(pad, 2, "\r\n") == 0) {
                m_buf.erase(0, pad + 2);
                m_phase = Phase::Headers;
                co_return Error{};
            }
            co_return make_error_code(std::errc::invalid_argument);
        }
    }

    capy::task<Error> run_headers() {
        for (;;) {
            std::size_t head_end = 0;
            std::size_t consume = 0;
            if (m_buf.size() >= 2 && m_buf[0] == '\r' && m_buf[1] == '\n') {
                consume = 2;
            } else {
                head_end = m_buf.find("\r\n\r\n");
                if (head_end == std::string::npos) {
                    if (m_buf.size() > kMaxPartHeaderBytes) {
                        co_return make_error_code(std::errc::message_size);
                    }
                    if (m_eof) {
                        co_return make_error_code(std::errc::invalid_argument);
                    }
                    if (const auto ec = co_await fill(); ec) {
                        co_return ec;
                    }
                    continue;
                }
                consume = head_end + 4;
            }
            if (head_end > kMaxPartHeaderBytes) {
                co_return make_error_code(std::errc::message_size);
            }
            MultipartPart part;
            bool head_error = false;
            multipart_detail::parse_part_head(std::string_view{m_buf}.substr(0, head_end), part, &head_error);
            m_buf.erase(0, consume);
            if (head_error || !multipart_detail::valid_param(part.name) ||
                !multipart_detail::valid_param(part.filename) || !multipart_detail::valid_param(part.content_type)) {
                co_return make_error_code(std::errc::invalid_argument);
            }
            if (m_max_parts != 0 && m_parts >= m_max_parts) {
                co_return make_error_code(std::errc::message_size);
            }
            ++m_parts;
            m_part_bytes = 0;
            m_current = MultipartField{
                this,        m_generation, std::move(part.name), std::move(part.filename), std::move(part.content_type),
                part.is_file};
            m_phase = Phase::Body;
            co_return Error{};
        }
    }

    static constexpr std::size_t kMaxBoundaryPadding = 1024;
    static constexpr std::size_t kMaxPartHeaderBytes = 64 * 1024;

    Body *m_body{};
    std::string m_delim;
    std::string m_break;
    std::string m_buf;
    MultipartField m_current;
    bool m_preamble_trimmed{false};
    bool m_eof{false};
    std::size_t m_max_part_bytes{0};
    std::size_t m_max_parts{0};
    std::size_t m_parts{0};
    std::size_t m_part_bytes{0};
    std::uint64_t m_generation{0};
    Phase m_phase{Phase::Start};
};

inline capy::task<Result<std::optional<std::string>>> MultipartField::chunk() {
    if (m_stream == nullptr || m_generation != m_stream->m_generation) {
        co_return Result<std::optional<std::string>>{make_error_code(std::errc::invalid_argument), std::nullopt};
    }
    co_return co_await m_stream->read_chunk_raw();
}

inline capy::task<Result<std::string>> MultipartField::bytes() {
    std::string out;
    for (;;) {
        auto [ec, piece] = co_await this->chunk();
        if (ec) {
            co_return Result<std::string>{ec, std::string{}};
        }
        if (!piece) {
            co_return Result<std::string>{Error{}, std::move(out)};
        }
        out += *piece;
    }
}

inline capy::task<Result<std::string>> MultipartField::text() {
    auto [ec, data] = co_await bytes();
    if (ec) {
        co_return Result<std::string>{ec, std::string{}};
    }
    if (!detail::utf8_valid(data)) {
        co_return Result<std::string>{make_error_code(std::errc::illegal_byte_sequence), std::string{}};
    }
    co_return Result<std::string>{Error{}, std::move(data)};
}

// Pulls `body` to EOF through the parser. Returns std::errc::invalid_argument
// when the framing is malformed or a callback aborts.
inline capy::task<Error> read_multipart_stream(Body &body, std::string boundary, MultipartStreamCallbacks callbacks,
                                               std::size_t max_part_bytes = kDefaultMultipartMaxPartBytes,
                                               std::size_t max_parts = kDefaultMultipartMaxParts) {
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
