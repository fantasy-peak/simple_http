// Regression tests for the P2 findings of the 2026-12-17 review.
//
// Module + test level are marked on each case: all are fast unit tests except
// the WebSocket tunnel refusal check, which uses one loopback socket.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/engine/h3/settings.h>
#include <simple_http/http/extract.h>
#include <simple_http/http/params.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/session.h>
#include <simple_http/openapi/openapi.h>
#include <simple_http/proxy/websocket_target.h>
#include <simple_http/proxy/websocket_tunnel.h>
#include <simple_http/websocket/websocket.h>

#include "review_test_support.h"

namespace p2_review_fixtures {
struct ParamsFixture {
    int page{0};
};

struct BodyFixture {
    int id{0};
};
} // namespace p2_review_fixtures

namespace {

using p2_review_fixtures::BodyFixture;
using p2_review_fixtures::ParamsFixture;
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

std::vector<OutFrame> h2_wire_frames(std::string_view wire) {
    std::vector<OutFrame> out;
    std::size_t pos = 0;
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

std::vector<std::uint32_t> h2_rst_codes(std::string_view wire, std::uint32_t stream_id) {
    std::vector<std::uint32_t> codes;
    for (const auto &frame : h2_wire_frames(wire)) {
        if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::RstStream) && frame.id == stream_id &&
            frame.payload.size() >= 4) {
            const auto *p = reinterpret_cast<const unsigned char *>(frame.payload.data());
            codes.push_back((static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
                            (static_cast<std::uint32_t>(p[2]) << 8) | p[3]);
        }
    }
    return codes;
}

simple_http::Body body_from_string(std::string text) {
    struct State {
        std::string text;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(text), false});
    return simple_http::Body(
        simple_http::Body::Reader{[state]() -> simple_http::capy::task<simple_http::Result<simple_http::ReadResult>> {
            if (state->sent) {
                co_return simple_http::Result<simple_http::ReadResult>{Error{}, simple_http::ReadResult::end()};
            }
            state->sent = true;
            co_return simple_http::Result<simple_http::ReadResult>{Error{},
                                                                   simple_http::ReadResult::chunk(state->text)};
        }});
}

simple_http::capy::task<Error> read_two_ws_messages(simple_http::review_test::ScriptedStream stream) {
    simple_http::WebSocketOptions options;
    options.expect_masked = false;
    options.max_message_bytes = 1024;
    simple_http::WebSocket ws(simple_http::capy::any_stream(std::move(stream)), options);
    auto [first_ec, first] = co_await ws.read(1000ms);
    if (first_ec || !first.has_value()) {
        co_return first_ec ? first_ec : make_error_code(std::errc::invalid_argument);
    }
    auto [second_ec, second] = co_await ws.read(1000ms);
    co_return second_ec;
}

} // namespace

// 模块: h1/server；层级: 快速单测
TEST_CASE("p2 20261217: h1 HEAD early error omits the response body", "[p2][h1][server]") {
    simple_http::review_test::ScriptedStream stream;
    stream.in = "HEAD / HTTP/1.1\r\nHost: bad host\r\n\r\n";

    simple_http::H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.rst_avoidance_delay = 0ms;

    simple_http::Router router;
    simple_http::corosio::io_context context{1};
    const auto out = stream.out;
    simple_http::review_test::run_session_watched(context, 100ms,
                                                  simple_http::h1::session(std::move(stream), router, limits, "peer"));

    CHECK(out->find("HTTP/1.1 400") != std::string::npos);
    CHECK(out->find("content-length: 9") != std::string::npos);
    const auto head_end = out->find("\r\n\r\n");
    REQUIRE(head_end != std::string::npos);
    CHECK(out->size() == head_end + 4);
}

