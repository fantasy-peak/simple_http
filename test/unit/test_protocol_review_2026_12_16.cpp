// Independent protocol review reproductions (2026-12-16).
// Each case drives the real library code and asserts the corrected contract.
// Behavior is cross-checked against Go net/http where applicable.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/client/client.h>
#include <simple_http/client/stream.h>
#include <simple_http/encoding/compression.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/proxy/websocket.h>
#include <simple_http/proxy/websocket_tunnel.h>
#include <simple_http/server/server.h>
#include <simple_http/sse/stream.h>
#include <simple_http/websocket/deflate.h>
#include <simple_http/websocket/upgrade.h>
#include <simple_http/websocket/websocket.h>

#include "../support/ws_test_support.h"
#include "coro_test_support.h"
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

std::string h2_head_block(std::string_view method, std::string_view path, std::string_view authority = "localhost") {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    if (!authority.empty()) {
        h2::hpack_append_literal(block, ":authority", authority);
    }
    return block;
}

class FailingFinishSink final : public ResponseSink {
  public:
    bool closed = false;
    capy::task<Error> send_head(int, Headers, std::optional<std::size_t>, bool) override { co_return Error{}; }
    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    capy::task<Error> finish_body(std::string_view) override { co_return make_error_code(std::errc::io_error); }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return !closed; }
    void close_after() noexcept override { closed = true; }
};

} // namespace

// ---------------------------------------------------------------------------
// Shared / server HTTP/1.1
// ---------------------------------------------------------------------------

TEST_CASE("review20261216: Request::cookie sees later Cookie header fields", "[review20261216][h1][cookie]") {
    Headers headers;
    headers.add("Cookie", "a=1");
    headers.add("Cookie", "sid=abc");
    Request req(Method::Get, "GET", Version::Http11, "/", std::move(headers), Body(Body::Reader{}), "peer", true);
    CHECK(req.cookie("sid") == "abc");
    CHECK(req.cookie("a") == "1");
}

TEST_CASE("review20261216: Response::finish closes the sink when finish_body fails", "[review20261216][response][h1]") {
    FailingFinishSink sink;
    Response response(sink, false);
    response.status(200).content_type("text/plain");
    CHECK(run_result(response.begin()) == Error{});
    CHECK(run_result(response.finish("tail")) == std::errc::io_error);
    CHECK(sink.closed);
}

TEST_CASE("review20261216: compression HEAD matches GET for non-200 statuses", "[review20261216][compress][h1]") {
    CaptureSink inner;
    inner.head = true;
    CompressionConfig config;
    config.enabled = true;
    config.min_bytes = 1;
    config.max_buffer_bytes = 0;
    CompressingSink sink(inner, config, "gzip");
    Response response(sink, true);
    response.status(404).content_type("text/html");
    const std::string body(2048, 'a');
    CHECK(run_result(response.send(body)) == Error{});
    CHECK(inner.status == 404);
    CHECK(inner.headers.contains("content-encoding"));
    CHECK(inner.content_length.has_value());
    CHECK(*inner.content_length < body.size());
}

TEST_CASE("review20261216: chunked trailer values reject control bytes", "[review20261216][h1]") {
    ScriptedStream stream;
    stream.in = "POST /x HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                "1\r\na\r\n0\r\nx-bad: foo\x01"
                "bar\r\n\r\n";

    std::error_code body_ec{};
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)body;
        body_ec = ec;
        res.status(400);
        co_await res.send("bad\n");
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h1::session(std::move(stream), router, limits, "peer"));

    CHECK(body_ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: overlong chunk-size line is rejected even when one read has CRLF",
          "[review20261216][h1][limits]") {
    ScriptedStream stream;
    // 9000 '0' bytes parse as the zero chunk if the length check is skipped.
    stream.in =
        "POST /x HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(9000, '0') + "\r\n\r\n";

    std::error_code body_ec{};
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)body;
        body_ec = ec;
        res.status(400);
        co_await res.send("bad\n");
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h1::session(std::move(stream), router, limits, "peer"));

    CHECK(body_ec == std::errc::message_size);
}

TEST_CASE("review20261216: HEAD 204 send_head_only does not emit Content-Length", "[review20261216][h1]") {
    ScriptedStream stream;
    stream.in = "HEAD /x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";

    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(204);
        co_await res.send_head_only(123);
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h1::session(std::move(stream), router, limits, "peer"));

    CHECK(out->find("HTTP/1.1 204") != std::string::npos);
    CHECK(out->find("content-length") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Client HTTP/1.1
// ---------------------------------------------------------------------------

TEST_CASE("review20261216: empty ClientStream::write does not terminate the chunked body",
          "[review20261216][client][h1]") {
    ScriptedStream stream;
    const auto out = stream.out;
    ClientStream client(capy::any_stream(std::move(stream)), Method::Post, true);

    CHECK(run_result(client.write("")) == Error{});
    CHECK(run_result(client.write("hello")) == Error{});
    CHECK(run_result(client.write("")) == Error{});
    CHECK(run_result(client.finish()) == Error{});

    CHECK(*out == "5\r\nhello\r\n0\r\n\r\n");
}

TEST_CASE("review20261216: ClientStream enforces max_body_bytes without a decoder",
          "[review20261216][client][stream]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 10\r\n\r\n0123456789";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, false, 4);

    auto [ec, body] = run_result(client.read_all());
    CHECK(ec == std::errc::message_size);
    CHECK(body.empty());
}

TEST_CASE("review20261216: ClientStream finish_trailers validates before marking finished",
          "[review20261216][client][stream]") {
    ScriptedStream stream;
    const auto out = stream.out;
    ClientStream client(capy::any_stream(std::move(stream)), Method::Post, true);

    Headers bad;
    bad.add("content-length", "10");
    CHECK(run_result(client.finish_trailers(std::move(bad))) == std::errc::invalid_argument);
    CHECK(run_result(client.finish()) == Error{});
    CHECK(*out == "0\r\n\r\n");
}

TEST_CASE("review20261216: client HTTP/1.1 101 response is bodyless", "[review20261216][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 101 Switching Protocols\r\n\r\nrawbytes";

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ec == Error{});
    CHECK(response.status == 101);
    CHECK(response.body.empty());
}

