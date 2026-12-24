// Regression tests for the 2026-12-20 review findings.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/cookie_jar.h>
#include <simple_http/core/limits.h>
#include <simple_http/core/mime.h>
#include <simple_http/core/url_path.h>
#include <simple_http/engine/h1/chunked_line.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/path.h>
#include <simple_http/middleware/timeout.h>
#include <simple_http/websocket/deflate.h>

#include "review_test_support.h"

namespace {

using namespace std::chrono_literals;
using simple_http::Error;
using simple_http::H1Limits;
using simple_http::Headers;
using simple_http::Method;
using simple_http::Request;
using simple_http::Response;
using simple_http::Router;
using simple_http::Task;
using simple_http::detail::parse_chunk_size_line;
using simple_http::review_test::dispatch;
using simple_http::review_test::make_request;
using simple_http::review_test::run_session_watched;
using simple_http::review_test::ScriptedStream;

} // namespace

// 模块: h1/server；层级: 快速单测
TEST_CASE("review20261220: h1 chunk-size line rejects bare LF and junk", "[review][h1][smuggling]") {
    for (const std::string_view suffix : {"5 \n", "5 garbage", "5;x\n", "5\rx"}) {
        ScriptedStream stream;
        stream.in = "POST /x HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
        stream.in.append(suffix);
        stream.in += "\r\nAAAAA\r\n0\r\n\r\n";
        Router router;
        router.post("/x", [](Request &req, Response &res) -> Task {
            auto [ec, body] = co_await req.body().read_all();
            res.status(ec ? 400 : 200);
            co_await res.send("");
        });
        const auto out = stream.out;
        simple_http::corosio::io_context ctx{1};
        run_session_watched(ctx, 300ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
        CHECK(out->find("HTTP/1.1 400") != std::string::npos);
    }
}

// 模块: h1/chunked；层级: 快速单测
TEST_CASE("review20261220: chunk-size line grammar accepts valid extensions", "[review][h1][chunked]") {
    std::uint64_t size = 0;
    CHECK(parse_chunk_size_line("5", size));
    CHECK(size == 5);
    CHECK(parse_chunk_size_line("5 ", size));
    CHECK(parse_chunk_size_line("5;name=value", size));
    CHECK(parse_chunk_size_line("5 ; name = \"quoted value\"", size));
    CHECK(parse_chunk_size_line("A;ext", size));
    CHECK(size == 0xA);
    CHECK_FALSE(parse_chunk_size_line("", size));
    CHECK_FALSE(parse_chunk_size_line("5 garbage", size));
    CHECK_FALSE(parse_chunk_size_line("5;", size));
    CHECK_FALSE(parse_chunk_size_line("5;name=", size));
    CHECK_FALSE(parse_chunk_size_line("5;name=\"unterminated", size));
    CHECK_FALSE(parse_chunk_size_line("5 \n", size));
    CHECK_FALSE(parse_chunk_size_line("5\rx", size));
}

// 模块: h1/server；层级: 快速单测
TEST_CASE("review20261220: absolute-form h1 request still validates Host header", "[review][h1][host]") {
    for (const std::string_view raw :
         {"GET http://example.com/ HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", "GET http://example.com/ HTTP/1.1\r\n\r\n",
          "GET http://example.com/ HTTP/1.1\r\nHost: bad host\r\n\r\n"}) {
        ScriptedStream stream;
        stream.in = raw;
        std::atomic<bool> handled{false};
        Router router;
        router.get("/", [&handled](Request &, Response &res) -> Task {
            handled.store(true);
            co_await res.send("ok");
        });
        const auto out = stream.out;
        simple_http::corosio::io_context ctx{1};
        run_session_watched(ctx, 200ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
        CHECK(out->find("HTTP/1.1 400") != std::string::npos);
        CHECK_FALSE(handled.load());
    }

    SECTION("valid absolute-form still overrides Host") {
        ScriptedStream stream;
        stream.in = "GET http://example.com/ HTTP/1.1\r\nHost: other\r\n\r\n";
        std::string seen_host;
        Router router;
        router.get("/", [&seen_host](Request &req, Response &res) -> Task {
            if (const auto host = req.header(simple_http::field::host)) {
                seen_host.assign(*host);
            }
            co_await res.send("ok");
        });
        const auto out = stream.out;
        simple_http::corosio::io_context ctx{1};
        run_session_watched(ctx, 200ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
        CHECK(out->find("HTTP/1.1 200") != std::string::npos);
        CHECK(seen_host == "example.com");
    }
}

// 模块: router；层级: 快速单测
TEST_CASE("review20261220: router rejects traversal paths before route matching", "[review][router][security]") {
    Router router;
    std::string seen;
    router.get("/{x}", [&seen](Request &req, Response &res) -> Task {
        seen.assign(req.path_param("x"));
        co_await res.send("ok");
    });

    auto reject_case = [&](std::string target, int expected_status) {
        const auto sink = dispatch(router, make_request(std::move(target), Method::Get));
        CHECK(sink->status == expected_status);
        CHECK(seen.empty());
    };

    reject_case("/..", simple_http::status::bad_request);
    reject_case("/%2e%2e", simple_http::status::bad_request);
    reject_case("/bad%ZZ", simple_http::status::bad_request);
    reject_case("/" + std::string(simple_http::kMaxPathBytes + 1, 'a'), simple_http::status::uri_too_long);

    SECTION("CONNECT authority-form target is not rejected as malformed") {
        Router connect_router;
        connect_router.fallback([](Request &, Response &res) -> Task {
            res.status(simple_http::status::ok);
            co_await res.send("ok");
        });
        const auto sink = dispatch(connect_router, make_request("example.com:443", Method::Connect));
        CHECK(sink->status == simple_http::status::ok);
    }
}

// 模块: h1/server；层级: 快速单测
TEST_CASE("review20261220: browser-facing content-type and mime sniff", "[review][mime]") {
    CHECK(simple_http::mime::detect_content_type("hello") == "text/plain; charset=utf-8");
    CHECK(simple_http::mime::detect_content_type("<html><body>x") == "text/html; charset=utf-8");
    CHECK(simple_http::mime::detect_content_type(std::string("\x89PNG\r\n\x1a\n", 8)) == "image/png");

    Router router;
    router.get("/", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("hello");
    });
    const auto sink = dispatch(router, make_request("/", Method::Get));
    REQUIRE(sink->headers.get("content-type").has_value());
    CHECK(*sink->headers.get("content-type") == "text/plain; charset=utf-8");
}

// 模块: cookie_jar；层级: 快速单测
TEST_CASE("review20261220: cookie jar orders longer path first", "[review][cookie]") {
    simple_http::CookieJar jar;
    Headers root_cookie;
    root_cookie.add("set-cookie", "a=root; Path=/");
    jar.store("https://example.com/", root_cookie);
    Headers admin_cookie;
    admin_cookie.add("set-cookie", "a=admin; Path=/admin");
    jar.store("https://example.com/", admin_cookie);
    CHECK(jar.cookie_header("https://example.com/admin/x") == "a=admin; a=root");
}

// 模块: middleware/path+csrf；层级: 快速单测
TEST_CASE("review20261220: strip_prefix trailing slash and csrf directory exemption", "[review][middleware]") {
    Router router;
    router.use(simple_http::middleware::strip_prefix("/api/"));
    router.get("/x", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    CHECK(dispatch(router, make_request("/api/x", Method::Get))->status == 200);

    Router csrf_router;
    simple_http::CsrfConfig cfg;
    cfg.secure = false;
    cfg.exempt_paths = {"/webhooks/"};
    csrf_router.use(simple_http::middleware::csrf(cfg));
    csrf_router.post("/webhooks/", [](Request &, Response &res) -> Task {
        res.status(204);
        co_await res.send("");
    });
    CHECK(dispatch(csrf_router, make_request("/webhooks/", Method::Post))->status == 204);
}

// 模块: websocket/deflate；层级: 快速单测
TEST_CASE("review20261220: ws inflater accepts RFC7692 final deflate block", "[review][ws][deflate]") {
    simple_http::WebSocketInflater inflater(15);
    const unsigned char sample[] = {0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x00};
    std::string out;
    CHECK(inflater.feed(std::string_view(reinterpret_cast<const char *>(sample), sizeof(sample)), out, 1024) ==
          simple_http::WebSocketInflateStatus::Ok);
    CHECK(out == "Hello");
}

// 模块: h2/codec；层级: 快速单测
TEST_CASE("review20261220: h2 settings reject duplicates and invalid values", "[review][h2][validation]") {
    const auto make = [](std::initializer_list<std::pair<std::uint16_t, std::uint32_t>> entries) {
        std::string payload;
        for (const auto &[id, value] : entries) {
            payload.push_back(static_cast<char>((id >> 8) & 0xff));
            payload.push_back(static_cast<char>(id & 0xff));
            simple_http::h2::append_u32(payload, value);
        }
        return payload;
    };
    CHECK(simple_http::h2::parse_settings(make({{simple_http::h2::H2_SETTINGS_ENABLE_PUSH, 0}})).has_value());
    const auto repeated =
        simple_http::h2::parse_settings(make({{simple_http::h2::H2_SETTINGS_INITIAL_WINDOW_SIZE, 100},
                                              {simple_http::h2::H2_SETTINGS_INITIAL_WINDOW_SIZE, 200}}));
    REQUIRE(repeated.has_value());
    CHECK(repeated->initial_window_size == 200U);
    CHECK_FALSE(simple_http::h2::parse_settings(make({{simple_http::h2::H2_SETTINGS_ENABLE_PUSH, 2},
                                                      {simple_http::h2::H2_SETTINGS_ENABLE_PUSH, 0}}))
                    .has_value());
    CHECK_FALSE(
        simple_http::h2::parse_settings(make({{simple_http::h2::H2_SETTINGS_ENABLE_CONNECT_PROTOCOL, 2}})).has_value());
}

// 模块: h1/server；层级: 快速单测
TEST_CASE("review20261220: h1 426 keeps Upgrade and Connection upgrade", "[review][h1][websocket]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: x\r\n\r\n";
    Router router;
    router.get("/chat", [](Request &, Response &res) -> Task {
        res.status(simple_http::status::upgrade_required);
        res.header(simple_http::field::upgrade, "websocket");
        co_await res.send("upgrade required\n");
    });
    const auto out = stream.out;
    simple_http::corosio::io_context ctx{1};
    run_session_watched(ctx, 200ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
    CHECK(out->find("upgrade: websocket") != std::string::npos);
    CHECK(out->find("connection: upgrade") != std::string::npos);
}

// 模块: client/stream；层级: 快速单测
TEST_CASE("review20261220: ClientStream finish failure is sticky", "[review][client][stream]") {
    ScriptedStream stream;
    stream.write_fail = std::make_shared<std::atomic<bool>>(true);
    simple_http::ClientStream cs(simple_http::capy::any_stream(std::move(stream)), Method::Post, true);
    const Error first_ec = simple_http::review_test::run_result(cs.write("x"));
    REQUIRE(first_ec);
    const Error second_ec = simple_http::review_test::run_result(cs.finish());
    CHECK(second_ec == first_ec);
}

// 模块: client/proxy；层级: 快速单测
TEST_CASE("review20261220: socks5 encodes IPv6 literal as ATYP=0x04", "[review][client][proxy]") {
    ScriptedStream stream;
    stream.in = std::string("\x05\x00", 2) + std::string("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10);
    const auto out = stream.out;
    const auto url = simple_http::detail::parse_url("http://[2001:db8::1]:8080/");
    REQUIRE(url.has_value());
    simple_http::ProxyConfig proxy;
    proxy.kind = simple_http::ProxyKind::Socks5;
    const Error ec = simple_http::review_test::run_result(simple_http::detail::socks5_tunnel(stream, *url, proxy));
    CHECK_FALSE(ec);
    const std::string expected = std::string("\x05\x01\x00\x04", 4) + std::string("\x20\x01\x0d\xb8", 4);
    CHECK(out->find(expected) != std::string::npos);
}

// 模块: h2/settings；层级: 快速单测
TEST_CASE("review20261220: h2 initial-window overflow maps to FLOW_CONTROL_ERROR", "[review][h2][settings]") {
    ScriptedStream stream;
    std::string settings;
    settings.push_back('\0');
    settings.push_back('\x04'); // SETTINGS_INITIAL_WINDOW_SIZE
    simple_http::h2::append_u32(settings, 0x80000000U);
    std::string input{simple_http::h2::kH2ClientPreface};
    input += simple_http::review_test::h2_frame(4, 0, 0, {});
    input += simple_http::review_test::h2_frame(4, 0, 0, settings);
    stream.in = std::move(input);

    Router router;
    simple_http::H2Limits limits;
    limits.idle_timeout = 0ms;
    simple_http::corosio::io_context ctx{1};
    const auto out = stream.out;
    run_session_watched(ctx, 250ms, simple_http::h2::session(std::move(stream), router, limits, "peer", ctx));

    bool found_goaway = false;
    std::uint32_t code = 0;
    for (std::size_t off = 0; off + 9 <= out->size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + off);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (off + 9 + length > out->size()) {
            break;
        }
        if (p[3] == 7 && length >= 8) { // GOAWAY
            found_goaway = true;
            code = (static_cast<std::uint32_t>(p[9 + 4]) << 24) | (static_cast<std::uint32_t>(p[9 + 5]) << 16) |
                   (static_cast<std::uint32_t>(p[9 + 6]) << 8) | p[9 + 7];
        }
        off += 9 + length;
    }
    CHECK(found_goaway);
    CHECK(code == simple_http::h2::H2_FLOW_CONTROL_ERROR);
}

// 模块: websocket/deflate；层级: 快速单测
TEST_CASE("review20261220: ws inflater rejects bytes after the final deflate block", "[review][ws][deflate]") {
    const unsigned char sample[] = {0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x00};
    const std::string_view final_block{reinterpret_cast<const char *>(sample), sizeof(sample)};

    std::string coalesced{final_block};
    coalesced += "trailing";
    simple_http::WebSocketInflater whole(15);
    std::string out;
    CHECK(whole.feed(coalesced, out, 1024) == simple_http::WebSocketInflateStatus::Error);

    simple_http::WebSocketInflater split(15);
    out.clear();
    CHECK(split.feed(final_block, out, 1024) == simple_http::WebSocketInflateStatus::Ok);
    CHECK(split.feed("trailing", out, 1024) == simple_http::WebSocketInflateStatus::Error);
}

// 模块: mime；层级: 快速单测
TEST_CASE("review20261220: mime sniff matches Go tag/binary rules", "[review][mime][sniff]") {
    using simple_http::mime::detect_content_type;
    CHECK(detect_content_type("<htmlx") == "text/plain; charset=utf-8");
    CHECK(detect_content_type(std::string("\0<html>", 7)) == "application/octet-stream");
    CHECK(detect_content_type(std::string(511, 'a') + "\xC3") == "text/plain; charset=utf-8");
    CHECK(detect_content_type(std::string("\x80", 1)) == "text/plain; charset=utf-8");
    CHECK(detect_content_type(std::string("\xC0\x80", 2)) == "text/plain; charset=utf-8");
    CHECK(detect_content_type(std::string("\x1F\x8B\x08", 3)) == "application/x-gzip");
    CHECK(detect_content_type(std::string("PK\x03\x04", 4)) == "application/zip");
    CHECK(detect_content_type("BM") == "image/bmp");
    CHECK(detect_content_type("OTTO") == "font/otf");
    CHECK(detect_content_type(std::string("\x00\x61\x73\x6D", 4)) == "application/wasm");
}

// 模块: middleware/timeout；层级: 快速单测
TEST_CASE("review20261220: timeout 504 drops queued response trailers", "[review][middleware][timeout]") {
    ScriptedStream stream;
    stream.in = "GET /t HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    Router router;
    router.use(simple_http::middleware::timeout(20ms));
    router.get("/t", [](Request &, Response &res) -> Task {
        res.trailer("x-secret", "leak");
        (void)co_await simple_http::corosio::delay(100ms);
        co_return;
    });
    simple_http::corosio::io_context ctx{1};
    const auto out = stream.out;
    run_session_watched(ctx, 250ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
    CHECK(out->find("HTTP/1.1 504") != std::string::npos);
    CHECK(out->find("x-secret") == std::string::npos);
    CHECK(out->find("x-secret: leak") == std::string::npos);
}

// 模块: h1/server；层级: 快速单测
TEST_CASE("review20261220: h1 handler Connection close disables reuse", "[review][h1][keepalive]") {
    ScriptedStream stream;
    stream.in = "GET /x HTTP/1.1\r\nHost: x\r\n\r\nGET /x HTTP/1.1\r\nHost: x\r\n\r\n";
    std::atomic<int> handled{0};
    Router router;
    router.get("/x", [&](Request &, Response &res) -> Task {
        ++handled;
        res.header("connection", "close");
        co_await res.send("bye");
    });
    const auto out = stream.out;
    simple_http::corosio::io_context ctx{1};
    run_session_watched(ctx, 300ms, simple_http::h1::session(std::move(stream), router, H1Limits{}, "peer"));
    CHECK(handled.load() == 1);
    CHECK(out->find("connection: close") != std::string::npos);
}

// 模块: h2/server；层级: 协议集成测试（ScriptedStream）
TEST_CASE("review20261220: small h2 initial window still flushes WINDOW_UPDATE", "[review][h2][flow]") {
    std::string wire{simple_http::h2::kH2ClientPreface};
    wire += simple_http::review_test::h2_frame(4, 0, 0, {}); // client SETTINGS
    std::string head;
    simple_http::h2::hpack_append_literal(head, ":method", "POST");
    simple_http::h2::hpack_append_literal(head, ":scheme", "http");
    simple_http::h2::hpack_append_literal(head, ":path", "/upload");
    simple_http::h2::hpack_append_literal(head, ":authority", "x");
    wire += simple_http::review_test::h2_frame(1, 0x4, 1, head); // END_HEADERS
    wire += simple_http::review_test::h2_frame(0, 0, 1, std::string(1024, 'a'));

    ScriptedStream stream;
    stream.in = std::move(wire);
    Router router;
    router.post("/upload", [](Request &req, Response &) -> Task {
        auto [ec, chunk] = co_await req.body().read();
        if (ec || chunk.eof) {
            co_return;
        }
        (void)co_await req.body().read(); // park until the session is stopped
        co_return;
    });
    simple_http::H2Limits limits;
    limits.initial_window = 1024;
    limits.read_timeout = 0ms;
    const auto out = stream.out;
    simple_http::corosio::io_context ctx{1};
    run_session_watched(ctx, 200ms, simple_http::h2::session(std::move(stream), router, limits, "peer", ctx));

    bool stream_update = false;
    for (std::size_t off = 0; off + 9 <= out->size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + off);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (off + 9 + length > out->size()) {
            break;
        }
        if (p[3] == 8 && length >= 4) { // WINDOW_UPDATE
            const std::uint32_t sid = (static_cast<std::uint32_t>(p[5]) << 24) |
                                      (static_cast<std::uint32_t>(p[6]) << 16) |
                                      (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
            const std::uint32_t inc = (static_cast<std::uint32_t>(p[9]) << 24) |
                                      (static_cast<std::uint32_t>(p[10]) << 16) |
                                      (static_cast<std::uint32_t>(p[11]) << 8) | p[12];
            if (sid == 1 && (inc & 0x7fffffffU) > 0) {
                stream_update = true;
            }
        }
        off += 9 + length;
    }
    CHECK(stream_update);
}
