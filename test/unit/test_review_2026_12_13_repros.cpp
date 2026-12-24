// Reproductions for the 2026-12-13 timeout review. Each test encodes the
// expected (Go-parity) behavior and fails on the reviewed commit; the matching
// fix is in the same change set.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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

#include <simple_http/client/client.h>
#include <simple_http/detail/deadline_queue.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_decoder.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/file_response.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/middleware/session.h>
#include <simple_http/sse/stream.h>
#include <simple_http/websocket/upgrade.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

using namespace std::chrono_literals;

constexpr auto kSettings = static_cast<std::uint8_t>(h2::H2FrameType::Settings);
constexpr auto kHeaders = static_cast<std::uint8_t>(h2::H2FrameType::Headers);
constexpr auto kData = static_cast<std::uint8_t>(h2::H2FrameType::Data);
constexpr auto kEndHeaders = static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS);
constexpr auto kEndStreamAndHeaders = static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS);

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

// A client-to-server (masked) text frame, as WebSocket requires.
std::string masked_text_frame(std::string_view payload) {
    static constexpr unsigned char mask[4] = {0x11, 0x22, 0x33, 0x44};
    std::string frame;
    frame.push_back(static_cast<char>(0x80 | static_cast<unsigned char>(WebSocketOpcode::Text)));
    frame.push_back(static_cast<char>(0x80 | static_cast<unsigned char>(payload.size())));
    frame.append(reinterpret_cast<const char *>(mask), 4);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        frame.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]));
    }
    return frame;
}

// Inner sink that records ResponseController calls, so a decorator can be
// checked for forwarding independently of the engine sink underneath it.
class RecordingSink final : public ResponseSink {
  public:
    Deadline read_deadline;
    Deadline write_deadline;
    std::size_t deadline_calls = 0;

    capy::task<Error> send_head(int, Headers, std::optional<std::size_t>, bool) override { co_return Error{}; }
    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    capy::task<Error> finish_body(std::string_view) override { co_return Error{}; }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
    Error set_read_deadline(Deadline deadline) override {
        read_deadline = deadline;
        ++deadline_calls;
        return Error{};
    }
    Error set_write_deadline(Deadline deadline) override {
        write_deadline = deadline;
        ++deadline_calls;
        return Error{};
    }
};

bool h2_response_has_status(std::string_view out, std::string_view status) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (p[3] == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            h2::HpackDecoder decoder;
            std::vector<h2::HpackHeader> fields;
            const std::string_view payload(out.data() + offset + h2::kH2FrameHeaderSize, length);
            if (decoder.decode(payload, fields)) {
                for (const auto &field : fields) {
                    if (field.name == ":status" && field.value == status) {
                        return true;
                    }
                }
            }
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
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5] & 0x7f) << 24) |
                                 (static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 8) |
                                 p[8];
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (p[3] == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && id == stream_id && length == 4) {
            return static_cast<int>((static_cast<std::uint32_t>(p[9]) << 24) |
                                    (static_cast<std::uint32_t>(p[10]) << 16) |
                                    (static_cast<std::uint32_t>(p[11]) << 8) | p[12]);
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return -1;
}

template <class Session>
bool run_until_done(corosio::io_context &context, Session &session, std::chrono::milliseconds limit) {
    bool done = false;
    std::stop_source stop;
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
            stop.request_stop();
            co_await corosio::delay(std::chrono::milliseconds{20});
            context.stop();
        }
    };
    capy::run_async(context.get_executor(), stop.get_token())(body());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return done;
}

} // namespace

TEST_CASE("h2: websocket read does not inherit the HTTP read timeout", "[repro][h2][ws]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettings, 0, 0, {});
    stream.in += h2_frame(kHeaders, kEndHeaders, 1, h2_websocket_connect_block());
    stream.in += h2_frame(kData, 0, 1, masked_text_frame("hi"));

    std::atomic<bool> accepted{false};
    std::atomic<int> read_code{-1};
    std::atomic<bool> got_payload{false};

    Router router;
    router.route(Method::Connect, "/ws", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        accepted.store(!ec);
        if (ec) {
            read_code.store(1000);
            co_return;
        }
        // Outlive the 50 ms HTTP read deadline armed when the stream was
        // created; the frame is already buffered.
        co_await corosio::delay(120ms);
        auto [read_ec, message] = co_await ws->read();
        read_code.store(read_ec ? 1 : 0);
        got_payload.store(message.has_value() && message->data == "hi");
    });

    H2Limits limits;
    limits.read_timeout = 50ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.idle_timeout = 1000ms;
    limits.websocket_read_timeout = 5000ms;
    limits.websocket_write_timeout = 5000ms;

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    (void)run_until_done(context, session, 500ms);

    CHECK(accepted.load());
    CHECK(read_code.load() == 0);
    CHECK(got_payload.load());
}

