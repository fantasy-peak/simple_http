#pragma once

// Rate limiting for the coroutine-native backend: a token bucket with a 429 +
// Retry-After response, the tower-http RateLimitLayer / golang.org/x/time/rate
// shape, in two forms.
//
//     // One bucket for the whole application:
//     router.use(simple_http::middleware::rate_limit(
//         simple_http::middleware::make_token_bucket(100, 200))); // 100 req/s
//
//     // Per-client buckets (default key = the request peer, which real_ip()
//     // rewrites when a trusted proxy forwarded the request):
//     router.use(simple_http::middleware::rate_limit(
//         std::make_shared<simple_http::middleware::RateLimiter>(10, 20)));
//
// A refused request is answered 429 (body "too many requests") with a plain
// Retry-After equal to the whole seconds until the bucket refills, and never
// reaches the rest of the chain.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "simple_http/core/async_types.h"
#include "simple_http/core/http_field.h"
#include "simple_http/core/http_status.h"
#include "simple_http/core/types.h" // StringHash / detail::unordered_find
#include "simple_http/request.h"
#include "simple_http/response.h"
#include "simple_http/router.h"

namespace simple_http {
namespace middleware {

// A token bucket, thread-safe. `rate` tokens are added per second up to a
// burst-sized capacity; try_acquire() consumes one token or fails when empty.
//
// A limiter may be shared by every connection (and worker), which is why the
// state sits behind a mutex even though request handling itself is
// single-threaded per connection.
class TokenBucket {
  public:
    // A non-positive/non-finite rate and a zero burst are configuration errors,
    // not "block every request": without this, seconds_until_token() divided by
    // zero and a burst of 0 could never admit anything while promising a finite
    // Retry-After. Fail at construction instead.
    TokenBucket(double rate, std::size_t burst)
        : m_rate(rate), m_burst(burst), m_tokens(static_cast<double>(burst)), m_last(std::chrono::steady_clock::now()) {
        if (!(rate > 0.0) || !std::isfinite(rate)) {
            throw std::invalid_argument("TokenBucket: rate must be positive and finite");
        }
        if (burst == 0) {
            throw std::invalid_argument("TokenBucket: burst must be positive");
        }
    }

    bool try_acquire() {
        std::lock_guard<std::mutex> lock(m_mutex);
        refill_locked();
        if (m_tokens >= 1.0) {
            m_tokens -= 1.0;
            return true;
        }
        return false;
    }

    // Whole seconds until at least one token is available (0 if one is).
    [[nodiscard]] std::int64_t seconds_until_token() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        refill_locked();
        if (m_tokens >= 1.0) {
            return 0;
        }
        const double seconds = std::ceil((1.0 - m_tokens) / m_rate);
        if (!std::isfinite(seconds) || seconds >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
            return std::numeric_limits<std::int64_t>::max();
        }
        return static_cast<std::int64_t>(seconds);
    }

  private:
    void refill_locked() const {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - m_last).count();
        m_tokens = std::min(static_cast<double>(m_burst), m_tokens + elapsed * m_rate);
        m_last = now;
    }

    mutable std::mutex m_mutex;
    double m_rate;
    std::size_t m_burst;
    mutable double m_tokens;
    mutable std::chrono::steady_clock::time_point m_last;
};

inline std::shared_ptr<TokenBucket> make_token_bucket(double rate, std::size_t burst) {
    return std::make_shared<TokenBucket>(rate, burst);
}

// A per-key limiter: an independent token bucket per key. The key space is
// bounded by max_keys; at the cap, idle buckets older than `idle_ttl` are
// reclaimed first, then the least-recently-used bucket is evicted. That keeps
// memory bounded without turning the cap into a permanent 429 for every client
// arriving after the first max_keys distinct keys.
class RateLimiter {
  public:
    // idle_ttl = 0 disables time-based reclamation (LRU eviction still applies
    // at the cap). A negative TTL, a non-positive/non-finite rate, a zero burst
    // or max_keys=0 are configuration errors.
    RateLimiter(double rate, std::size_t burst, std::size_t max_keys = 10000,
                std::chrono::milliseconds idle_ttl = std::chrono::minutes(10))
        : m_rate(rate), m_burst(burst), m_max_keys(max_keys), m_idle_ttl(idle_ttl) {
        if (!(rate > 0.0) || !std::isfinite(rate)) {
            throw std::invalid_argument("RateLimiter: rate must be positive and finite");
        }
        if (burst == 0) {
            throw std::invalid_argument("RateLimiter: burst must be positive");
        }
        if (max_keys == 0) {
            throw std::invalid_argument("RateLimiter: max_keys must be positive");
        }
        if (idle_ttl.count() < 0) {
            throw std::invalid_argument("RateLimiter: idle_ttl must not be negative");
        }
    }

