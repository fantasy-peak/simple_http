#pragma once

// Server-Sent Events: the parser is reused verbatim; the stream is coroutine
// native and owns its (type-erased) HTTP/1.1 connection.

#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/timeout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "simple_http/client_stream.h"
#include "simple_http/core/async_types.h"
#include "simple_http/core/http_version.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

struct SseEvent {
    std::string event{"message"};
    std::string data;
    std::string id;
    std::optional<int> retry_ms;
};

struct SseOptions {
    Headers headers;
    std::string last_event_id;
    bool require_event_stream{true};
    // Whole-stream deadline; 0 disables. A long-lived SSE caller should leave
    // this at 0, like Go with http.Client.Timeout.
    std::chrono::milliseconds request_timeout{0};
    // See StreamOptions::version.
    std::optional<HttpVersionPolicy> version{};
};

class SseParser {
  public:
    static constexpr std::size_t max_line_bytes = 1u << 20;
    static constexpr std::size_t max_event_bytes = 8u << 20;
    // Chunk framing is not event data: a size/trailer line is short by
    // construction and must not grow the read buffer without bound.
    static constexpr std::size_t max_framing_line_bytes = 8u << 10;

    [[nodiscard]] bool overflowed() const noexcept { return m_overflow; }

    std::vector<SseEvent> feed(std::string_view bytes) {
        m_buf.append(bytes);
        std::vector<SseEvent> out;
        std::size_t pos = 0;
        for (;;) {
            std::size_t end = std::string::npos;
            std::size_t term = 0;
            std::size_t i = std::max(pos, m_scan_from);
            for (; i < m_buf.size(); ++i) {
                if (m_buf[i] == '\n') {
                    end = i;
                    term = 1;
                    break;
                }
                if (m_buf[i] == '\r') {
                    if (i + 1 >= m_buf.size()) {
                        m_scan_from = i;
                        break;
                    }
                    end = i;
                    term = (m_buf[i + 1] == '\n') ? 2 : 1;
                    break;
                }
            }
            if (end == std::string::npos) {
                if (i >= m_buf.size()) {
                    m_scan_from = m_buf.size();
                }
                break;
            }
            process_line(std::string_view{m_buf.data() + pos, end - pos}, out);
            pos = end + term;
            m_scan_from = pos;
        }
        m_buf.erase(0, pos);
        m_scan_from = m_scan_from >= pos ? m_scan_from - pos : 0;
        if (m_buf.empty()) {
            m_scan_from = 0;
        }
        if (m_buf.size() > max_line_bytes) {
            m_buf.clear();
            m_scan_from = 0;
            m_overflow = true;
        }
        return out;
    }

    std::vector<SseEvent> finish() {
        std::vector<SseEvent> out;
        if (!m_buf.empty()) {
            process_line(m_buf, out);
            m_buf.clear();
        }
        m_scan_from = 0;
        dispatch(out);
        return out;
    }

  private:
    void process_line(std::string_view line, std::vector<SseEvent> &out) {
        if (line.empty()) {
            dispatch(out);
            return;
        }
        if (line.front() == ':') {
            return;
        }
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        std::string_view value;
        if (colon != std::string_view::npos) {
            value = line.substr(colon + 1);
            if (!value.empty() && value.front() == ' ') {
                value.remove_prefix(1);
            }
        }
        if (field == "data") {
            if (m_data.size() + value.size() + 1 > max_event_bytes) {
                m_overflow = true;
                m_data.clear();
                m_has_data = false;
                return;
            }
            m_data.append(value);
            m_data.push_back('\n');
            m_has_data = true;
        } else if (field == "event") {
            m_event.assign(value);
        } else if (field == "id") {
            if (value.find('\0') == std::string_view::npos) {
                m_id.assign(value);
            }
        } else if (field == "retry") {
            int parsed = 0;
            const auto *first = value.data();
            const auto *last = value.data() + value.size();
            if (!value.empty() && std::from_chars(first, last, parsed).ec == std::errc{}) {
                m_retry = parsed;
            }
        }
    }

    void dispatch(std::vector<SseEvent> &out) {
        if (!m_has_data) {
            m_event.clear();
            return;
        }
        SseEvent event;
        event.event = m_event.empty() ? "message" : m_event;
        event.data = std::move(m_data);
        if (!event.data.empty() && event.data.back() == '\n') {
            event.data.pop_back();
        }
        event.id = m_id;
        event.retry_ms = m_retry;
        out.push_back(std::move(event));
        m_data.clear();
        m_has_data = false;
        m_event.clear();
        m_retry.reset();
    }

