// Regression tests for the P1 findings of the 2026-12-17 review.
//
// Module + test level are marked on each case: all are fast unit tests except
// the WebSocket reverse-proxy idle check, which starts two loopback servers.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>

#include <simple_http/client/client.h>
#include <simple_http/core/base64.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/proxy/http.h>
#include <simple_http/proxy/websocket.h>
#include <simple_http/proxy/websocket_tunnel.h>
#include <simple_http/server/server.h>
#include <simple_http/websocket/upgrade.h>
#include <simple_http/websocket/websocket.h>

#include "review_test_support.h"

namespace {

using namespace std::chrono_literals;
using simple_http::Error;
using simple_http::Headers;
using simple_http::Method;
using simple_http::Request;
using simple_http::Response;
using simple_http::Task;
using simple_http::Version;

struct OutFrame {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t id = 0;
    std::string_view payload;
};

std::vector<OutFrame> h2_frames(std::string_view wire) {
    std::vector<OutFrame> out;
    const std::size_t head_end = wire.find("\r\n\r\n");
    if (head_end == std::string_view::npos) {
        return out;
    }
    std::size_t pos = head_end + 4;
    while (pos + 9 <= wire.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(wire.data() + pos);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        const std::uint8_t type = p[3];
        const std::uint8_t flags = p[4];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5] & 0x7F) << 24) |
                                 (static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 8) |
                                 p[8];
        if (pos + 9 + length > wire.size()) {
            break;
        }
        out.push_back(OutFrame{type, flags, id, wire.substr(pos + 9, length)});
        pos += 9 + length;
    }
    return out;
}

bool has_h2_frame(std::string_view wire, simple_http::h2::H2FrameType type, std::uint32_t id) {
    for (const auto &frame : h2_frames(wire)) {
        if (frame.type == static_cast<std::uint8_t>(type) && frame.id == id) {
            return true;
        }
    }
    return false;
}

std::string h2_status_head(int status) {
    std::string block;
    simple_http::h2::hpack_append_status(block, status);
    return block;
}

std::string raw_settings_request(std::string_view settings, bool duplicate = false) {
    std::string req = "GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n";
    req += "HTTP2-Settings: ";
    req += settings;
    req += "\r\n";
    if (duplicate) {
        req += "HTTP2-Settings: ";
        req += settings;
        req += "\r\n";
    }
    req += "\r\n";
    return req;
}

simple_http::H1Limits h1_limits_for_upgrade() {
    simple_http::H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.rst_avoidance_delay = 0ms;
    return limits;
}

simple_http::H2Limits h2_limits_for_upgrade() {
    simple_http::H2Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.first_settings_timeout = 1000ms;
    return limits;
}

} // namespace

