#pragma once

// HTTP/1.x response-body framing shared by ClientStream and SseStream. The
// owner supplies the byte source (`read_some`) and keeps its own EOF/done flag;
// this class owns the buffered framing state (length, chunked, close-delimited).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h" // trim_ows
#include "simple_http/core/types.h"      // is_http_token, contains_invalid_field_value
#include "simple_http/engine/h1/chunked_line.h"
#include "simple_http/proto/headers.h"

namespace simple_http {
namespace detail {

class H1BodyReader {
  public:
    enum class Mode { chunked, length, eof, none };

    struct Chunk {
        std::string data;
        bool eof{false};
    };

    // `initial` is the bytes left over after the response head (the first body
    // bytes may already be in the same read). Resets every framing state, so
    // one reader can be reused for a second body.
    void configure(Mode mode, std::uint64_t length, std::string initial = {}) {
        m_mode = mode;
        m_remaining = length;
        m_raw = std::move(initial);
        m_chunk_remaining = 0;
        m_phase = Phase::size;
        m_trailer_bytes = 0;
        m_io_error.reset();
    }

    // Reads one body chunk. `max_line_bytes` bounds a chunk-size or trailer
    // line. `max_trailer_bytes` bounds the trailer section (0 = unbounded).
    // When `trailers` is non-null, trailing fields are parsed and validated
    // into it.
    template <class Source>
    capy::task<Result<Chunk>> read(Source &source, std::size_t max_line_bytes, std::size_t max_trailer_bytes = 0,
                                   Headers *trailers = nullptr) {
        switch (m_mode) {
        case Mode::none:
            co_return Result<Chunk>{Error{}, Chunk{{}, true}};
        case Mode::length:
            co_return co_await read_length(source);
        case Mode::eof:
            co_return co_await read_until_eof(source);
        case Mode::chunked:
            co_return co_await read_chunked(source, max_line_bytes, max_trailer_bytes, trailers);
        }
        co_return Result<Chunk>{make_error_code(std::errc::invalid_argument), {}};
    }

  private:
    static constexpr std::size_t kIoBufferBytes = 8192;

    enum class Phase { size, data, data_crlf, trailers };

    [[nodiscard]] Error io_error() const { return m_io_error.value_or(make_error_code(std::errc::connection_reset)); }

    template <class Source> capy::task<bool> fill_raw(Source &source) {
        if (m_io_error) {
            co_return false;
        }
        std::array<char, kIoBufferBytes> buffer{};
        auto [ec, n] = co_await source.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            // A clean FIN mid-frame is truncation, not a successful end.
            m_io_error = ec == capy::cond::eof ? make_error_code(std::errc::connection_reset) : ec;
            co_return false;
        }
        if (n == 0) {
            co_return false;
        }
        m_raw.append(buffer.data(), n);
        co_return true;
    }

