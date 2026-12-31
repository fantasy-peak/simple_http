#pragma once

// Lazy remote JWKS cache with TTL/unknown-kid refresh and refresh cooldown.
// Internal to auth/; thread-safe across worker threads.

#include "simple_http/core/glaze_support.h"

#if SIMPLE_HTTP_HAS_GLAZE

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "simple_http/auth/detail/jwks_fetcher.h"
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

    capy::task<Result<std::shared_ptr<const Jwks>>> ensure(corosio::io_context &context, std::int64_t now, bool force) {
        if (!m_fetcher) {
            co_return Result<std::shared_ptr<const Jwks>>{make_error_code(JwtErrc::key_unavailable), nullptr};
        }
        std::shared_ptr<const Jwks> cached;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cached = m_jwks;
            const bool fresh =
                cached && m_last_success > 0 && now >= m_last_success && now - m_last_success < m_ttl.count();
            if (!force && fresh) {
                co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
            }
            if (m_active_refreshes > 0) {
                // A background refresh is already running. Serve cached keys
                // when available; on a cold start (no cache yet) let this
                // request fetch concurrently instead of rejecting a valid token
                // with 401 or blocking the event-loop thread.
                if (cached) {
                    co_return Result<std::shared_ptr<const Jwks>>{Error{}, std::move(cached)};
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
            }
            ++m_active_refreshes;
            m_last_attempt = now;
        }
        struct Reset {
            RemoteJwks *self;
            ~Reset() {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                --self->m_active_refreshes;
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
};

// Ensures the header JSON is escaped as a JSON string in the payload builder.

} // namespace jwt_detail
} // namespace simple_http

#endif // SIMPLE_HTTP_HAS_GLAZE