// 模块: h2/server；层级: 快速单测
TEST_CASE("p2 20261217: h2 short-body protocol error wins over incomplete response reset", "[p2][h2][server]") {
    simple_http::review_test::ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string{simple_http::h2::kH2ClientPreface};
    stream.in += simple_http::review_test::h2_frame(4, 0, 0, {});
    std::string head;
    simple_http::h2::hpack_append_literal(head, ":method", "POST");
    simple_http::h2::hpack_append_literal(head, ":scheme", "http");
    simple_http::h2::hpack_append_literal(head, ":path", "/x");
    simple_http::h2::hpack_append_literal(head, ":authority", "localhost");
    simple_http::h2::hpack_append_literal(head, "content-length", "10");
    stream.in += simple_http::review_test::h2_frame(1, 0x4, 1, head);
    stream.in += simple_http::review_test::h2_frame(0, 0x1, 1, "abc");

    std::error_code body_ec{};
    simple_http::Router router;
    router.post("/x", [&body_ec](Request &req, Response &res) -> Task {
        res.status(200).content_type("text/plain");
        co_await res.begin();
        auto [ec, body] = co_await req.body().read_all(0);
        (void)body;
        body_ec = ec;
    });

    simple_http::H2Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.first_settings_timeout = 1000ms;
    simple_http::corosio::io_context context{1};
    const auto out = stream.out;
    simple_http::review_test::run_session_watched(
        context, 200ms, simple_http::h2::session(std::move(stream), router, limits, "peer", context));

    CHECK(body_ec == std::errc::protocol_error);
    const auto codes = h2_rst_codes(*out, 1);
    REQUIRE_FALSE(codes.empty());
    CHECK(codes.front() == simple_http::h2::H2_PROTOCOL_ERROR);
    CHECK(codes.end() == std::find(codes.begin(), codes.end(), simple_http::h2::H2_INTERNAL_ERROR));
}

// 模块: h2/server；层级: 快速单测
TEST_CASE("p2 20261217: h2 DATA after local CANCEL does not emit a second RST", "[p2][h2][server]") {
    simple_http::review_test::ScriptedStream stream;
    stream.hold_reads->store(true);
    const auto feed = stream.feed;
    stream.in = std::string{simple_http::h2::kH2ClientPreface};
    stream.in += simple_http::review_test::h2_frame(4, 0, 0, {});
    std::string head;
    simple_http::h2::hpack_append_literal(head, ":method", "POST");
    simple_http::h2::hpack_append_literal(head, ":scheme", "http");
    simple_http::h2::hpack_append_literal(head, ":path", "/x");
    simple_http::h2::hpack_append_literal(head, ":authority", "localhost");
    stream.in += simple_http::review_test::h2_frame(1, 0x4, 1, head);

    simple_http::Router router;
    router.post("/x", [](Request &req, Response &) -> Task {
        req.cancel();
        co_await simple_http::corosio::delay(60ms);
    });

    simple_http::H2Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.first_settings_timeout = 1000ms;
    simple_http::corosio::io_context context{1};
    const auto out = stream.out;
    auto feeder = [&]() -> Task {
        co_await simple_http::corosio::delay(20ms);
        feed->append(simple_http::review_test::h2_frame(0, 0x1, 1, "x"));
    };
    simple_http::capy::run_async(context.get_executor())(feeder());
    simple_http::review_test::run_session_watched(
        context, 150ms, simple_http::h2::session(std::move(stream), router, limits, "peer", context));

    const auto codes = h2_rst_codes(*out, 1);
    REQUIRE(codes.size() == 1);
    CHECK(codes.front() == simple_http::h2::H2_CANCEL);
}

// 模块: h3/settings；层级: 快速单测
TEST_CASE("p2 20261217: h3 max_header_bytes 0 advertises the maximum field section size", "[p2][h3]") {
    simple_http::H3Limits limits;
    limits.max_header_bytes = 0;
    const auto settings = simple_http::h3::make_settings(limits);
    CHECK(settings.max_field_section_size == (std::uint64_t{1} << 62) - 1);
    limits.max_header_bytes = 1024;
    CHECK(simple_http::h3::make_settings(limits).max_field_section_size == 1024);
}

