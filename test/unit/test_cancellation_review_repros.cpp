// Focused reproductions for cancellation review findings. Each case fails on
// the pre-fix implementation and passes once the documented contract holds.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/client.h>
#include <simple_http/core/cancel.h>
#include <simple_http/core/observer.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/middleware/timeout.h>
#include <simple_http/proxy/http.h>
#include <simple_http/server/server.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace std::chrono_literals;

namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

std::string h2_request_block(std::string_view method, std::string_view path) {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "example.com");
    return block;
}

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
ServerConfig make_h3_server_config() {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = 100ms;
    config.quic.enable = true;
    config.quic.port = 0;
    config.quic.tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    config.quic.tls.private_key_file = "test/tls_certificates/server_key.pem";
    return config;
}

ClientConfig make_h3_client_config() {
    ClientConfig config;
    config.default_version = HttpVersionPolicy::Http3;
    config.verify_peer = false;
    return config;
}

template <typename Predicate> void wait_for(Predicate &&predicate, std::chrono::milliseconds limit = 2000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
}
#endif

} // namespace

TEST_CASE("repro: h2 set_write_deadline cancels the active request as WriteTimeout",
          "[review][cancel][h2][write-timeout]") {
    review_test::ScriptedStream stream;
    stream.hold_reads->store(true);
    auto hold_reads = stream.hold_reads;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += review_test::h2_frame(4, 0, 0, {}); // SETTINGS
    stream.in += review_test::h2_frame(1, 0x5, 1, h2_request_block("GET", "/x"));

    Router router;
    Error send_ec{};
    CancelReason reason{CancelReason::None};
    bool cancelled = false;
    bool done = false;
    router.get("/x", [&](Request &req, Response &res) -> capy::task<void> {
        (void)res.set_write_deadline(std::chrono::steady_clock::now() - 1ms);
        res.status(200).content_type("text/plain");
        send_ec = co_await res.send("ok");
        reason = req.cancel_reason();
        cancelled = req.cancelled();
        done = true;
    });

    corosio::io_context context{1};
    H2Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;

    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    auto watchdog = [&]() -> capy::task<> {
        for (int i = 0; i < 500 && !done; ++i) {
            (void)co_await corosio::delay(1ms);
        }
        // Unblock the session read loop so its coroutine frames finish before
        // the context is stopped (LeakSanitizer would otherwise see them as
        // abandoned when the test exits).
        hold_reads->store(false);
        (void)co_await corosio::delay(20ms);
        context.stop();
    };
    capy::run_async(context.get_executor())(session());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(send_ec == make_error_code(std::errc::timed_out));
    CHECK(cancelled);
    CHECK(reason == CancelReason::WriteTimeout);
}

TEST_CASE("repro: client send deadline is not dropped when remaining time rounds to zero",
          "[review][cancel][client][deadline]") {
    corosio::io_context context{1};
    Client client{context};
    Error result{};
    bool done = false;

    RequestOptions options;
    // is_http_token() scans the token before the remaining budget is computed.
    // A long valid token makes the deadline expire in between; ceil() then
    // yields <= 0 and the pre-fix `if (request_budget > 0)` skips the timeout.
    options.method_token.assign(32u * 1024u * 1024u, 'a');
    options.deadline = std::chrono::steady_clock::now() + 2ms;

    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.send(Method::Get, "not-a-url", Headers{}, "", std::move(options));
        (void)response;
        result = ec;
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(2000ms);
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    REQUIRE(done);
    CHECK(result == make_error_code(std::errc::timed_out));
}

TEST_CASE("repro: timeout middleware cancels its child token at expiry, before the handler unwinds",
          "[review][cancel][middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(20ms));
    bool canceled_at_resume = false;
    CancelReason reason_at_resume{CancelReason::None};
    bool resumed_with_error = false;
    bool handler_done = false;
    router.get("/slow", [&](Request &req, Response &) -> capy::task<void> {
        const auto [ec] = co_await corosio::delay(500ms);
        if (ec) {
            resumed_with_error = true;
            canceled_at_resume = req.cancelled();
            reason_at_resume = req.cancel_reason();
        }
        handler_done = true;
    });

    auto request = review_test::make_request("/slow", Method::Get);
    auto writer = review_test::dispatch(router, request);

    CHECK(writer->status == status::gateway_timeout);
    CHECK(handler_done);
    CHECK(resumed_with_error);
    CHECK(canceled_at_resume);
    CHECK(reason_at_resume == CancelReason::RequestTimeout);
}

