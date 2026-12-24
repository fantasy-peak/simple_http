// End-to-end cancellation surface additions: explicit client CancelToken and
// Deadline options, SSE/WebSocket cancel, and server shutdown/close semantics.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <system_error>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/client/client.h>
#include <simple_http/core/cancel.h>
#include <simple_http/server/server.h>
#include <simple_http/sse/stream.h>
#include <simple_http/websocket/upgrade.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace std::chrono_literals;

TEST_CASE("client: cancel_token cancels an in-flight request", "[cancel][client]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    Client client{context};
    CancelToken request_token = CancelToken::root();
    Error result{};
    bool done = false;
    auto request_seen = std::make_shared<capy::async_event>();
    auto release_server = std::make_shared<capy::async_event>();

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(url).cancel_token(request_token).send();
        (void)response;
        result = ec;
        done = true;
        release_server->set();
    };
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            release_server->set();
            co_return;
        }
        std::array<char, 512> buffer{};
        (void)co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        request_seen->set();
        (void)co_await release_server->wait();
        peer.close();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await request_seen->wait();
        (void)co_await corosio::delay(10ms);
        request_token.cancel(CancelReason::CallerCanceled);
        (void)co_await corosio::delay(500ms);
        if (!done) {
            context.stop();
        }
    };

    capy::run_async(context.get_executor())(serve());
    capy::run_async(context.get_executor())(watchdog());
    capy::run_async(context.get_executor())(request());
    context.run();

    REQUIRE(done);
    CHECK(result == make_error_code(std::errc::operation_canceled));
}

TEST_CASE("client: cancel_token bound to an opened stream cancels a parked read", "[cancel][client][stream]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    Client client{context};
    CancelToken token = CancelToken::root();
    Error open_ec{};
    Error head_ec{};
    Error read_ec{};
    bool done = false;
    auto release_server = std::make_shared<capy::async_event>();

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            release_server->set();
            co_return;
        }
        std::array<char, 512> buffer{};
        (void)co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        static constexpr std::string_view head = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n";
        (void)co_await capy::write(peer, capy::const_buffer(head.data(), head.size()));
        (void)co_await release_server->wait();
        peer.close();
    };
    auto request = [&]() -> capy::task<> {
        StreamOptions options;
        options.method = Method::Get;
        options.request_has_body = false;
        options.cancel_token = token;
        auto [ec, stream] = co_await client.open_stream(url, options);
        open_ec = ec;
        if (ec || !stream) {
            done = true;
            release_server->set();
            client.shutdown();
            co_return;
        }
        head_ec = co_await stream->read_head();
        token.cancel(CancelReason::CallerCanceled);
        auto [rec, chunk] = co_await stream->read();
        (void)chunk;
        read_ec = rec;
        done = true;
        release_server->set();
        client.shutdown();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(1000ms);
        if (!done) {
            client.shutdown();
            context.stop();
        }
    };

    capy::run_async(context.get_executor())(serve());
    capy::run_async(context.get_executor())(watchdog());
    capy::run_async(context.get_executor())(request());
    context.run();

    CHECK(open_ec == Error{});
    CHECK(head_ec == Error{});
    CHECK(done);
    CHECK(read_ec == make_error_code(std::errc::operation_canceled));
}

TEST_CASE("client: deadline times out an in-flight request", "[cancel][client][deadline]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    Client client{context};
    CancelToken request_token = CancelToken::root();
    const auto deadline = std::chrono::steady_clock::now() + 40ms;
    Error result{};
    bool done = false;
    auto release_server = std::make_shared<capy::async_event>();

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(url).cancel_token(request_token).deadline(deadline).send();
        (void)response;
        result = ec;
        done = true;
        release_server->set();
        client.shutdown();
    };
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            (void)co_await release_server->wait();
            co_return;
        }
        std::array<char, 512> buffer{};
        (void)co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        (void)co_await release_server->wait();
        peer.close();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(1000ms);
        if (!done) {
            client.shutdown();
            context.stop();
        }
    };

    capy::run_async(context.get_executor())(serve());
    capy::run_async(context.get_executor())(watchdog());
    capy::run_async(context.get_executor())(request());
    context.run();

    REQUIRE(done);
    CHECK(result == make_error_code(std::errc::timed_out));
    CHECK_FALSE(request_token.cancelled());
}