    std::string m_buf;
    std::size_t m_scan_from{0};
    bool m_overflow{false};
    std::string m_data;
    std::string m_event;
    std::string m_id;
    std::optional<int> m_retry;
    bool m_has_data{false};
};

class SseStream {
  public:
    enum class Mode { chunked, length, eof, none };

    SseStream(capy::any_stream stream, Mode mode, std::uint64_t length, int status, Headers headers,
              std::string initial, std::chrono::milliseconds request_timeout = {})
        : m_stream(std::move(stream)), m_mode(mode), m_remaining(length), m_status(status),
          m_headers(std::move(headers)), m_raw(std::move(initial)),
          m_request_deadline(request_timeout.count() > 0 ? std::optional<std::chrono::steady_clock::time_point>(
                                                               std::chrono::steady_clock::now() + request_timeout)
                                                         : std::nullopt) {}

    // HTTP/2: a dedicated stream whose DATA frames supply the body. The head
    // must already be read; status/headers come from it.
    SseStream(std::shared_ptr<detail::StreamingTransport> transport, int status, Headers headers)
        : m_transport(std::move(transport)), m_mode(Mode::eof), m_status(status), m_headers(std::move(headers)) {}

    ~SseStream() {
        if (m_transport) {
            m_transport->close();
        }
    }

    SseStream(const SseStream &) = delete;
    SseStream &operator=(const SseStream &) = delete;
    SseStream(SseStream &&) = delete;
    SseStream &operator=(SseStream &&) = delete;

    [[nodiscard]] int status() const noexcept { return m_status; }
    [[nodiscard]] const Headers &headers() const noexcept { return m_headers; }
    [[nodiscard]] bool overflowed() const noexcept { return m_parser.overflowed(); }

    // nullopt means the stream ended.
    [[nodiscard]] capy::task<Result<std::optional<SseEvent>>> read() {
        for (;;) {
            if (!m_queue.empty()) {
                SseEvent event = std::move(m_queue.front());
                m_queue.pop_front();
                co_return Result<std::optional<SseEvent>>{Error{}, std::move(event)};
            }
            if (m_done) {
                co_return Result<std::optional<SseEvent>>{Error{}, std::nullopt};
            }
            auto [ec, chunk] = co_await read_body();
            if (ec) {
                co_return Result<std::optional<SseEvent>>{ec, std::nullopt};
            }
            if (!chunk.data.empty()) {
                auto events = m_parser.feed(chunk.data);
                for (auto &event : events) {
                    m_queue.push_back(std::move(event));
                }
            }
            if (chunk.eof) {
                m_done = true;
                auto events = m_parser.finish();
                for (auto &event : events) {
                    m_queue.push_back(std::move(event));
                }
            }
        }
    }

  private:
    struct BodyChunk {
        std::string data;
        bool eof{false};
    };

    [[nodiscard]] bool request_expired() const noexcept {
        return m_request_deadline.has_value() && *m_request_deadline <= std::chrono::steady_clock::now();
    }

