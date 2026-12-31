#pragma once

// Request body reader. The connection coroutine owns framing; a Body forwards
// reads to a provider (HTTP/1.x pulls from the socket on demand).

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/proto/headers.h"

namespace simple_http {

struct ReadResult {
    std::string data;
    bool eof = false;

    static ReadResult chunk(std::string data) { return ReadResult{std::move(data), false}; }
    static ReadResult end() { return ReadResult{{}, true}; }
};

class Body {
  public:
    using Reader = std::function<capy::task<Result<ReadResult>>()>;

    explicit Body(Reader reader) : m_reader(std::move(reader)) {}
    // `trailers` is shared with the framing pump: trailer fields decoded after
    // the body has been consumed land in the same map Request::trailers()
    // exposes (h1 chunked trailer section, h2 trailing HEADERS).
    Body(Reader reader, std::shared_ptr<Headers> trailers)
        : m_reader(std::move(reader)), m_trailers(std::move(trailers)) {}

    Body(Body &&other) noexcept
        : m_reader(std::move(other.m_reader)), m_trailers(std::move(other.m_trailers)),
          m_on_read(std::move(other.m_on_read)), m_invalid(other.m_invalid), m_cancelled(other.m_cancelled),
          m_moved_out(other.m_moved_out), m_invalid_error(other.m_invalid_error), m_read_limit(other.m_read_limit),
          m_bytes_read(other.m_bytes_read), m_limit_exceeded(other.m_limit_exceeded) {
        other.m_reader = {};
        other.m_moved_out = true;
    }
    Body &operator=(Body &&other) noexcept {
        if (this != &other) {
            m_reader = std::move(other.m_reader);
            m_trailers = std::move(other.m_trailers);
            m_on_read = std::move(other.m_on_read);
            m_invalid = other.m_invalid;
            m_cancelled = other.m_cancelled;
            m_invalid_error = other.m_invalid_error;
            m_read_limit = other.m_read_limit;
            m_bytes_read = other.m_bytes_read;
            m_limit_exceeded = other.m_limit_exceeded;
            m_moved_out = m_moved_out || other.m_moved_out;
            other.m_reader = {};
            other.m_moved_out = true;
        }
        return *this;
    }
    Body(const Body &) = delete;
    Body &operator=(const Body &) = delete;

    // Trailer fields decoded so far. Empty until the terminating section has
    // been read; the reference stays valid for the Body's lifetime.
    [[nodiscard]] Headers &trailers() noexcept {
        if (!m_trailers) {
            m_trailers = std::make_shared<Headers>();
        }
        return *m_trailers;
    }
    [[nodiscard]] const Headers &trailers() const noexcept {
        static const Headers kEmpty;
        return m_trailers ? *m_trailers : kEmpty;
    }

    // Internal observability hook: called after each provider read with the
    // error (empty on success) and the chunk size. Installed only when a
    // ServerObserver is active.
    void set_read_callback(std::function<void(Error, std::size_t)> callback) { m_on_read = std::move(callback); }

    // Internal: replace the provider (e.g. after request decompression) while
    // preserving the observer callback and invalid/cancel state. The new
    // provider starts a new byte representation, so route-limit accounting
    // restarts at zero (a sticky exceeded state stays set).
    void replace_reader(Reader reader, std::shared_ptr<Headers> trailers = {}) {
        m_reader = std::move(reader);
        if (trailers) {
            m_trailers = std::move(trailers);
        }
        m_bytes_read = 0;
    }

    // Cumulative read limit for this request body. nullopt/0 disables the
    // extra limit; protocol-level limits still apply. Once exceeded, reads fail
    // with message_size (mapped by extractors to 413).
    void set_read_limit(std::optional<std::size_t> limit) noexcept {
        if (limit && *limit == 0) {
            limit.reset();
        }
        m_read_limit = limit;
    }
    [[nodiscard]] std::optional<std::size_t> read_limit() const noexcept { return m_read_limit; }

    // After a protocol takeover (Hijack) the request body is no longer
    // readable: further reads fail with the supplied error instead of racing
    // the raw stream. Go's net/http documents the same restriction.
    void invalidate(Error reason = make_error_code(std::errc::operation_not_permitted)) noexcept {
        m_reader = nullptr;
        m_invalid = true;
        m_invalid_error = reason;
    }

    // A Body without a provider reports end-of-body.
    [[nodiscard]] capy::task<Result<ReadResult>> read() {
        if (m_invalid) {
            co_return Result<ReadResult>{m_invalid_error, ReadResult{}};
        }
        if (m_limit_exceeded || (m_read_limit && m_bytes_read > *m_read_limit)) {
            m_limit_exceeded = true;
            co_return Result<ReadResult>{make_error_code(std::errc::message_size), ReadResult{}};
        }
        if (!m_reader) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        auto [ec, result] = co_await m_reader();
        if (!ec) {
            // Re-check the limit after the await: set_read_limit() may have
            // been called while the provider read was suspended.
            if (m_read_limit && (m_bytes_read > *m_read_limit || result.data.size() > (*m_read_limit - m_bytes_read))) {
                ec = make_error_code(std::errc::message_size);
                m_limit_exceeded = true;
                result = ReadResult{};
            } else {
                m_bytes_read += result.data.size();
            }
        }
        if (m_on_read) {
            try {
                m_on_read(ec, ec ? 0 : result.data.size());
            } catch (...) {
            }
        }
        co_return Result<ReadResult>{ec, std::move(result)};
    }

    // `max_bytes == 0` means no extra limit.
    [[nodiscard]] capy::task<Result<std::string>> read_all(std::size_t max_bytes = 0) {
        std::string out;
        bool first = true;
        for (;;) {
            auto [ec, result] = co_await read();
            if (ec)
                co_return Result<std::string>{ec, std::string{}};
            if (result.eof)
                co_return Result<std::string>{Error{}, std::move(out)};
            if (max_bytes != 0 && (out.size() > max_bytes || result.data.size() > max_bytes - out.size()))
                co_return Result<std::string>{make_error_code(std::errc::message_size), std::string{}};
            if (first) {
                out = std::move(result.data);
                first = false;
            } else {
                out.append(result.data);
            }
        }
    }

    // Stops future reads (returns operation_canceled) without invalidating the
    // response path. A pending provider read is woken by cancelling its
    // coroutine; this only records the terminal state.
    void cancel() noexcept {
        m_cancelled = true;
        m_invalid = true;
        m_invalid_error = make_error_code(std::errc::operation_canceled);
    }

    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(m_reader); }
    // True once this Body object's provider has been moved out, and stays
    // true if a replacement provider is installed afterwards: the connection
    // must still treat the original body pump as detached.
    [[nodiscard]] bool moved_out() const noexcept { return m_moved_out; }

  private:
    Reader m_reader;
    mutable std::shared_ptr<Headers> m_trailers;
    std::function<void(Error, std::size_t)> m_on_read;
    bool m_invalid = false;
    bool m_cancelled = false;
    bool m_moved_out = false;
    Error m_invalid_error;
    std::optional<std::size_t> m_read_limit;
    std::size_t m_bytes_read = 0;
    bool m_limit_exceeded = false;
};

} // namespace simple_http
