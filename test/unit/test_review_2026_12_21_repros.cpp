// Reproductions for the 2026-12-21 review of the deadline-queue / h2
// multiplexing commit. Each case asserts the intended behavior.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http.h>
#include <simple_http/engine/h2/session.h>

#include "review_test_support.h"

namespace http = simple_http;
namespace h2 = simple_http::h2;

namespace {

using namespace std::chrono_literals;
using simple_http::review_test::ScriptedStream;

std::string h2_frame(std::uint8_t type, std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
    std::string out;
    h2::serialize_frame_header(out, static_cast<std::uint32_t>(payload.size()), type, flags, stream_id);
    out.append(payload);
    return out;
}

std::string status_block(int status, std::string_view extra_name = {}, std::string_view extra_value = {}) {
    std::string block;
    h2::hpack_append_literal(block, ":status", std::to_string(status));
    if (!extra_name.empty()) {
        h2::hpack_append_literal(block, extra_name, extra_value);
    }
    return block;
}

bool wire_has_data_for_stream(const std::string &wire, std::uint32_t stream_id) {
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader header{};
    while (wire.size() - off >= h2::kH2FrameHeaderSize &&
           h2::parse_frame_header(std::string_view{wire}.substr(off, h2::kH2FrameHeaderSize), header) &&
           wire.size() - off >= h2::kH2FrameHeaderSize + header.length) {
        if (static_cast<h2::H2FrameType>(header.type) == h2::H2FrameType::Data && header.stream_id == stream_id) {
            return true;
        }
        off += h2::kH2FrameHeaderSize + header.length;
    }
    return false;
}

} // namespace

TEST_CASE("client: idle pooled h2 session from open_stream releases its socket", "[review2026][h2][stream][pool]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());

    http::corosio::io_context ioc(1);
    http::Error setup_ec{};
    http::Error read_ec{};
    std::string body;
    std::size_t conns_after_idle = 1;
    std::size_t conns_after_shutdown = 1;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.enable_http2 = true;
        client_config.idle_connection_timeout = 100ms;
        http::Client client(ioc, std::move(client_config));
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        auto [ec, stream] =
            co_await client.open_stream("http://127.0.0.1:" + std::to_string(server.port()) + "/x", options);
        if (ec || !stream) {
            setup_ec = ec ? ec : make_error_code(std::errc::invalid_argument);
            ioc.stop();
            co_return;
        }
        if (const auto finish_ec = co_await stream->finish()) {
            setup_ec = finish_ec;
            ioc.stop();
            co_return;
        }
        for (;;) {
            auto [rec, result] = co_await stream->read();
            if (rec) {
                read_ec = rec;
                break;
            }
            if (result.eof) {
                break;
            }
            body += result.data;
        }
        stream.reset();
        // The session becomes idle and its timer closes it. The pooled entry
        // must release the underlying socket, not keep the fd alive.
        co_await http::corosio::delay(1500ms);
        conns_after_idle = server.active_connections();
        client.shutdown();
        co_await http::corosio::delay(100ms);
        conns_after_shutdown = server.active_connections();
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(setup_ec == http::Error{});
    CHECK(read_ec == http::Error{});
    CHECK(body == "ok");
    CHECK(conns_after_idle == 0);
    CHECK(conns_after_shutdown == 0);
    server.stop();
}

TEST_CASE("client: h2 streaming transport is not finished after a reset", "[review2026][h2][stream]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error head_ec{};
    bool finished_after_error = false;
    auto task = [&]() -> http::Task {
        auto transport = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Get, "/bad",
                                                                                  http::StreamOptions{}, config, true);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            context.stop();
            co_return;
        }
        std::string rst;
        h2::append_u32(rst, h2::H2_CANCEL);
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, rst);
        head_ec = co_await transport->read_head();
        finished_after_error = transport->finished();
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(head_ec != http::Error{});
    CHECK_FALSE(finished_after_error);
}