TEST_CASE("h1: error responses honor WriteTimeout like net/http", "[repro][h1]") {
    const std::string bad_host = "GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n";
    const std::string bad_length = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: nope\r\n\r\n";
    for (const auto *request : {&bad_host, &bad_length}) {
        ScriptedStream stream;
        stream.in = *request;
        stream.write_gate = std::make_shared<std::atomic<bool>>(false);

        H1Limits limits;
        limits.idle_timeout = 0ms;
        limits.read_header_timeout = 1000ms;
        limits.read_timeout = 0ms;
        // net/http has no HTTP/1 per-byte write budget: the protocol-level
        // error response is bounded by the absolute WriteTimeout alone.
        limits.write_timeout = 50ms;
        limits.write_byte_timeout = 0ms;

        Router router;
        corosio::io_context context{1};
        auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
        INFO("request: " << request->substr(0, request->find("\r\n")));
        CHECK(run_until_done(context, session, 1000ms));
    }
}

TEST_CASE("h1: one-shot send re-arms write_byte_timeout after each write", "[repro][h1]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.max_write = 8;
    stream.write_delay = 4ms;

    H1Limits limits;
    limits.idle_timeout = 1000ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 30ms;

    const std::string body(200, 'x');
    Router router;
    router.get("/", [&body](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send(body);
    });

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    (void)run_until_done(context, session, 1000ms);

    CHECK(out->starts_with("HTTP/1.1 200"));
    CHECK(out->find(body) != std::string::npos);
}

TEST_CASE("response: controller deadlines pass through decorator sinks", "[repro][controller]") {
    RecordingSink inner;

    {
        CompressingSink sink(inner, CompressionConfig{}, "gzip");
        Response response(sink, false);
        CHECK(response.set_write_deadline(std::nullopt) == Error{});
    }
    {
        const auto request = make_request("/", Method::Get);
        middleware::detail::EtagSink sink(inner, *request, middleware::EtagConfig{});
        Response response(sink, false);
        CHECK(response.set_write_deadline(std::nullopt) == Error{});
    }
    {
        auto store = std::make_shared<MemorySessionStore>();
        auto session = std::make_shared<Session>("id", SessionData{}, [](std::string_view) {});
        simple_http::detail::SessionCommit commit{store, session, "", 0};
        simple_http::detail::SessionSink sink(inner, commit);
        Response response(sink, false);
        CHECK(response.set_write_deadline(std::nullopt) == Error{});
    }
    {
        simple_http::detail::FixedLengthSink sink(inner, 10);
        Response response(sink, false);
        CHECK(response.set_write_deadline(std::nullopt) == Error{});
    }
    CHECK(inner.deadline_calls == 4);
}

TEST_CASE("client: pooled h1 bounds the first-byte wait with response_header_timeout", "[repro][client]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    ClientConfig config;
    config.response_header_timeout = 50ms;

    corosio::io_context context{1};
    auto connection = std::make_shared<detail::H1ClientConnection>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com");
    connection->start();

    std::error_code result{};
    std::atomic<bool> done{false};
    auto driver = [&]() -> capy::task<> {
        auto [ec, response] = co_await connection->send(Method::Get, "/", Headers{}, std::string{}, RequestOptions{});
        (void)response;
        result = ec;
        done.store(true);
        connection->close();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(300ms);
        if (!done.load()) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(driver());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done.load());
    CHECK(result == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("client: expect-continue timeout still sends the body", "[repro][client]") {
    ScriptedStream stream;
    stream.hold_reads->store(true); // the peer never answers with 100

    const auto url = detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());

    StreamOptions options;
    options.method = Method::Post;
    options.auto_expect_continue = true;
    options.expect_continue_timeout = 50ms;

    const auto out = stream.out;
    auto probe = [&]() -> capy::task<std::pair<std::error_code, bool>> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, {});
        if (ec) {
            co_return std::pair<std::error_code, bool>{ec, false};
        }
        const auto write_ec = co_await client->write("payload");
        co_return std::pair<std::error_code, bool>{write_ec, out->find("7\r\npayload\r\n") != std::string::npos};
    };
    const auto [ec, body_sent] = run_result(probe());

    CHECK(ec == Error{});
    CHECK(body_sent);
}

