// Response trailers (RFC 9110 §6.5) on the coroutine tree: the Response facade
// accumulates them, h1 carries them in the chunked terminator, and h2 sends a
// trailing HEADERS frame with END_STREAM. Request trailers are checked over h2.
//
// Wire cases use a real Server plus a blocking raw client so they assert the
// bytes, not a mock.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio.hpp>

#include <simple_http/engine/h2/h2_frame.h>
#include <simple_http/response.h>
#include <simple_http/router.h>
#include <simple_http/server.h>

#include "wire_test_support.h"

using namespace simple_http;
using namespace next_test;

namespace {

capy::task<> capture_result(capy::task<Error> task, std::optional<Error> &result) { result = co_await std::move(task); }

Error drive(corosio::io_context &ioc, capy::task<Error> task) {
    std::optional<Error> result;
    capy::run_async(ioc.get_executor())(capture_result(std::move(task), result));
    ioc.run();
    ioc.restart();
    REQUIRE(result.has_value());
    return *result;
}

ServerConfig h1_config() {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    cfg.worker_threads = 1;
    cfg.shutdown_grace = std::chrono::milliseconds{200};
    return cfg;
}

ServerConfig h2_config() {
    ServerConfig cfg = h1_config();
    cfg.h2_only = true;
    return cfg;
}

std::vector<std::pair<std::string, std::string>> request_fields(std::string_view method, std::string_view path) {
    return {{":method", std::string(method)},
            {":scheme", "http"},
            {":path", std::string(path)},
            {":authority", "example.com"}};
}

} // namespace

// --- Response facade: no connection involved --------------------------------

TEST_CASE("trailers: send() with trailers uses streaming framing", "[trailers]") {
    corosio::io_context ioc;
    RecordingSink sink;
    Response res{sink, false};
    res.trailer("grpc-status", "0").trailer("server-timing", "db;dur=3");

    CHECK_FALSE(drive(ioc, res.send("payload")));

    CHECK(sink.status == 200);
    CHECK(sink.bodyless == false);
    CHECK_FALSE(sink.content_length.has_value()); // trailers need chunked framing
    CHECK(sink.chunks == std::vector<std::string>{"payload"});
    CHECK(sink.announced_trailers.get("grpc-status").value_or("") == "0");
    CHECK(sink.trailers.get("grpc-status").value_or("") == "0");
    CHECK(sink.trailers.get("server-timing").value_or("") == "db;dur=3");
    CHECK(sink.finished);
}

TEST_CASE("trailers: finish() delivers accumulated trailers after the last chunk", "[trailers]") {
    corosio::io_context ioc;
    RecordingSink sink;
    Response res{sink, false};
    res.trailer("grpc-status", "0");

    CHECK_FALSE(drive(ioc, res.begin()));
    CHECK_FALSE(drive(ioc, res.write("part")));
    CHECK_FALSE(drive(ioc, res.finish("tail")));

    CHECK(sink.chunks == std::vector<std::string>{"part"});
    CHECK(sink.last_chunk == "tail");
    CHECK(sink.trailers.get("grpc-status").value_or("") == "0");
    CHECK(sink.finished);
}

TEST_CASE("trailers: a second response head is refused", "[trailers]") {
    corosio::io_context ioc;
    RecordingSink sink;
    Response res{sink, false};

    CHECK_FALSE(drive(ioc, res.send("one")));
    CHECK(sink.heads == 1);
    CHECK(drive(ioc, res.send("two")) == make_error_code(std::errc::invalid_argument));
    CHECK(drive(ioc, res.begin()) == make_error_code(std::errc::invalid_argument));
    CHECK(sink.heads == 1);
}

TEST_CASE("trailers: HEAD keeps Content-Length and sends no body", "[trailers]") {
    corosio::io_context ioc;
    RecordingSink sink;
    sink.head = true;
    Response res{sink, true};
    res.trailer("x-checksum", "abc123");

    CHECK_FALSE(drive(ioc, res.send("hello")));

    CHECK(sink.status == 200);
    CHECK(sink.bodyless);
    REQUIRE(sink.content_length.has_value());
    CHECK(*sink.content_length == 5);
    CHECK(sink.chunks.empty());
    CHECK(sink.last_chunk.empty());
}

TEST_CASE("trailers: a 204 with trailers stays bodyless", "[trailers]") {
    corosio::io_context ioc;
    RecordingSink sink;
    Response res{sink, false};
    res.status(204).trailer("x-checksum", "abc123");

    CHECK_FALSE(drive(ioc, res.send("must not appear")));

    CHECK(sink.status == 204);
    CHECK(sink.bodyless);
    CHECK(sink.chunks.empty());
    CHECK(sink.last_chunk.empty());
}

TEST_CASE("trailers: streaming begin rejects 204/304 and interim statuses", "[trailers]") {
    corosio::io_context ioc;
    for (const int code : {204, 304, 100}) {
        RecordingSink sink;
        Response res{sink, false};
        res.status(code);
        CHECK(drive(ioc, res.begin()) == make_error_code(std::errc::invalid_argument));
        CHECK(sink.heads == 0);
    }
}

