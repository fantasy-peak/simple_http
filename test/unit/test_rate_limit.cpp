// handler/rate_limit.h: token-bucket / per-key rate limiting (assertions preserved).

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <simple_http/middleware/rate_limit.h>

using namespace simple_http;

namespace {
TEST_CASE("rate limit: the token bucket admits burst then refills", "[rate_limit]") {
    // 0.01 tokens/s: effectively no refill during the test, so the third
    // acquisition can only fail on the exhausted burst.
    auto bucket = middleware::make_token_bucket(/*rate=*/0.01, /*burst=*/2);
    CHECK(bucket->try_acquire());
    CHECK(bucket->try_acquire());
    CHECK_FALSE(bucket->try_acquire()); // empty: over the burst

    // A fast bucket refills as time passes: 20/s fills at least one token in
    // 120 ms, so the acquisition succeeds again.
    auto refill = middleware::make_token_bucket(/*rate=*/20, /*burst=*/1);
    CHECK(refill->try_acquire());
    CHECK_FALSE(refill->try_acquire());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    CHECK(refill->try_acquire());
    CHECK_FALSE(refill->try_acquire()); // consumed again
}

TEST_CASE("rate limit: per-key limiter keeps independent buckets", "[rate_limit]") {
    // Burst 1 so the second acquisition of the same key must fail; a slow rate
    // keeps no refill from sneaking in between assertions.
    auto limiter = std::make_shared<middleware::RateLimiter>(0.01, 1);
    CHECK(limiter->try_acquire("alice"));
    CHECK_FALSE(limiter->try_acquire("alice"));
    CHECK(limiter->try_acquire("bob")); // a different key has its own bucket
}

TEST_CASE("rate limit: a hostile key space cannot grow the map past max_keys", "[rate_limit]") {
    // max_keys=4; 100 distinct keys must not create more than 4 buckets. The
    // old code inserted the key before checking the cap, so the map grew
    // without bound (the cap refused the request but kept the node).
    auto limiter = std::make_shared<middleware::RateLimiter>(/*rate=*/0.01, /*burst=*/1, /*max_keys=*/4);
    for (int i = 0; i < 100; ++i)
        (void)limiter->try_acquire("hostile-" + std::to_string(i));
    CHECK(limiter->bucket_count() <= 4);

    // At the cap a new key evicts the least-recently-used bucket instead of
    // being refused forever. This is what keeps a busy proxy from locking out
    // every client that arrives after the first max_keys distinct addresses.
    CHECK(limiter->try_acquire("a-brand-new-key"));
    CHECK(limiter->bucket_count() <= 4);
}

TEST_CASE("rate limit: idle buckets are reclaimed at the cap", "[rate_limit]") {
    // One key, 20 ms TTL: after it goes idle, a second key must be admitted
    // without evicting a *live* bucket.
    middleware::RateLimiter limiter(/*rate=*/0.01, /*burst=*/1, /*max_keys=*/1, std::chrono::milliseconds(20));
    CHECK(limiter.try_acquire("alice"));
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(limiter.try_acquire("bob"));
    CHECK(limiter.bucket_count() == 1);
}

TEST_CASE("rate limit: invalid token-bucket configuration is rejected", "[rate_limit]") {
    CHECK_THROWS_AS(middleware::TokenBucket(0.0, 1), std::invalid_argument);
    CHECK_THROWS_AS(middleware::TokenBucket(-1.0, 1), std::invalid_argument);
    CHECK_THROWS_AS(middleware::TokenBucket(std::nan(""), 1), std::invalid_argument);
    CHECK_THROWS_AS(middleware::TokenBucket(1.0, 0), std::invalid_argument);

    CHECK_THROWS_AS(middleware::RateLimiter(0.0, 1, 1), std::invalid_argument);
    CHECK_THROWS_AS(middleware::RateLimiter(1.0, 0, 1), std::invalid_argument);
    CHECK_THROWS_AS(middleware::RateLimiter(1.0, 1, 0), std::invalid_argument);
    CHECK_THROWS_AS(middleware::RateLimiter(1.0, 1, 1, std::chrono::milliseconds(-1)), std::invalid_argument);
}

} // namespace
