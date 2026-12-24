// Regression tests for the 2026-12-14 review findings. Each test encodes the
// expected behavior and fails on the reviewed commit (b99341f); the matching
// fix lives in the same change set.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/client.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/websocket/upgrade.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

using namespace std::chrono_literals;

constexpr auto kSettings = static_cast<std::uint8_t>(h2::H2FrameType::Settings);
constexpr auto kHeaders = static_cast<std::uint8_t>(h2::H2FrameType::Headers);
constexpr auto kPing = static_cast<std::uint8_t>(h2::H2FrameType::Ping);
constexpr auto kEndHeaders = static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS);
constexpr auto kEndStreamAndHeaders = static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS);

std::string h2_get_block(std::string_view path) {
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "example.com");
    return block;
}

std::string h2_websocket_connect_block() {
    std::string block;
    h2::hpack_append_literal(block, ":method", "CONNECT");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/ws");
    h2::hpack_append_literal(block, ":authority", "example.com");
    h2::hpack_append_literal(block, ":protocol", "websocket");
    h2::hpack_append_literal(block, "sec-websocket-version", "13");
    h2::hpack_append_literal(block, "sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
    return block;
}

bool h2_has_goaway(std::string_view out, std::uint32_t error_code) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (p[3] == static_cast<std::uint8_t>(h2::H2FrameType::Goaway) && length >= 8) {
            const auto *payload = p + h2::kH2FrameHeaderSize;
            const std::uint32_t code =
                (static_cast<std::uint32_t>(payload[4]) << 24) | (static_cast<std::uint32_t>(payload[5]) << 16) |
                (static_cast<std::uint32_t>(payload[6]) << 8) | static_cast<std::uint32_t>(payload[7]);
            if (code == error_code) {
                return true;
            }
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return false;
}

// Drives a coroutine against a private single-threaded context with a watchdog,
// returning false when the watchdog had to stop the context (i.e. it hung).
template <class Body> bool run_with_watchdog(corosio::io_context &context, Body body, std::chrono::milliseconds limit) {
    bool done = false;
    std::stop_source stop;
    auto runner = [&]() -> capy::task<> {
        co_await body();
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(limit);
        if (!done) {
            stop.request_stop();
            co_await corosio::delay(std::chrono::milliseconds{20});
            context.stop();
        }
    };
    capy::run_async(context.get_executor(), stop.get_token())(runner());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return done;
}

} // namespace

TEST_CASE("client: streaming head budget combines ResponseHeaderTimeout and request_timeout", "[review][client]") {
    ClientConfig config;
    CHECK(effective_stream_head_timeout(config) == 0ms);
    config.response_header_timeout = 30ms;
    CHECK(effective_stream_head_timeout(config) == 30ms);
    config.request_timeout = 10ms;
    CHECK(effective_stream_head_timeout(config) == 10ms);
    config.response_header_timeout = 0ms;
    CHECK(effective_stream_head_timeout(config) == 10ms);
}

TEST_CASE("client: a streaming head read honors the head budget", "[review][client][stream]") {
    auto url = detail::parse_url("http://example.com/stream");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true); // the peer never sends a head

    StreamOptions options; // whole-request timeout disabled: head budget alone
    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, 50ms);
        if (ec) {
            co_return ec;
        }
        co_return co_await client->read_head();
    };
    CHECK(run_result(probe()) == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("client: expect-continue timeout keeps a partially read head", "[review][client]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = "HTTP/1.1 100 Con"; // interim head split across the timeout
    const auto feed = stream.feed;

    auto url = detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());

    StreamOptions options;
    options.method = Method::Post;
    options.auto_expect_continue = true;
    options.expect_continue_timeout = 50ms;

    corosio::io_context context{1};
    std::string body;
    std::error_code result = make_error_code(std::errc::operation_not_supported);
    bool done = false;
    auto driver = [&, feed]() -> capy::task<> {
        co_await corosio::delay(120ms);
        feed->append("tinue\r\n\r\n");
        feed->append("HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
    };
    auto probe = [&]() -> capy::task<> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, {});
        if (!ec) {
            ec = co_await client->write("payload");
        }
        if (!ec) {
            auto [read_ec, all] = co_await client->read_all();
            ec = read_ec;
            if (!ec) {
                body = std::move(all);
            }
        }
        result = ec;
        done = true;
        context.stop();
    };
    capy::run_async(context.get_executor())(driver());
    capy::run_async(context.get_executor())(probe());
    context.run();

    CHECK(done);
    CHECK(result == Error{});
    CHECK(body == "ok");
}