    bool try_acquire(std::string_view key) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        auto it = simple_http::detail::unordered_find(m_buckets, key);
        if (it == m_buckets.end()) {
            make_room_locked(now);
            m_lru.emplace_front(key);
            auto lru_it = m_lru.begin();
            auto [inserted, ok] =
                m_buckets.emplace(*lru_it, Entry{std::make_shared<TokenBucket>(m_rate, m_burst), lru_it, now});
            (void)ok;
            it = inserted;
        } else {
            // Promote to most-recently-used; m_lru is ordered by recency and
            // therefore also by last_used, which is what the idle sweep relies
            // on.
            m_lru.splice(m_lru.begin(), m_lru, it->second.lru);
            it->second.last_used = now;
        }
        return it->second.bucket->try_acquire();
    }

    // How many keys currently hold a bucket. Read-only introspection for tests
    // and metrics; never grows past max_keys.
    [[nodiscard]] std::size_t bucket_count() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_buckets.size();
    }

    // Seconds until `key` would admit a request; 0 when it already would, or
    // when the key has no bucket yet. Read-only; a refused request uses it for
    // Retry-After.
    [[nodiscard]] std::int64_t seconds_until_token(std::string_view key) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = simple_http::detail::unordered_find(m_buckets, key);
        if (it == m_buckets.end()) {
            return 0;
        }
        return it->second.bucket->seconds_until_token();
    }

  private:
    struct Entry {
        std::shared_ptr<TokenBucket> bucket;
        std::list<std::string>::iterator lru;
        std::chrono::steady_clock::time_point last_used;
    };

    // Called with the mutex held, before inserting a new key.
    void make_room_locked(std::chrono::steady_clock::time_point now) {
        if (m_buckets.size() < m_max_keys) {
            return;
        }
        // m_lru is most-recent first, so expired entries - if any - are at the
        // back. Reclaim them before touching a live bucket.
        if (m_idle_ttl.count() > 0) {
            while (!m_lru.empty()) {
                auto it = m_buckets.find(m_lru.back());
                if (it == m_buckets.end()) {
                    m_lru.pop_back();
                    continue;
                }
                if (now - it->second.last_used < m_idle_ttl) {
                    break;
                }
                m_buckets.erase(it);
                m_lru.pop_back();
                if (m_buckets.size() < m_max_keys) {
                    return;
                }
            }
        }
        // Still full (every bucket is active, or TTL is disabled): evict the
        // least-recently-used one. A new client gets a fresh burst instead of a
        // permanent 429; the evicted client simply starts over on its next
        // request, the only bounded-memory policy that keeps the limiter usable
        // under key churn.
        if (!m_lru.empty()) {
            auto victim = m_buckets.find(m_lru.back());
            if (victim != m_buckets.end()) {
                m_buckets.erase(victim);
            }
            m_lru.pop_back();
        }
    }

    double m_rate;
    std::size_t m_burst;
    std::size_t m_max_keys;
    std::chrono::milliseconds m_idle_ttl;
    mutable std::mutex m_mutex;
    // Transparent hashing/equality so a lookup by string_view never has to
    // materialise a std::string key.
    std::unordered_map<std::string, Entry, StringHash, std::equal_to<>> m_buckets;
    std::list<std::string> m_lru; // front = most recently used
};

namespace detail {

// The default per-request key: the peer address. real_ip() writes the
// forwarded client back into Request::peer(), so a proxied address throttles
// together wherever it appears.
inline std::string request_key(const Request &req) {
    const std::string_view peer = req.peer_address();
    if (!peer.empty() && peer.front() == '[') {
        const auto close = peer.find(']');
        return close == std::string_view::npos ? std::string{peer} : std::string{peer.substr(1, close - 1)};
    }
    const auto colon = peer.rfind(':');
    if (colon != std::string_view::npos && peer.find(':') == colon) {
        return std::string{peer.substr(0, colon)};
    }
    return std::string{peer};
}

// The one rejection shape both forms share.
inline capy::task<void> reject(Response &res, std::int64_t retry_after) {
    res.header(std::string{field::retry_after}, std::to_string(retry_after));
    res.status(status::too_many_requests);
    res.content_type("text/plain; charset=utf-8");
    co_await res.send("too many requests");
}

} // namespace detail

// Global rate limit: shared `bucket`. Requests beyond the bucket's rate and
// burst are answered 429 with Retry-After and never reach the rest of the
// chain.
inline Middleware rate_limit(std::shared_ptr<TokenBucket> bucket) {
    return [bucket = std::move(bucket)](Request &, Response &res, Next next) -> capy::task<void> {
        if (bucket && !bucket->try_acquire()) {
            co_await detail::reject(res, bucket->seconds_until_token());
            co_return; // answered here
        }
        co_await next();
    };
}

// Per-key rate limit: `limiter` keeps one bucket per key; `key_from` picks the
// key (default: the peer address). Requests beyond a key's budget are answered
// 429 and never reach the rest of the chain.
inline Middleware rate_limit(std::shared_ptr<RateLimiter> limiter,
                             std::function<std::string(const Request &)> key_from = detail::request_key) {
    return [limiter = std::move(limiter), key_from = std::move(key_from)](Request &req, Response &res,
                                                                          Next next) -> capy::task<void> {
        if (limiter) {
            const std::string key = key_from(req);
            if (!limiter->try_acquire(key)) {
                // The per-key bucket knows when it refills, so the response
                // carries the same Retry-After as the shared-bucket limiter.
                co_await detail::reject(res, limiter->seconds_until_token(key));
                co_return;
            }
        }
        co_await next();
    };
}

} // namespace middleware
} // namespace simple_http