TEST_CASE("trailers: out-of-range status is refused", "[trailers]") {
    corosio::io_context ioc;
    for (const int code : {0, 99, 600, 9999}) {
        RecordingSink sink;
        Response res{sink, false};
        res.status(code);
        CHECK(drive(ioc, res.send("x")) == make_error_code(std::errc::invalid_argument));
        CHECK(sink.heads == 0);
    }
    for (const int code : {200, 599}) {
        RecordingSink sink;
        Response res{sink, false};
        res.status(code);
        CHECK_FALSE(drive(ioc, res.send("")));
        CHECK(sink.status == code);
    }
}

// --- h1 wire ----------------------------------------------------------------

TEST_CASE("trailers/h1: the chunked terminator carries the trailer section", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/grpc", [](Request &, Response &res) -> capy::task<> {
        res.content_type("application/grpc");
        res.trailer("grpc-status", "0");
        (void)co_await res.begin();
        (void)co_await res.write("hello");
        (void)co_await res.finish();
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /grpc HTTP/1.1\r\nHost: x\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(true, response));

    CHECK(response.status == 200);
    CHECK(response.body == "hello");
    CHECK(response.headers.find("transfer-encoding: chunked") != std::string::npos);
    CHECK(response.headers.find("trailer: grpc-status") != std::string::npos);
    CHECK(response.trailers.get("grpc-status").value_or("") == "0");
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: an injected trailer value is dropped, valid ones survive", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/inject", [](Request &, Response &res) -> capy::task<> {
        res.trailer("x-bad", "a\r\nInjected: 1");
        res.trailer("x-ok", "fine");
        (void)co_await res.begin();
        (void)co_await res.write("x");
        (void)co_await res.finish();
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /inject HTTP/1.1\r\nHost: x\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(true, response));

    CHECK(response.body == "x");
    CHECK(response.trailers.get("x-ok").value_or("") == "fine");
    CHECK_FALSE(response.trailers.contains("x-bad"));
    CHECK(response.headers.find("Injected:") == std::string::npos);
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: an empty write does not terminate a chunked body", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/empty", [](Request &, Response &res) -> capy::task<> {
        (void)co_await res.begin();
        (void)co_await res.write("");
        (void)co_await res.write("tail");
        (void)co_await res.finish();
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /empty HTTP/1.1\r\nHost: x\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(true, response));

    CHECK(response.body == "tail");
    CHECK(response.headers.find("transfer-encoding: chunked") != std::string::npos);
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: an unfinished streamed response is not reused", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/a", [](Request &, Response &res) -> capy::task<> {
        (void)co_await res.begin();
        // Deliberately no finish(): the chunked body has no terminator.
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /a HTTP/1.1\r\nHost: x\r\n\r\n"
                      "GET /b HTTP/1.1\r\nHost: x\r\n\r\n"));
    const std::string wire = conn.read_to_eof();
    std::size_t count = 0;
    for (std::size_t pos = wire.find("HTTP/1.1 200"); pos != std::string::npos;
         pos = wire.find("HTTP/1.1 200", pos + 1)) {
        ++count;
    }
    CHECK(count == 1);
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: HTTP/1.0 streamed body is close-delimited, trailers dropped", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/s", [](Request &, Response &res) -> capy::task<> {
        res.trailer("x-checksum", "abc123");
        (void)co_await res.begin();
        (void)co_await res.write("first ");
        (void)co_await res.write("second");
        (void)co_await res.finish();
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /s HTTP/1.0\r\nHost: x\r\nConnection: keep-alive\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(true, response));

    CHECK(response.status == 200);
    CHECK(response.headers.find("transfer-encoding") == std::string::npos);
    CHECK(response.body == "first second");
    CHECK(response.trailers.empty());
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: HTTP/1.0 one-shot with trailers keeps Content-Length", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/one", [](Request &, Response &res) -> capy::task<> {
        res.trailer("x-checksum", "abc123");
        (void)co_await res.send("hello");
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /one HTTP/1.0\r\nHost: x\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(true, response));

    CHECK(response.status == 200);
    CHECK(response.headers.find("content-length: 5") != std::string::npos);
    CHECK(response.headers.find("transfer-encoding") == std::string::npos);
    CHECK(response.headers.find("x-checksum") == std::string::npos);
    CHECK(response.body == "hello");
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h1: a 204 with trailers stays bodyless", "[trailers][h1]") {
    Server server{h1_config()};
    server.route(Method::Get, "/none", [](Request &, Response &res) -> capy::task<> {
        res.status(204).trailer("x-checksum", "abc123");
        (void)co_await res.send("must not appear");
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H1Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /none HTTP/1.1\r\nHost: x\r\n\r\n"));
    H1Response response;
    REQUIRE(conn.read_response(false, response));

    CHECK(response.status == 204);
    CHECK(response.headers.find("transfer-encoding") == std::string::npos);
    CHECK(response.headers.find("must not appear") == std::string::npos);
    CHECK(response.trailers.empty());
    conn.close();
    server.stop();
}

// --- h2 wire ----------------------------------------------------------------

TEST_CASE("trailers/h2: trailers are a trailing HEADERS frame with END_STREAM", "[trailers][h2]") {
    Server server{h2_config()};
    server.route(Method::Get, "/grpc", [](Request &, Response &res) -> capy::task<> {
        res.content_type("application/grpc");
        res.trailer("grpc-status", "0");
        (void)co_await res.begin();
        (void)co_await res.write("hello");
        (void)co_await res.finish();
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H2Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(
        conn.send_headers(1, codec::H2_FLAG_END_HEADERS | codec::H2_FLAG_END_STREAM, request_fields("GET", "/grpc")));

    std::vector<codec::HpackHeader> fields;
    std::vector<H2Frame> frames;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data, &frames));

    CHECK(data == "hello");
    REQUIRE(frames.size() >= 3);
    CHECK(frames[0].type == static_cast<std::uint8_t>(codec::H2FrameType::Headers));
    CHECK(frames[1].type == static_cast<std::uint8_t>(codec::H2FrameType::Data));
    CHECK((frames[1].flags & codec::H2_FLAG_END_STREAM) == 0); // END_STREAM withheld
    CHECK(frames.back().type == static_cast<std::uint8_t>(codec::H2FrameType::Headers));
    CHECK((frames.back().flags & codec::H2_FLAG_END_STREAM) != 0);
    CHECK((frames.back().flags & codec::H2_FLAG_END_HEADERS) != 0);

    bool saw_status = false;
    for (const auto &field : fields) {
        if (field.name == "grpc-status" && field.value == "0") {
            saw_status = true;
        }
    }
    CHECK(saw_status);
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h2: request trailers reach Request::trailers()", "[trailers][h2]") {
    Server server{h2_config()};
    server.route(Method::Post, "/echo", [](Request &req, Response &res) -> capy::task<> {
        auto [ec, body] = co_await req.body().read_all(0);
        if (ec) {
            res.status(400);
            co_await res.send("bad");
            co_return;
        }
        const std::string check(req.trailers().get("x-check").value_or("missing"));
        co_await res.send(body + ":" + check);
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H2Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, codec::H2_FLAG_END_HEADERS, request_fields("POST", "/echo")));
    REQUIRE(conn.send_frame(codec::H2FrameType::Data, 0, 1, "abc"));

    std::string trailer_block;
    codec::hpack_append_literal(trailer_block, "x-check", "yes");
    REQUIRE(conn.send_frame(codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS | codec::H2_FLAG_END_STREAM, 1,
                            trailer_block));

    std::vector<codec::HpackHeader> fields;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data));
    CHECK(data == "abc:yes");
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h2: a HEAD response with trailers ends at HEADERS", "[trailers][h2]") {
    Server server{h2_config()};
    server.route(Method::Get, "/head", [](Request &, Response &res) -> capy::task<> {
        res.content_type("text/plain");
        res.trailer("x-checksum", "abc123");
        (void)co_await res.send("hello");
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H2Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(
        conn.send_headers(1, codec::H2_FLAG_END_HEADERS | codec::H2_FLAG_END_STREAM, request_fields("HEAD", "/head")));

    std::vector<codec::HpackHeader> fields;
    std::vector<H2Frame> frames;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data, &frames));

    REQUIRE(frames.size() == 1);
    CHECK(frames[0].type == static_cast<std::uint8_t>(codec::H2FrameType::Headers));
    CHECK((frames[0].flags & codec::H2_FLAG_END_STREAM) != 0);
    CHECK(data.empty());
    conn.close();
    server.stop();
}

TEST_CASE("trailers/h2: a 204 response never carries a DATA frame", "[trailers][h2]") {
    Server server{h2_config()};
    server.route(Method::Get, "/none", [](Request &, Response &res) -> capy::task<> {
        res.status(204);
        (void)co_await res.send("must not appear");
    });
    REQUIRE_FALSE(server.start());
    const auto port = server.port();

    H2Conn conn{port};
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(
        conn.send_headers(1, codec::H2_FLAG_END_HEADERS | codec::H2_FLAG_END_STREAM, request_fields("GET", "/none")));

    std::vector<codec::HpackHeader> fields;
    std::vector<H2Frame> frames;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data, &frames));

    REQUIRE(frames.size() == 1);
    CHECK((frames[0].flags & codec::H2_FLAG_END_STREAM) != 0);
    bool saw_204 = false;
    for (const auto &field : fields) {
        if (field.name == ":status" && field.value == "204") {
            saw_204 = true;
        }
    }
    CHECK(saw_204);
    CHECK(data.empty());
    conn.close();
    server.stop();
}
