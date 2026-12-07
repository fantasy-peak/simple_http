// Reproductions for the HIGH findings in review_protocol_stack_2026-12-07.md.
// Each case drives the real session/facade and asserts the corrected contract;
// it is expected to fail before the corresponding fix.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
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

#include <simple_http/client.h>
#include <simple_http/detail/h1_session.h>
#include <simple_http/detail/h2_session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/response.h>
#include <simple_http/router.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

// Returns true when `out` carries a HEADERS frame for `stream_id`.
bool has_headers_on(std::string_view out, std::uint32_t stream_id, std::size_t start = 0) {
    for (std::size_t offset = start; offset + 9 <= out.size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        const std::uint8_t type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
        if (offset + 9 + length > out.size()) {
            return false;
        }
        if (type == 1 && id == stream_id) {
            return true;
        }
        offset += 9 + length;
    }
    return false;
}

std::string text_block(std::string_view method, std::string_view scheme, std::string_view path) {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", scheme);
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "localhost");
    return block;
}

} // namespace

TEST_CASE("repro H-04: h1 chunked body read after EOF is idempotent", "[repro][h1][high]") {
    ScriptedStream stream;
    stream.in = "POST /x HTTP/1.1\r\nhost: h\r\ntransfer-encoding: chunked\r\n\r\n"
                "5\r\nhello\r\n0\r\n\r\n";
    stream.hold_reads->store(true); // a second read would park waiting for the next request

    std::atomic<bool> done{false};
    std::error_code second_ec{};
    bool second_eof = false;
    bool second_has_data = false;

    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        (void)co_await req.body().read_all();
        auto [ec, result] = co_await req.body().read();
        second_ec = ec;
        second_eof = result.eof;
        second_has_data = !result.data.empty();
        done.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{100};

    corosio::io_context context{1};
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{600});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h1::session(std::move(stream), router, limits, "peer"));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done.load());
    CHECK(second_ec == std::error_code{});
    CHECK(second_eof);
    CHECK_FALSE(second_has_data);
}

TEST_CASE("repro H-05: an invalid status does not defeat the 500 fallback", "[repro][response][high]") {
    ScriptedStream stream;
    stream.in = "GET /x HTTP/1.1\r\nhost: h\r\n\r\n";
    stream.hold_reads->store(true);

    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(600); // invalid; the session must still answer with a 500
        co_return;
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{100};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h1::session(std::move(stream), router, limits, "peer"));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(out->find("HTTP/1.1 500") != std::string::npos);
}

TEST_CASE("repro H-01: empty HTTP/2 DATA frames are not delivered as body chunks", "[repro][h2][high]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    constexpr int kEmptyFrames = 200;
    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});                                 // SETTINGS
    input += h2_frame(1, 0x4, 1, text_block("POST", "http", "/x")); // HEADERS, no END_STREAM
    for (int i = 0; i < kEmptyFrames; ++i) {
        input += h2_frame(0, 0, 1, {}); // zero-length DATA
    }
    input += h2_frame(0, 0x1, 1, {}); // empty DATA, END_STREAM
    stream.in = std::move(input);

    std::atomic<bool> done{false};
    int empty_chunks = 0;
    int total_chunks = 0;

    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{50}); // let every frame queue first
        for (;;) {
            auto [ec, result] = co_await req.body().read();
            if (ec || result.eof) {
                break;
            }
            ++total_chunks;
            if (result.data.empty()) {
                ++empty_chunks;
            }
        }
        done.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    auto watchdog = [&context]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{1000});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h2::session(std::move(stream), router, limits, "peer", context));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done.load());
    CHECK(empty_chunks == 0);
    CHECK(total_chunks == 0);
}