// 模块: h2c/server；层级: 快速单测
TEST_CASE("p1 20261217: h2c upgrade applies HTTP2-Settings initial stream window", "[p1][h2c][server]") {
    simple_http::review_test::ScriptedStream stream;
    // SETTINGS_INITIAL_WINDOW_SIZE = 0 (base64url of 00 04 00 00 00 00).
    stream.in = raw_settings_request("AAQAAAAA");
    stream.in += simple_http::h2::kH2ClientPreface;
    stream.hold_reads->store(true);

    std::atomic<bool> handled{false};
    simple_http::Router router;
    router.get("/", [&handled](Request &, Response &res) -> Task {
        handled.store(true);
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    simple_http::corosio::io_context context{1};
    simple_http::h1::H2cUpgradeConfig h2c{h2_limits_for_upgrade(), &context};
    const auto out = stream.out;
    simple_http::review_test::run_session_watched(
        context, 300ms,
        simple_http::h1::session(std::move(stream), router, h1_limits_for_upgrade(), "peer", {}, false, h2c, &context));

    CHECK(out->find("HTTP/1.1 101 Switching Protocols") != std::string::npos);
    CHECK(handled.load());
    CHECK(has_h2_frame(*out, simple_http::h2::H2FrameType::Headers, 1));
    // The handler tried to write "ok", but the client's HTTP2-Settings window
    // is zero: no DATA may be emitted before the preface SETTINGS/WINDOW_UPDATE.
    CHECK_FALSE(has_h2_frame(*out, simple_http::h2::H2FrameType::Data, 1));
}

// 模块: h2c/server；层级: 快速单测
TEST_CASE("p1 20261217: h2c upgrade rejects invalid HTTP2-Settings", "[p1][h2c][server]") {
    const std::string bad_window =
        simple_http::base64_url_encode(std::string("\x00\x04\x80\x00\x00\x00", 6)); // INITIAL_WINDOW_SIZE=2^31

    const std::vector<std::pair<std::string, bool>> cases{
        {"!!!", false},
        {"AAM", false}, // not a multiple of 6 bytes after decoding? length 3 chars => 2 bytes
        {bad_window, false},
        {"AAMAAABkAAQAAP__", true}, // duplicate header field
    };
    for (const auto &[settings, duplicate] : cases) {
        DYNAMIC_SECTION("settings=" << settings << " duplicate=" << duplicate) {
            simple_http::review_test::ScriptedStream stream;
            stream.in = raw_settings_request(settings, duplicate);

            std::atomic<bool> handled{false};
            simple_http::Router router;
            router.get("/", [&handled](Request &, Response &) -> Task {
                handled.store(true);
                co_return;
            });

            simple_http::corosio::io_context context{1};
            simple_http::h1::H2cUpgradeConfig h2c{h2_limits_for_upgrade(), &context};
            const auto out = stream.out;
            simple_http::review_test::run_session_watched(context, 150ms,
                                                          simple_http::h1::session(std::move(stream), router,
                                                                                   h1_limits_for_upgrade(), "peer", {},
                                                                                   false, h2c, &context));

            CHECK(out->find("HTTP/1.1 400") != std::string::npos);
            CHECK(out->find("101 Switching Protocols") == std::string::npos);
            CHECK_FALSE(handled.load());
        }
    }
}

// 模块: client/h2；层级: 快速单测
TEST_CASE("p1 20261217: one-shot h2 exchange keeps a stream promised by GOAWAY", "[p1][client][h2]") {
    const auto url = simple_http::detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    simple_http::ClientConfig config;
    simple_http::RequestOptions options;

    SECTION("GOAWAY last-stream-id >= 1 lets stream 1 complete") {
        simple_http::review_test::ScriptedStream stream;
        std::string frames = simple_http::review_test::h2_frame(4, 0, 0, {});
        std::string goaway;
        simple_http::h2::append_u32(goaway, 1);
        simple_http::h2::append_u32(goaway, 0);
        frames += simple_http::review_test::h2_frame(7, 0, 0, goaway);
        std::string head = h2_status_head(200);
        simple_http::h2::hpack_append_literal(head, "content-length", "2");
        frames += simple_http::review_test::h2_frame(1, simple_http::h2::H2_FLAG_END_HEADERS, 1, head);
        frames += simple_http::review_test::h2_frame(0, simple_http::h2::H2_FLAG_END_STREAM, 1, "ok");
        stream.in = std::move(frames);

        auto [ec, response] = simple_http::review_test::run_result(
            simple_http::detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, options));
        CHECK(ec == Error{});
        CHECK(response.status == 200);
        CHECK(response.body == "ok");
    }

    SECTION("GOAWAY last-stream-id 0 rejects stream 1") {
        simple_http::review_test::ScriptedStream stream;
        std::string frames = simple_http::review_test::h2_frame(4, 0, 0, {});
        std::string goaway;
        simple_http::h2::append_u32(goaway, 0);
        simple_http::h2::append_u32(goaway, 0);
        frames += simple_http::review_test::h2_frame(7, 0, 0, goaway);
        stream.in = std::move(frames);

        auto [ec, response] = simple_http::review_test::run_result(
            simple_http::detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, options));
        (void)response;
        CHECK(ec == std::errc::connection_reset);
    }

    SECTION("short GOAWAY is a protocol error") {
        simple_http::review_test::ScriptedStream stream;
        stream.in = simple_http::review_test::h2_frame(4, 0, 0, {});
        stream.in += simple_http::review_test::h2_frame(7, 0, 0, std::string(4, '\0'));

        auto [ec, response] = simple_http::review_test::run_result(
            simple_http::detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, options));
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }
}