TEST_CASE("client: reset h2 stream write does not send DATA after waiting for the write lock",
          "[review2026][h2][stream][timeout]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto out = scripted.out;
    auto feed = scripted.feed;
    auto block = scripted.block_data_stream_id;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error setup_ec{};
    http::Error victim_ec{};
    http::Error blocker_ec{};
    bool blocker_done = false;
    auto task = [&]() -> http::Task {
        http::StreamOptions victim_options;
        victim_options.method = http::Method::Post;
        auto victim = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Post, "/victim",
                                                                               victim_options, config, false);
        http::StreamOptions blocker_options;
        blocker_options.method = http::Method::Post;
        auto blocker = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Post, "/blocker",
                                                                                blocker_options, config, false);
        if (const auto ec = co_await victim->start(context)) {
            setup_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await blocker->start(context)) {
            setup_ec = ec;
            context.stop();
            co_return;
        }
        // Hold the shared session write lock in blocker's DATA write for stream 3.
        block->store(3);
        auto blocker_task = [&blocker, &blocker_ec, &blocker_done]() -> http::Task {
            blocker_ec = co_await blocker->write("hold");
            blocker_done = true;
            co_return;
        };
        http::capy::run_async(context.get_executor())(blocker_task());
        co_await http::corosio::delay(20ms);
        auto reset_timer = [&feed, &block]() -> http::Task {
            co_await http::corosio::delay(100ms);
            std::string rst;
            h2::append_u32(rst, h2::H2_CANCEL);
            *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
            *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, rst);
            co_await http::corosio::delay(20ms);
            block->store(0);
            co_return;
        };
        http::capy::run_async(context.get_executor())(reset_timer());
        // victim is waiting on the session write lock when the server resets it.
        victim_ec = co_await victim->write("payload");
        for (int i = 0; i < 300 && !blocker_done; ++i) {
            co_await http::corosio::delay(1ms);
        }
        co_await http::corosio::delay(10ms);
        victim->close();
        blocker->close();
        session->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(setup_ec == http::Error{});
    CHECK(victim_ec == std::make_error_code(std::errc::operation_canceled));
    CHECK(blocker_ec == http::Error{});
    CHECK_FALSE(wire_has_data_for_stream(*out, 1));
}

TEST_CASE("client: h2 server-initiated even stream is a protocol error", "[review2026][h2][stream][protocol]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error head_ec{};
    auto task = [&]() -> http::Task {
        auto transport = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Get, "/x",
                                                                                  http::StreamOptions{}, config, true);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            context.stop();
            co_return;
        }
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        // Even stream id 2 is server-initiated while push is disabled.
        *feed +=
            h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                     static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 2, status_block(200));
        *feed +=
            h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                     static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, status_block(200));
        head_ec = co_await transport->read_head();
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(head_ec == std::make_error_code(std::errc::protocol_error));
}

TEST_CASE("client: stream reset during blocked HEADERS write fails start()", "[review2026][h2][stream]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;
    auto gate_after = std::make_shared<std::size_t>(2);
    scripted.write_gate_after_calls = gate_after;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error start_ec{};
    bool start_done = false;
    auto task = [&]() -> http::Task {
        auto transport = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Get, "/x",
                                                                                  http::StreamOptions{}, config, true);
        auto start_task = [&transport, &start_ec, &start_done, &context]() -> http::Task {
            start_ec = co_await transport->start(context);
            start_done = true;
            co_return;
        };
        http::capy::run_async(context.get_executor())(start_task());
        co_await http::corosio::delay(30ms);
        std::string rst;
        h2::append_u32(rst, h2::H2_CANCEL);
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, rst);
        co_await http::corosio::delay(30ms);
        *gate_after = 1000000;
        for (int i = 0; i < 200 && !start_done; ++i) {
            co_await http::corosio::delay(1ms);
        }
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(start_done);
    CHECK(start_ec == std::make_error_code(std::errc::operation_canceled));
}

TEST_CASE("client: WINDOW_UPDATE on an even server stream is a protocol error", "[review2026][h2][stream][protocol]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error head_ec{};
    auto task = [&]() -> http::Task {
        auto transport = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Get, "/x",
                                                                                  http::StreamOptions{}, config, true);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            context.stop();
            co_return;
        }
        std::string increment;
        h2::append_u32(increment, 100);
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::WindowUpdate), 0, 2, increment);
        *feed +=
            h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                     static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, status_block(200));
        head_ec = co_await transport->read_head();
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(head_ec == std::make_error_code(std::errc::protocol_error));
}

TEST_CASE("client: closing an h2 session cancels an in-flight write and releases the socket",
          "[review2026][h2][stream]") {
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto out = scripted.out;
    auto block = scripted.block_data_stream_id;
    auto destroyed = scripted.destroyed;

    http::corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error setup_ec{};
    http::Error write_ec{};
    bool timer_done = false;
    bool destroyed_after_close = false;
    auto task = [&]() -> http::Task {
        http::StreamOptions options;
        options.method = http::Method::Post;
        auto transport = std::make_shared<http::detail::H2SessionStreamTransport>(session, http::Method::Post, "/x",
                                                                                  options, config, false);
        if (const auto ec = co_await transport->start(context)) {
            setup_ec = ec;
            context.stop();
            co_return;
        }
        block->store(1);
        auto close_timer = [&]() -> http::Task {
            co_await http::corosio::delay(50ms);
            session->close();
            co_await http::corosio::delay(100ms);
            block->store(0);
            timer_done = true;
            co_return;
        };
        http::capy::run_async(context.get_executor())(close_timer());
        write_ec = co_await transport->write("hold");
        for (int i = 0; i < 200 && !timer_done; ++i) {
            co_await http::corosio::delay(1ms);
        }
        destroyed_after_close = destroyed->load();
        transport->close();
        context.stop();
        co_return;
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(setup_ec == http::Error{});
    CHECK(write_ec != http::Error{});
    CHECK_FALSE(wire_has_data_for_stream(*out, 1));
    CHECK(destroyed_after_close);
}