TEST_CASE("h1: h2c 101 write honors the configured write budget", "[repro][h1][h2c]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
                "HTTP2-Settings: AAMAAABkAAQAAP__\r\n\r\n";
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 50ms;

    Router router;
    corosio::io_context context{1};
    h1::H2cUpgradeConfig h2c;
    h2c.context = &context;
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, h2c, &context);
    };
    CHECK(run_until_done(context, session, 1000ms));
}

TEST_CASE("h1: an expired read deadline surfaces as timed_out", "[repro][h1][controller]") {
    ScriptedStream stream;
    stream.in = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    stream.hold_reads->store(true);

    std::atomic<int> observed{99};
    corosio::io_context context{1};
    Router router;
    router.post("/", [&observed, &context](Request &req, Response &res) -> capy::task<void> {
        auto expire = [&res]() -> capy::task<> {
            co_await corosio::delay(20ms);
            (void)res.set_read_deadline(std::chrono::steady_clock::now());
        };
        capy::run_async(context.get_executor())(expire());
        auto [ec, chunk] = co_await req.body().read();
        (void)chunk;
        observed.store(ec == std::errc::timed_out ? 1 : (ec == std::errc::operation_canceled ? 2 : 0));
        res.status(200);
        co_await res.send("ok");
    });

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;

    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    (void)run_until_done(context, session, 1000ms);
    CHECK(observed.load() == 1);
}

namespace {

std::string sse_head(std::string_view extra = {}) {
    std::string head = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\n";
    head += extra;
    head += "\r\n";
    return head;
}

} // namespace

TEST_CASE("sse: a chunked body timeout is not reported as connection_reset", "[repro][client][sse]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = sse_head("transfer-encoding: chunked\r\n") + "a\r\ndata: hi\n\n\r\n";

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    options.request_timeout = 50ms;

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, sse] = co_await detail::sse_handshake(std::move(stream), *url, options);
        if (ec) {
            co_return ec;
        }
        auto [first_ec, first] = co_await sse->read();
        (void)first;
        if (first_ec) {
            co_return first_ec;
        }
        auto [second_ec, second] = co_await sse->read();
        (void)second;
        co_return second_ec;
    };
    CHECK(run_result(probe()) == std::errc::timed_out);
}

TEST_CASE("sse: a close-delimited body timeout is not reported as a clean EOF", "[repro][client][sse]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = sse_head();

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    options.request_timeout = 50ms;

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, sse] = co_await detail::sse_handshake(std::move(stream), *url, options);
        if (ec) {
            co_return ec;
        }
        auto [read_ec, event] = co_await sse->read();
        (void)event;
        co_return read_ec;
    };
    CHECK(run_result(probe()) == std::errc::timed_out);
}

TEST_CASE("sse: request_timeout is one absolute budget across head and body", "[repro][client][sse]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    const auto feed = stream.feed;
    const auto head = sse_head("transfer-encoding: chunked\r\n");

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    options.request_timeout = 200ms;

    corosio::io_context context{1};
    std::error_code observed{};
    std::chrono::milliseconds elapsed{0};
    auto started = std::chrono::steady_clock::now();

    auto driver = [&, feed]() -> capy::task<> {
        co_await corosio::delay(120ms);
        // A read parked under hold_reads still picks up `feed` and returns the
        // head, then parks again for the body.
        feed->append(head);
    };
    auto probe = [&]() -> capy::task<> {
        auto [ec, sse] = co_await detail::sse_handshake(std::move(stream), *url, options);
        if (!ec) {
            auto [read_ec, event] = co_await sse->read();
            (void)event;
            ec = read_ec;
        }
        observed = ec;
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        context.stop();
    };
    capy::run_async(context.get_executor())(driver());
    capy::run_async(context.get_executor())(probe());
    context.run();

    CHECK(observed == std::errc::timed_out);
    CHECK(elapsed < 280ms);
}

TEST_CASE("sse: a request_timeout head failure is timed_out, not response_head_timeout", "[repro][client][sse]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    options.request_timeout = 50ms;

    auto probe = [&]() -> capy::task<std::error_code> {
        auto [ec, sse] = co_await detail::sse_handshake(std::move(stream), *url, options);
        (void)sse;
        co_return ec;
    };
    CHECK(run_result(probe()) == std::errc::timed_out);
}

TEST_CASE("detail: a sub-millisecond remaining budget does not disable timeouts", "[repro][deadline]") {
    using namespace std::chrono;
    CHECK(detail::remaining_budget(std::nullopt).count() == 0);
    CHECK(detail::remaining_budget(std::chrono::steady_clock::now() - 1ms).count() == 0);
    // (0, 1ms) must become 1ms, not the "disabled" sentinel 0.
    CHECK(detail::remaining_budget(std::chrono::steady_clock::now() + 500us).count() == 1);
    CHECK(detail::remaining_budget(std::chrono::steady_clock::now() + 5ms).count() >= 4);
}

TEST_CASE("detail: cancelling a far-future deadline reclaims it promptly", "[repro][deadline]") {
    corosio::io_context context{1};
    auto queue = std::make_shared<detail::DeadlineQueue>(context);
    queue->start();

    const auto id = queue->schedule(std::chrono::steady_clock::now() + std::chrono::hours{1}, [] {});

    std::size_t pending = 99;
    std::size_t cancelled = 99;
    auto task = [&]() -> capy::task<> {
        // Let the run loop consume the schedule wake-up and park on the hour.
        co_await corosio::delay(20ms);
        queue->cancel(id);
        co_await corosio::delay(80ms);
        pending = queue->pending();
        cancelled = queue->cancelled();
        queue->stop();
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(pending == 0);
    CHECK(cancelled == 0);
}

TEST_CASE("detail: cancelling non-top deadlines reclaims them in place", "[repro][deadline]") {
    corosio::io_context context{1};
    auto queue = std::make_shared<detail::DeadlineQueue>(context);
    const auto now = std::chrono::steady_clock::now();
    const auto far = queue->schedule(now + std::chrono::hours{1}, [] {});
    const auto a = queue->schedule(now + std::chrono::minutes{10}, [] {});
    const auto b = queue->schedule(now + std::chrono::minutes{20}, [] {});
    (void)far;
    (void)a;
    (void)b;
    queue->cancel(a);
    queue->cancel(b);
    CHECK(queue->pending() == 1);
    CHECK(queue->cancelled() == 0);
    queue->cancel(far);
    CHECK(queue->pending() == 0);
}

TEST_CASE("detail: cancelling an already-fired deadline is a no-op", "[repro][deadline]") {
    corosio::io_context context{1};
    auto queue = std::make_shared<detail::DeadlineQueue>(context);
    queue->start();

    bool fired = false;
    const auto id = queue->schedule(std::chrono::steady_clock::now(), [&fired] { fired = true; });

    std::size_t cancelled = 99;
    auto task = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + 500ms;
        while (!fired && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(5ms);
        }
        co_await corosio::delay(20ms); // let the run loop finish popping
        queue->cancel(id);
        cancelled = queue->cancelled();
        queue->stop();
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(fired);
    CHECK(cancelled == 0);
}

TEST_CASE("h2: an open stream is not polled at the idle cadence", "[repro][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettings, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/slow");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(kHeaders, kEndStreamAndHeaders, 1, block);
    const auto reads = stream.read_calls;

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(500ms);
        res.status(200);
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.idle_timeout = 50ms;

    corosio::io_context context{1};
    std::size_t observed = 0;
    std::stop_source stop;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(350ms);
        observed = *reads;
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(driver());
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    capy::run_async(context.get_executor(), stop.get_token())(session());
    context.run();

    INFO("read calls in 350 ms: " << observed);
    // The preloaded frames need no read; the loop then parks on one read.
    // Any idle-cadence polling would show several more.
    CHECK(observed <= 2);
}

TEST_CASE("h2: websocket handshake timeout resets only its stream", "[repro][h2][ws]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettings, 0, 0, {});
    stream.in += h2_frame(kHeaders, kEndHeaders, 1, h2_websocket_connect_block());
    const auto gate = std::make_shared<std::atomic<bool>>(false);
    stream.write_gate = gate;

    std::atomic<int> accept_code{99};
    std::atomic<bool> accepted{false};
    Router router;
    router.route(Method::Connect, "/ws", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        (void)ws;
        accept_code.store(ec ? 1 : 0);
        accepted.store(true);
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 5000ms;
    limits.idle_timeout = 1000ms;
    limits.websocket_handshake_timeout = 50ms;

    corosio::io_context context{1};
    const auto out = stream.out;
    auto opener = [gate]() -> capy::task<> {
        co_await corosio::delay(100ms);
        gate->store(true);
    };
    std::stop_source stop;
    auto stopper = [&context, &stop]() -> capy::task<> {
        co_await corosio::delay(300ms);
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(opener());
    capy::run_async(context.get_executor())(stopper());
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    capy::run_async(context.get_executor(), stop.get_token())(session());
    context.run();

    CHECK(accepted.load());
    CHECK(accept_code.load() != 0);
    // RFC 9113 §5.4.2: the failed upgrade is a stream error. The already
    // queued 200 may reach the wire, but the stream must be reset and the
    // connection must not be torn down for it.
    const int rst = h2_rst_code(*out, 1);
    CHECK((rst == static_cast<int>(h2::H2_CANCEL) || rst == static_cast<int>(h2::H2_INTERNAL_ERROR)));
}

TEST_CASE("h2: idle timeout waits for buffered response bytes", "[repro][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    const auto gate = std::make_shared<std::atomic<bool>>(false);
    stream.write_gate = gate;

    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettings, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/big");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(kHeaders, kEndStreamAndHeaders, 1, block);

    const std::string body(32 * 1024, 'x');
    Router router;
    router.get("/big", [&body](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send(body);
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 1000ms;
    limits.idle_timeout = 50ms;

    corosio::io_context context{1};
    const auto out = stream.out;
    auto opener = [gate]() -> capy::task<> {
        co_await corosio::delay(200ms);
        gate->store(true);
    };
    capy::run_async(context.get_executor())(opener());
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    (void)run_until_done(context, session, 800ms);

    INFO("response bytes on the wire: " << out->size());
    // h2 DATA frame headers interrupt the body, so count its octets.
    CHECK(std::count(out->begin(), out->end(), 'x') >= static_cast<std::ptrdiff_t>(body.size()));
}

TEST_CASE("client: h2 ping health check matches the ACK payload", "[repro][client][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    const auto out = stream.out;
    const auto feed = stream.feed;

    ClientConfig config;
    config.read_idle_timeout = 200ms;
    config.ping_timeout = 200ms;
    config.idle_connection_timeout = 0ms;

    corosio::io_context context{1};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    bool wrong_ack_sent = false;
    bool usable_after = true;
    auto driver = [&]() -> capy::task<> {
        std::optional<std::string> payload;
        const auto deadline = std::chrono::steady_clock::now() + 1000ms;
        while (!payload && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(5ms);
            std::size_t offset = out->starts_with(h2::kH2ClientPreface) ? h2::kH2ClientPreface.size() : 0;
            while (offset + h2::kH2FrameHeaderSize <= out->size()) {
                const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
                const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) |
                                           (static_cast<std::size_t>(p[1]) << 8) | static_cast<std::size_t>(p[2]);
                if (offset + h2::kH2FrameHeaderSize + length > out->size()) {
                    break;
                }
                if (p[3] == static_cast<std::uint8_t>(h2::H2FrameType::Ping) && (p[4] & h2::H2_FLAG_ACK) == 0 &&
                    length == 8) {
                    payload = out->substr(offset + h2::kH2FrameHeaderSize, length);
                    break;
                }
                offset += h2::kH2FrameHeaderSize + length;
            }
        }
        if (payload) {
            std::string wrong = *payload;
            wrong[0] ^= 0xFF;
            feed->append(h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Ping), h2::H2_FLAG_ACK, 0, wrong));
            wrong_ack_sent = true;
        }
        co_await corosio::delay(300ms);
        usable_after = session->usable();
        session->close();
    };
    capy::run_async(context.get_executor())(driver());
    context.run();

    CHECK(wrong_ack_sent);
    // The unmatched ACK must not satisfy the health check; the session closes
    // one ping_timeout after the real PING (~400 ms), not a ping later.
    CHECK_FALSE(usable_after);
}

TEST_CASE("client: h2 stream deadline stops after a normal response", "[repro][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    std::string block;
    h2::hpack_append_status(block, 200);
    h2::hpack_append_literal(block, "content-length", "2");
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, block);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");

    ScriptedStream stream;
    stream.in = std::move(frames);

    corosio::io_context context{1};
    ClientConfig config;
    StreamOptions options;
    options.request_timeout = 50ms;

    std::error_code body_ec{};
    bool finished = false;
    std::error_code head_ec{};
    auto task = [&]() -> capy::task<> {
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(stream)), *url, options, config, true);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            context.stop();
            co_return;
        }
        for (;;) {
            auto [ec, chunk] = co_await transport->read_body();
            if (ec) {
                body_ec = ec;
                break;
            }
            if (chunk.eof) {
                finished = true;
                break;
            }
        }
        // Outlive request_timeout; the response is already complete.
        co_await corosio::delay(120ms);
        head_ec = co_await transport->read_head();
        transport->close();
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(finished);
    CHECK(body_ec == Error{});
    CHECK(head_ec == Error{});
}

TEST_CASE("h1: a parked body read observes an extended read deadline", "[repro][h1][controller]") {
    const auto scenario = [](bool with_context, std::chrono::milliseconds &elapsed) -> std::error_code {
        ScriptedStream stream;
        stream.in = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
        stream.hold_reads->store(true);
        const auto hold = stream.hold_reads;

        H1Limits limits;
        limits.idle_timeout = 0ms;
        limits.read_header_timeout = 1000ms;
        limits.read_timeout = 50ms;
        limits.write_timeout = 0ms;
        limits.write_byte_timeout = 0ms;

        corosio::io_context context{1};
        std::error_code observed{};
        Router router;
        router.post("/", [&](Request &req, Response &res) -> capy::task<void> {
            auto extend = [&res]() -> capy::task<> {
                co_await corosio::delay(20ms);
                (void)res.set_read_deadline(std::chrono::steady_clock::now() + 200ms);
            };
            capy::run_async(context.get_executor())(extend());
            const auto started = std::chrono::steady_clock::now();
            auto [ec, chunk] = co_await req.body().read();
            (void)chunk;
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
            observed = ec;
            hold->store(false); // let the session see EOF instead of parking
            res.status(200);
            co_await res.send("ok");
        });
        auto session = [&]() -> capy::task<> {
            co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt,
                                 with_context ? &context : nullptr);
        };
        (void)run_until_done(context, session, 1000ms);
        return observed;
    };

    std::chrono::milliseconds extended{};
    CHECK(scenario(true, extended) == std::errc::timed_out);
    CHECK(extended >= 180ms);

    // Without a worker context the read deadline is still baked into the read,
    // documenting the pre-fix behavior this change replaces.
    std::chrono::milliseconds fixed{};
    CHECK(scenario(false, fixed) == std::errc::timed_out);
    CHECK(fixed < 150ms);
}

TEST_CASE("h1: a parked response write observes an extended write deadline", "[repro][h1][controller]") {
    const auto scenario = [](bool with_context, std::chrono::milliseconds &elapsed) -> std::error_code {
        ScriptedStream stream;
        stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
        stream.write_gate = std::make_shared<std::atomic<bool>>(false);

        H1Limits limits;
        limits.idle_timeout = 0ms;
        limits.read_header_timeout = 1000ms;
        limits.read_timeout = 0ms;
        limits.write_timeout = 50ms;
        limits.write_byte_timeout = 0ms;

        corosio::io_context context{1};
        std::error_code observed{};
        Router router;
        router.get("/", [&](Request &, Response &res) -> capy::task<void> {
            auto extend = [&res]() -> capy::task<> {
                co_await corosio::delay(20ms);
                (void)res.set_write_deadline(std::chrono::steady_clock::now() + 200ms);
            };
            capy::run_async(context.get_executor())(extend());
            const auto started = std::chrono::steady_clock::now();
            res.status(200);
            res.content_type("text/plain");
            observed = co_await res.send("ok");
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        });
        auto session = [&]() -> capy::task<> {
            co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt,
                                 with_context ? &context : nullptr);
        };
        (void)run_until_done(context, session, 1000ms);
        return observed;
    };

    std::chrono::milliseconds extended{};
    CHECK(scenario(true, extended) == std::errc::timed_out);
    CHECK(extended >= 180ms);

    // The no-context fallback keeps the baked-in write deadline (pre-fix shape).
    std::chrono::milliseconds fixed{};
    CHECK(scenario(false, fixed) == std::errc::timed_out);
    CHECK(fixed < 150ms);
}