TEST_CASE("review20261216: client h1 Host override is validated like h2", "[review20261216][client][h1]") {
    std::string request;
    {
        Headers headers;
        headers.add("Host", "");
        CHECK(detail::build_h1_request(request, Method::Get, "/x", "example.com:80", headers, 0, true) == Error{});
        CHECK(request.find("host: example.com:80\r\n") != std::string::npos);
    }
    {
        Headers headers;
        headers.add("Host", "bad host");
        CHECK(detail::build_h1_request(request, Method::Get, "/x", "example.com:80", headers, 0, true) ==
              std::errc::invalid_argument);
    }
    {
        Headers headers;
        headers.add("Host", "a.example");
        headers.add("Host", "b.example");
        CHECK(detail::build_h1_request(request, Method::Get, "/x", "example.com:80", headers, 0, true) ==
              std::errc::invalid_argument);
    }
}

TEST_CASE("review20261216: SSE/WS handshakes strip hop-by-hop headers", "[review20261216][client][sse]") {
    ScriptedStream stream;
    const auto out = stream.out;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: 0\r\n\r\n";

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    options.headers.add("Transfer-Encoding", "chunked");
    options.headers.add("Connection", "keep-alive");
    options.headers.add("Proxy-Authorization", "Basic secret");
    auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
    CHECK(ec == Error{});
    REQUIRE(sse != nullptr);
    CHECK(out->find("transfer-encoding") == std::string::npos);
    CHECK(out->find("connection:") == std::string::npos);
    CHECK(out->find("proxy-authorization") == std::string::npos);
}

TEST_CASE("review20261216: SSE retry accepts only full non-negative decimal digits", "[review20261216][sse]") {
    {
        SseParser parser;
        auto events = parser.feed("retry: 1000junk\ndata: x\n\n");
        REQUIRE(events.size() == 1);
        CHECK_FALSE(events[0].retry_ms.has_value());
    }
    {
        SseParser parser;
        auto events = parser.feed("retry: -5\ndata: x\n\n");
        REQUIRE(events.size() == 1);
        CHECK_FALSE(events[0].retry_ms.has_value());
    }
    {
        SseParser parser;
        auto events = parser.feed("retry: 1500\ndata: x\n\n");
        REQUIRE(events.size() == 1);
        CHECK(events[0].retry_ms == 1500);
    }
}

TEST_CASE("review20261216: SSE handshake content-type is case-insensitive and CL must be unique",
          "[review20261216][client][sse]") {
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: TEXT/EVENT-STREAM\r\ncontent-length: 0\r\n\r\n";
        const auto url = detail::parse_url("http://example.com/events");
        REQUIRE(url.has_value());
        SseOptions options;
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
        CHECK(ec == Error{});
        CHECK(sse != nullptr);
    }
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: 0\r\n"
                    "content-length: 10\r\n\r\n";
        const auto url = detail::parse_url("http://example.com/events");
        REQUIRE(url.has_value());
        SseOptions options;
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
        CHECK(ec == std::errc::protocol_error);
        CHECK(sse == nullptr);
    }
}

TEST_CASE("review20261216: ClientStream ignores Transfer-Encoding on HTTP/1.0 like buffered path",
          "[review20261216][client][stream]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto [ec, body] = run_result(client.read_all());
    CHECK(ec == Error{});
    CHECK(body == "5\r\nhello\r\n0\r\n\r\n");
}

// ---------------------------------------------------------------------------
// Server HTTP/2
// ---------------------------------------------------------------------------