TEST_CASE("repro H-03: HTTP/2 decodes HEADERS for an already ended stream", "[repro][h2][high]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    // Trailing HEADERS on stream 1: literal with incremental indexing, name
    // ":path" (static index 4), value "/y". This must reach the HPACK decoder
    // even though stream 1 already ended.
    const std::string trailer_block = std::string("\x44\x02/y", 4);
    // Stream 3: :method POST, :scheme http, :path from dynamic index 62, :authority.
    std::string stream3_block;
    stream3_block += static_cast<char>(0x83); // :method POST
    stream3_block += static_cast<char>(0x86); // :scheme http
    stream3_block += static_cast<char>(0xBE); // indexed, dynamic entry 62
    stream3_block += static_cast<char>(0x01); // literal, name index 1
    stream3_block += static_cast<char>(0x09);
    stream3_block += "localhost";

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});                                // SETTINGS
    input += h2_frame(1, 0x5, 1, text_block("GET", "http", "/x")); // HEADERS END_STREAM
    input += h2_frame(1, 0x5, 1, trailer_block);                   // illegal trailing HEADERS
    input += h2_frame(1, 0x4, 3, stream3_block);                   // HEADERS, END_HEADERS
    stream.in = std::move(input);

    std::atomic<bool> y_handled{false};
    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{300});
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
        co_await corosio::delay(std::chrono::milliseconds{800});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(h2::session(std::move(stream), router, limits, "peer", context));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(y_handled.load());
    CHECK(has_headers_on(*out, 3));
}

TEST_CASE("repro H-02a: h2 writer failure wakes a reader parked at the high-water mark", "[repro][h2][high]") {
    ScriptedStream stream;
    auto gate = std::make_shared<std::atomic<bool>>(false);
    auto fail = std::make_shared<std::atomic<bool>>(false);
    stream.write_gate = gate;
    stream.write_fail = fail;
    stream.hold_reads->store(true);

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {}); // SETTINGS
    const std::string ping_payload(8, '\0');
    for (int i = 0; i < 130000; ++i) {
        input += h2_frame(6, 0, 0, ping_payload); // PING -> 17-byte ACK each
    }
    stream.in = std::move(input);

    std::atomic<bool> finished{false};
    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    auto session_task = [&]() -> capy::task<> {
        co_await h2::session(std::move(stream), router, limits, "peer", context);
        finished.store(true);
        co_return;
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{400});
        fail->store(true);
        gate->store(true);
        co_await corosio::delay(std::chrono::milliseconds{600});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(finished.load());
}

TEST_CASE("repro H-02b: h2 read-side close cancels a parked writer", "[repro][h2][high]") {
    ScriptedStream stream;
    auto gate = std::make_shared<std::atomic<bool>>(false);
    stream.write_gate = gate;

    std::string input{h2::kH2ClientPreface};
    input += h2_frame(4, 0, 0, {});                   // SETTINGS
    input += h2_frame(7, 0, 0, std::string(8, '\0')); // GOAWAY: peer asks to stop
    stream.in = std::move(input);

    std::atomic<bool> finished{false};
    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    auto session_task = [&]() -> capy::task<> {
        co_await h2::session(std::move(stream), router, limits, "peer", context);
        finished.store(true);
        co_return;
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{1500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(session_task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(finished.load());
}

TEST_CASE("repro H-07: h2 cancel of a fully written request sends RST_STREAM", "[repro][client][h2][high]") {
    ScriptedStream scripted;
    auto out = scripted.out;
    scripted.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    scripted.hold_reads = std::make_shared<std::atomic<bool>>(true);

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    std::stop_source stop;
    Error result{};
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Get, "/", Headers{}, std::string{}, RequestOptions{});
        (void)response;
        result = ec;
        co_return;
    };
    auto watcher = [&]() -> capy::task<> {
        while (!has_headers_on(*out, 1, h2::kH2ClientPreface.size())) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor(), stop.get_token())(request());
    capy::run_async(context.get_executor())(watcher());
    context.run();

    CHECK(result == capy::cond::canceled);
    // Parse past the client preface; the RST must target stream 1 with CANCEL.
    bool saw_cancel = false;
    std::string_view wire{*out};
    wire.remove_prefix(h2::kH2ClientPreface.size());
    for (std::size_t offset = 0; offset + 9 <= wire.size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(wire.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        const std::uint8_t type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
        if (offset + 9 + length > wire.size()) {
            break;
        }
        if (type == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && id == 1 && length == 4 &&
            h2::read_u32(wire.substr(offset + 9, 4), 0) == 8) {
            saw_cancel = true;
        }
        offset += 9 + length;
    }
    CHECK(saw_cancel);
}
