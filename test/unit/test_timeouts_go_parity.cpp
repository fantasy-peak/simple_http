// Go-style absolute read/write deadline regressions: h1 split idle/header,
// h1 absolute write deadline and progress budget, h2 per-stream deadlines and
// idle handling that ignores PING.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/client.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_decoder.h>
#include <simple_http/engine/h2/session.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

constexpr std::uint8_t kSettingsFrame = static_cast<std::uint8_t>(h2::H2FrameType::Settings);
constexpr std::uint8_t kHeadersFrame = static_cast<std::uint8_t>(h2::H2FrameType::Headers);
constexpr std::uint8_t kPingFrame = static_cast<std::uint8_t>(h2::H2FrameType::Ping);
constexpr std::uint8_t kRstStreamFrame = static_cast<std::uint8_t>(h2::H2FrameType::RstStream);
constexpr std::uint8_t kEndHeaders = static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS);
constexpr std::uint8_t kEndStreamAndHeaders =
    static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS);

std::string h2_request_block(std::string_view method, std::string_view path) {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "example.com");
    return block;
}

std::string h2_headers_payload(std::string_view out, std::uint32_t stream_id) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const auto type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (type == static_cast<unsigned char>(h2::H2FrameType::Headers) && id == stream_id) {
            return std::string(out.substr(offset + h2::kH2FrameHeaderSize, length));
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return {};
}

bool response_has_status(std::string_view out, std::string_view status) {
    h2::HpackDecoder decoder;
    std::vector<h2::HpackHeader> fields;
    if (out.empty() || !decoder.decode(h2_headers_payload(out, 1), fields)) {
        return false;
    }
    for (const auto &field : fields) {
        if (field.name == ":status" && field.value == status) {
            return true;
        }
    }
    return false;
}

bool h2_has_frame(std::string_view out, std::uint8_t wanted) {
    std::size_t offset = out.starts_with(h2::kH2ClientPreface) ? h2::kH2ClientPreface.size() : 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        if (p[3] == wanted) {
            return true;
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return false;
}

int h2_rst_code(std::string_view out, std::uint32_t stream_id) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const auto type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (type == kRstStreamFrame && id == stream_id && length == 4) {
            const auto *q = p + h2::kH2FrameHeaderSize;
            return static_cast<int>((static_cast<std::uint32_t>(q[0]) << 24) |
                                    (static_cast<std::uint32_t>(q[1]) << 16) | (static_cast<std::uint32_t>(q[2]) << 8) |
                                    static_cast<std::uint32_t>(q[3]));
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return -1;
}

template <class Session>
bool run_until_done(corosio::io_context &context, Session &session, std::chrono::milliseconds limit) {
    bool done = false;
    auto body = [&]() -> capy::task<> {
        co_await session();
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(body());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return done;
}

} // namespace

TEST_CASE("h1: keep-alive idle uses idle_timeout, not read_header_timeout", "[timeouts][h1]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.hold_reads->store(true);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{50};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    // The old split treated read_header_timeout as the keep-alive idle budget,
    // so this would stay open for the full second.
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{400}));
}

TEST_CASE("h1: write_byte_timeout stops a client that never reads", "[timeouts][h1]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{50};

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{400}));
}

TEST_CASE("h1: write_timeout is absolute from the request head", "[timeouts][h1]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{50};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{100});
        res.status(200);
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    auto started = std::chrono::steady_clock::now();
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{400}));
    // The handler's 100 ms sleep consumed the 50 ms absolute budget; a
    // per-write timer would have granted a fresh 50 ms and finished at ~150 ms.
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{140});
}

TEST_CASE("h2: per-stream read_timeout fails the body but leaves the handler running", "[timeouts][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});
    std::string block = h2_request_block("POST", "/read");
    h2::hpack_append_literal(block, "content-length", "10");
    stream.in += h2_frame(kHeadersFrame, kEndHeaders, 1, block);

    std::atomic<bool> body_timed_out{false};
    Router router;
    router.post("/read", [&body_timed_out](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read();
        (void)body;
        body_timed_out.store(ec == std::errc::timed_out);
        res.status(ec == std::errc::timed_out ? 200 : 500).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = std::chrono::milliseconds{50};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    limits.idle_timeout = std::chrono::milliseconds{50};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{1000}));
    CHECK(body_timed_out.load());
    CHECK(response_has_status(*out, "200"));
}