TEST_CASE("review20261216: h2 server rejects duplicate Host header per RFC 9113", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string block = h2_head_block("GET", "/x");
    h2::hpack_append_literal(block, "host", "localhost");
    h2::hpack_append_literal(block, "host", "evil.example");

    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);

    std::atomic<bool> handled{false};
    Router router;
    router.get("/x", [&](Request &, Response &res) -> capy::task<void> {
        handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK_FALSE(handled.load());
    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("review20261216: h2 server accepts missing :authority (not mandatory in RFC 9113 8.3.1)",
          "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, h2_head_block("GET", "/x", ""));

    std::atomic<bool> handled{false};
    Router router;
    router.get("/x", [&](Request &, Response &res) -> capy::task<void> {
        handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(handled.load());
    CHECK_FALSE(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("review20261216: h2 server rejects invalid Host bytes per RFC 9110", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string block = h2_head_block("GET", "/x", "");
    h2::hpack_append_literal(block, "host", "a b");

    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);

    std::atomic<bool> handled{false};
    Router router;
    router.get("/x", [&](Request &, Response &res) -> capy::task<void> {
        handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK_FALSE(handled.load());
    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("review20261216: h2 server rejects pseudo headers in trailers", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string trailers;
    h2::hpack_append_literal(trailers, ":path", "/evil");

    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, h2_head_block("POST", "/x"));
    stream.in += h2_frame(1, 0x5, 1, trailers);

    Router router;
    router.post("/x", [](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)ec;
        (void)body;
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("review20261216: h2 server validates GOAWAY stream id and frame size", "[review20261216][h2][server]") {
    {
        ScriptedStream stream;
        stream.hold_reads->store(true);
        stream.in = std::string{h2::kH2ClientPreface};
        stream.in += h2_frame(4, 0, 0, {});
        stream.in += h2_frame(7, 0, 1, std::string(8, '\0')); // GOAWAY on stream 1

        Router router;
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        const auto out = stream.out;
        run_session_watched(context, std::chrono::milliseconds{250},
                            h2::session(std::move(stream), router, limits, "peer", context));
        CHECK(goaway_code(*out) == h2::H2_PROTOCOL_ERROR);
    }
    {
        ScriptedStream stream;
        stream.hold_reads->store(true);
        stream.in = std::string{h2::kH2ClientPreface};
        stream.in += h2_frame(4, 0, 0, {});
        stream.in += h2_frame(7, 0, 0, std::string(4, '\0')); // short GOAWAY

        Router router;
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        const auto out = stream.out;
        run_session_watched(context, std::chrono::milliseconds{250},
                            h2::session(std::move(stream), router, limits, "peer", context));
        CHECK(goaway_code(*out) == h2::H2_FRAME_SIZE_ERROR);
    }
}

TEST_CASE("review20261216: h2 server rejects even stream ids from the client", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 3, h2_head_block("GET", "/x")); // opens stream 3
    stream.in += h2_frame(0, 0, 2, "x");                          // even stream id 2

    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(goaway_code(*out) == h2::H2_PROTOCOL_ERROR);
}

TEST_CASE("review20261216: peer RST_STREAM cancels the Request stop token", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    const auto feed = stream.feed;
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, h2_head_block("POST", "/x"));

    std::atomic<bool> started{false};
    std::atomic<bool> observed_cancel{false};
    std::atomic<CancelReason> observed_reason{CancelReason::None};
    std::atomic<bool> done{false};
    Router router;
    router.post("/x", [&](Request &req, Response &res) -> capy::task<void> {
        started.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{400};
        while (!req.cancelled() && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        observed_cancel.store(req.cancelled());
        observed_reason.store(req.cancel_reason());
        done.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    std::stop_source stop;
    capy::run_async(context.get_executor(),
                    stop.get_token())(h2::session(std::move(stream), router, limits, "peer", context));
    auto controller = [&]() -> capy::task<> {
        for (int i = 0; i < 300 && !started.load(); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        *feed += h2_frame(3, 0, 1, std::string("\0\0\0\x08", 4));
        for (int i = 0; i < 600 && !done.load(); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(controller());
    context.run();

    CHECK(started.load());
    CHECK(observed_cancel.load());
    CHECK(observed_reason.load() == CancelReason::PeerReset);
}

// ---------------------------------------------------------------------------
// Client HTTP/2
// ---------------------------------------------------------------------------

TEST_CASE("review20261216: client h2 keeps a parsed response when the stream errors", "[review20261216][client][h2]") {
    ScriptedStream stream;
    stream.write_delay = std::chrono::milliseconds{20};
    stream.hold_reads->store(true);
    std::string status200;
    h2::hpack_append_literal(status200, ":status", "200");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, status200);
    stream.in += h2_frame(3, 0, 1, std::string("\0\0\0\x08", 4)); // RST_STREAM CANCEL

    corosio::io_context context{1};
    ClientConfig config;
    config.response_header_timeout = std::chrono::milliseconds{0};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    Error request_ec{};
    int status = 0;
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Get, "/", Headers{}, std::string{}, RequestOptions{});
        request_ec = ec;
        status = response.status;
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(request());
    context.run();

    CHECK(request_ec != Error{});
    CHECK(status == 200);
}

TEST_CASE("review20261216: client h2 rejects connection-specific response headers", "[review20261216][client][h2]") {
    ScriptedStream stream;
    std::string block;
    h2::hpack_append_literal(block, ":status", "200");
    h2::hpack_append_literal(block, "connection", "close");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: client h2 rejects DATA for a HEAD response", "[review20261216][client][h2]") {
    ScriptedStream stream;
    std::string block;
    h2::hpack_append_literal(block, ":status", "200");
    h2::hpack_append_literal(block, "content-length", "3");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, block); // HEADERS, no END_STREAM
    stream.in += h2_frame(0, 0x1, 1, "abc"); // DATA + END_STREAM

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Head, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: client h2 reader rejects trailing HEADERS without END_STREAM",
          "[review20261216][client][h2]") {
    detail::H2ResponseReader reader(64 * 1024, 64 * 1024, Method::Get);
    std::string head;
    h2::hpack_append_literal(head, ":status", "200");
    h2::H2FrameHeader headers{static_cast<std::uint32_t>(head.size()),
                              static_cast<std::uint8_t>(h2::H2FrameType::Headers), 0x4, 1};
    CHECK(reader.on_headers(headers, head) == 0);

    std::string trailers;
    h2::hpack_append_literal(trailers, "x-check", "yes");
    h2::H2FrameHeader trailing{static_cast<std::uint32_t>(trailers.size()),
                               static_cast<std::uint8_t>(h2::H2FrameType::Headers), 0x4, 1};
    CHECK(reader.on_headers(trailing, trailers) == -1);
    CHECK(reader.error() == std::errc::protocol_error);
}

TEST_CASE("review20261216: h2c upgrade sends the real HTTP2-Settings payload", "[review20261216][client][h2]") {
    ScriptedStream stream;
    const auto out = stream.out;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    RequestOptions options;
    auto [ec, response] =
        run_result(detail::h2c_upgrade_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, options));
    (void)response;
    CHECK(ec == Error{});
    const auto pos = out->find("http2-settings: ");
    REQUIRE(pos != std::string::npos);
    const auto end = out->find("\r\n", pos);
    REQUIRE(end != std::string::npos);
    CHECK(end > pos + std::string_view("http2-settings: ").size());
}

TEST_CASE("review20261216: h2c upgrade skips informational responses", "[review20261216][client][h2]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 103 Early Hints\r\nlink: </x>\r\n\r\n"
                "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    RequestOptions options;
    auto [ec, response] =
        run_result(detail::h2c_upgrade_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, options));
    CHECK(ec == Error{});
    CHECK(response.status == 200);
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

TEST_CASE("review20261216: WebSocket transport EOF marks the connection closed", "[review20261216][ws]") {
    ScriptedStream stream;
    WebSocketOptions options;
    options.read_timeout = std::chrono::milliseconds{0};
    options.expect_masked = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    auto [ec, message] = run_result(ws.read());
    (void)message;
    CHECK(ec == std::errc::connection_reset);
    CHECK_FALSE(ws.is_open());
}

TEST_CASE("review20261216: WebSocket write failure poisons the connection", "[review20261216][ws]") {
    ScriptedStream stream;
    stream.write_fail = std::make_shared<std::atomic<bool>>(true);
    WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{0};
    options.expect_masked = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    corosio::io_context context{1};
    Error ec{};
    auto task = [&]() -> Task {
        ec = co_await ws.write_text("hi");
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();
    CHECK(ec != Error{});
    CHECK_FALSE(ws.is_open());
}

TEST_CASE("review20261216: WebSocket close with invalid UTF-8 reason is an error", "[review20261216][ws]") {
    ScriptedStream stream;
    stream.in = std::string("\x88\x03\x03\xe8\xff", 5); // Close 1000 + invalid UTF-8
    WebSocketOptions options;
    options.read_timeout = std::chrono::milliseconds{0};
    options.expect_masked = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    auto [ec, message] = run_result(ws.read());
    (void)message;
    CHECK(ec == std::errc::invalid_argument);
}

TEST_CASE("review20261216: WebSocketInflater rejects output already past budget", "[review20261216][ws][deflate]") {
    WebSocketDeflater deflater(15);
    std::string compressed;
    bool compressed_flag = false;
    REQUIRE(deflater.compress("hello world hello world hello world", compressed, true, compressed_flag));
    REQUIRE(compressed_flag);

    WebSocketInflater inflater(15);
    std::string out(10, 'x');
    CHECK(inflater.feed(compressed, out, 4) == WebSocketInflateStatus::Overflow);
}

namespace {

struct WsWireFrame {
    std::uint8_t opcode = 0;
    bool rsv1 = false;
    std::string payload;
};

std::vector<WsWireFrame> parse_ws_frames(std::string_view out) {
    std::vector<WsWireFrame> frames;
    std::size_t pos = 0;
    while (pos + 2 <= out.size()) {
        const auto b0 = static_cast<unsigned char>(out[pos]);
        const auto b1 = static_cast<unsigned char>(out[pos + 1]);
        std::size_t len = b1 & 0x7fU;
        std::size_t header = 2;
        if (len == 126) {
            if (pos + 4 > out.size())
                break;
            len = (static_cast<std::size_t>(static_cast<unsigned char>(out[pos + 2])) << 8) |
                  static_cast<unsigned char>(out[pos + 3]);
            header = 4;
        } else if (len == 127) {
            if (pos + 10 > out.size())
                break;
            len = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                len = (len << 8) | static_cast<unsigned char>(out[pos + 2 + i]);
            }
            header = 10;
        }
        if (pos + header + len > out.size())
            break;
        WsWireFrame frame;
        frame.opcode = b0 & 0x0fU;
        frame.rsv1 = (b0 & 0x40U) != 0;
        frame.payload = std::string(out.substr(pos + header, len));
        frames.push_back(std::move(frame));
        pos += header + len;
    }
    return frames;
}

} // namespace

TEST_CASE("review20261216: h1 rejects a 24-char but invalid Sec-WebSocket-Key", "[review20261216][ws][h1]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\n"
                "Sec-WebSocket-Key: !!!!!!!!!!!!!!!!!!!!!!!!\r\nSec-WebSocket-Version: 13\r\n\r\n";

    Router router;
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h1::session(std::move(stream), router, limits, "peer"));
    CHECK(out->find("HTTP/1.1 400") != std::string::npos);
    CHECK(out->find("101 Switching Protocols") == std::string::npos);
}

TEST_CASE("review20261216: WebSocket write timeout is one absolute budget per frame", "[review20261216][ws]") {
    ScriptedStream stream;
    stream.max_write = 1;
    stream.write_delay = std::chrono::milliseconds{15};
    WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{40};
    options.expect_masked = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    corosio::io_context context{1};
    Error ec{};
    auto task = [&]() -> Task {
        ec = co_await ws.write_text("hello world!");
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();
    CHECK(ec == std::errc::timed_out);
}

TEST_CASE("review20261216: WebSocket compression order follows wire order", "[review20261216][ws][deflate]") {
    ScriptedStream stream;
    const auto out = stream.out;
    WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{0};
    options.expect_masked = false;
    options.mask_frames = false;
    options.deflate.enabled = true;
    options.deflate.server_no_context_takeover = false;
    options.deflate.client_no_context_takeover = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    auto t1 = ws.write_text("alpha alpha alpha");
    auto t2 = ws.write_text("beta beta beta");
    corosio::io_context context{1};
    Error ec1{}, ec2{};
    auto task = [&]() -> Task {
        // Await in reverse creation order: wire order is t2 then t1.
        ec2 = co_await std::move(t2);
        ec1 = co_await std::move(t1);
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(ec1 == Error{});
    CHECK(ec2 == Error{});
    const auto frames = parse_ws_frames(*out);
    REQUIRE(frames.size() == 2);
    CHECK(frames[0].rsv1);
    CHECK(frames[1].rsv1);

    WebSocketInflater inflater(15);
    std::string first;
    REQUIRE(inflater.feed(frames[0].payload, first, 1024) == WebSocketInflateStatus::Ok);
    REQUIRE(inflater.finish(first, 1024, false) == WebSocketInflateStatus::Ok);
    CHECK(first == "beta beta beta");
    std::string second;
    REQUIRE(inflater.feed(frames[1].payload, second, 1024) == WebSocketInflateStatus::Ok);
    REQUIRE(inflater.finish(second, 1024, false) == WebSocketInflateStatus::Ok);
    CHECK(second == "alpha alpha alpha");
}

TEST_CASE("review20261216: WebSocket reverse proxy rejects an unverified backend 101", "[review20261216][ws][proxy]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    auto backend = [&]() -> capy::task<> {
        auto [accept_ec, peer] = co_await acceptor.accept();
        if (accept_ec) {
            co_return;
        }
        std::array<char, 4096> buffer{};
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return;
            }
            request.append(buffer.data(), n);
        }
        std::string response = "HTTP/1.1 101 Switching Protocols\r\nupgrade: websocket\r\n"
                               "connection: Upgrade\r\nsec-websocket-accept: wrong\r\n\r\n";
        (void)co_await capy::write(peer, capy::const_buffer(response.data(), response.size()));
    };

    Headers headers;
    headers.add("Host", "front.example");
    headers.add("Upgrade", "websocket");
    headers.add("Connection", "Upgrade");
    headers.add("Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    headers.add("Sec-WebSocket-Version", "13");
    Request request(Method::Get, "GET", Version::Http11, "/chat", std::move(headers), Body(Body::Reader{}), "peer",
                    true, false, &context);

    WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = port;
    target.connect_timeout = std::chrono::milliseconds{1000};
    target.idle_timeout = std::chrono::milliseconds{100};

    Error tunnel_ec{};
    bool done = false;
    auto probe = [&]() -> capy::task<> {
        auto tunnel = co_await detail::open_websocket_tunnel(context, request, target);
        tunnel_ec = tunnel.ec;
        done = true;
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{2});
        context.stop();
    };
    capy::run_async(context.get_executor())(backend());
    capy::run_async(context.get_executor())(probe());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(tunnel_ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: explicit Http2 does not silently downgrade on ALPN h1",
          "[review20261216][client][h2][tls]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = std::chrono::milliseconds{50};
    TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    config.tls = std::move(tls);
    Server server{config};
    server.router().get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        res.content_type("text/plain");
        co_await res.send("ok");
    });
    REQUIRE(server.start() == Error{});

    corosio::io_context context{1};
    ClientConfig client_config;
    client_config.verify_peer = false;
    Client client{context, client_config};
    const std::string url = "https://127.0.0.1:" + std::to_string(server.port()) + "/x";

    Error explicit_ec{};
    int auto_status = 0;
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(url).version(HttpVersionPolicy::Http2).send();
        (void)response;
        explicit_ec = ec;
        auto [auto_ec, auto_response] = co_await client.get(url).version(HttpVersionPolicy::Auto).send();
        (void)auto_ec;
        auto_status = auto_response.status;
        (void)client.shutdown();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{2});
        context.stop();
    };
    capy::run_async(context.get_executor())(probe());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    server.stop();

    CHECK(explicit_ec == std::errc::protocol_error);
    CHECK(auto_status == 200);
}

TEST_CASE("review20261216: client h2 rejects 101 as a final response", "[review20261216][client][h2]") {
    ScriptedStream stream;
    std::string block;
    h2::hpack_append_literal(block, ":status", "101");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)

TEST_CASE("review20261216: h3 client fails closed when a proxy is configured", "[review20261216][client][h3][proxy]") {
    corosio::io_context context{1};
    ClientConfig config;
    config.proxy.kind = ProxyKind::Http;
    config.proxy.host = "127.0.0.1";
    config.proxy.port = 9;
    Client client{context, config};
    Error result{};
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("https://example.com/").version(HttpVersionPolicy::Http3).send();
        (void)response;
        result = ec;
        (void)client.shutdown();
        context.stop();
    };
    capy::run_async(context.get_executor())(probe());
    context.run();
    CHECK(result == std::errc::operation_not_supported);
}

#endif

TEST_CASE("review20261216: h2 server writes GOAWAY for an invalid client preface", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(24, 'X');
    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{150},
                        h2::session(std::move(stream), router, limits, "peer", context));
    CHECK(goaway_code(*out) == h2::H2_PROTOCOL_ERROR);
}

TEST_CASE("review20261216: orphan continuation uses protocol error 1002, not stale UTF-8 1007",
          "[review20261216][ws]") {
    ScriptedStream stream;
    std::string input;
    input += std::string("\x81\x01"
                         "a",
                         3);                 // complete text "a"
    input += std::string("\x80\x02\xff", 3); // FIN continuation, 1 of 2 bytes
    stream.in = std::move(input);
    stream.feed->push_back(static_cast<char>(0xfe));

    WebSocketOptions options;
    options.read_timeout = std::chrono::milliseconds{0};
    options.expect_masked = false;
    WebSocket ws(capy::any_stream(std::move(stream)), options);

    corosio::io_context context{1};
    Error first_ec{};
    Error second_ec{};
    std::string first_data;
    auto task = [&]() -> Task {
        auto [ec1, msg1] = co_await ws.read();
        first_ec = ec1;
        if (msg1.has_value()) {
            first_data = msg1->data;
        }
        auto [ec2, msg2] = co_await ws.read();
        (void)msg2;
        second_ec = ec2;
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(first_ec == Error{});
    CHECK(first_data == "a");
    CHECK(second_ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: h2 persistent response header timeout starts after upload",
          "[review20261216][client][h2][timeout]") {
    ScriptedStream stream;
    const auto out = stream.out;
    const auto feed = stream.feed;
    stream.hold_reads = std::make_shared<std::atomic<bool>>(true);
    stream.write_delay = std::chrono::milliseconds{20};
    stream.in = h2_frame(4, 0, 0, {});

    corosio::io_context context{1};
    ClientConfig config;
    config.response_header_timeout = std::chrono::milliseconds{0};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    RequestOptions options;
    options.head_timeout = std::chrono::milliseconds{50};
    const std::string body(32768, 'a');
    Error request_ec{};
    int status = 0;
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Post, "/upload", Headers{}, body, options);
        request_ec = ec;
        status = response.status;
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    auto controller = [&]() -> capy::task<> {
        bool sent = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!sent && std::chrono::steady_clock::now() < deadline) {
            std::string_view wire{*out};
            if (wire.starts_with(h2::kH2ClientPreface)) {
                wire.remove_prefix(h2::kH2ClientPreface.size());
            }
            for (const auto &frame : parse_frames(wire)) {
                if (frame.type == 0 && frame.id == 1 && (frame.flags & 0x1U) != 0) {
                    sent = true;
                }
            }
            if (!sent) {
                co_await corosio::delay(std::chrono::milliseconds{1});
            }
        }
        std::string block;
        h2::hpack_append_literal(block, ":status", "200");
        *feed += h2_frame(1, 0x5, 1, block);
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{3});
        context.stop();
    };
    capy::run_async(context.get_executor())(request());
    capy::run_async(context.get_executor())(controller());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(request_ec == Error{});
    CHECK(status == 200);
}

TEST_CASE("review20261216: h2 persistent session rejects DATA on a HEAD response", "[review20261216][client][h2]") {
    ScriptedStream stream;
    stream.write_delay = std::chrono::milliseconds{20};
    stream.hold_reads->store(true);
    std::string block;
    h2::hpack_append_literal(block, ":status", "200");
    h2::hpack_append_literal(block, "content-length", "3");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, block);
    stream.in += h2_frame(0, 0x1, 1, "abc");

    corosio::io_context context{1};
    ClientConfig config;
    config.response_header_timeout = std::chrono::milliseconds{0};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    Error request_ec{};
    auto request = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Head, "/", Headers{}, std::string{}, RequestOptions{});
        (void)response;
        request_ec = ec;
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(request());
    context.run();
    CHECK(request_ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: h2 server rejects Host that disagrees with :authority per RFC 9113",
          "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string block = h2_head_block("GET", "/x", "example.com");
    h2::hpack_append_literal(block, "host", "other.example");
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);

    std::atomic<bool> handled{false};
    Router router;
    router.get("/x", [&](Request &, Response &res) -> capy::task<void> {
        handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK_FALSE(handled.load());
    CHECK(has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("review20261216: client h2 rejects DATA on a 204 response per RFC 9113", "[review20261216][client][h2]") {
    ScriptedStream stream;
    std::string block;
    h2::hpack_append_literal(block, ":status", "204");
    h2::hpack_append_literal(block, "content-length", "3");
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, block);
    stream.in += h2_frame(0, 0x1, 1, "abc");
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ec == std::errc::protocol_error);
    CHECK(response.body.empty());
}

TEST_CASE("review20261216: client retry backoff aborts on request timeout", "[review20261216][client][h1][timeout]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    std::atomic<int> accepts{0};
    const std::string base = "http://127.0.0.1:" + std::to_string(port) + "/";

    ClientConfig config;
    config.request_timeout = std::chrono::milliseconds{80};
    config.retry_statuses = {503};
    config.max_retries = 3;
    Client client{context, config};

    auto serve = [&]() -> capy::task<> {
        for (;;) {
            auto [accept_ec, peer] = co_await acceptor.accept();
            if (accept_ec) {
                co_return;
            }
            accepts.fetch_add(1);
            std::array<char, 2048> buffer{};
            (void)co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            std::string response = "HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\n"
                                   "retry-after: 1\r\nconnection: close\r\n\r\n";
            std::string_view view{response};
            while (!view.empty()) {
                auto [ec, n] = co_await peer.write_some(capy::const_buffer(view.data(), view.size()));
                if (ec || n == 0) {
                    break;
                }
                view.remove_prefix(n);
            }
            (void)peer.close();
        }
    };
    Error result{};
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(base).send();
        (void)response;
        result = ec;
        (void)client.shutdown();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{1});
        context.stop();
    };
    capy::run_async(context.get_executor())(serve());
    capy::run_async(context.get_executor())(probe());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(result != Error{});
    CHECK(accepts.load() == 1);
}

