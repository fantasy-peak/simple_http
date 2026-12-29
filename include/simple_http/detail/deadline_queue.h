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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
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
        const bool was_empty = m_heap.empty();
        const auto index = m_heap.size();
        m_heap.push_back(Entry{when, id, std::move(fire)});
        m_index.emplace(id, index);
        sift_up(index);
        // Only a new earliest deadline changes when run() should wake; waking
        // for later timers would cancel and restart the pending timeout.
        if (was_empty || m_heap.front().id == id) {
            m_wake.set();
        }
        return id;
    }

    // Cancelling an id that already fired (or was never scheduled) is a
    // no-op. Removing the heap entry in place keeps long connections with many
    // short-lived streams bounded, even when the cancelled entry is not the
    // current minimum.
    void cancel(std::uint64_t id) {
        if (id == 0) {
            return;
        }
        const auto it = m_index.find(id);
        if (it == m_index.end()) {
            return;
        }
        const bool was_front = it->second == 0;
        erase_at(it->second);
        // Cancelling a non-minimum entry leaves run()'s wake target unchanged.
        if (was_front) {
            m_wake.set();
        }
    }

    // Test seams: the live heap size and the number of cancelled ids that are
    // still waiting to be popped.
    [[nodiscard]] std::size_t pending() const noexcept { return m_heap.size(); }
    [[nodiscard]] std::size_t cancelled() const noexcept { return 0; }

  private:
    struct Entry {
        std::chrono::steady_clock::time_point when;
        std::uint64_t id;
        Callback fire;
    };

    static bool earlier(const Entry &left, const Entry &right) noexcept {
        return left.when != right.when ? left.when < right.when : left.id < right.id;
    }

    void swap_entries(std::size_t a, std::size_t b) noexcept {
        std::swap(m_heap[a], m_heap[b]);
        m_index[m_heap[a].id] = a;
        m_index[m_heap[b].id] = b;
    }

    void sift_up(std::size_t index) noexcept {
        while (index > 0) {
            const std::size_t parent = (index - 1) / 2;
            if (!earlier(m_heap[index], m_heap[parent])) {
                break;
            }
            swap_entries(index, parent);
            index = parent;
        }
    }

    void sift_down(std::size_t index) noexcept {
        const std::size_t size = m_heap.size();
        for (;;) {
            const std::size_t left = index * 2 + 1;
            if (left >= size) {
                break;
            }
            std::size_t best = left;
            const std::size_t right = left + 1;
            if (right < size && earlier(m_heap[right], m_heap[left])) {
                best = right;
            }
            if (!earlier(m_heap[best], m_heap[index])) {
                break;
            }
            swap_entries(index, best);
            index = best;
        }
    }

    void erase_at(std::size_t index) {
        m_index.erase(m_heap[index].id);
        if (index + 1 != m_heap.size()) {
            m_heap[index] = std::move(m_heap.back());
            m_index[m_heap[index].id] = index;
        }
        m_heap.pop_back();
        if (index < m_heap.size()) {
            if (index > 0 && earlier(m_heap[index], m_heap[(index - 1) / 2])) {
                sift_up(index);
            } else {
                sift_down(index);
            }
        }
    }

    Entry pop_top() {
        Entry due = std::move(m_heap.front());
        erase_at(0);
        return due;
    }

    static capy::task<void> run(std::shared_ptr<DeadlineQueue> self) {
        while (!self->m_stopped) {
            if (self->m_heap.empty()) {
                self->m_wake.clear();
                auto [ec] = co_await self->m_wake.wait();
                if (ec) {
                    break;
                }
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            if (self->m_heap.front().when > now) {
                self->m_wake.clear();
                auto [ec] = co_await corosio::timeout(self->m_wake.wait(), self->m_heap.front().when);
                if (ec && ec != capy::cond::timeout) {
                    break;
                }
                continue;
            }

            Entry due = self->pop_top();
            if (due.fire) {
                try {
                    due.fire();
                } catch (...) {
                }
            }
        }
    }

    corosio::io_context *m_context;
    std::vector<Entry> m_heap;
    std::unordered_map<std::uint64_t, std::size_t> m_index;
    capy::async_event m_wake;
    std::uint64_t m_next = 0;
    bool m_started = false;
    bool m_stopped = false;
};

} // namespace simple_http::detail