TEST_CASE("client: streaming request_timeout bounds the request-head write", "[review][client][stream]") {
    ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false); // the peer never reads

    auto url = detail::parse_url("http://example.com/stream");
    REQUIRE(url.has_value());

    StreamOptions options;
    options.request_timeout = 50ms;

    corosio::io_context context{1};
    std::error_code result{};
    bool done = false;
    auto probe = [&]() -> capy::task<> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, {});
        (void)client;
        result = ec;
        done = true;
        context.stop();
    };
    const bool finished = run_with_watchdog(context, probe, 600ms);

    CHECK(finished);
    CHECK(done);
    CHECK(result == std::errc::timed_out);
}

TEST_CASE("client: h2 request-head write honors request_timeout", "[review][client][h2]") {
    auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true);
    // Preface and SETTINGS are writes 0 and 1; the request HEADERS is write 2.
    stream.write_gate_after_calls = std::make_shared<std::size_t>(2);

    ClientConfig config;
    config.write_byte_timeout = 0ms; // only the whole-stream budget can stop it

    corosio::io_context context{1};
    std::error_code start_ec{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        StreamOptions options;
        options.request_timeout = 50ms;
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(stream)), *url, options, config, false);
        start_ec = co_await transport->start(context);
        done = true;
        transport->close();
        context.stop();
    };
    const bool finished = run_with_watchdog(context, task, 600ms);

    CHECK(finished);
    CHECK(done);
    CHECK(start_ec == std::errc::timed_out);
}

TEST_CASE("client: a chunked body timeout during chunk data is timed_out", "[review][client][stream]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n5\r\nab";

    auto url = detail::parse_url("http://example.com/stream");
    REQUIRE(url.has_value());
    StreamOptions options;
    options.request_timeout = 100ms;

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, {});
        if (ec) {
            co_return ec;
        }
        auto [first_ec, first] = co_await client->read(); // the buffered "ab"
        (void)first;
        if (first_ec) {
            co_return first_ec;
        }
        auto [second_ec, second] = co_await client->read(); // parks in chunk data
        (void)second;
        co_return second_ec;
    };
    CHECK(run_result(probe()) == std::errc::timed_out);
}

TEST_CASE("h2: PING before SETTINGS is a protocol error", "[review][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kPing, 0, 0, std::string(8, '\0'));
    const auto out = stream.out;

    Router router;
    H2Limits limits;
    // A long first-settings timer proves the fix (not the timer) fails the
    // connection; the reviewed commit only ACKs the PING and lingers.
    limits.first_settings_timeout = 5000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.idle_timeout = 0ms;

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    const bool finished = run_with_watchdog(context, session, 400ms);

    CHECK(finished);
    CHECK(h2_has_goaway(*out, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2: a websocket handshake is not starved by another stream's queue", "[review][h2][ws]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.write_delay = 40ms;    // slow but progressing socket
    stream.max_write = 16 * 1024; // the body spans several writes

    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettings, 0, 0, {});
    stream.in += h2_frame(kHeaders, kEndStreamAndHeaders, 1, h2_get_block("/big"));
    stream.in += h2_frame(kHeaders, kEndHeaders, 3, h2_websocket_connect_block());

    std::atomic<int> accept_code{99};
    std::error_code accept_ec{};
    std::atomic<bool> accepted{false};
    Router router;
    router.get("/big", [](Request &, Response &res) -> capy::task<void> {
        // Queue the body after the WebSocket head so it trails it in the
        // connection writer, keeping the outbound queue non-empty for a while.
        co_await corosio::delay(5ms);
        res.status(200).content_type("text/plain");
        co_await res.send(std::string(64 * 1024, 'x'));
    });
    router.route(Method::Connect, "/ws", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        (void)ws;
        accept_ec = ec;
        accept_code.store(ec ? 1 : 0);
        accepted.store(true);
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 1000ms;
    limits.idle_timeout = 200ms;
    limits.websocket_handshake_timeout = 140ms;
    limits.websocket_read_timeout = 5000ms;
    limits.websocket_write_timeout = 5000ms;

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    // The upgraded tunnel keeps the session open; the watchdog stops it once
    // the handshake has had time to settle.
    const bool finished = run_with_watchdog(context, session, 600ms);
    (void)finished;

    INFO("accept error: " << accept_ec.message() << " (" << accept_ec.value() << ")");
    CHECK(accepted.load());
    // The 200 must reach the wire even though /big keeps the queue non-empty.
    CHECK(accept_code.load() == 0);
}