    template <class Source> capy::task<Result<Chunk>> read_length(Source &source) {
        if (m_remaining == 0) {
            co_return Result<Chunk>{Error{}, Chunk{{}, true}};
        }
        std::string data;
        if (!m_raw.empty()) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, m_raw.size()));
            data.assign(m_raw, 0, take);
            m_raw.erase(0, take);
            m_remaining -= take;
            co_return Result<Chunk>{Error{}, Chunk{std::move(data), m_remaining == 0}};
        }
        std::array<char, kIoBufferBytes> buffer{};
        auto [ec, n] = co_await source.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            if (ec == capy::cond::eof) {
                ec = make_error_code(std::errc::connection_reset);
            }
            co_return Result<Chunk>{ec, {}};
        }
        if (n == 0) {
            co_return Result<Chunk>{make_error_code(std::errc::connection_reset), {}};
        }
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, n));
        data.assign(buffer.data(), take);
        if (take < n) {
            m_raw.append(buffer.data() + take, n - take);
        }
        m_remaining -= take;
        co_return Result<Chunk>{Error{}, Chunk{std::move(data), m_remaining == 0}};
    }

    template <class Source> capy::task<Result<Chunk>> read_until_eof(Source &source) {
        if (!m_raw.empty()) {
            std::string data = std::move(m_raw);
            m_raw.clear();
            co_return Result<Chunk>{Error{}, Chunk{std::move(data), false}};
        }
        std::array<char, kIoBufferBytes> buffer{};
        auto [ec, n] = co_await source.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            if (ec == capy::cond::eof) {
                co_return Result<Chunk>{Error{}, Chunk{{}, true}};
            }
            co_return Result<Chunk>{ec, {}};
        }
        if (n == 0) {
            co_return Result<Chunk>{Error{}, Chunk{{}, true}};
        }
        co_return Result<Chunk>{Error{}, Chunk{std::string(buffer.data(), n), false}};
    }

    template <class Source>
    capy::task<Result<Chunk>> read_chunked(Source &source, std::size_t max_line_bytes, std::size_t max_trailer_bytes,
                                           Headers *trailers) {
        for (;;) {
            if (m_phase == Phase::size) {
                std::size_t line_end = m_raw.find("\r\n");
                while (line_end == std::string::npos) {
                    if (!co_await fill_raw(source)) {
                        co_return Result<Chunk>{io_error(), {}};
                    }
                    line_end = m_raw.find("\r\n");
                    if (line_end == std::string::npos && chunk_line_over_limit(m_raw, max_line_bytes)) {
                        co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (line_end > max_line_bytes) {
                    co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                }
                const std::string_view line{m_raw.data(), line_end};
                std::uint64_t size = 0;
                if (!parse_chunk_size_line(line, size)) {
                    co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, line_end + 2);
                m_chunk_remaining = size;
                m_phase = size == 0 ? Phase::trailers : Phase::data;
                continue;
            }
            if (m_phase == Phase::data) {
                if (m_chunk_remaining == 0) {
                    m_phase = Phase::data_crlf;
                    continue;
                }
                if (m_raw.empty() && !co_await fill_raw(source)) {
                    co_return Result<Chunk>{io_error(), {}};
                }
                const std::size_t take =
                    static_cast<std::size_t>(std::min<std::uint64_t>(m_chunk_remaining, m_raw.size()));
                std::string data = m_raw.substr(0, take);
                m_raw.erase(0, take);
                m_chunk_remaining -= take;
                co_return Result<Chunk>{Error{}, Chunk{std::move(data), false}};
            }
            if (m_phase == Phase::data_crlf) {
                while (m_raw.size() < 2) {
                    if (!co_await fill_raw(source)) {
                        co_return Result<Chunk>{io_error(), {}};
                    }
                }
                if (m_raw[0] != '\r' || m_raw[1] != '\n') {
                    co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, 2);
                m_phase = Phase::size;
                continue;
            }
            // Trailers: consume through the blank line.
            for (;;) {
                std::size_t line_end = m_raw.find("\r\n");
                while (line_end == std::string::npos) {
                    if (!co_await fill_raw(source)) {
                        co_return Result<Chunk>{io_error(), {}};
                    }
                    line_end = m_raw.find("\r\n");
                    if (line_end == std::string::npos && chunk_line_over_limit(m_raw, max_line_bytes)) {
                        co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                }
                if (line_end > max_line_bytes) {
                    co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                }
                const bool empty = line_end == 0;
                if (!empty) {
                    if (max_trailer_bytes != 0 && m_trailer_bytes + line_end + 2 > max_trailer_bytes) {
                        co_return Result<Chunk>{make_error_code(std::errc::message_size), {}};
                    }
                    m_trailer_bytes += line_end + 2;
                    const std::string_view line{m_raw.data(), line_end};
                    const std::size_t colon = line.find(':');
                    if (colon == std::string_view::npos) {
                        co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    const std::string_view name = line.substr(0, colon);
                    const std::string_view value = trim_ows(line.substr(colon + 1));
                    if (!is_http_token(name) || contains_invalid_field_value(value) ||
                        is_forbidden_trailer_field(name)) {
                        co_return Result<Chunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    if (trailers != nullptr) {
                        trailers->add(std::string{name}, std::string{value});
                    }
                }
                m_raw.erase(0, line_end + 2);
                if (empty) {
                    co_return Result<Chunk>{Error{}, Chunk{{}, true}};
                }
            }
        }
    }

    Mode m_mode = Mode::none;
    std::uint64_t m_remaining = 0;
    std::uint64_t m_chunk_remaining = 0;
    Phase m_phase = Phase::size;
    std::string m_raw;
    std::optional<Error> m_io_error;
    std::size_t m_trailer_bytes = 0;
};

} // namespace detail
} // namespace simple_http