TEST_CASE("review20261216: huge ClientStream request timeout saturates instead of wrapping",
          "[review20261216][client][stream][timeout]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, false, 0, 64 * 1024, {},
                        std::chrono::milliseconds{1000}, std::chrono::milliseconds::max());
    auto [ec, body] = run_result(client.read_all());
    CHECK(ec == Error{});
    CHECK(body == "ok");
}

TEST_CASE("review20261216: decode_response_body leaves 101 responses untouched", "[review20261216][client][h1]") {
    ClientResponse response;
    response.status = 101;
    response.headers.add("content-encoding", "gzip");
    CHECK(detail::decode_response_body(response, Method::Get, 0) == Error{});
    CHECK(response.headers.contains("content-encoding"));
}

TEST_CASE("review20261216: WebSocket reverse proxy advertises supported version on upgrade error",
          "[review20261216][ws][proxy]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 8\r\n\r\n";

    Router router;
    WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 1;
    router.route({Method::Get, Method::Connect}, "/chat", make_websocket_reverse_proxy(target));

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.write_timeout = std::chrono::milliseconds{1000};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{250},
                        h1::session(std::move(stream), router, limits, "peer"));

    CHECK(out->find("HTTP/1.1 426") != std::string::npos);
    CHECK(out->find("sec-websocket-version: 13") != std::string::npos);
}