TEST_CASE("client: pre-canceled and expired stream options stop before any dial", "[cancel][client][stream]") {
    corosio::io_context context{1};
    Client client{context};
    CancelToken pre_canceled = CancelToken::root();
    pre_canceled.cancel(CancelReason::CallerCanceled);
    StreamOptions stream_options;
    stream_options.cancel_token = pre_canceled;
    SseOptions sse_options;
    sse_options.cancel_token = pre_canceled;
    WebSocketOptions ws_options;
    ws_options.cancel_token = pre_canceled;

    Error stream_ec{};
    Error sse_ec{};
    Error ws_ec{};
    auto task = [&]() -> capy::task<> {
        auto [sec, stream] = co_await client.open_stream("http://127.0.0.1:1/", stream_options);
        stream_ec = sec;
        auto [ec, sse] = co_await client.open_sse("http://127.0.0.1:1/", sse_options);
        sse_ec = ec;
        auto [wec, ws] = co_await client.open_websocket("ws://127.0.0.1:1/", ws_options);
        ws_ec = wec;
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(stream_ec == make_error_code(std::errc::operation_canceled));
    CHECK(sse_ec == make_error_code(std::errc::operation_canceled));
    CHECK(ws_ec == make_error_code(std::errc::operation_canceled));

    corosio::io_context expired_context{1};
    Client expired_client{expired_context};
    const Deadline expired = std::chrono::steady_clock::now() - 1s;
    StreamOptions expired_stream;
    expired_stream.deadline = expired;
    SseOptions expired_sse;
    expired_sse.deadline = expired;
    WebSocketOptions expired_ws;
    expired_ws.deadline = expired;
    Error expired_stream_ec{};
    Error expired_sse_ec{};
    Error expired_ws_ec{};
    auto expired_task = [&]() -> capy::task<> {
        auto [sec, stream] = co_await expired_client.open_stream("http://127.0.0.1:1/", expired_stream);
        expired_stream_ec = sec;
        auto [ec, sse] = co_await expired_client.open_sse("http://127.0.0.1:1/", expired_sse);
        expired_sse_ec = ec;
        auto [wec, ws] = co_await expired_client.open_websocket("ws://127.0.0.1:1/", expired_ws);
        expired_ws_ec = wec;
    };
    capy::run_async(expired_context.get_executor())(expired_task());
    expired_context.run();

    CHECK(expired_stream_ec == make_error_code(std::errc::timed_out));
    CHECK(expired_sse_ec == make_error_code(std::errc::timed_out));
    CHECK(expired_ws_ec == make_error_code(std::errc::timed_out));
}

TEST_CASE("client: stream deadline bounds body reads after the head", "[cancel][client][stream][deadline]") {
    review_test::ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n";
    stream.hold_reads->store(true);
    detail::ParsedUrl url;
    url.scheme = "http";
    url.host = "example.com";
    url.authority = "example.com";
    url.path_query = "/";
    url.port = 80;
    url.tls = false;
    StreamOptions options;
    options.request_has_body = false;
    options.deadline = std::chrono::steady_clock::now() + 50ms;
    const auto result = review_test::run_result([&]() -> capy::task<Error> {
        auto [ec, stream_ptr] = co_await detail::stream_handshake(std::move(stream), url, options, {}, {}, {});
        if (ec) {
            co_return ec;
        }
        auto [read_ec, chunk] = co_await stream_ptr->read();
        (void)chunk;
        co_return read_ec;
    }());
    CHECK(result == make_error_code(std::errc::timed_out));
}

TEST_CASE("sse: stream deadline bounds a parked event read", "[cancel][sse][deadline]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    Client client{context};
    SseOptions options;
    options.deadline = std::chrono::steady_clock::now() + 100ms;
    Error open_ec{};
    Error read_ec{};
    bool done = false;
    auto release_server = std::make_shared<capy::async_event>();

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/events";
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            release_server->set();
            co_return;
        }
        std::array<char, 512> buffer{};
        (void)co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        static constexpr std::string_view head =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
        (void)co_await capy::write(peer, capy::const_buffer(head.data(), head.size()));
        (void)co_await release_server->wait();
        peer.close();
    };
    auto request = [&]() -> capy::task<> {
        auto [ec, stream] = co_await client.open_sse(url, options);
        open_ec = ec;
        if (ec || !stream) {
            done = true;
            release_server->set();
            client.shutdown();
            co_return;
        }
        auto [rec, event] = co_await stream->read();
        (void)event;
        read_ec = rec;
        done = true;
        release_server->set();
        client.shutdown();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(1000ms);
        if (!done) {
            client.shutdown();
            context.stop();
        }
    };

    capy::run_async(context.get_executor())(serve());
    capy::run_async(context.get_executor())(watchdog());
    capy::run_async(context.get_executor())(request());
    context.run();

    CHECK(open_ec == Error{});
    CHECK(done);
    CHECK(read_ec == make_error_code(std::errc::timed_out));
}