// 模块: any/extract/json/openapi；层级: 快速单测
TEST_CASE("p2 20261217: JSON parsers reject trailing garbage", "[p2][glaze][params][openapi]") {
    using HeaderPage = simple_http::Header<int, "x-page">;
    auto req = simple_http::review_test::make_request("/", Method::Get, {{"x-page", "12junk"}});
    auto extracted = simple_http::review_test::run_result(simple_http::Extractor<HeaderPage>::run(*req));
    CHECK_FALSE(extracted.ok());
    CHECK(extracted.error.status == simple_http::status::bad_request);

    CHECK_FALSE(simple_http::form_params<ParamsFixture>("page=12junk").has_value());
    CHECK(simple_http::form_params<ParamsFixture>("page=12").has_value());

    Headers headers;
    Request body_req(Method::Post, "POST", Version::Http11, "/json", std::move(headers),
                     body_from_string(R"({"id":1} trailing)"), "", false, false, nullptr, nullptr);
    auto json_extracted =
        simple_http::review_test::run_result(simple_http::Extractor<simple_http::Json<BodyFixture>>::run(body_req));
    CHECK_FALSE(json_extracted.ok());
    CHECK(json_extracted.error.status == simple_http::status::bad_request);

    Headers openapi_headers;
    Request openapi_req(Method::Post, "POST", Version::Http11, "/openapi", std::move(openapi_headers),
                        body_from_string(R"({"id":1} trailing)"), "", false, false, nullptr, nullptr);
    simple_http::openapi::BodyReadError err;
    auto parsed =
        simple_http::review_test::run_result(simple_http::openapi::async_read_body<BodyFixture>(openapi_req, err));
    CHECK_FALSE(parsed.has_value());
    CHECK(err.status == 400);
}

// 模块: client/sse；层级: 快速单测
TEST_CASE("p2 20261217: h1.0 SSE ignores Transfer-Encoding and reads to EOF", "[p2][client][sse]") {
    simple_http::review_test::ScriptedStream stream;
    stream.in = "HTTP/1.0 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
                "data: hi\n\n";
    const auto url = simple_http::detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    simple_http::SseOptions options;
    auto [ec, sse] =
        simple_http::review_test::run_result(simple_http::detail::sse_handshake(std::move(stream), *url, options));
    REQUIRE(ec == Error{});
    REQUIRE(sse != nullptr);
    auto [event_ec, event] = simple_http::review_test::run_result(sse->read());
    CHECK(event_ec == Error{});
    REQUIRE(event.has_value());
    CHECK(event->data == "hi");
}

// 模块: websocket/parser；层级: 快速单测
TEST_CASE("p2 20261217: stale fragmented-text state does not turn a continuation protocol error into 1007",
          "[p2][ws]") {
    simple_http::review_test::ScriptedStream stream;
    stream.max_read = 1;
    // A complete fragmented text message, then a continuation frame without a
    // started message whose single payload octet is invalid UTF-8.
    stream.in.append("\x01\x01h");    // FIN=0, Text, len=1, "h"
    stream.in.append("\x80\x01i");    // FIN=1, Continuation, len=1, "i"
    stream.in.append("\x80\x01\xff"); // FIN=1, Continuation, len=1, 0xff (no message active)

    CHECK(simple_http::review_test::run_result(read_two_ws_messages(std::move(stream))) == std::errc::protocol_error);
}