TEST_CASE("review20261216: server-initiated h2 reset frees stream slot immediately per RFC 9113 5.1",
          "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string slow_head;
    h2::hpack_append_literal(slow_head, ":method", "POST");
    h2::hpack_append_literal(slow_head, ":scheme", "http");
    h2::hpack_append_literal(slow_head, ":path", "/slow");
    h2::hpack_append_literal(slow_head, ":authority", "localhost");
    h2::hpack_append_literal(slow_head, "content-length", "100");
    std::string fast_head = h2_head_block("POST", "/fast");

    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, slow_head);
    stream.in += h2_frame(0, 0x0, 1, "abcd");
    std::string increment;
    h2::append_u32(increment, 0x7FFFFFFFU);
    stream.in += h2_frame(8, 0, 1, increment);   // send window overflow -> server reset
    stream.in += h2_frame(1, 0x5, 3, fast_head); // should be accepted because slot freed

    std::atomic<bool> fast_handled{false};
    Router router;
    router.post("/slow", [](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all(0);
        (void)ec;
        (void)body;
        res.status(200);
        co_await res.send("slow\n");
    });
    router.post("/fast", [&](Request &, Response &res) -> capy::task<void> {
        fast_handled.store(true);
        res.status(200);
        co_await res.send("ok\n");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.max_concurrent_streams = 1;
    limits.initial_connection_window = h2_default_window;
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{300},
                        h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(fast_handled.load());
    CHECK(window_update_total(*out, 0) >= 4);
    CHECK(has_rst(*out, 1, h2::H2_FLOW_CONTROL_ERROR));
}

TEST_CASE("review20261216: client h2 retries a REFUSED_STREAM POST per RFC 9113 8.7", "[review20261216][client][h2]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/refused";

    std::atomic<int> requests{0};
    auto write_bytes = [](corosio::tcp_socket &peer, std::string_view data) -> capy::task<> {
        while (!data.empty()) {
            auto [ec, n] = co_await peer.write_some(capy::const_buffer(data.data(), data.size()));
            if (ec || n == 0) {
                co_return;
            }
            data.remove_prefix(n);
        }
    };
    auto server = [&]() -> capy::task<> {
        auto [accept_ec, peer] = co_await acceptor.accept();
        if (accept_ec) {
            co_return;
        }
        co_await write_bytes(peer, h2_frame(4, 0, 0, {})); // server SETTINGS
        std::string pending;
        std::array<char, 4096> buffer{};
        for (;;) {
            auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return;
            }
            pending.append(buffer.data(), n);
            if (pending.size() >= h2::kH2ClientPreface.size() && pending.starts_with(h2::kH2ClientPreface)) {
                pending.erase(0, h2::kH2ClientPreface.size());
            }
            while (pending.size() >= 9) {
                const auto *p = reinterpret_cast<const unsigned char *>(pending.data());
                const std::size_t length =
                    (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
                if (pending.size() < 9 + length) {
                    break;
                }
                const std::uint8_t type = p[3];
                const std::uint8_t flags = p[4];
                const std::uint32_t id = (static_cast<std::uint32_t>(p[5] & 0x7fU) << 24) |
                                         (static_cast<std::uint32_t>(p[6]) << 16) |
                                         (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
                pending.erase(0, 9 + length);
                if (type != 1 || (flags & 0x4U) == 0) {
                    continue;
                }
                if (id == 1) {
                    requests.fetch_add(1);
                    std::string rst;
                    h2::append_u32(rst, h2::H2_REFUSED_STREAM);
                    co_await write_bytes(peer, h2_frame(3, 0, 1, rst));
                } else if (id == 3) {
                    requests.fetch_add(1);
                    std::string block;
                    h2::hpack_append_literal(block, ":status", "200");
                    co_await write_bytes(peer, h2_frame(1, 0x5, 3, block));
                }
            }
        }
    };

    ClientConfig config;
    config.default_version = HttpVersionPolicy::Http2;
    Client client{context, config};
    Error result_ec{};
    int status = 0;
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.post(url).body("payload").send();
        result_ec = ec;
        status = response.status;
        (void)client.shutdown();
        context.stop();
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{2});
        context.stop();
    };
    capy::run_async(context.get_executor())(server());
    capy::run_async(context.get_executor())(probe());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(result_ec == Error{});
    CHECK(status == 200);
    CHECK(requests.load() == 2);
}