TEST_CASE("repro: h2 parked stream read canceled by token reports operation_canceled",
          "[review][cancel][client][stream][h2]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    config.worker_threads = 1;
    config.shutdown_grace = 50ms;
    Server server{std::move(config)};
    server.router().get("/hold", [](Request &req, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.begin();
        for (int i = 0; i < 200 && !req.cancelled(); ++i) {
            (void)co_await corosio::delay(10ms);
        }
    });
    REQUIRE(server.start() == Error{});

    corosio::io_context ioc{1};
    Client client{ioc};
    CancelToken token = CancelToken::root();
    Error open_ec{};
    Error head_ec{};
    Error read_ec{};
    bool read_done = false;

    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/hold";
    auto task = [&]() -> capy::task<> {
        StreamOptions options;
        options.method = Method::Get;
        options.request_has_body = false;
        options.version = HttpVersionPolicy::Http2;
        options.cancel_token = token;
        auto [ec, stream] = co_await client.open_stream(url, std::move(options));
        open_ec = ec;
        if (ec || !stream) {
            client.shutdown();
            co_return;
        }
        std::shared_ptr<ClientStream> shared(std::move(stream));
        head_ec = co_await shared->read_head();
        auto reader = [&]() -> capy::task<> {
            auto [rec, chunk] = co_await shared->read();
            (void)chunk;
            read_ec = rec;
            read_done = true;
        };
        capy::run_async(ioc.get_executor())(reader());
        (void)co_await corosio::delay(30ms); // let read() park on the body
        token.cancel(CancelReason::ClientShutdown);
        for (int i = 0; i < 300 && !read_done; ++i) {
            (void)co_await corosio::delay(1ms);
        }
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    server.stop();
    CHECK(open_ec == Error{});
    CHECK(head_ec == Error{});
    CHECK(read_done);
    CHECK(read_ec == make_error_code(std::errc::operation_canceled));
}

TEST_CASE("repro: client stream cancel records cancelled and its cause on the observation",
          "[review][cancel][client][stream][observer]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = 50ms;
    Server server{std::move(config)};
    server.router().get("/stream", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.begin();
        co_await res.write("chunk");
        (void)co_await corosio::delay(1000ms);
    });
    REQUIRE(server.start() == Error{});

    struct CaptureObserver final : ClientObserver {
        std::atomic<bool> finished{false};
        std::atomic<bool> cancelled{false};
        std::atomic<CancelReason> reason{CancelReason::None};
        void on_exchange_finish(const ClientExchangeInfo &, const ClientExchangeResult &result) override {
            cancelled.store(result.cancelled);
            reason.store(result.cancel_reason);
            finished.store(true);
        }
    };
    auto observer = std::make_shared<CaptureObserver>();

    corosio::io_context ioc{1};
    ClientConfig client_config;
    client_config.observer = observer;
    Client client{ioc, std::move(client_config)};
    CancelToken token = CancelToken::root();
    Error open_ec{};
    Error read_ec{};

    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/stream";
    auto task = [&]() -> capy::task<> {
        StreamOptions options;
        options.method = Method::Get;
        options.request_has_body = false;
        options.cancel_token = token;
        auto [ec, stream] = co_await client.open_stream(url, std::move(options));
        open_ec = ec;
        if (ec || !stream) {
            client.shutdown();
            co_return;
        }
        (void)co_await stream->read_head();
        token.cancel(CancelReason::ClientShutdown);
        for (int i = 0; i < 100 && !stream->finished(); ++i) {
            (void)co_await corosio::delay(1ms);
        }
        auto [rec, chunk] = co_await stream->read();
        (void)chunk;
        read_ec = rec;
        for (int i = 0; i < 200 && !observer->finished.load(); ++i) {
            (void)co_await corosio::delay(1ms);
        }
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    server.stop();
    CHECK(open_ec == Error{});
    CHECK(read_ec == make_error_code(std::errc::operation_canceled));
    REQUIRE(observer->finished.load());
    CHECK(observer->cancelled.load());
    CHECK(observer->reason.load() == CancelReason::ClientShutdown);
}

TEST_CASE("repro: reverse proxy does not write 502 after downstream token cancellation",
          "[review][cancel][proxy][timeout]") {
    ServerConfig upstream_config;
    upstream_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    upstream_config.worker_threads = 1;
    upstream_config.shutdown_grace = 50ms;
    Server upstream{std::move(upstream_config)};
    std::atomic<bool> upstream_started{false};
    upstream.router().get("/slow", [&](Request &, Response &res) -> capy::task<void> {
        upstream_started.store(true);
        (void)co_await corosio::delay(1000ms);
        res.status(200).content_type("text/plain");
        (void)co_await res.send("late");
    });
    REQUIRE(upstream.start() == Error{});

    proxy::ProxyConfig proxy_config;
    proxy_config.target.host = "127.0.0.1";
    proxy_config.target.port = upstream.port();
    proxy_config.target.scheme = "http";
    proxy::HttpReverseProxy proxy{proxy_config};

    ServerConfig frontend_config;
    frontend_config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    frontend_config.worker_threads = 1;
    frontend_config.shutdown_grace = 50ms;
    Server frontend{std::move(frontend_config)};
    frontend.router().use([](Request &req, Response &res, Next next) -> capy::task<void> {
        const CancelToken previous = req.cancel_token();
        CancelToken child = previous.valid() ? previous.child() : CancelToken::root();
        req.set_cancel_token(child);
        auto finished = std::make_shared<bool>(false);
        auto *context = req.io_context();
        auto timer_task = [child, finished]() -> capy::task<> {
            (void)co_await corosio::delay(100ms);
            if (!*finished) {
                child.cancel(CancelReason::RequestTimeout);
            }
        };
        capy::run_async(context->get_executor())(timer_task());
        co_await next();
        *finished = true;
        req.set_cancel_token(previous);
        if (!res.started()) {
            res.status(status::gateway_timeout);
            res.content_type("text/plain");
            co_await res.send("Gateway Timeout");
        }
    });
    frontend.router().fallback(proxy.handler());
    REQUIRE(frontend.start() == Error{});

    corosio::io_context ioc{1};
    Client client{ioc};
    Error result_ec{};
    int response_status = 0;
    bool returned = false;
    const std::string url = "http://127.0.0.1:" + std::to_string(frontend.port()) + "/slow";
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(url).send();
        result_ec = ec;
        response_status = response.status;
        returned = true;
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    proxy.shutdown();
    frontend.stop();
    upstream.stop();

    CHECK(upstream_started.load());
    CHECK(returned);
    CHECK(result_ec == Error{});
    CHECK(response_status == status::gateway_timeout);
}

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
TEST_CASE("repro: h3 set_write_deadline cancels the active request as WriteTimeout",
          "[review][cancel][h3][write-timeout]") {
    Server server{make_h3_server_config()};
    std::atomic<CancelReason> reason{CancelReason::None};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
    server.router().get("/write-deadline", [&](Request &req, Response &res) -> capy::task<void> {
        (void)res.set_write_deadline(std::chrono::steady_clock::now() - 1ms);
        res.status(200).content_type("text/plain");
        (void)co_await res.send("ok");
        reason.store(req.cancel_reason());
        cancelled.store(req.cancelled());
        done.store(true);
    });
    REQUIRE(server.start() == Error{});
    const auto port = server.quic_port();
    REQUIRE(port != 0);

    corosio::io_context ioc{1};
    Client client{ioc, make_h3_client_config()};
    bool returned = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] =
            co_await client.get("https://127.0.0.1:" + std::to_string(port) + "/write-deadline").send();
        (void)ec;
        (void)response;
        returned = true;
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    wait_for([&] { return done.load(); });
    server.stop();
    CHECK(returned);
    CHECK(done.load());
    CHECK(cancelled.load());
    CHECK(reason.load() == CancelReason::WriteTimeout);
}

