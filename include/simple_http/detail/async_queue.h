#pragma once

// Single-threaded bounded byte queue used for pushed request bodies (HTTP/2).
// Producers use try_push (never block the connection read loop); consumers
// await pop. `on_space` lets the producer refill from its paused-frame list.

#include <boost/capy/ex/async_event.hpp>
#include <boost/corosio/timeout.hpp>

#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/detail/deadline.h"
#include "simple_http/http/body.h"

namespace simple_http {

class ByteQueue {
  public:
    explicit ByteQueue(std::size_t capacity) : m_capacity(capacity) {}

    ByteQueue(const ByteQueue &) = delete;
    ByteQueue &operator=(const ByteQueue &) = delete;
    ByteQueue(ByteQueue &&) = delete;
    ByteQueue &operator=(ByteQueue &&) = delete;

    [[nodiscard]] bool try_push(std::string data) {
        if (m_closed || m_items.size() >= m_capacity) {
            return false;
        }
        m_items.push_back(std::move(data));
        m_ready.set();
        return true;
    }

    void finish() {
        m_closed = true;
        m_ready.set();
    }

    void fail(Error error) {
        if (!m_error.has_value()) {
            m_error = error;
        }
        m_closed = true;
        m_ready.set();
    }

    // Drop buffered bytes without reporting them as consumed. Used when the
    // stream is reset and their flow-control credit was already returned.
    void clear() noexcept { m_items.clear(); }

    [[nodiscard]] bool has_space() const noexcept { return !m_closed && m_items.size() < m_capacity; }

    void set_on_consumed(std::function<void(std::size_t)> callback) { m_on_consumed = std::move(callback); }
    void set_on_space(std::function<void()> callback) { m_on_space = std::move(callback); }

    // Go's HTTP/2 ReadTimeout: once the absolute deadline passes, the body is
    // closed and every read fails, even if bytes are buffered. A future
    // deadline (or nullopt) replaces the previous one and re-enables reads,
    // matching ResponseController.SetReadDeadline.
    void set_read_deadline(detail::Deadline deadline) {
        m_deadline = deadline;
        m_deadline_expired = detail::expired(deadline);
        m_ready.set();
    }

    [[nodiscard]] capy::task<Result<ReadResult>> pop() {
        for (;;) {
            if (m_deadline_expired || detail::expired(m_deadline)) {
                m_deadline_expired = true;
                co_return Result<ReadResult>{make_error_code(std::errc::timed_out), {}};
            }
            if (!m_items.empty()) {
                std::string data = std::move(m_items.front());
                m_items.pop_front();
                if (m_on_consumed) {
                    m_on_consumed(data.size());
                }
                if (m_on_space) {
                    m_on_space();
                }
                co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(data))};
            }
            if (m_error.has_value()) {
                co_return Result<ReadResult>{*m_error, {}};
            }
            if (m_closed) {
                co_return Result<ReadResult>{Error{}, ReadResult::end()};
            }
            m_ready.clear();
            if (m_deadline.has_value()) {
                if (detail::expired(m_deadline)) {
                    m_deadline_expired = true;
                    co_return Result<ReadResult>{make_error_code(std::errc::timed_out), {}};
                }
                auto [ec] = co_await corosio::timeout(m_ready.wait(), *m_deadline);
                if (ec == capy::cond::timeout) {
                    m_deadline_expired = true;
                    co_return Result<ReadResult>{make_error_code(std::errc::timed_out), {}};
                }
                if (ec) {
                    co_return Result<ReadResult>{ec, {}};
                }
            } else {
                auto [ec] = co_await m_ready.wait();
                if (ec) {
                    co_return Result<ReadResult>{ec, {}};
                }
            }
        }
    }

  private:
    std::deque<std::string> m_items;
    std::size_t m_capacity;
    std::optional<Error> m_error;
    bool m_closed = false;
    detail::Deadline m_deadline;
    bool m_deadline_expired = false;
    capy::async_event m_ready;
    std::function<void(std::size_t)> m_on_consumed;
    std::function<void()> m_on_space;
};

} // namespace simple_http