TEST_CASE("review20261216: h2 server reports FRAME_SIZE_ERROR for truncated mandatory frame fields",
          "[review20261216][h2][server]") {
    {
        ScriptedStream stream;
        stream.hold_reads->store(true);
        stream.in = std::string{h2::kH2ClientPreface};
        stream.in += h2_frame(4, 0, 0, {});
        stream.in += h2_frame(1, 0x8, 1, {}); // HEADERS + PADDED without Pad Length
        Router router;
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        const auto out = stream.out;
        run_session_watched(context, std::chrono::milliseconds{200},
                            h2::session(std::move(stream), router, limits, "peer", context));
        CHECK(goaway_code(*out) == h2::H2_FRAME_SIZE_ERROR);
    }
    {
        ScriptedStream stream;
        stream.hold_reads->store(true);
        stream.in = std::string{h2::kH2ClientPreface};
        stream.in += h2_frame(4, 0, 0, {});
        stream.in += h2_frame(1, 0x24, 1, std::string(2, '\0')); // END_HEADERS|PRIORITY, <5 bytes
        Router router;
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        const auto out = stream.out;
        run_session_watched(context, std::chrono::milliseconds{200},
                            h2::session(std::move(stream), router, limits, "peer", context));
        CHECK(goaway_code(*out) == h2::H2_FRAME_SIZE_ERROR);
    }
}