TEST_CASE("websocket: stream deadline bounds a parked frame read", "[cancel][websocket][deadline]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    Server server{std::move(config)};
    std::atomic<bool> accepted{false};
    server.router().route({Method::Get, Method::Connect}, "/ws", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        if (ec || !ws) {
            co_return;
        }
        accepted.store(true);
        for (;;) {
            auto [rec, msg] = co_await ws->read();
            if (rec || !msg) {
                co_return;
            }
        }
    });
    REQUIRE(server.start() == Error{});

    corosio::io_context context{1};
    Client client{context};
    const std::string url = "ws://127.0.0.1:" + std::to_string(server.port()) + "/ws";
    WebSocketOptions options;
    options.deadline = std::chrono::steady_clock::now() + 150ms;
    Error open_ec{};
    Error read_ec{};
    bool done = false;
    auto request = [&]() -> capy::task<> {
        auto [ec, ws] = co_await client.open_websocket(url, options);
        open_ec = ec;
        if (ec || !ws) {
            done = true;
            client.shutdown();
            co_return;
        }
        auto [rec, msg] = co_await ws->read();
        (void)msg;
        read_ec = rec;
        done = true;
        client.shutdown();
    };
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(1500ms);
        if (!done) {
            client.shutdown();
            context.stop();
        }
    };

    capy::run_async(context.get_executor())(request());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    server.close();

    CHECK(accepted.load());
    CHECK(open_ec == Error{});
    CHECK(done);
    CHECK(read_ec == make_error_code(std::errc::timed_out));
}

TEST_CASE("sse: cancel is idempotent and makes subsequent reads report cancellation", "[cancel][sse]") {
    corosio::io_context context{1};
    SseStream stream{ClientByteStream{}, SseStream::Mode::eof, 0, 200, Headers{}, std::string{}};
    stream.cancel();
    stream.cancel();

    Error read_ec{};
    bool has_event = true;
    auto task = [&]() -> capy::task<> {
        auto [ec, event] = co_await stream.read();
        read_ec = ec;
        has_event = event.has_value();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(read_ec == make_error_code(std::errc::operation_canceled));
    CHECK_FALSE(has_event);
}

TEST_CASE("websocket: cancel is idempotent and reports operation_canceled", "[cancel][websocket]") {
    corosio::io_context context{1};
    WebSocket socket{capy::any_stream{}};
    socket.cancel();
    socket.cancel();

    Error read_ec{};
    bool has_message = true;
    auto task = [&]() -> capy::task<> {
        auto [ec, message] = co_await socket.read();
        read_ec = ec;
        has_message = message.has_value();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(read_ec == make_error_code(std::errc::operation_canceled));
    CHECK_FALSE(has_message);
}

TEST_CASE("h1: client disconnect during body read records ClientDisconnected", "[cancel][h1]") {
    review_test::ScriptedStream stream;
    stream.eof_is_clean = false;
    stream.in = "POST /x HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n";

    std::atomic<bool> handled{false};
    std::atomic<CancelReason> reason{CancelReason::None};
    Router router;
    router.post("/x", [&](Request &req, Response &) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all();
        (void)body;
        if (ec) {
            reason.store(req.cancel_reason());
        }
        handled.store(true);
    });

    corosio::io_context context{1};
    capy::run_async(context.get_executor())(h1::session(std::move(stream), router, H1Limits{}, "peer"));
    context.run();

    CHECK(handled.load());
    CHECK(reason.load() == CancelReason::ClientDisconnected);
}

TEST_CASE("server: shutdown and close are idempotent and preserve empty-server success", "[cancel][server]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = 50ms;
    Server server{std::move(config)};
    REQUIRE(server.start() == Error{});

    CHECK(server.shutdown(50ms) == Error{});
    CHECK(server.shutdown(50ms) == Error{});
    server.close();
    server.stop();
}
