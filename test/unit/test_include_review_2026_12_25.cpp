// Regression tests for the 2026-12-25 include/ review fixes.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <simple_http/client/detail/h2_protocol.h>
#include <simple_http/core/async_types.h>
#include <simple_http/encoding/compression.h>
#include <simple_http/http/json.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/middleware/timeout.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace review_2026_12_25_types {

struct Pet {
    std::int64_t id{};
    std::string name;
};

} // namespace review_2026_12_25_types

using review_2026_12_25_types::Pet;

namespace {

capy::task<> write_json_task(Response &res, Error &ec) {
    ec = co_await async_write_json(res, Pet{1, "rex"});
    co_return;
}

} // namespace

TEST_CASE("h2 response body rules distinguish non-2xx CONNECT", "[h2][client][connect]") {
    CHECK(!detail::h2_response_has_body(Method::Connect, 200));
    CHECK(!detail::h2_response_has_body(Method::Connect, 204));
    CHECK(detail::h2_response_has_body(Method::Connect, 407));
    CHECK(detail::h2_response_has_body(Method::Connect, 403));
    CHECK(!detail::h2_response_has_body(Method::Head, 200));
    CHECK(!detail::h2_response_has_body(Method::Get, 304));
    CHECK(detail::h2_response_has_body(Method::Get, 200));
}

TEST_CASE("csrf: empty exempt_paths entry does not exempt unsafe methods", "[middleware][csrf]") {
    CsrfConfig cfg;
    cfg.exempt_paths = {""};
    auto req = make_request("/admin", Method::Post);
    auto sink = run_middleware(middleware::csrf(cfg), req,
                               [](Request &, Response &res) -> capy::task<> { co_await res.status(200).send("ok"); });
    CHECK(sink->last_status == 403);
}

TEST_CASE("timeout middleware cleans its timer when the chain throws", "[middleware][timeout]") {
    auto req = make_request("/boom");
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, false);
    const auto start = std::chrono::steady_clock::now();
    auto run_task_body_71 = [&]() -> capy::task<> {
        Next thrower = []() -> capy::task<> { throw std::runtime_error("boom"); };
        try {
            co_await middleware::timeout(std::chrono::seconds{30})(*req, res, std::move(thrower));
        } catch (const std::runtime_error &) {
        }
        co_return;
    };
    run_task(run_task_body_71());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < std::chrono::seconds{1});
}

TEST_CASE("compression flush reaches the inner etag sink", "[middleware][compression][etag]") {
    auto sink = std::make_shared<CaptureSink>();
    auto req = make_request("/s", Method::Get, {{"accept-encoding", "gzip"}});
    Response res(*sink, false);
    bool bytes_before_finish = false;
    auto run_task_body_88 = [&]() -> capy::task<> {
        auto terminal = [&]() -> capy::task<> {
            res.status(200).content_type("text/plain");
            // GCC 13 may evaluate expressions inside Catch2's builtin_constant_p
            // probe, so a co_await passed directly as the assertion expression can
            // run twice. Keep each awaited call in a local first.
            const auto begin_ec = co_await res.begin();
            REQUIRE(!begin_ec);
            const auto write_ec = co_await res.write("hello world");
            REQUIRE(!write_ec);
            const auto flush_ec = co_await res.flush();
            REQUIRE(!flush_ec);
            bytes_before_finish = !sink->chunks.empty();
            co_await res.finish();
        };
        Next after_etag = [&]() -> capy::task<> {
            CompressionConfig cfg;
            cfg.enabled = true;
            co_await middleware::compression(cfg)(*req, res, terminal);
        };
        co_await middleware::etag()(*req, res, after_etag);
    };
    run_task(run_task_body_88());
    CHECK(bytes_before_finish);
}

TEST_CASE("async_write_json preserves an existing Content-Type", "[json][response]") {
    auto sink = std::make_shared<CaptureSink>();
    auto req = make_request("/", Method::Get);
    Response res(*sink, false);
    res.content_type("application/json; charset=utf-8");
    Error ec{};
    auto task = [&]() -> capy::task<> { co_await write_json_task(res, ec); };
    run_task(task());
    CHECK(!ec);
    const auto values = sink->last_headers.get_all("content-type");
    REQUIRE(values.size() == 1);
    CHECK(values.front() == "application/json; charset=utf-8");
}
