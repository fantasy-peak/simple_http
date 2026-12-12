// WS upgrades run the HTTP middleware chain before switching protocols.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/detail/h1_session.h>
#include <simple_http/detail/h2_session.h>
#include <simple_http/engine/h2/hpack_decode.h>
#include <simple_http/websocket_reverse_proxy.h>

#include "../support/ws_test_support.h"
#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

constexpr std::string_view kWsHandshake = "GET {path} HTTP/1.1\r\n"
                                          "Host: test\r\n"
                                          "{connection}"
                                          "Upgrade: websocket\r\n"
                                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                          "Sec-WebSocket-Version: 13\r\n"
                                          "\r\n";

std::string ws_request(std::string_view path, bool close = false) {
    std::string request;
    request.reserve(256);
    for (const char ch : kWsHandshake) {
        request.push_back(ch);
    }
    const auto replace = [&](std::string_view from, std::string_view to) {
        const auto pos = request.find(from);
        if (pos != std::string::npos) {
            request.replace(pos, from.size(), to);
        }
    };
    replace("{path}", path);
    replace("{connection}", close ? "Connection: Upgrade, close\r\n" : "Connection: Upgrade\r\n");
    return request;
}

template <class Session> bool run_session(corosio::io_context &context, Session session) {
    bool done = false;
    auto body = [&]() -> capy::task<> {
        co_await session();
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        for (int i = 0; i < 300 && !done; ++i) {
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

bool h2_has_status(std::string_view out, std::string_view status) {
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

std::string h2_extended_connect_block() {
    std::string block;
    h2::hpack_append_literal(block, ":method", "CONNECT");
    h2::hpack_append_literal(block, ":protocol", "websocket");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/chat");
    h2::hpack_append_literal(block, ":authority", "example.com");
    // RFC 8441 §5 requires both on an extended CONNECT.
    h2::hpack_append_literal(block, "sec-websocket-version", "13");
    h2::hpack_append_literal(block, "sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
    return block;
}

} // namespace

TEST_CASE("ws: h1 global middleware rejects before the 101", "[ws][middleware][h1]") {
    ScriptedStream stream;
    stream.in = ws_request("/chat", /*close=*/true);

    Router router;
    bool saw_ws = false;
    router.use([&](Request &req, Response &res, Next) -> capy::task<void> {
        saw_ws = req.is_websocket();
        res.status(status::unauthorized).content_type("text/plain; charset=utf-8");
        co_await res.send("no\n");
    });
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(saw_ws);
    CHECK(out->find("HTTP/1.1 401") != std::string::npos);
    CHECK(out->find("101 Switching Protocols") == std::string::npos);
}

TEST_CASE("ws: h1 global and group middleware run before the handler", "[ws][middleware][h1]") {
    ScriptedStream stream;
    stream.in = ws_request("/api/chat");

    Router router;
    std::vector<int> order;
    bool saw_ws = false;
    router.use([&](Request &req, Response &, Next next) -> capy::task<void> {
        order.push_back(1);
        saw_ws = req.is_websocket();
        req.set_request_state(std::make_shared<int>(1));
        co_await next();
    });
    Middleware group_middleware = [&](Request &req, Response &, Next next) -> capy::task<void> {
        order.push_back(2);
        const auto value = req.get_request_state<int>();
        if (value) {
            req.set_request_state(std::make_shared<int>(*value + 1));
        }
        co_await next();
    };
    int handler_value = 0;
    Method handler_method = Method::Unknown;
    router.group("/api", {group_middleware}, [&](Router &api) {
        ws_test::ws(api, "/chat", [&](Request &req, WebSocket &ws) -> capy::task<void> {
            const auto value = req.get_request_state<int>();
            handler_value = value ? *value : 0;
            handler_method = req.method();
            co_await ws.close(websocket_close::normal);
        });
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(saw_ws);
    CHECK(order == std::vector<int>{1, 2});
    CHECK(handler_value == 2);
    CHECK(handler_method == Method::Get);
    CHECK(out->find("101 Switching Protocols") != std::string::npos);
}

TEST_CASE("ws: h1 WebSocket reverse proxy group middleware rejects before dialing the backend",
          "[ws][middleware][h1][proxy]") {
    ScriptedStream stream;
    stream.in = ws_request("/api/proxy", /*close=*/true);

    Router router;
    bool saw_ws = false;
    router.group("/api", {[&](Request &req, Response &res, Next) -> capy::task<void> {
                     saw_ws = req.is_websocket();
                     res.status(status::unauthorized).content_type("text/plain; charset=utf-8");
                     co_await res.send("no\n");
                 }},
                 [](Router &api) {
                     api.route({Method::Get, Method::Connect}, "/proxy",
                               make_websocket_reverse_proxy(WebSocketReverseProxyTarget{}));
                 });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(saw_ws);
    CHECK(out->find("HTTP/1.1 401") != std::string::npos);
    CHECK(out->find("502") == std::string::npos);
}

TEST_CASE("ws: h2 extended CONNECT runs global middleware", "[ws][middleware][h2]") {
    ScriptedStream stream;
    std::string input = std::string(h2::kH2ClientPreface);
    input += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    input += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                      static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS), 1,
                      h2_extended_connect_block());
    stream.in = std::move(input);

    Router router;
    bool saw_ws = false;
    router.use([&](Request &req, Response &res, Next) -> capy::task<void> {
        saw_ws = req.is_websocket();
        res.status(status::unauthorized).content_type("text/plain; charset=utf-8");
        co_await res.send("no\n");
    });
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_session(context, session));
    CHECK(saw_ws);
    CHECK(h2_has_status(*out, "401"));
    CHECK_FALSE(h2_has_status(*out, "200"));
}

TEST_CASE("ws: h2 extended CONNECT upgrades with the real CONNECT method", "[ws][upgrade][h2]") {
    ScriptedStream stream;
    std::string input = std::string(h2::kH2ClientPreface);
    input += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    input += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                      static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS), 1,
                      h2_extended_connect_block());
    stream.in = std::move(input);

    Router router;
    bool saw_ws = false;
    Method seen = Method::Unknown;
    ws_test::ws(router, "/chat", [&](Request &req, WebSocket &) -> capy::task<void> {
        saw_ws = req.is_websocket();
        seen = req.method();
        co_return;
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_session(context, session));
    CHECK(saw_ws);
    CHECK(seen == Method::Connect);
    CHECK(h2_has_status(*out, "200"));
}

TEST_CASE("ws: a plain GET misses the upgrade and gets 426", "[ws][upgrade][h1]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";

    Router router;
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(out->find("HTTP/1.1 426") != std::string::npos);
    CHECK(out->find("101 Switching Protocols") == std::string::npos);
}

TEST_CASE("ws: a malformed key is rejected by the upgrade API", "[ws][upgrade][h1]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n";

    Router router;
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(out->find("HTTP/1.1 400") != std::string::npos);
    CHECK(out->find("101 Switching Protocols") == std::string::npos);
}

TEST_CASE("ws: select_protocol negotiates one offered subprotocol", "[ws][upgrade][h1]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Protocol: chat, superchat\r\n\r\n";

    Router router;
    router.route({Method::Get, Method::Connect}, "/chat", [](Request &req, Response &res) -> capy::task<void> {
        WebSocketUpgradeOptions options;
        options.select_protocol = [](const Request &, std::span<const std::string> offered) {
            for (const auto &item : offered) {
                if (item == "superchat") {
                    return item;
                }
            }
            return std::string{};
        };
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res, options);
        (void)ec;
        (void)ws;
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(out->find("101 Switching Protocols") != std::string::npos);
    CHECK(out->find("sec-websocket-protocol: superchat") != std::string::npos);
}

TEST_CASE("ws: the default Origin check denies a cross-origin upgrade", "[ws][upgrade][h1][security]") {
    ScriptedStream stream;
    stream.in = "GET /chat HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                "Origin: https://evil.example\r\n\r\n";

    Router router;
    ws_test::ws(router, "/chat", [](Request &, WebSocket &) -> capy::task<void> { co_return; });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{1000};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{1000};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };

    REQUIRE(run_session(context, session));
    CHECK(out->find("HTTP/1.1 403") != std::string::npos);
    CHECK(out->find("101 Switching Protocols") == std::string::npos);
}