// 模块: websocket_tunnel；层级: 快速单测
TEST_CASE("p1 20261217: WebSocket proxy forwards encoded request target", "[p1][ws][proxy]") {
    simple_http::WebSocketReverseProxyTarget target;
    target.host = "backend.example";
    target.port = 8080;

    {
        Request req(Method::Get, "GET", Version::Http11, "/a%20b", Headers{},
                    simple_http::Body(simple_http::Body::Reader{}), "peer", true, false, nullptr);
        req.set_normalized_path("/a b");
        const auto out = simple_http::detail::websocket_tunnel_request_target(req, target);
        REQUIRE(out.has_value());
        CHECK(*out == "/a%20b");
    }
    {
        Request req(Method::Get, "GET", Version::Http11, "/a%3Fb", Headers{},
                    simple_http::Body(simple_http::Body::Reader{}), "peer", true, false, nullptr);
        req.set_normalized_path("/a?b");
        const auto out = simple_http::detail::websocket_tunnel_request_target(req, target);
        REQUIRE(out.has_value());
        CHECK(*out == "/a%3Fb");
    }
    {
        Request req(Method::Get, "GET", Version::Http11, "/old?x=1", Headers{},
                    simple_http::Body(simple_http::Body::Reader{}), "peer", true, false, nullptr);
        target.rewrite_path = "/new";
        const auto out = simple_http::detail::websocket_tunnel_request_target(req, target);
        REQUIRE(out.has_value());
        CHECK(*out == "/new?x=1");
    }
}

// 模块: reverse_proxy/websocket_tunnel；层级: 快速单测
TEST_CASE("p1 20261217: reverse proxies put a bare peer IP in X-Forwarded-For", "[p1][proxy]") {
    SECTION("WebSocket tunnel head strips the port and IPv6 brackets") {
        simple_http::WebSocketReverseProxyTarget target;
        target.host = "backend.example";
        target.port = 8080;

        Headers headers;
        headers.add("host", "front.example");
        headers.add("connection", "Upgrade");
        headers.add("upgrade", "websocket");
        headers.add("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
        headers.add("sec-websocket-version", "13");
        Request req(Method::Get, "GET", Version::Http11, "/chat", std::move(headers),
                    simple_http::Body(simple_http::Body::Reader{}), "203.0.113.9:5555", true, false, nullptr);
        const std::string head =
            simple_http::detail::build_websocket_tunnel_head(req, target, "/chat", "dGhlIHNhbXBsZSBub25jZQ==");
        CHECK(head.find("x-forwarded-for: 203.0.113.9\r\n") != std::string::npos);
        CHECK(head.find(":5555") == std::string::npos);

        Headers headers6;
        headers6.add("host", "front.example");
        headers6.add("connection", "Upgrade");
        headers6.add("upgrade", "websocket");
        headers6.add("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
        headers6.add("sec-websocket-version", "13");
        Request req6(Method::Get, "GET", Version::Http11, "/chat", std::move(headers6),
                     simple_http::Body(simple_http::Body::Reader{}), "[::1]:5555", true, false, nullptr);
        const std::string head6 =
            simple_http::detail::build_websocket_tunnel_head(req6, target, "/chat", "dGhlIHNhbXBsZSBub25jZQ==");
        CHECK(head6.find("x-forwarded-for: ::1\r\n") != std::string::npos);
    }

    SECTION("HTTP reverse proxy strips the port from the peer address") {
        simple_http::corosio::io_context context{1};
        simple_http::corosio::tcp_acceptor acceptor{
            context, simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0}};
        REQUIRE(acceptor.is_open());
        const auto port = acceptor.local_endpoint().port();

        std::string upstream_request;
        auto backend = [&]() -> simple_http::capy::task<> {
            auto [accept_ec, peer] = co_await acceptor.accept();
            if (accept_ec) {
                co_return;
            }
            std::array<char, 4096> buffer{};
            while (upstream_request.find("\r\n\r\n") == std::string::npos) {
                auto [ec, n] = co_await peer.read_some(simple_http::capy::mutable_buffer(buffer.data(), buffer.size()));
                if (ec || n == 0) {
                    co_return;
                }
                upstream_request.append(buffer.data(), n);
            }
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
            (void)co_await simple_http::capy::write(peer,
                                                    simple_http::capy::const_buffer(response.data(), response.size()));
        };

        Headers headers;
        headers.add("host", "front.example");
        Request req(Method::Get, "GET", Version::Http11, "/thing", std::move(headers),
                    simple_http::Body(simple_http::Body::Reader{}), "203.0.113.9:5555", true, false, &context);
        auto sink = std::make_shared<simple_http::review_test::CaptureSink>();
        Response res(*sink, false);
        simple_http::proxy::ProxyConfig target;
        target.target.host = "127.0.0.1";
        target.target.port = port;
        target.target.total_timeout = 1000ms;

        auto front = [&]() -> simple_http::capy::task<> {
            auto cfg = target;
            simple_http::detail::ClientTransport transport{context, simple_http::detail::proxy_client_config(cfg)};
            co_await simple_http::detail::proxy_forward_exchange(req, res, cfg, transport);
            context.stop();
        };
        auto watchdog = [&]() -> simple_http::capy::task<> {
            co_await simple_http::corosio::delay(2s);
            context.stop();
        };
        simple_http::capy::run_async(context.get_executor())(backend());
        simple_http::capy::run_async(context.get_executor())(front());
        simple_http::capy::run_async(context.get_executor())(watchdog());
        context.run();

        CHECK(sink->status == 200);
        CHECK(upstream_request.find("x-forwarded-for: 203.0.113.9\r\n") != std::string::npos);
        CHECK(upstream_request.find(":5555") == std::string::npos);
    }
}

// 模块: multipart_stream；层级: 快速单测（线性复杂度回归）
TEST_CASE("p1 20261217: repeated invalid multipart preamble is linear", "[p1][multipart]") {
    std::string body;
    for (int i = 0; i < 65536; ++i) {
        body += "\r\n--Bx";
    }
    body += "\r\n--B\r\n";

    simple_http::MultipartStreamCallbacks callbacks;
    simple_http::MultipartStreamParser parser("B");
    const auto start = std::chrono::steady_clock::now();
    CHECK(parser.feed(body, callbacks));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 250ms);
}