TEST_CASE("repro: h3 handler exception after response start is not classified as PeerReset",
          "[review][cancel][h3][observer]") {
    struct RecordingObserver final : ServerObserver {
        std::atomic<bool> finished{false};
        std::atomic<bool> cancelled{false};
        std::atomic<CancelReason> reason{CancelReason::None};
        void on_server_finish(const ServerExchangeInfo &info, const ServerExchangeResult &result) override {
            if (info.path == "/throw") {
                cancelled.store(result.cancelled);
                reason.store(result.cancel_reason);
                finished.store(true);
            }
        }
    };
    auto observer = std::make_shared<RecordingObserver>();
    auto config = make_h3_server_config();
    config.observer = observer;
    Server server{std::move(config)};
    server.router().get("/throw", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.begin();
        throw std::runtime_error("boom");
    });
    REQUIRE(server.start() == Error{});
    const auto port = server.quic_port();
    REQUIRE(port != 0);

    corosio::io_context ioc{1};
    Client client{ioc, make_h3_client_config()};
    bool returned = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("https://127.0.0.1:" + std::to_string(port) + "/throw").send();
        (void)ec;
        (void)response;
        returned = true;
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    wait_for([&] { return observer->finished.load(); });
    server.stop();
    CHECK(returned);
    REQUIRE(observer->finished.load());
    CHECK_FALSE(observer->cancelled.load());
    CHECK(observer->reason.load() == CancelReason::None);
}

TEST_CASE("repro: h3 normal stream close does not cancel a still-running handler",
          "[review][cancel][h3][stream-close]") {
    Server server{make_h3_server_config()};
    std::atomic<bool> handler_done{false};
    std::atomic<bool> was_cancelled{false};
    std::atomic<CancelReason> reason{CancelReason::None};
    server.router().get("/after", [&](Request &req, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        (void)co_await res.send("ok");
        (void)co_await corosio::delay(400ms);
        was_cancelled.store(req.cancelled());
        reason.store(req.cancel_reason());
        handler_done.store(true);
    });
    REQUIRE(server.start() == Error{});
    const auto port = server.quic_port();
    REQUIRE(port != 0);

    corosio::io_context ioc{1};
    Client client{ioc, make_h3_client_config()};
    Error result_ec{};
    bool returned = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("https://127.0.0.1:" + std::to_string(port) + "/after").send();
        result_ec = ec;
        // Keep the QUIC connection alive while the server handler finishes.
        (void)co_await corosio::delay(600ms);
        returned = true;
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(3000ms);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    wait_for([&] { return handler_done.load(); });
    server.stop();
    CHECK(returned);
    CHECK(result_ec == Error{});
    CHECK(handler_done.load());
    CHECK_FALSE(was_cancelled.load());
    CHECK(reason.load() == CancelReason::None);
}
#endif