    // Preserve the first I/O error (notably timed_out) instead of collapsing
    // every short read into connection_reset/EOF.
    [[nodiscard]] Error io_error() const { return m_io_error.value_or(make_error_code(std::errc::connection_reset)); }

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer) {
        if (request_expired()) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        if (!m_request_deadline.has_value()) {
            co_return co_await m_stream->read_some(buffer);
        }
        auto [ec, n] = co_await corosio::timeout(m_stream->read_some(buffer), *m_request_deadline);
        if (ec == capy::cond::timeout) {
            co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::timed_out), 0};
        }
        co_return std::tuple<Error, std::size_t>{ec, n};
    }

    capy::task<Result<BodyChunk>> read_body() {
        if (m_transport) {
            auto [ec, result] = co_await m_transport->read_body();
            if (ec) {
                co_return Result<BodyChunk>{ec, {}};
            }
            if (result.eof) {
                m_done = true;
            }
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(result.data), result.eof}};
        }
        switch (m_mode) {
        case Mode::none:
            m_done = true;
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        case Mode::length:
            co_return co_await read_length();
        case Mode::eof:
            co_return co_await read_until_eof();
        case Mode::chunked:
            co_return co_await read_chunked();
        }
        co_return Result<BodyChunk>{make_error_code(std::errc::invalid_argument), {}};
    }

    capy::task<Result<BodyChunk>> read_length() {
        if (m_remaining == 0) {
            m_done = true;
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        }
        std::string data;
        if (!m_raw.empty()) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, m_raw.size()));
            data.assign(m_raw, 0, take);
            m_raw.erase(0, take);
            m_remaining -= take;
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), m_remaining == 0}};
        }
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            co_return Result<BodyChunk>{ec, {}};
        }
        if (n == 0) {
            co_return Result<BodyChunk>{make_error_code(std::errc::connection_reset), {}};
        }
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(m_remaining, n));
        data.assign(buffer.data(), take);
        if (take < n) {
            m_raw.append(buffer.data() + take, n - take);
        }
        m_remaining -= take;
        co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), m_remaining == 0}};
    }

    capy::task<Result<BodyChunk>> read_until_eof() {
        if (!m_raw.empty()) {
            std::string data = std::move(m_raw);
            m_raw.clear();
            co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), false}};
        }
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            m_done = true;
            co_return Result<BodyChunk>{ec, {}};
        }
        if (n == 0) {
            m_done = true;
            co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
        }
        co_return Result<BodyChunk>{Error{}, BodyChunk{std::string(buffer.data(), n), false}};
    }

    capy::task<Result<BodyChunk>> read_chunked() {
        for (;;) {
            if (m_chunk_phase == ChunkPhase::size) {
                const std::size_t line_end = m_raw.find("\r\n");
                if (line_end == std::string::npos) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{io_error(), {}};
                    }
                    if (m_raw.size() > SseParser::max_framing_line_bytes) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    continue;
                }
                const std::string_view line{m_raw.data(), line_end};
                const std::size_t semi = line.find(';');
                const std::string_view size_text = line.substr(0, semi);
                std::size_t size = 0;
                const auto [ptr, ec] = std::from_chars(size_text.data(), size_text.data() + size_text.size(), size, 16);
                if (ec != std::errc{} || ptr != size_text.data() + size_text.size()) {
                    co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, line_end + 2);
                m_chunk_remaining = size;
                m_chunk_phase = size == 0 ? ChunkPhase::trailers : ChunkPhase::data;
                continue;
            }
            if (m_chunk_phase == ChunkPhase::data) {
                if (m_chunk_remaining == 0) {
                    m_chunk_phase = ChunkPhase::data_crlf;
                    continue;
                }
                if (m_raw.empty() && !co_await fill_raw()) {
                    co_return Result<BodyChunk>{io_error(), {}};
                }
                const std::size_t take =
                    static_cast<std::size_t>(std::min<std::uint64_t>(m_chunk_remaining, m_raw.size()));
                std::string data = m_raw.substr(0, take);
                m_raw.erase(0, take);
                m_chunk_remaining -= take;
                co_return Result<BodyChunk>{Error{}, BodyChunk{std::move(data), false}};
            }
            if (m_chunk_phase == ChunkPhase::data_crlf) {
                while (m_raw.size() < 2) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{io_error(), {}};
                    }
                }
                if (m_raw[0] != '\r' || m_raw[1] != '\n') {
                    co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                }
                m_raw.erase(0, 2);
                m_chunk_phase = ChunkPhase::size;
                continue;
            }
            // Trailers: consume through the blank line.
            for (;;) {
                const std::size_t line_end = m_raw.find("\r\n");
                if (line_end == std::string::npos) {
                    if (!co_await fill_raw()) {
                        co_return Result<BodyChunk>{io_error(), {}};
                    }
                    if (m_raw.size() > SseParser::max_framing_line_bytes) {
                        co_return Result<BodyChunk>{make_error_code(std::errc::protocol_error), {}};
                    }
                    continue;
                }
                const bool empty = line_end == 0;
                m_raw.erase(0, line_end + 2);
                if (empty) {
                    m_done = true;
                    co_return Result<BodyChunk>{Error{}, BodyChunk{{}, true}};
                }
            }
        }
    }

    capy::task<bool> fill_raw() {
        if (m_io_error) {
            co_return false;
        }
        std::array<char, 8192> buffer{};
        auto [ec, n] = co_await read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec) {
            m_io_error = ec;
            co_return false;
        }
        if (n == 0) {
            co_return false;
        }
        m_raw.append(buffer.data(), n);
        co_return true;
    }

    enum class ChunkPhase { size, data, data_crlf, trailers };

    std::optional<capy::any_stream> m_stream;
    std::shared_ptr<detail::StreamingTransport> m_transport;
    Mode m_mode;
    std::uint64_t m_remaining = 0;
    std::uint64_t m_chunk_remaining = 0;
    ChunkPhase m_chunk_phase = ChunkPhase::size;
    int m_status = 0;
    Headers m_headers;
    std::string m_raw;
    detail::Deadline m_request_deadline;
    std::optional<Error> m_io_error;
    SseParser m_parser;
    std::deque<SseEvent> m_queue;
    bool m_done = false;
};

} // namespace simple_http