TEST_CASE("h2: per-stream write_timeout resets only that stream", "[timeouts][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});
    stream.in += h2_frame(kHeadersFrame, kEndStreamAndHeaders, 1, h2_request_block("GET", "/slow"));

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{150});
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{50};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    limits.idle_timeout = std::chrono::milliseconds{50};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{1000}));
    CHECK(h2_rst_code(*out, 1) == static_cast<int>(h2::H2_INTERNAL_ERROR));
}

TEST_CASE("h2: idle timeout is not refreshed by PING", "[timeouts][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});

    H2Limits limits;
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    limits.idle_timeout = std::chrono::milliseconds{100};

    Router router;
    corosio::io_context context{1};
    const auto feed = stream.feed;
    std::atomic<bool> session_done{false};
    auto started = std::chrono::steady_clock::now();
    auto pinger = [&, feed]() -> capy::task<> {
        std::string payload(8, '\0');
        while (!session_done.load()) {
            co_await corosio::delay(std::chrono::milliseconds{20});
            if (session_done.load()) {
                break;
            }
            *feed += h2_frame(kPingFrame, 0, 0, payload);
        }
    };
    auto session = [&]() -> capy::task<> {
        co_await h2::session(std::move(stream), router, limits, "peer", context);
        session_done.store(true);
    };

    capy::run_async(context.get_executor())(pinger());
    const bool done = run_until_done(context, session, std::chrono::milliseconds{600});
    session_done.store(true);
    REQUIRE(done);
    // With PING counted as activity the connection would survive until the
    // pinger stopped (~400 ms) plus the idle timeout.
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{350});
}

TEST_CASE("h1: ResponseController can shorten a parked read deadline", "[timeouts][h1][controller]") {
    ScriptedStream stream;
    stream.in = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    stream.hold_reads->store(true);
    const auto hold_reads = stream.hold_reads;

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{5000};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    std::error_code observed{};
    std::chrono::milliseconds elapsed{};
    Router router;
    router.post("/", [&](Request &req, Response &res) -> capy::task<void> {
        auto shorten = [&res]() -> capy::task<> {
            co_await corosio::delay(std::chrono::milliseconds{20});
            (void)res.set_read_deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds{60});
        };
        capy::run_async(context.get_executor())(shorten());
        const auto started = std::chrono::steady_clock::now();
        auto [ec, chunk] = co_await req.body().read();
        (void)chunk;
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        observed = ec;
        hold_reads->store(false);
        res.status(200);
        co_await res.send("ok");
    });

    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{1000}));
    CHECK(observed == std::errc::timed_out);
    CHECK(elapsed >= std::chrono::milliseconds{50});
    CHECK(elapsed < std::chrono::milliseconds{500});
}

TEST_CASE("h1: ResponseController can shorten a parked write deadline", "[timeouts][h1][controller]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{5000};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    std::error_code observed{};
    std::chrono::milliseconds elapsed{};
    Router router;
    router.get("/", [&](Request &, Response &res) -> capy::task<void> {
        auto shorten = [&res]() -> capy::task<> {
            co_await corosio::delay(std::chrono::milliseconds{20});
            (void)res.set_write_deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds{60});
        };
        capy::run_async(context.get_executor())(shorten());
        const auto started = std::chrono::steady_clock::now();
        res.status(200);
        res.content_type("text/plain");
        observed = co_await res.send("ok");
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    });

    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{1000}));
    CHECK(observed == std::errc::timed_out);
    CHECK(elapsed >= std::chrono::milliseconds{50});
    CHECK(elapsed < std::chrono::milliseconds{500});
}

