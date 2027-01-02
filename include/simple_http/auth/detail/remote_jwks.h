#pragma once

// Lazy remote JWKS cache with TTL/unknown-kid refresh and refresh cooldown.
// Internal to auth/; thread-safe across worker threads.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>

#include "simple_http/auth/detail/jwks_fetcher.h"
#include "simple_http/auth/detail/jwt_types.h"
#include "simple_http/auth/jwks.h"
#include "simple_http/core/async_types.h"

namespace simple_http {
namespace jwt_detail {

class RemoteJwks {
  public:
    RemoteJwks(std::string url, std::size_t max_bytes, std::chrono::seconds ttl, std::chrono::seconds min_interval,
               JwksFetcher fetcher)
        : m_url(std::move(url)), m_max_bytes(max_bytes), m_ttl(ttl), m_min_interval(min_interval),
          m_fetcher(std::move(fetcher)) {}

    [[nodiscard]] std::shared_ptr<const Jwks> snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_jwks;
    }

    // Must be awaited on `context`'s executor (Model A): the waiter event and
    // the fetcher both run there, so the event is touched on one executor.
    capy::task<Result<std::shared_ptr<const Jwks>>> ensure(corosio::io_context &context, std::int64_t now, bool force) {
        if (!m_fetcher) {
            co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
        }
        std::shared_ptr<const Jwks> cached;
        std::uint64_t wait_target = 0;
        bool start_fetch = false;
        std::shared_ptr<Waiter> waiter;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cached = m_jwks;
            const bool fresh =
                cached && m_last_success > 0 && now >= m_last_success && now - m_last_success < m_ttl.count();
            if (!force && fresh) {
                co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
            }
            if (m_active_refreshes > 0) {
                if (cached) {
                    if (!force) {
                        // A background refresh is already running; stale cached
                        // keys are good enough for a non-forced lookup.
                        co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
                    }
                    // An unknown kid forced a refresh while another refresh is
                    // in flight. Wait for that refresh instead of handing back
                    // the stale snapshot that is known not to contain the kid.
                    // The waiter's event is bound to the context executor this
                    // coroutine runs on; Reset posts the wake-up there instead
                    // of polling.
                    waiter = std::make_shared<Waiter>(context.get_executor());
                    wait_target = m_refresh_completions + 1;
                    m_waiters.push_back(waiter);
                } else {
                    // Cold start (no cache yet): let this request fetch
                    // concurrently, matching the reentrant-fetch contract.
                    start_fetch = true;
                }
            } else {
                const bool cooling =
                    m_last_attempt > 0 && now >= m_last_attempt && now - m_last_attempt < m_min_interval.count();
                if (cooling) {
                    // Rate-limit repeated failed refreshes; an in-flight refresh
                    // above is exempt so cold-start waiters still make progress.
                    if (cached) {
                        co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
                    }
                    co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
                }
                start_fetch = true;
            }
            if (start_fetch) {
                ++m_active_refreshes;
                m_last_attempt = now;
            }
        }
        if (waiter) {
            struct WaiterCleanup {
                RemoteJwks *self;
                std::shared_ptr<Waiter> waiter;
                ~WaiterCleanup() {
                    {
                        std::lock_guard<std::mutex> lock(waiter->mutex);
                        waiter->active = false;
                    }
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    const auto it = std::find(self->m_waiters.begin(), self->m_waiters.end(), waiter);
                    if (it != self->m_waiters.end()) {
                        self->m_waiters.erase(it);
                    }
                }
            } cleanup{this, waiter};
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_refresh_completions >= wait_target || m_active_refreshes == 0) {
                    if (m_jwks) {
                        co_return Result<std::shared_ptr<const Jwks>>{Error{}, m_jwks};
                    }
                    co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
                }
            }
            auto [wait_ec] = co_await waiter->ready.wait();
            if (wait_ec) {
                co_return Result<std::shared_ptr<const Jwks>>{wait_ec, nullptr};
            }
            // The event is only set by Reset after it advanced
            // m_refresh_completions and the refresh result was published.
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_jwks) {
                co_return Result<std::shared_ptr<const Jwks>>{Error{}, m_jwks};
            }
            co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
        }
        struct Reset {
            RemoteJwks *self;
            ~Reset() {
                std::vector<std::shared_ptr<Waiter>> waiters;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    --self->m_active_refreshes;
                    ++self->m_refresh_completions;
                    waiters.swap(self->m_waiters);
                }
                for (auto &item : waiters) {
                    if (!item) {
                        continue;
                    }
                    std::lock_guard<std::mutex> lock(item->mutex);
                    if (!item->active) {
                        continue;
                    }
                    capy::run_async(item->executor)(notify_waiter(item));
                }
            }
        } reset{this};

        auto [ec, body] = co_await m_fetcher(context, m_url, m_max_bytes);
        if (!ec) {
            if (auto parsed = Jwks::parse(body)) {
                auto next = std::make_shared<Jwks>(std::move(*parsed));
                std::lock_guard<std::mutex> lock(m_mutex);
                m_jwks = next;
                m_last_success = now;
            }
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_jwks) {
            co_return Result<std::shared_ptr<const Jwks>>{Error{}, m_jwks};
        }
        co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
    }

  private:
    // One waiting caller's wake-up event. Events are owner-executor only
    // (Model A); ensure runs on the same `context` executor that reset posts
    // the wake-up to.
    struct Waiter {
        explicit Waiter(corosio::io_context::executor_type executor_arg) : executor(std::move(executor_arg)) {}

        std::mutex mutex;
        corosio::io_context::executor_type executor;
        capy::async_event ready;
        bool active{true};
    };

    static capy::task<void> notify_waiter(std::shared_ptr<Waiter> waiter) {
        waiter->ready.set();
        co_return;
    }

    std::string m_url;
    std::size_t m_max_bytes{0};
    std::chrono::seconds m_ttl{300};
    std::chrono::seconds m_min_interval{30};
    JwksFetcher m_fetcher;
    mutable std::mutex m_mutex;
    std::shared_ptr<const Jwks> m_jwks;
    std::int64_t m_last_success{0};
    std::int64_t m_last_attempt{0};
    std::size_t m_active_refreshes{0};
    std::uint64_t m_refresh_completions{0};
    std::vector<std::shared_ptr<Waiter>> m_waiters;
};

// Ensures the header JSON is escaped as a JSON string in the payload builder.

} // namespace jwt_detail
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE
