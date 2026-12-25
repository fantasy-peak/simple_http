// Reproductions for MEDIUM findings in review_protocol_stack_2026-12-07.md.
// Each case drives the real h2 session and asserts the corrected wire behavior.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <boost/capy/io/any_stream.hpp>

#include <simple_http/client/stream.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/websocket/frame.h>
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
#include <simple_http/engine/h3/client.h>
#endif
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/websocket/upgrade.h>

#include "../support/ws_test_support.h"
#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

struct Frame {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t id = 0;
    std::string payload;
};

std::vector<Frame> parse_frames(std::string_view out) {
    std::vector<Frame> frames;
    for (std::size_t offset = 0; offset + 9 <= out.size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + 9 + length > out.size()) {
            break;
        }
        frames.push_back(Frame{p[3], p[4],
                               (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                   (static_cast<std::uint32_t>(p[7]) << 8) | p[8],
                               std::string(out.substr(offset + 9, length))});
        offset += 9 + length;
    }
    return frames;
}

bool has_rst(std::string_view out, std::uint32_t id, std::uint32_t code) {
    for (const auto &frame : parse_frames(out)) {
        if (frame.type == 3 && frame.id == id && frame.payload.size() == 4 && h2::read_u32(frame.payload, 0) == code) {
            return true;
        }
    }
    return false;
}

std::uint32_t goaway_code(std::string_view out) {
    for (const auto &frame : parse_frames(out)) {
        if (frame.type == 7 && frame.payload.size() >= 8) {
            return h2::read_u32(frame.payload, 4);
        }
    }
    return 0xFFFFFFFFU;
}

std::uint64_t window_update_total(std::string_view out, std::uint32_t id) {
    std::uint64_t total = 0;
    for (const auto &frame : parse_frames(out)) {
        if (frame.type == 8 && frame.id == id && frame.payload.size() == 4) {
            total += h2::read_u32(frame.payload, 0);
        }
    }
    return total;
}

std::string head_block(std::string_view method, std::string_view path, std::string_view content_length = {}) {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "localhost");
    if (!content_length.empty()) {
        h2::hpack_append_literal(block, "content-length", content_length);
    }
    return block;
}

} // namespace

TEST_CASE("repro M-201: DATA on a closed stream returns connection credit", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});                        // SETTINGS
    input += h2_frame(1, 0x5, 1, head_block("GET", "/x")); // HEADERS END_STREAM
    input += h2_frame(0, 0, 1, "abcd");                    // DATA after END_STREAM
    stream.in = std::move(input);

    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{50});
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    const auto out = stream.out;
    std::stop_source stop;
    auto watchdog = [&context, &stop]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{400});
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor(),
                    stop.get_token())(h2::session(std::move(stream), router, limits, "peer", context));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(window_update_total(*out, 0) >= 4);
}

TEST_CASE("repro M-202: RST must not credit unread bytes twice", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    const std::string chunk(16384, 'x');
    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});                                  // SETTINGS
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x", "32768")); // HEADERS
    input += h2_frame(0, 0, 1, chunk);                               // DATA
    input += h2_frame(0, 0, 1, chunk);                               // DATA
    input += h2_frame(3, 0, 1, std::string("\0\0\0\x08", 4));        // RST(CANCEL)
    stream.in = std::move(input);

    std::atomic<bool> read_done{false};
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{50});
        for (;;) {
            auto [ec, result] = co_await req.body().read();
            if (ec || result.eof) {
                break;
            }
        }
        read_done.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    // Pin the connection window to the RFC default: the initial raise is
    // asserted elsewhere, and this case counts only the credit returned on RST.
    limits.initial_connection_window = h2_default_window;

    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{400},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(read_done.load());
    // The frame bytes are credited once when the stream is reset, not again
    // when the handler drains whatever the queue still holds.
    CHECK(window_update_total(*out, 0) == 32768);
}

TEST_CASE("repro M-204a: END_STREAM HEADERS with a nonzero content-length is malformed", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x5, 1, head_block("POST", "/x", "100"));
    stream.in = std::move(input);

    std::atomic<bool> handled{false};
    std::error_code body_ec;
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)body;
        body_ec = ec;
        handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK_FALSE(handled.load());
    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("repro M-204b: trailers END_STREAM with a short body is malformed", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string trailers;
    h2::hpack_append_literal(trailers, "x-check", "yes");
    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x", "100"));
    input += h2_frame(0, 0, 1, "abc");
    input += h2_frame(1, 0x5, 1, trailers);
    stream.in = std::move(input);

    std::error_code body_ec;
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)body;
        body_ec = ec;
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(body_ec == std::errc::protocol_error);
    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("repro M-205: a complete response resets the stream with NO_ERROR", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x", "10")); // body never sent
    stream.in = std::move(input);

    Router router;
    router.post("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(has_rst(*out, 1, 0)); // NO_ERROR
    CHECK_FALSE(has_rst(*out, 1, h2::H2_CANCEL));
}

TEST_CASE("M-206a: WU=0 follows Go's stream-error rule", "[repro][h2][medium][go-parity]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(8, 0, 5, std::string("\0\0\0\0", 4)); // idle stream 5
    stream.in = std::move(input);

    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{200},
                        h2::session(std::move(stream), router, limits, "peer", context));

    // Go's frame parser turns increment 0 into a stream error before the
    // idle-stream check, so the stream is reset and no GOAWAY is sent.
    CHECK(has_rst(*out, 5, h2::H2_PROTOCOL_ERROR));
    CHECK(goaway_code(*out) == 0xFFFFFFFFU);
}

TEST_CASE("M-206b: PRIORITY size error matches Go's connection-level handling", "[repro][h2][medium][go-parity]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x"));
    input += h2_frame(2, 0, 1, std::string(4, '\0')); // PRIORITY, wrong length
    stream.in = std::move(input);

    Router router;
    router.post("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{200});
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    // RFC 9113 §6.3 asks for a stream error, but Go's frame parser returns a
    // connection error and the existing conformance suite pins that behavior.
    CHECK(goaway_code(*out) == h2::H2_FRAME_SIZE_ERROR);
    CHECK_FALSE(has_rst(*out, 1, h2::H2_FRAME_SIZE_ERROR));
}

TEST_CASE("M-206c: HEADERS on a closed stream matches Go's connection error", "[repro][h2][medium][go-parity]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    const std::string trailer_block = std::string("\x44\x02/y", 4); // (:path, /y) inserted
    std::string stream3_block;
    stream3_block += static_cast<char>(0x83); // :method POST
    stream3_block += static_cast<char>(0x86); // :scheme http
    stream3_block += static_cast<char>(0xBE); // dynamic index 62
    stream3_block += static_cast<char>(0x01); // :authority literal
    stream3_block += static_cast<char>(0x09);
    stream3_block += "localhost";

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x5, 1, head_block("GET", "/x"));    // stream 1 ends
    input += h2_frame(3, 0, 1, std::string("\0\0\0\x08", 4)); // RST: stream 1 closed
    input += h2_frame(1, 0x5, 1, trailer_block);              // HEADERS on closed stream
    input += h2_frame(1, 0x4, 3, stream3_block);              // references dynamic entry
    stream.in = std::move(input);

    std::atomic<bool> y_handled{false};
    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{200});
        res.status(200);
        co_await res.send("x\n");
    });
    router.post("/y", [&](Request &, Response &res) -> capy::task<void> {
        y_handled.store(true);
        res.status(200);
        co_await res.send("y\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h2::session(std::move(stream), router, limits, "peer", context));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    // Go rejects a HEADERS frame for a stream below maxClientStreamID with a
    // connection-level PROTOCOL_ERROR (h2_bundle.go processHeaders).
    CHECK_FALSE(y_handled.load());
    CHECK(goaway_code(*out) == h2::H2_PROTOCOL_ERROR);
}

TEST_CASE("repro M-206d: trailers without END_STREAM are a stream error", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string trailers;
    h2::hpack_append_literal(trailers, "x-check", "yes");
    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x"));
    input += h2_frame(1, 0x4, 1, trailers); // trailing HEADERS without END_STREAM
    stream.in = std::move(input);

    Router router;
    router.post("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{200});
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("repro M-207: SETTINGS initial-window change must not overflow a stream window", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    constexpr std::uint32_t increment = 2147483647U - 65535U;
    std::string window_update;
    h2::append_u32(window_update, increment);

    std::string settings;
    settings.push_back('\0');
    settings.push_back('\x04');      // SETTINGS_INITIAL_WINDOW_SIZE
    h2::append_u32(settings, 65536); // +1 over the initial window

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, head_block("POST", "/x"));
    input += h2_frame(8, 0, 1, window_update);
    input += h2_frame(4, 0, 0, settings);
    stream.in = std::move(input);

    Router router;
    router.post("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{200});
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(goaway_code(*out) == h2::H2_FLOW_CONTROL_ERROR);
}

capy::task<> one_h2_get(std::shared_ptr<detail::H2ClientSession> session) {
    (void)co_await session->request(Method::Get, "/x", Headers{}, std::string{}, RequestOptions{});
}

capy::task<> one_h2_get_counted(std::shared_ptr<detail::H2ClientSession> session, std::atomic<int> *finished) {
    (void)co_await session->request(Method::Get, "/x", Headers{}, std::string{}, RequestOptions{});
    ++*finished;
}

TEST_CASE("M-104: read_header_timeout bounds a dribbled request head", "[repro][h1][medium]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n"; // no terminating blank line
    stream.hold_reads->store(true);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{50};
    limits.read_timeout = std::chrono::milliseconds{0};

    Router router;
    corosio::io_context context{1};
    std::atomic<bool> finished{false};
    auto session_task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer");
        finished.store(true);
        co_return;
    };
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{300});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(finished.load());
}

TEST_CASE("M-105: write_timeout stops a client that never reads", "[repro][h1][medium]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{50};

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok");
    });
    corosio::io_context context{1};
    std::atomic<bool> finished{false};
    auto session_task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer");
        finished.store(true);
        co_return;
    };
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{300});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(finished.load());
}

TEST_CASE("M-102: read_timeout bounds an Expect body the client never sends", "[repro][h1][medium]") {
    ScriptedStream stream;
    stream.in = "POST /x HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\ncontent-length: 10\r\n\r\n";
    stream.hold_reads->store(true);

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{100};

    Router router;
    router.post("/x", [](Request &req, Response &res) -> capy::task<void> {
        co_await res.begin();
        (void)co_await req.body().read();
        co_await res.finish("done");
    });
    corosio::io_context context{1};
    std::atomic<bool> finished{false};
    auto session_task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer");
        finished.store(true);
        co_return;
    };
    // Covers the 100 ms read timeout plus the default 500 ms rst-avoidance
    // delay (the unread body triggers a lingering close).
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{900});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(finished.load());
}

namespace {
class TrailerSink final : public ResponseSink {
  public:
    Headers finished_trailers;

    capy::task<Error> send_head(int, Headers, std::optional<std::size_t>, bool, const Headers &) override {
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    capy::task<Error> finish_body(std::string_view, Headers trailers) override {
        finished_trailers = std::move(trailers);
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
};
} // namespace

TEST_CASE("repro M-303: bodyless responses drop trailers", "[repro][response][medium]") {
    TrailerSink sink;
    Response response(sink, false);
    response.status(204).trailer("x-check", "yes");
    CHECK(run_result(response.send("")) == Error{});
    CHECK(sink.finished_trailers.fields().empty());
}

TEST_CASE("repro M-601: a large known-length body is not buffered whole", "[repro][compress][medium]") {
    CaptureSink inner;
    CompressionConfig config;
    config.enabled = true;
    config.max_buffer_bytes = 1024;
    CompressingSink sink(inner, config, "gzip");

    Headers headers;
    headers.add("content-type", "text/plain");
    constexpr std::size_t kSize = 10 * 1024 * 1024;
    const auto head_ec = run_result(sink.send_head(200, headers, kSize, false, Headers{}));
    CHECK(head_ec == Error{});
    // Streaming compression reaches the inner sink immediately; whole-body
    // buffering would not have sent the head yet.
    CHECK(inner.started);

    const std::string chunk(1024 * 1024, 'x');
    CHECK(run_result(sink.write_body(chunk)) == Error{});
    CHECK(run_result(sink.finish_body({}, Headers{})) == Error{});
}

TEST_CASE("repro M-402: h1 WS cancel wakes a blocked read", "[repro][ws][medium]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    stream.hold_reads->store(true);

    Router router;
    Request *request = nullptr;
    std::atomic<bool> woke{false};
    std::error_code read_ec{};
    ws_test::ws(router, "/chat", [&](Request &req, WebSocket &ws) -> capy::task<void> {
        request = &req;
        auto [ec, message] = co_await ws.read();
        (void)message;
        read_ec = ec;
        woke.store(true);
        co_return;
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{1000};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    auto session_task = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer");
        co_return;
    };
    auto canceller = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{50});
        if (request != nullptr) {
            request->cancel();
        }
        co_await corosio::delay(std::chrono::milliseconds{200});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(canceller());
    context.run();

    CHECK(woke.load());
    CHECK(read_ec == std::errc::operation_canceled);
}

TEST_CASE("M-405: WS origin defaults to same-origin, check_origin overrides it", "[repro][ws][medium]") {
    const auto request = [](std::vector<std::pair<std::string, std::string>> fields) {
        return make_request("/chat", Method::Get, std::move(fields));
    };
    const auto allow_app = [](const Request &req) {
        const auto origin = req.header(field::origin);
        return !origin.has_value() || *origin == "https://app.example.com";
    };

    CHECK(websocket_default_origin_allowed(*request({{"host", "example.com"}}))); // no Origin
    CHECK(websocket_default_origin_allowed(*request({{"host", "example.com"}, {"origin", "https://example.com"}})));
    CHECK_FALSE(
        websocket_default_origin_allowed(*request({{"host", "example.com"}, {"origin", "https://evil.example"}})));
    CHECK(allow_app(*request({{"host", "example.com"}, {"origin", "https://app.example.com"}})));
    CHECK_FALSE(allow_app(*request({{"host", "example.com"}, {"origin", "https://evil.example"}})));
}

TEST_CASE("M-406/M-403: WS parser treats 0 as unlimited and reports TooLarge", "[repro][ws][medium]") {
    std::string frame;
    frame.push_back(static_cast<char>(0x81)); // FIN | text
    frame.push_back(static_cast<char>(0x85)); // masked | length 5
    const std::array<unsigned char, 4> mask{1, 2, 3, 4};
    frame.append(reinterpret_cast<const char *>(mask.data()), mask.size());
    const std::string payload = "hello";
    for (std::size_t i = 0; i < payload.size(); ++i) {
        frame.push_back(static_cast<char>(payload[i] ^ mask[i % mask.size()]));
    }

    WebSocketFrameParser unlimited(0);
    unlimited.append(frame);
    WebSocketFrame f;
    CHECK(unlimited.next(f) == WebSocketFrameParser::Status::Frame);
    CHECK(f.payload == "hello");

    WebSocketFrameParser small(2);
    small.append(frame);
    CHECK(small.next(f) == WebSocketFrameParser::Status::TooLarge);
}

TEST_CASE("repro M-101: invalid Host values are rejected like Go", "[repro][h1][medium]") {
    auto status_for = [](std::string host_line) {
        ScriptedStream stream;
        stream.in = "GET /plain HTTP/1.1\r\n" + std::move(host_line) + "\r\n";
        Router router;
        router.get("/plain", [](Request &, Response &res) -> capy::task<void> {
            res.status(200);
            co_await res.send("ok");
        });
        H1Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{100};
        const auto out = stream.out;
        run_void(h1::session(std::move(stream), router, limits, "peer"));
        if (out->find("HTTP/1.1 400") != std::string::npos) {
            return 400;
        }
        if (out->find("HTTP/1.1 200") != std::string::npos) {
            return 200;
        }
        return 0;
    };

    CHECK(status_for("Host: a b\r\n") == 400);
    CHECK(status_for("Host: a@b\r\n") == 400);
    CHECK(status_for("Host:\r\n") == 200); // Go accepts an empty Host value
}

TEST_CASE("repro M-107: 1xx cannot be sent as a final response", "[repro][response][medium]") {
    CaptureSink sink;
    Response response(sink, false);
    response.status(103);
    const auto ec = run_result(response.send("x"));
    CHECK(ec == make_error_code(std::errc::invalid_argument));
    CHECK_FALSE(sink.started);
    CHECK(sink.body.empty());
}

TEST_CASE("repro M-503: h2 starts with Go's 100-stream cap", "[repro][client][h2][medium]") {
    ScriptedStream scripted;
    auto out = scripted.out;
    scripted.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    scripted.hold_reads = std::make_shared<std::atomic<bool>>(true);

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    std::atomic<int> finished{0};
    for (int i = 0; i < 150; ++i) {
        capy::run_async(context.get_executor())(one_h2_get_counted(session, &finished));
    }
    std::size_t headers = 0;
    auto probe = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{100});
        std::string_view wire{*out};
        wire.remove_prefix(h2::kH2ClientPreface.size());
        for (const auto &frame : parse_frames(wire)) {
            if (frame.type == 1) {
                ++headers;
            }
        }
        session->close();
        // Let every parked request observe the close before stopping the loop.
        for (int i = 0; i < 1000 && finished.load() < 150; ++i) {
            (void)co_await corosio::delay(std::chrono::milliseconds{1});
        }
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(probe());
    context.run();

    CHECK(headers == 100); // Go's http2initialMaxConcurrentStreams
}

capy::task<> one_h2_post(std::shared_ptr<detail::H2ClientSession> session, std::string body, RequestOptions options) {
    (void)co_await session->request(Method::Post, "/x", Headers{}, std::move(body), options);
}

TEST_CASE("repro M-507: waiting for the h2 write lock is not a body timeout", "[repro][client][h2][medium]") {
    ScriptedStream scripted;
    auto out = scripted.out;
    auto gate = std::make_shared<std::atomic<bool>>(true);
    const auto feed = scripted.feed;
    scripted.write_gate = gate;
    scripted.hold_reads = std::make_shared<std::atomic<bool>>(true);
    scripted.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    RequestOptions options;
    options.idle_timeout = std::chrono::milliseconds{20};
    // Stream 1 uploads until the 65535-byte stream window is exhausted, then
    // parks waiting for WINDOW_UPDATE without holding the write lock.
    capy::run_async(context.get_executor())(one_h2_post(session, std::string(100000, 'x'), options));

    bool usable = false;
    auto watcher = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{500};
        std::size_t uploaded = 0;
        while (uploaded < 65535 && std::chrono::steady_clock::now() < deadline) {
            uploaded = 0;
            std::string_view wire{*out};
            if (wire.size() >= h2::kH2ClientPreface.size()) {
                wire.remove_prefix(h2::kH2ClientPreface.size());
                for (const auto &frame : parse_frames(wire)) {
                    if (frame.type == 0 && frame.id == 1) {
                        uploaded += frame.payload.size();
                    }
                }
            }
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        co_await corosio::delay(std::chrono::milliseconds{5}); // let stream 1 park on its window
        gate->store(false);
        // Stream 3 acquires the write lock and blocks inside write_some.
        capy::run_async(context.get_executor())(one_h2_get(session));
        co_await corosio::delay(std::chrono::milliseconds{5});
        // Wake stream 1's sender; it now waits for the lock held by stream 3.
        *feed = h2_frame(8, 0, 0, std::string("\0\0\xff\xff", 4)) + h2_frame(8, 0, 1, std::string("\0\0\xff\xff", 4));
        co_await corosio::delay(std::chrono::milliseconds{60});
        usable = session->usable();
        gate->store(true);
        session->close();
        // Let the parked requests observe the close before stopping the loop.
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watcher());
    context.run();

    CHECK(usable);
}

TEST_CASE("repro M-506: max_header_bytes=0 means no h2 header-list limit", "[repro][client][h2][medium]") {
    std::string block;
    h2::hpack_append_literal(block, ":status", "200");
    for (int i = 0; i < 100; ++i) {
        h2::hpack_append_literal(block, "x-h" + std::to_string(i), std::string(1000, 'v'));
    }
    ScriptedStream scripted;
    scripted.hold_reads = std::make_shared<std::atomic<bool>>(true);
    scripted.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    {
        constexpr std::size_t kMaxFrame = 16384;
        std::size_t offset = 0;
        bool first = true;
        while (offset < block.size()) {
            const std::size_t chunk = std::min(kMaxFrame, block.size() - offset);
            const bool last = offset + chunk == block.size();
            std::uint8_t flags = 0;
            if (first) {
                flags |= 0x1; // END_STREAM on HEADERS
            }
            if (last) {
                flags |= 0x4; // END_HEADERS
            }
            const auto type = first ? h2::H2FrameType::Headers : h2::H2FrameType::Continuation;
            scripted.in += h2_frame(static_cast<std::uint8_t>(type), flags, 1, block.substr(offset, chunk));
            first = false;
            offset += chunk;
        }
    }

    corosio::io_context context{1};
    ClientConfig config;
    config.max_header_bytes = 0;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    Error ec{};
    int status = 0;
    std::size_t fields = 0;
    auto request = [&]() -> capy::task<> {
        auto [request_ec, response] =
            co_await session->request(Method::Get, "/", Headers{}, std::string{}, RequestOptions{});
        ec = request_ec;
        status = response.status;
        fields = response.headers.fields().size();
        session->close();
        // Let the parked requests observe the close before stopping the loop.
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(request());
    context.run();

    CHECK(ec == Error{});
    CHECK(status == 200);
    CHECK(fields >= 100);
}

TEST_CASE("M-509: h3 response field names must be lowercase", "[repro][client][h3][medium]") {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    CHECK(h3::detail::h3_valid_response_field_name("content-type"));
    CHECK_FALSE(h3::detail::h3_valid_response_field_name("Content-Type"));
    CHECK_FALSE(h3::detail::h3_valid_response_field_name("bad name"));
#else
    SUCCEED("HTTP/3 disabled");
#endif
}

TEST_CASE("repro M-505: expect-continue skips non-100 interim responses", "[repro][client][medium]") {
    ScriptedStream scripted;
    scripted.in = "HTTP/1.1 103 Early Hints\r\nlink: </style.css>\r\n\r\n"
                  "HTTP/1.1 100 Continue\r\n\r\n"
                  "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";

    ClientStream stream(capy::any_stream(std::move(scripted)), Method::Post, /*request_chunked=*/true,
                        /*expect_continue=*/true);
    std::error_code write_ec;
    std::error_code head_ec;
    int status = 0;
    run_void([&]() -> capy::task<> {
        write_ec = co_await stream.write("body");
        if (!write_ec) {
            head_ec = co_await stream.read_head();
            status = stream.status();
        }
        co_return;
    }());

    CHECK(write_ec == std::error_code{});
    CHECK(head_ec == std::error_code{});
    CHECK(status == 200);
}

TEST_CASE("repro M-203: a reset waiting stream frees its stream-table slot", "[repro][h2][medium]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    // Rapid reset opens a slot in the wire table while the handler keeps its
    // executing slot, so stream 3 is accepted but queued.
    std::string first{h2::kH2ClientPreface};
    first += h2_frame(4, 0, 0, {});                                   // SETTINGS
    first += h2_frame(1, 0x4, 1, head_block("POST", "/slow"));        // HEADERS, handler blocks
    first += h2_frame(3, 0, 1, std::string("\0\0\0\x08", 4));         // RST stream 1
    first += h2_frame(1, 0x5, 3, head_block("GET", "/x"));            // HEADERS, queued
    first += h2_frame(8, 0, 3, std::string("\0\0\0\0", 4));           // WU=0: reset queued stream
    const auto second = h2_frame(1, 0x5, 5, head_block("GET", "/x")); // arrives after the handler returns

    stream.in = first;
    const auto feed = stream.feed;
    const auto hold = stream.hold_reads;

    std::atomic<bool> x5_handled{false};
    Router router;
    router.post("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{100});
        res.status(200);
        co_await res.send("slow\n");
    });
    router.get("/x", [&](Request &, Response &res) -> capy::task<void> {
        x5_handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.max_concurrent_streams = 1;
    limits.max_queued_streams = 10;

    corosio::io_context context{1};
    const auto out = stream.out;
    auto deliver_second = [&, feed, hold]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{250});
        *feed = second;
        hold->store(false);
        co_return;
    };
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{600});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h2::session(std::move(stream), router, limits, "peer", context));
    capy::run_async(context.get_executor())(deliver_second());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(x5_handled.load());
    CHECK_FALSE(has_rst(*out, 5, 7)); // REFUSED_STREAM
}