TEST_CASE("review20261216: h2 server validates DATA padding even on a closed stream", "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, h2_head_block("GET", "/x"));
    stream.in += h2_frame(0, 0x8, 1, std::string(1, static_cast<char>(5))); // PADDED pad len 5 > payload
    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{100});
        res.status(200);
        co_await res.send("ok\n");
    });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{200},
                        h2::session(std::move(stream), router, limits, "peer", context));
    CHECK(goaway_code(*out) == h2::H2_PROTOCOL_ERROR);
}

TEST_CASE("review20261216: h2 server resets a request body shorter than Content-Length",
          "[review20261216][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string{h2::kH2ClientPreface};
    stream.in += h2_frame(4, 0, 0, {});
    std::string head;
    h2::hpack_append_literal(head, ":method", "POST");
    h2::hpack_append_literal(head, ":scheme", "http");
    h2::hpack_append_literal(head, ":path", "/x");
    h2::hpack_append_literal(head, ":authority", "localhost");
    h2::hpack_append_literal(head, "content-length", "10");
    stream.in += h2_frame(1, 0x4, 1, head);
    stream.in += h2_frame(0, 0x1, 1, "abc");

    std::error_code body_ec{};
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

TEST_CASE("review20261216: h2 persistent session isolates per-stream header list overflow",
          "[review20261216][client][h2]") {
    ScriptedStream stream;
    const auto out = stream.out;
    const auto feed = stream.feed;
    stream.in = h2_frame(4, 0, 0, {});

    corosio::io_context context{1};
    ClientConfig config;
    config.max_header_bytes = 512;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    Error ec1{}, ec2{};
    int status1 = 0, status2 = 0;
    std::atomic<bool> controller_done{false};
    auto req1 = [&]() -> capy::task<> {
        auto [ec, response] =
            co_await session->request(Method::Get, "/big", Headers{}, std::string{}, RequestOptions{});
        ec1 = ec;
        status1 = response.status;
        co_return;
    };
    auto req2 = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Get, "/ok", Headers{}, std::string{}, RequestOptions{});
        ec2 = ec;
        status2 = response.status;
        co_return;
    };
    auto controller = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        bool sent = false;
        while (!sent && std::chrono::steady_clock::now() < deadline) {
            std::string_view wire{*out};
            if (wire.starts_with(h2::kH2ClientPreface)) {
                wire.remove_prefix(h2::kH2ClientPreface.size());
            }
            bool seen1 = false, seen3 = false;
            for (const auto &frame : parse_frames(wire)) {
                if (frame.type == 1) {
                    if (frame.id == 1)
                        seen1 = true;
                    if (frame.id == 3)
                        seen3 = true;
                }
            }
            if (seen1 && seen3) {
                std::string big;
                h2::hpack_append_status(big, 200);
                for (int i = 0; i < 100; ++i) {
                    h2::hpack_append_literal(big, "server", "x");
                }
                std::string ok;
                h2::hpack_append_status(ok, 200);
                *feed += h2_frame(1, 0x5, 1, big);
                *feed += h2_frame(1, 0x5, 3, ok);
                sent = true;
                break;
            }
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        controller_done.store(true);
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{3});
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    capy::run_async(context.get_executor())(req1());
    capy::run_async(context.get_executor())(req2());
    capy::run_async(context.get_executor())(controller());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    session->close();

    CHECK(controller_done.load());
    CHECK(ec1 != Error{});
    CHECK(ec2 == Error{});
    CHECK(status2 == 200);
    (void)status1;
}

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
TEST_CASE("review20261216: h3 SessionCache prunes expired entries and is bounded", "[review20261216][client][h3]") {
    h3::SessionCache cache;
    h3::SessionEntry expired;
    expired.expires = std::chrono::steady_clock::now() - std::chrono::seconds{1};
    cache.put("old", expired);
    h3::SessionEntry fresh;
    fresh.expires = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    cache.put("fresh", fresh);
    CHECK(cache.size() == 1);

    for (std::size_t i = 0; i < 74; ++i) {
        h3::SessionEntry entry;
        entry.expires = std::chrono::steady_clock::now() + std::chrono::seconds{60};
        cache.put("key-" + std::to_string(i), entry);
    }
    CHECK(cache.size() <= 64);
}

TEST_CASE("review20261216: QUIC config sets a finite handshake timeout", "[review20261216][h3][quic]") {
    quic::QuicConnectionConfig config;
    auto params = quic::make_ngtcp2_params(config, 0);
    CHECK(params.settings.handshake_timeout != std::numeric_limits<ngtcp2_duration>::max());
    CHECK(params.settings.handshake_timeout > 0);
}
#endif

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
TEST_CASE("review20261216: h3 settings and authority helpers are bounded/validated", "[review20261216][client][h3]") {
    CHECK(h3::detail::h3_max_field_section_size(0) == (std::uint64_t{1} << 62) - 1);
    CHECK(h3::detail::h3_max_field_section_size(1024) == 1024);

    Headers headers;
    headers.add("Host", "");
    auto fallback = h3::detail::h3_request_authority(headers, "example.com");
    REQUIRE(fallback.has_value());
    CHECK(*fallback == "example.com");

    headers.clear();
    headers.add("Host", "bad host");
    CHECK_FALSE(h3::detail::h3_request_authority(headers, "example.com").has_value());

    headers.clear();
    headers.add("Host", "a.example");
    headers.add("Host", "b.example");
    CHECK_FALSE(h3::detail::h3_request_authority(headers, "example.com").has_value());

    CHECK_FALSE(
        h3::detail::h3_shutdown_excludes_stream(static_cast<std::int64_t>(NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID), true, 0));
    CHECK_FALSE(h3::detail::h3_shutdown_excludes_stream(4, true, 0));
    CHECK(h3::detail::h3_shutdown_excludes_stream(0, true, 0));
}
#endif