TEST_CASE("h1: ResponseController can clear an expired write deadline", "[timeouts][h1][controller]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{50};
    limits.write_byte_timeout = std::chrono::milliseconds{0};

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{80});
        (void)res.set_write_deadline(std::nullopt);
        res.status(200);
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{400}));
}

TEST_CASE("h2: ResponseController can clear a pending write deadline", "[timeouts][h2][controller]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});
    stream.in += h2_frame(kHeadersFrame, kEndStreamAndHeaders, 1, h2_request_block("GET", "/slow"));

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{50});
        (void)res.set_write_deadline(std::nullopt);
        co_await corosio::delay(std::chrono::milliseconds{150});
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{150};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    limits.idle_timeout = std::chrono::milliseconds{50};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{1000}));
    CHECK(response_has_status(*out, "200"));
    CHECK(h2_rst_code(*out, 1) == -1);
}

TEST_CASE("client: response_header_timeout bounds the wait for a response head", "[timeouts][client]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    ClientConfig config;
    config.response_header_timeout = std::chrono::milliseconds{50};

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, response] = co_await detail::read_h1_response(stream, Method::Get, config, RequestOptions{});
        (void)response;
        co_return ec;
    };
    const auto result = run_result(probe());
    CHECK(result == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("client: h2 read_idle_timeout sends a PING", "[timeouts][client][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = h2_frame(kSettingsFrame, 0, 0, {});
    const auto out = stream.out;

    ClientConfig config;
    config.read_idle_timeout = std::chrono::milliseconds{50};
    config.ping_timeout = std::chrono::milliseconds{50};
    config.idle_connection_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    bool ping_seen = false;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{120});
        ping_seen = h2_has_frame(*out, kPingFrame);
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{50});
    };
    capy::run_async(context.get_executor())(driver());
    context.run();

    CHECK(ping_seen);
}

TEST_CASE("client: streaming request_timeout covers body reads", "[timeouts][client][stream]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    detail::ParsedUrl url;
    url.scheme = "http";
    url.host = "example.com";
    url.authority = "example.com";
    url.path_query = "/";
    url.port = 80;
    url.tls = false;
    StreamOptions options;
    options.request_timeout = std::chrono::milliseconds{50};
    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, stream_ptr] = co_await detail::stream_handshake(std::move(stream), url, options, {}, {}, {});
        if (ec) {
            co_return ec;
        }
        auto [read_ec, chunk] = co_await stream_ptr->read();
        (void)chunk;
        co_return read_ec;
    };
    const auto result = run_result(probe());
    CHECK(result == std::errc::timed_out);
}

TEST_CASE("client: h2 write_byte_timeout stops a non-reading peer", "[timeouts][client][h2]") {
    ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    auto probe = [&]() -> capy::task<bool> {
        co_return co_await detail::write_all_progress(stream, "payload", std::chrono::milliseconds{50});
    };
    CHECK_FALSE(run_result(probe()));
}

TEST_CASE("client: websocket handshake_timeout bounds the 101 wait", "[timeouts][client][ws]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    detail::ParsedUrl url;
    url.scheme = "ws";
    url.host = "example.com";
    url.authority = "example.com";
    url.path_query = "/chat";
    url.port = 80;
    url.tls = false;

    WebSocketOptions options;
    options.handshake_timeout = std::chrono::milliseconds{50};

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, ws] = co_await detail::websocket_handshake(std::move(stream), url, options, Headers{},
                                                             std::size_t{64} * 1024, options.handshake_timeout);
        (void)ws;
        co_return ec;
    };
    CHECK(run_result(probe()) == make_client_error(ClientErrc::websocket_handshake_timeout));
}

TEST_CASE("h1: websocket 101 write honors websocket_handshake_timeout", "[timeouts][h1][ws]") {
    ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    stream.in = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    limits.websocket_handshake_timeout = std::chrono::milliseconds{50};

    Router router;
    router.get("/ws", [](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        (void)ec;
        (void)ws;
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    REQUIRE(run_until_done(context, session, std::chrono::milliseconds{400}));
}
