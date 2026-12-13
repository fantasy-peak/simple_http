#pragma once

// Per-connection absolute-deadline timer. One coroutine owns a min-heap, so a
// connection with many streams needs one timer rather than one coroutine per
// stream. All methods run on the connection's executor.
//
// The owner must call stop() before dropping the last reference: run() holds a
// self-reference, so ~DeadlineQueue cannot stop a running coroutine.

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/timeout.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <queue>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simple_http/core/async_types.h"

namespace simple_http::detail {

class DeadlineQueue : public std::enable_shared_from_this<DeadlineQueue> {
  public:
    using Callback = std::function<void()>;

    explicit DeadlineQueue(corosio::io_context &context) : m_context(&context) {}

    DeadlineQueue(const DeadlineQueue &) = delete;
    DeadlineQueue &operator=(const DeadlineQueue &) = delete;
    DeadlineQueue(DeadlineQueue &&) = delete;
    DeadlineQueue &operator=(DeadlineQueue &&) = delete;

    ~DeadlineQueue() { stop(); }

    void start() {
        if (m_started) {
            return;
        }
        m_started = true;
        auto self = shared_from_this();
        capy::run_async(m_context->get_executor())(run(std::move(self)));
    }

    void stop() {
        m_stopped = true;
        m_wake.set();
    }

    // Returns an id usable with cancel(). [[nodiscard]]: dropping the handle
    // leaves a timer that can never be cancelled.
    [[nodiscard]] std::uint64_t schedule(std::chrono::steady_clock::time_point when, Callback fire) {
        const auto id = ++m_next;
        m_live.insert(id);
        m_heap.push(Entry{when, id, std::move(fire)});
        m_wake.set();
        return id;
    }

    // Cancelling an id that already fired (or was never scheduled) is a
    // no-op; otherwise the cancelled set would grow without bound on long
    // connections. A pending entry is also reclaimed immediately instead of
    // lingering in the heap until its original deadline.
    void cancel(std::uint64_t id) {
        if (id == 0 || m_live.erase(id) == 0) {
            return;
        }
        m_cancelled.insert(id);
        m_wake.set();
    }

    // Test seams: the live heap size and the number of cancelled ids that are
    // still waiting to be popped.
    [[nodiscard]] std::size_t pending() const noexcept { return m_heap.size(); }
    [[nodiscard]] std::size_t cancelled() const noexcept { return m_cancelled.size(); }

  private:
    struct Entry {
        std::chrono::steady_clock::time_point when;
        std::uint64_t id;
        Callback fire;
    };
    struct Later {
        bool operator()(const Entry &left, const Entry &right) const noexcept { return left.when > right.when; }
    };

    static capy::task<void> run(std::shared_ptr<DeadlineQueue> self) {
        while (!self->m_stopped) {
            while (!self->m_heap.empty() && self->m_cancelled.contains(self->m_heap.top().id)) {
                self->m_cancelled.erase(self->m_heap.top().id);
                self->m_heap.pop();
            }
            if (self->m_heap.empty()) {
                self->m_wake.clear();
                auto [ec] = co_await self->m_wake.wait();
                if (ec) {
                    break;
                }
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            if (self->m_heap.top().when > now) {
                self->m_wake.clear();
                auto [ec] = co_await corosio::timeout(self->m_wake.wait(), self->m_heap.top().when);
                if (ec && ec != capy::cond::timeout) {
                    break;
                }
                continue;
            }

            Entry due = self->m_heap.top();
            self->m_heap.pop();
            self->m_live.erase(due.id);
            if (self->m_cancelled.contains(due.id)) {
                self->m_cancelled.erase(due.id);
                continue;
            }
            if (due.fire) {
                due.fire();
            }
        }
    }

    corosio::io_context *m_context;
    std::priority_queue<Entry, std::vector<Entry>, Later> m_heap;
    std::unordered_set<std::uint64_t> m_live;
    std::unordered_set<std::uint64_t> m_cancelled;
    capy::async_event m_wake;
    std::uint64_t m_next = 0;
    bool m_started = false;
    bool m_stopped = false;
};

} // namespace simple_http::detail
