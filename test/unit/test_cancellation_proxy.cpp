// Downstream cancellation in the streaming reverse proxy must propagate to
// the upstream exchange/stream (Go ReverseProxy request-context semantics).

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <system_error>
#include <thread>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/client.h>
#include <simple_http/core/cancel.h>
#include <simple_http/middleware/timeout.h>
#include <simple_http/proxy/http.h>
#include <simple_http/server/server.h>

using namespace simple_http;
using namespace std::chrono_literals;

TEST_CASE("proxy: downstream H2 stream cancel cancels the upstream H2 request", "[cancel][proxy][h2]") {
    ServerConfig upstream_config;
    upstream_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    upstream_config.h2_only = true;
    upstream_config.worker_threads = 1;
    upstream_config.shutdown_grace = 200ms;

    Server upstream{std::move(upstream_config)};
    std::atomic<bool> upstream_started{false};
    std::atomic<bool> upstream_cancelled{false};
    std::atomic<CancelReason> upstream_reason{CancelReason::None};
    upstream.router().get("/slow", [&](Request &req, Response &) -> capy::task<void> {
        upstream_started.store(true);
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!req.cancelled() && std::chrono::steady_clock::now() < deadline) {
            (void)co_await corosio::delay(5ms);
        }
        upstream_reason.store(req.cancel_reason());
        upstream_cancelled.store(req.cancelled());
    });
    REQUIRE(upstream.start() == Error{});

    proxy::ProxyConfig proxy_config;
    proxy_config.target.host = "127.0.0.1";
    proxy_config.target.port = upstream.port();
    proxy_config.target.scheme = "http";
    proxy_config.target.version = HttpVersionPolicy::Http2;
    proxy::HttpReverseProxy proxy{proxy_config};

    ServerConfig frontend_config;
    frontend_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    frontend_config.h2_only = true;
    frontend_config.worker_threads = 1;
    frontend_config.shutdown_grace = 200ms;
    Server frontend{std::move(frontend_config)};
    frontend.router().fallback(proxy.handler());
    REQUIRE(frontend.start() == Error{});

    corosio::io_context ioc{1};
    Client client{ioc};
    Error open_ec{};
    bool returned = false;
    bool cancelled_ok = false;

    const std::string url = "http://127.0.0.1:" + std::to_string(frontend.port()) + "/slow";
    auto task = [&]() -> capy::task<void> {
        StreamOptions options;
        options.method = Method::Get;
        options.request_has_body = false;
        options.version = HttpVersionPolicy::Http2;
        auto [ec, stream] = co_await client.open_stream(url, std::move(options));
        open_ec = ec;
        if (ec || !stream) {
            returned = true;
            client.shutdown();
            co_return;
        }
        for (int i = 0; i < 2000 && !upstream_started.load(); ++i) {
            (void)co_await corosio::delay(1ms);
        }
        stream->cancel();
        cancelled_ok = true;
        returned = true;
        client.shutdown(); // close the persistent H2 session so ioc.run() can drain
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        if (!returned) {
            client.shutdown();
            ioc.stop();
        }
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    for (int i = 0; i < 2000 && !upstream_cancelled.load(); ++i) {
        std::this_thread::sleep_for(1ms);
    }

    proxy.shutdown();
    frontend.stop();
    upstream.stop();

    CHECK(returned);
    CHECK(open_ec == Error{});
    CHECK(cancelled_ok);
    CHECK(upstream_started.load());
    CHECK(upstream_cancelled.load());
    CHECK(upstream_reason.load() == CancelReason::PeerReset);
}

TEST_CASE("proxy: timeout middleware cancels the upstream request", "[cancel][proxy][timeout]") {
    ServerConfig upstream_config;
    upstream_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    upstream_config.h2_only = true;
    upstream_config.worker_threads = 1;
    upstream_config.shutdown_grace = 200ms;

    Server upstream{std::move(upstream_config)};
    std::atomic<bool> upstream_started{false};
    std::atomic<bool> upstream_cancelled{false};
    std::atomic<CancelReason> upstream_reason{CancelReason::None};
    upstream.router().get("/slow", [&](Request &req, Response &) -> capy::task<void> {
        upstream_started.store(true);
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!req.cancelled() && std::chrono::steady_clock::now() < deadline) {
            (void)co_await corosio::delay(5ms);
        }
        upstream_reason.store(req.cancel_reason());
        upstream_cancelled.store(req.cancelled());
    });
    REQUIRE(upstream.start() == Error{});

    proxy::ProxyConfig proxy_config;
    proxy_config.target.host = "127.0.0.1";
    proxy_config.target.port = upstream.port();
    proxy_config.target.scheme = "http";
    proxy_config.target.version = HttpVersionPolicy::Http2;
    proxy::HttpReverseProxy proxy{proxy_config};

    ServerConfig frontend_config;
    frontend_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    frontend_config.worker_threads = 1;
    frontend_config.shutdown_grace = 200ms;
    Server frontend{std::move(frontend_config)};
    frontend.router().use(middleware::timeout(std::chrono::milliseconds{200}));
    frontend.router().fallback(proxy.handler());
    REQUIRE(frontend.start() == Error{});

    corosio::io_context ioc{1};
    Client client{ioc};
    Error result_ec{};
    int response_status = 0;
    bool returned = false;

    const std::string url = "http://127.0.0.1:" + std::to_string(frontend.port()) + "/slow";
    auto task = [&]() -> capy::task<void> {
        auto [ec, response] = co_await client.get(url).send();
        result_ec = ec;
        response_status = response.status;
        returned = true;
        client.shutdown();
    };
    auto watchdog = [&]() -> capy::task<void> {
        (void)co_await corosio::delay(3000ms);
        if (!returned) {
            client.shutdown();
            ioc.stop();
        }
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    for (int i = 0; i < 2000 && !upstream_cancelled.load(); ++i) {
        std::this_thread::sleep_for(1ms);
    }

    proxy.shutdown();
    frontend.stop();
    upstream.stop();

    CHECK(returned);
    CHECK(result_ec == Error{});
    CHECK(response_status == status::gateway_timeout);
    CHECK(upstream_started.load());
    CHECK(upstream_cancelled.load());
    CHECK(upstream_reason.load() == CancelReason::PeerReset);
}