TEST_CASE("client: h2 request HEADERS honor write_byte_timeout", "[repro][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true);
    // Preface and SETTINGS are writes 0 and 1; the request HEADERS is write 2.
    stream.write_gate_after_calls = std::make_shared<std::size_t>(2);

    ClientConfig config;
    config.write_byte_timeout = 50ms;

    corosio::io_context context{1};
    std::error_code start_ec{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(stream)), *url, StreamOptions{}, config, false);
        start_ec = co_await transport->start(context);
        done = true;
        transport->close();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(600ms);
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(start_ec != Error{});
}

TEST_CASE("client: pooled h2 request HEADERS honor write_byte_timeout", "[repro][client][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    // Preface and SETTINGS are writes 0 and 1; the sent request is write 2.
    stream.write_gate_after_calls = std::make_shared<std::size_t>(2);

    ClientConfig config;
    config.write_byte_timeout = 50ms;

    corosio::io_context context{1};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    std::error_code result{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        co_await corosio::delay(10ms);
        auto [ec, response] = co_await session->request(Method::Get, "/", Headers{}, std::string{}, RequestOptions{});
        (void)response;
        result = ec;
        done = true;
        session->close();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(600ms);
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(result != Error{});
}

TEST_CASE("client: h2 request DATA honor write_byte_timeout", "[repro][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.write_gate_after_calls = std::make_shared<std::size_t>(std::numeric_limits<std::size_t>::max());
    const auto calls = stream.write_calls;
    const auto gate_calls = stream.write_gate_after_calls;

    ClientConfig config;
    config.write_byte_timeout = 50ms;

    corosio::io_context context{1};
    std::error_code write_ec{};
    bool started = false;
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(stream)), *url, StreamOptions{}, config, false);
        if (const auto ec = co_await transport->start(context)) {
            write_ec = ec;
            done = true;
            context.stop();
            co_return;
        }
        started = true;
        // Block from the next write on, then upload a DATA frame.
        *gate_calls = *calls;
        write_ec = co_await transport->write("data");
        done = true;
        transport->close();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(600ms);
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(started);
    CHECK(done);
    CHECK(write_ec != Error{});
}

TEST_CASE("limits: go_defaults matches net/http zero values", "[repro][limits]") {
    const auto h1 = H1Limits::go_defaults();
    CHECK(h1.effective_idle_timeout().count() == 0);
    CHECK(h1.effective_read_header_timeout().count() == 0);
    CHECK(h1.effective_read_timeout().count() == 0);
    CHECK(h1.effective_write_timeout().count() == 0);
    CHECK(h1.effective_write_byte_timeout().count() == 0);
    CHECK(h1.effective_websocket_read_timeout().count() == 0);
    CHECK(h1.effective_websocket_write_timeout().count() == 0);

    const auto h2 = H2Limits::go_defaults();
    CHECK(h2.effective_idle_timeout().count() == 0);
    CHECK(h2.effective_read_timeout().count() == 0);
    CHECK(h2.effective_write_timeout().count() == 0);
    CHECK(h2.effective_write_byte_timeout().count() == 0);
    // net/http always arms its fixed 2s first-SETTINGS guard, even with zero
    // config.
    CHECK(h2.effective_first_settings_timeout() == std::chrono::milliseconds{2000});
    CHECK(h2.effective_websocket_read_timeout().count() == 0);
    CHECK(h2.effective_websocket_write_timeout().count() == 0);
}