// 模块: websocket_reverse_proxy/h1 tunnel；层级: 协议集成测试（双回环 Server）
TEST_CASE("p1 20261217: WebSocket reverse proxy idle_timeout is tunnel-wide", "[p1][ws][proxy]") {
    std::atomic<int> ticks{0};
    simple_http::ServerConfig backend_cfg;
    backend_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    backend_cfg.shutdown_grace = 100ms;
    simple_http::Server backend_server{backend_cfg};
    backend_server.router().route(
        {Method::Get, Method::Connect}, "/push", [&ticks](Request &req, Response &res) -> Task {
            if (!req.is_websocket()) {
                co_await res.status(426).header("upgrade", "websocket").send("upgrade required");
                co_return;
            }
            auto [ec, ws] = co_await simple_http::WebSocketUpgrade::accept(req, res);
            if (ec || !ws) {
                co_return;
            }
            for (int i = 0; i < 10; ++i) {
                co_await simple_http::corosio::delay(50ms);
                if (co_await ws->write_text("tick")) {
                    break;
                }
                ticks.fetch_add(1);
            }
            (void)co_await ws->close();
        });
    REQUIRE(backend_server.start() == Error{});

    simple_http::WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = backend_server.port();
    target.idle_timeout = 200ms;
    simple_http::ServerConfig front_cfg;
    front_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    front_cfg.shutdown_grace = 100ms;
    simple_http::Server front_server{front_cfg};
    front_server.router().route({Method::Get, Method::Connect}, "/push",
                                simple_http::make_websocket_reverse_proxy(target));
    REQUIRE(front_server.start() == Error{});

    int received = 0;
    bool handshake_ok = false;
    simple_http::corosio::io_context client_ctx{1};
    const std::string url = "ws://127.0.0.1:" + std::to_string(front_server.port()) + "/push";
    auto client = [&]() -> simple_http::capy::task<> {
        simple_http::Client c{client_ctx, simple_http::ClientConfig{}};
        auto [ec, ws] = co_await c.open_websocket(url);
        if (ec || !ws) {
            client_ctx.stop();
            co_return;
        }
        handshake_ok = true;
        for (;;) {
            auto [read_ec, msg] = co_await ws->read(1000ms);
            if (read_ec || !msg.has_value()) {
                break;
            }
            if (msg->data == "tick") {
                ++received;
            }
        }
        client_ctx.stop();
    };
    auto watchdog = [&]() -> simple_http::capy::task<> {
        co_await simple_http::corosio::delay(3s);
        client_ctx.stop();
    };
    simple_http::capy::run_async(client_ctx.get_executor())(client());
    simple_http::capy::run_async(client_ctx.get_executor())(watchdog());
    client_ctx.run();

    front_server.stop();
    backend_server.stop();

    CHECK(handshake_ok);
    REQUIRE(handshake_ok);
    // The browser never writes. The backend ticks every 50 ms for ~500 ms, so
    // a per-direction 200 ms frontend read timeout would cut this to ~3 ticks.
    CHECK(received >= 8);
    CHECK(ticks.load() >= 8);
}