// 模块: websocket_tunnel；层级: 协议集成测试（单回环 socket）
TEST_CASE("p2 20261217: ws tunnel refusal reports a truncated Content-Length body", "[p2][ws][proxy]") {
    simple_http::corosio::io_context context{1};
    simple_http::corosio::tcp_acceptor acceptor{
        context, simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    auto backend = [&]() -> simple_http::capy::task<> {
        auto [accept_ec, peer] = co_await acceptor.accept();
        if (accept_ec) {
            co_return;
        }
        std::array<char, 4096> buffer{};
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            auto [ec, n] = co_await peer.read_some(simple_http::capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return;
            }
            request.append(buffer.data(), n);
        }
        constexpr std::string_view response = "HTTP/1.1 403 Forbidden\r\ncontent-length: 100\r\n\r\n0123456789";
        (void)co_await simple_http::capy::write(peer,
                                                simple_http::capy::const_buffer(response.data(), response.size()));
        (void)peer.shutdown(simple_http::corosio::shutdown_type::shutdown_send);
        co_await simple_http::corosio::delay(100ms);
    };

    Headers headers;
    headers.add("Host", "front.example");
    headers.add("Upgrade", "websocket");
    headers.add("Connection", "Upgrade");
    headers.add("Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    headers.add("Sec-WebSocket-Version", "13");
    Request request(Method::Get, "GET", Version::Http11, "/chat", std::move(headers),
                    simple_http::Body(simple_http::Body::Reader{}), "peer", true, false, &context);

    simple_http::WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = port;
    target.connect_timeout = 1000ms;

    Error tunnel_ec{};
    bool done = false;
    auto probe = [&]() -> simple_http::capy::task<> {
        auto tunnel = co_await simple_http::detail::open_websocket_tunnel(context, request, target);
        tunnel_ec = tunnel.ec;
        done = true;
        context.stop();
    };
    auto watchdog = [&]() -> simple_http::capy::task<> {
        co_await simple_http::corosio::delay(2s);
        context.stop();
    };
    simple_http::capy::run_async(context.get_executor())(backend());
    simple_http::capy::run_async(context.get_executor())(probe());
    simple_http::capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(tunnel_ec == std::errc::connection_reset);
}

// 模块: middleware/session；层级: 快速单测
TEST_CASE("p2 20261217: rolling session with regenerate_id emits one Set-Cookie", "[p2][session][middleware]") {
    simple_http::Router router;
    auto store = std::make_shared<simple_http::MemorySessionStore>();
    simple_http::SessionConfig config;
    config.secure = false;
    router.use(simple_http::middleware::session(store, config));
    router.get("/login", [](Request &req, Response &res) -> Task {
        if (auto *state = simple_http::session(req); state != nullptr) {
            state->regenerate_id();
        }
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    auto first =
        simple_http::review_test::dispatch(router, simple_http::review_test::make_request("/login", Method::Get));
    CHECK(first->status == 200);
    auto first_cookies = first->headers.get_all(simple_http::field::set_cookie);
    REQUIRE(first_cookies.size() == 1);
    const std::string first_value{first_cookies.front()};
    CHECK(first_value.find("sid=") == 0);

    const std::string cookie_pair = first_value.substr(0, first_value.find(';'));
    auto second = simple_http::review_test::dispatch(
        router, simple_http::review_test::make_request("/login", Method::Get, {{"cookie", cookie_pair}}));
    CHECK(second->status == 200);
    auto second_cookies = second->headers.get_all(simple_http::field::set_cookie);
    REQUIRE(second_cookies.size() == 1);
    CHECK(std::string{second_cookies.front()}.find("sid=") == 0);
    CHECK(std::string{second_cookies.front()} != first_value);
}

// 模块: middleware/session；层级: 快速单测
TEST_CASE("p2 20261217: MemorySessionStore expiry index stays consistent across touch/destroy", "[p2][session]") {
    using simple_http::SessionData;
    simple_http::MemorySessionStore store(10);
    const std::int64_t future = simple_http::now_unix() + 600;
    SessionData data;
    data.values["k"] = "v";
    data.expires_unix = future;

    CHECK(simple_http::review_test::run_result(store.save("a", data)) == Error{});
    CHECK(simple_http::review_test::run_result(store.save("b", data)) == Error{});
    CHECK(simple_http::review_test::run_result(store.save("c", data)) == Error{});
    CHECK(store.size() == 3);

    CHECK(simple_http::review_test::run_result(store.touch("a", simple_http::now_unix() - 10)) == Error{});
    auto [load_ec, loaded] = simple_http::review_test::run_result(store.load("a"));
    CHECK(load_ec == Error{});
    CHECK_FALSE(loaded.has_value());
    CHECK(store.size() == 2);
    CHECK(simple_http::review_test::run_result(store.destroy("b")) == Error{});
    CHECK(store.size() == 1);
    CHECK(simple_http::review_test::run_result(store.destroy("c")) == Error{});
    CHECK(store.size() == 0);

    simple_http::MemorySessionStore bounded(2);
    CHECK(simple_http::review_test::run_result(bounded.save("a", data)) == Error{});
    CHECK(simple_http::review_test::run_result(bounded.save("b", data)) == Error{});
    CHECK(simple_http::review_test::run_result(bounded.save("c", data)) == Error{});
    CHECK(bounded.size() == 2);
}