TEST_CASE("review20261216: client H1 response trailers reject forbidden fields", "[review20261216][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\na\r\n0\r\ncontent-length: 5\r\n\r\n";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto [ec, body] = run_result(client.read_all());
    (void)body;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: buffered client rejects overlong chunk line with CRLF in one read",
          "[review20261216][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(9000, '0') + "\r\n\r\n";
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto [ec, response] = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: streaming client rejects overlong chunk line with CRLF in one read",
          "[review20261216][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(9000, '0') + "\r\n\r\n";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto [ec, body] = run_result(client.read_all());
    (void)body;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("review20261216: Response::send closes the sink when finish_body fails", "[review20261216][response][h1]") {
    FailingFinishSink sink;
    Response response(sink, false);
    response.status(200).content_type("text/plain");
    CHECK(run_result(response.send("body")) == std::errc::io_error);
    CHECK(sink.closed);
}

TEST_CASE("review20261216: WebSocket client validates selected subprotocol per RFC 6455",
          "[review20261216][client][ws]") {
    Headers offer;
    offer.add("Sec-WebSocket-Protocol", "chat, superchat");
    {
        Headers response;
        response.add("Sec-WebSocket-Protocol", "superchat");
        std::string selected;
        CHECK(detail::websocket_response_subprotocol(offer, response, selected) == Error{});
        CHECK(selected == "superchat");
    }
    {
        Headers response;
        response.add("Sec-WebSocket-Protocol", "other");
        std::string selected;
        CHECK(detail::websocket_response_subprotocol(offer, response, selected) == std::errc::protocol_error);
        CHECK(selected.empty());
    }
    {
        Headers response;
        response.add("Sec-WebSocket-Protocol", "chat, superchat");
        std::string selected;
        CHECK(detail::websocket_response_subprotocol(offer, response, selected) == std::errc::protocol_error);
    }
    {
        Headers response;
        response.add("Sec-WebSocket-Protocol", "chat");
        response.add("Sec-WebSocket-Protocol", "superchat");
        std::string selected;
        CHECK(detail::websocket_response_subprotocol(offer, response, selected) == std::errc::protocol_error);
    }
    {
        Headers response;
        response.add("Sec-WebSocket-Protocol", "chat");
        std::string selected;
        CHECK(detail::websocket_response_subprotocol(Headers{}, response, selected) == std::errc::protocol_error);
    }
}

TEST_CASE("review20261216: WebSocket client validates response extensions per RFC 7692",
          "[review20261216][client][ws][deflate]") {
    using N = WebSocketDeflateClientNegotiation;
    auto headers_with = [](std::initializer_list<std::string_view> values) {
        Headers h;
        for (const auto value : values) {
            h.add("Sec-WebSocket-Extensions", std::string(value));
        }
        return h;
    };
    CHECK(detail::websocket_client_deflate_negotiation_headers(Headers{}, false) == N::none);
    CHECK(detail::websocket_client_deflate_negotiation_headers(
              headers_with({"permessage-deflate; server_no_context_takeover; client_no_context_takeover"}), true) ==
          N::accepted);
    CHECK(detail::websocket_client_deflate_negotiation_headers(
              headers_with({"permessage-deflate; server_no_context_takeover; client_no_context_takeover"}), false) ==
          N::invalid);
    CHECK(detail::websocket_client_deflate_negotiation_headers(headers_with({"x-other"}), true) == N::invalid);
    CHECK(detail::websocket_client_deflate_negotiation_headers(
              headers_with({"permessage-deflate; server_no_context_takeover; client_no_context_takeover; foo=bar"}),
              true) == N::invalid);
    CHECK(detail::websocket_client_deflate_negotiation_headers(
              headers_with({"permessage-deflate; server_no_context_takeover; client_no_context_takeover",
                            "permessage-deflate; server_no_context_takeover; client_no_context_takeover"}),
              true) == N::invalid);
    CHECK(detail::websocket_client_deflate_negotiation_headers(
              headers_with({"permessage-deflate; server_no_context_takeover; client_no_context_takeover", "x-other"}),
              true) == N::invalid);
}

TEST_CASE("review20261216: h2 persistent read loop is not blocked by a stalled frame write",
          "[review20261216][client][h2]") {
    ScriptedStream stream;
    const auto out = stream.out;
    const auto feed = stream.feed;
    const auto block_data = stream.block_data_stream_id;
    stream.in = h2_frame(4, 0, 0, {});

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(stream)), config, "example.com", "http");
    session->start();

    Error ec1{};
    int status1 = 0;
    std::atomic<bool> req1_done{false};
    std::atomic<bool> blocked_at_timeout{false};
    const std::string body(100000, 'x');
    const auto executor = context.get_executor();

    auto req1_fn = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Get, "/a", Headers{}, std::string{}, RequestOptions{});
        ec1 = ec;
        status1 = response.status;
        req1_done.store(true);
    };
    auto upload_fn = [&]() -> capy::task<> {
        auto [ec, response] = co_await session->request(Method::Post, "/u", Headers{}, body, RequestOptions{});
        (void)ec;
        (void)response;
    };
    auto header_sent = [&](std::uint32_t id) {
        std::string_view wire{*out};
        if (wire.starts_with(h2::kH2ClientPreface)) {
            wire.remove_prefix(h2::kH2ClientPreface.size());
        }
        for (const auto &frame : parse_frames(wire)) {
            if (frame.type == 1 && frame.id == id) {
                return true;
            }
        }
        return false;
    };
    auto scenario = [&]() -> capy::task<> {
        capy::run_async(executor)(req1_fn());
        for (int i = 0; i < 2000 && !header_sent(1); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        block_data->store(3);
        capy::run_async(executor)(upload_fn());
        for (int i = 0; i < 2000 && !header_sent(3); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        std::string ok;
        h2::hpack_append_status(ok, 200);
        *feed += h2_frame(6, 0, 0, std::string(8, 'p')); // PING while DATA write is stalled
        *feed += h2_frame(1, 0x5, 1, ok);                // response for stream 1
        co_await corosio::delay(std::chrono::milliseconds{300});
        blocked_at_timeout.store(!req1_done.load());
        block_data->store(0);
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{50});
        context.stop();
    };
    capy::run_async(executor)(scenario());
    context.run();
    block_data->store(0);
    session->close();

    CHECK_FALSE(blocked_at_timeout.load());
    CHECK(req1_done.load());
    CHECK(ec1 == Error{});
    CHECK(status1 == 200);
}
