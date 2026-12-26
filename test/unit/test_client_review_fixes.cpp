// Regression tests for the client review findings.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http.h>
#include <simple_http/engine/h2/frame.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

std::string h2_status_block(int status) {
    std::string block;
    h2::hpack_append_literal(block, ":status", std::to_string(status));
    return block;
}

// Reads one frame at `off` and advances.
bool next_frame(const std::string &wire, std::size_t &off, h2::H2FrameHeader &header, std::string_view &payload) {
    if (off + h2::kH2FrameHeaderSize > wire.size()) {
        return false;
    }
    if (!h2::parse_frame_header(std::string_view{wire.data() + off, h2::kH2FrameHeaderSize}, header)) {
        return false;
    }
    if (off + h2::kH2FrameHeaderSize + header.length > wire.size()) {
        return false;
    }
    payload = std::string_view{wire.data() + off + h2::kH2FrameHeaderSize, header.length};
    off += h2::kH2FrameHeaderSize + header.length;
    return true;
}

std::vector<std::uint32_t> window_updates(const std::string &wire) {
    std::vector<std::uint32_t> increments;
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader frame;
    std::string_view payload;
    while (next_frame(wire, off, frame, payload)) {
        if (static_cast<h2::H2FrameType>(frame.type) == h2::H2FrameType::WindowUpdate && frame.length == 4) {
            increments.push_back(h2::read_u32(payload, 0));
        }
    }
    return increments;
}

std::size_t count_increment(const std::vector<std::uint32_t> &increments, std::uint32_t value) {
    std::size_t count = 0;
    for (const auto increment : increments) {
        if (increment == value) {
            ++count;
        }
    }
    return count;
}

// Preface + SETTINGS precedes the request HEADERS; the gate keeps the response
// unread until the request stream exists.
constexpr std::size_t kRequestHeadWritten = 40;

struct SessionOutcome {
    Error ec;
    ClientResponse response;
    std::string wire;
};

// `gate_after_out_bytes` delays the response until the request head is written.
SessionOutcome drive_h2_session(std::string server_frames, Method method = Method::Get,
                                std::size_t gate_after_out_bytes = 0, std::string request_body = {}) {
    ScriptedStream scripted;
    auto out = scripted.out;
    scripted.in = std::move(server_frames);
    if (gate_after_out_bytes != 0) {
        scripted.read_gate_after_bytes = std::make_shared<std::size_t>(0);
        scripted.read_after_out_bytes = std::make_shared<std::size_t>(gate_after_out_bytes);
    }

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    auto payload = std::make_shared<std::string>(std::move(request_body));
    SessionOutcome result;
    auto task = [session, &result, method, payload]() -> capy::task<> {
        auto [ec, response] = co_await session->request(method, "/", Headers{}, std::move(*payload), RequestOptions{});
        result.ec = ec;
        result.response = std::move(response);
        // Let a scheduled RST_STREAM run before the session is torn down.
        (void)co_await corosio::delay(std::chrono::milliseconds{5});
        session->close();
        co_return;
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    result.wire = std::move(*out);
    return result;
}

bool has_rst(const std::string &wire, std::uint32_t stream_id, std::uint32_t code) {
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader frame;
    std::string_view payload;
    while (next_frame(wire, off, frame, payload)) {
        if (static_cast<h2::H2FrameType>(frame.type) == h2::H2FrameType::RstStream && frame.stream_id == stream_id &&
            h2::read_u32(payload, 0) == code) {
            return true;
        }
    }
    return false;
}

std::size_t data_bytes(const std::string &wire) {
    std::size_t total = 0;
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader frame;
    std::string_view payload;
    while (next_frame(wire, off, frame, payload)) {
        if (static_cast<h2::H2FrameType>(frame.type) == h2::H2FrameType::Data) {
            total += payload.size();
        }
    }
    return total;
}

} // namespace

// --- HTTP/1.1 framing -------------------------------------------------------

TEST_CASE("client: CHUNKED must be the only Transfer-Encoding coding", "[review][client][h1][framing]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    // `chunked` must be the sole coding; the pre-fix code matched it anywhere.
    for (const std::string_view value : {"chunked, gzip", "gzip, chunked", "xchunked"}) {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: " + std::string(value) +
                    "\r\n\r\n"
                    "5\r\nhello\r\n0\r\n\r\n";
        ClientConfig config;
        auto [ec, response] = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }

    // A plain chunked response still parses.
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
    ClientConfig config;
    auto [ec, response] = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ec == Error{});
    CHECK(response.body == "hello");

    // HTTP/1.0 ignores Transfer-Encoding and uses Content-Length (Go parity).
    ScriptedStream http10;
    http10.in = "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\nhello";
    auto [ten_ec, ten_response] =
        run_result(detail::exchange(http10, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ten_ec == Error{});
    CHECK(ten_response.body == "hello");
}

TEST_CASE("client: every Connection field is inspected for close", "[review][client][h1][pool]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\nconnection: keep-alive\r\nconnection: close\r\n\r\n";
    bool reusable = true;
    ClientConfig config;
    auto [ec, response] = run_result(
        detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config, RequestOptions{}, &reusable));
    (void)response;
    CHECK(ec == Error{});
    CHECK_FALSE(reusable);
}

TEST_CASE("client: the chunked trailer section is bounded", "[review][client][h1][framing]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    config.max_header_bytes = 1024;

    std::string trailers;
    for (int i = 0; i < 100; ++i) {
        trailers += "x-pad: " + std::string(40, 'a') + "\r\n";
    }
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n" + trailers + "\r\n";
    auto [ec, response] = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::message_size);

    // A normal trailer section is still accepted.
    ScriptedStream ok;
    ok.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nx-ok: v\r\n\r\n";
    auto [ok_ec, ok_response] = run_result(detail::exchange(ok, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ok_ec == Error{});
}

TEST_CASE("client: ClientStream validates and bounds response trailers", "[review][client][stream]") {
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nbad name: x\r\n\r\n";
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
        auto [ec, body] = run_result(client.read_all());
        (void)body;
        CHECK(ec == std::errc::protocol_error);
    }
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nx-ok: v\r\n\r\n";
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
        auto [ec, body] = run_result(client.read_all());
        CHECK(ec == Error{});
        CHECK(body.empty());
        CHECK(client.trailers().get("x-ok").value_or("") == "v");
    }
    {
        // The response head obeys the caller's limit.
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nx-long: " + std::string(200, 'a') + "\r\ncontent-length: 0\r\n\r\n";
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, false, 0, 128);
        auto [ec, body] = run_result(client.read_all());
        (void)body;
        CHECK(ec == std::errc::message_size);
    }
    {
        ScriptedStream stream;
        std::string trailers;
        for (int i = 0; i < 200; ++i) {
            trailers += "x-pad: " + std::string(400, 'a') + "\r\n";
        }
        stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n" + trailers + "\r\n";
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
        auto [ec, body] = run_result(client.read_all());
        (void)body;
        CHECK(ec == std::errc::message_size);
    }
}

TEST_CASE("client: ClientStream decodes an encoding it advertised", "[review][client][stream]") {
    const std::string plain = "streamed-body-0123456789";
    const std::string gzip = compress_all(kEncodingGzip, plain, CompressionConfig{});
    REQUIRE_FALSE(gzip.empty());
    const std::string head =
        "HTTP/1.1 200 OK\r\ncontent-encoding: gzip\r\ncontent-length: " + std::to_string(gzip.size()) + "\r\n\r\n";

    {
        ScriptedStream stream;
        stream.in = head + gzip;
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, true, 0);
        auto [ec, body] = run_result(client.read_all());
        CHECK(ec == Error{});
        CHECK(body == plain);
        CHECK_FALSE(client.head().headers.contains("content-encoding"));
        CHECK_FALSE(client.head().headers.contains("content-length"));
    }
    {
        ScriptedStream stream;
        stream.in = head + gzip;
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, false, 0);
        auto [ec, body] = run_result(client.read_all());
        CHECK(ec == Error{});
        CHECK(body == gzip);
    }
    {
        ScriptedStream stream;
        stream.in = head + gzip;
        ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false, false, true, 4);
        auto [ec, body] = run_result(client.read_all());
        (void)body;
        CHECK(ec == std::errc::message_size);
    }
}

TEST_CASE("client: SSE rejects an ambiguous Transfer-Encoding plus Content-Length", "[review][client][sse]") {
    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
                    "Content-Length: 5\r\n\r\n";
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
        (void)sse;
        CHECK(ec == std::errc::protocol_error);
    }
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
        CHECK(ec == Error{});
        CHECK(sse != nullptr);
    }
    {
        // Content-Length is a 64-bit framing value, not an int.
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\nContent-Length: 3000000000\r\n\r\n";
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options));
        CHECK(ec == Error{});
        CHECK(sse != nullptr);
    }
}

// --- WebSocket compression --------------------------------------------------

TEST_CASE("client: permessage-deflate response negotiation follows gorilla", "[review][client][ws]") {
    using Negotiation = WebSocketDeflateClientNegotiation;
    CHECK(websocket_client_deflate_negotiation("") == Negotiation::none);
    CHECK(websocket_client_deflate_negotiation("x-other") == Negotiation::none);
    CHECK(websocket_client_deflate_negotiation("permessage-deflate") == Negotiation::invalid);
    CHECK(websocket_client_deflate_negotiation("permessage-deflate; server_no_context_takeover") ==
          Negotiation::invalid);
    CHECK(websocket_client_deflate_negotiation(
              "permessage-deflate; server_no_context_takeover; client_no_context_takeover") == Negotiation::accepted);
    CHECK(websocket_client_deflate_negotiation(
              "PerMessage-Deflate; SERVER_NO_CONTEXT_TAKEOVER; Client_No_Context_Takeover") == Negotiation::accepted);
}

// --- HTTP/2 framing and flow control ---------------------------------------

TEST_CASE("client: an h2 DATA frame before HEADERS is a protocol error", "[review][client][h2]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "x");

    const auto outcome = drive_h2_session(std::move(frames), Method::Get, kRequestHeadWritten);
    CHECK(outcome.ec == std::errc::protocol_error);
}

TEST_CASE("client: h2 flow control counts the whole DATA payload including padding", "[review][client][h2]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames +=
        h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, h2_status_block(200));
    // PADDED: pad length 5, two data bytes, five padding bytes: payload 8.
    std::string padded;
    padded.push_back(5);
    padded += "hi";
    padded += std::string(5, '\0');
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_PADDED, 1, padded);
    // PADDED|END_STREAM, all padding: payload 1 + 4.
    std::string padded_end;
    padded_end.push_back(4);
    padded_end += std::string(4, '\0');
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_PADDED | h2::H2_FLAG_END_STREAM, 1,
                       padded_end);

    const auto outcome = drive_h2_session(std::move(frames), Method::Get, kRequestHeadWritten);
    CHECK(outcome.ec == Error{});
    CHECK(outcome.response.status == 200);
    CHECK(outcome.response.body == "hi");

    const auto increments = window_updates(outcome.wire);
    CHECK(count_increment(increments, 8) == 2); // connection + stream
    CHECK(count_increment(increments, 5) == 2); // connection + stream, empty-data frame
}

TEST_CASE("client: the one-shot h2 client disables server push", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                          h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 1, h2_status_block(200));
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    CHECK(ec == Error{});
    CHECK(response.status == 200);

    bool found_settings = false;
    bool push_disabled = false;
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader frame;
    std::string_view payload;
    while (next_frame(*stream.out, off, frame, payload)) {
        if (static_cast<h2::H2FrameType>(frame.type) != h2::H2FrameType::Settings) {
            continue;
        }
        found_settings = true;
        for (std::size_t pos = 0; pos + 6 <= payload.size(); pos += 6) {
            const auto id = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[pos]) << 8) |
                                                       static_cast<unsigned char>(payload[pos + 1]));
            if (id == h2::H2_SETTINGS_ENABLE_PUSH) {
                push_disabled = h2::read_u32(payload, pos + 2) == 0;
            }
        }
    }
    CHECK(found_settings);
    CHECK(push_disabled);
}

TEST_CASE("client: the one-shot h2 client stops uploading after an early response", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                          h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 1, h2_status_block(413));
    ClientConfig config;
    const std::string body(100000, 'x');
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Post, *url, Headers{}, body, config));
    CHECK(ec == Error{});
    CHECK(response.status == 413);
}

TEST_CASE("client: h2 enforces Content-Length on the response", "[review][client][h2][framing]") {
    const auto frames = [](std::string_view content_length, std::string_view data, bool end_stream) {
        std::string out = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        std::string block = h2_status_block(200);
        if (!content_length.empty()) {
            h2::hpack_append_literal(block, "content-length", std::string(content_length));
        }
        const auto headers_flags = h2::H2_FLAG_END_HEADERS | (end_stream && data.empty() ? h2::H2_FLAG_END_STREAM : 0);
        out += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), headers_flags, 1, block);
        if (!data.empty()) {
            out += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), end_stream ? h2::H2_FLAG_END_STREAM : 0,
                            1, data);
        }
        return out;
    };

    CHECK(drive_h2_session(frames("5", "hi", true), Method::Get, kRequestHeadWritten).ec ==
          std::errc::connection_reset);
    CHECK(drive_h2_session(frames("2", "hello", true), Method::Get, kRequestHeadWritten).ec ==
          std::errc::protocol_error);
    CHECK(drive_h2_session(frames("5", "", true), Method::Get, kRequestHeadWritten).ec == std::errc::connection_reset);

    // Go ignores a malformed or repeated Content-Length.
    {
        const auto outcome = drive_h2_session(frames("5junk", "hi", true), Method::Get, kRequestHeadWritten);
        CHECK(outcome.ec == Error{});
        CHECK(outcome.response.body == "hi");
    }
    {
        std::string out = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        std::string block = h2_status_block(200);
        h2::hpack_append_literal(block, "content-length", "5");
        h2::hpack_append_literal(block, "content-length", "5");
        out += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, block);
        out += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");
        const auto outcome = drive_h2_session(std::move(out), Method::Get, kRequestHeadWritten);
        CHECK(outcome.ec == Error{});
        CHECK(outcome.response.body == "hi");
    }
}

TEST_CASE("client: the one-shot h2 path enforces Content-Length", "[review][client][h2][framing]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    std::string block = h2_status_block(200);
    h2::hpack_append_literal(block, "content-length", "5");
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, block);
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");
    ClientConfig config;
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::connection_reset);
}

TEST_CASE("client: h2 resets an early non-2xx response while uploading", "[review][client][h2]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                       h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 1, h2_status_block(413));
    const auto outcome =
        drive_h2_session(std::move(frames), Method::Post, kRequestHeadWritten, std::string(100000, 'x'));
    CHECK(outcome.ec == Error{});
    CHECK(outcome.response.status == 413);
    CHECK(has_rst(outcome.wire, 1, 0)); // NO_ERROR
}

TEST_CASE("client: h2 keeps uploading after an early 2xx end", "[review][client][h2]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                       h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 1, h2_status_block(200));
    std::string increment;
    h2::append_u32(increment, 50000);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::WindowUpdate), 0, 0, increment);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::WindowUpdate), 0, 1, increment);

    const std::string body(100000, 'x');
    const auto outcome = drive_h2_session(std::move(frames), Method::Post, kRequestHeadWritten, body);
    CHECK(outcome.ec == Error{});
    CHECK(outcome.response.status == 200);
    CHECK(data_bytes(outcome.wire) == body.size());
    CHECK_FALSE(has_rst(outcome.wire, 1, 0));
}

TEST_CASE("client: h2 writes RST_STREAM(CANCEL) on cancellation", "[review][client][h2]") {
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
    auto request = [&, session]() -> capy::task<> {
        auto [ec, response] =
            co_await session->request(Method::Post, "/", Headers{}, std::string(100000, 'x'), RequestOptions{});
        (void)response;
        result = ec;
        co_return;
    };
    auto watcher = [&, session]() -> capy::task<> {
        while (out->size() < 40000) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        session->close();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    auto request_task = request();
    auto watcher_task = watcher();
    capy::run_async(context.get_executor(), stop.get_token())(std::move(request_task));
    capy::run_async(context.get_executor())(std::move(watcher_task));
    context.run();

    CHECK(result == capy::cond::canceled);
    CHECK(has_rst(*out, 1, 8)); // CANCEL
}

// --- request shaping --------------------------------------------------------

TEST_CASE("client: an unknown method never reaches the wire", "[review][client]") {
    corosio::io_context context{1};
    Client client{context};
    Error result{};
    auto task = [&client, &result]() -> capy::task<> {
        auto [ec, response] =
            co_await client.send(Method::Unknown, "http://127.0.0.1:1/", Headers{}, std::string{}, {});
        (void)response;
        result = ec;
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    CHECK(result == std::errc::invalid_argument);
}

// --- proxy helpers ----------------------------------------------------------

TEST_CASE("client: SOCKS5 refuses an oversized domain name before writing", "[review][client][proxy]") {
    detail::ParsedUrl url;
    url.host = std::string(300, 'a');
    url.port = 80;
    url.authority = url.host + ":80";
    ProxyConfig proxy;
    proxy.kind = ProxyKind::Socks5;
    proxy.host = "proxy";
    proxy.port = 1080;

    ScriptedStream stream;
    stream.in = std::string("\x05\x00", 2);
    const Error ec = run_result(detail::socks5_tunnel(stream, url, proxy));
    CHECK(ec == make_client_error(ClientErrc::proxy_error));
    CHECK(stream.out->empty());
}

TEST_CASE("client: NO_PROXY matches Go httpproxy rules", "[review][client][proxy]") {
    ClientConfig config;
    config.proxy.kind = ProxyKind::Http;
    config.proxy.host = "proxy.example";
    config.proxy.port = 3128;
    const auto bypasses = [&](std::string_view url, std::initializer_list<std::string_view> entries) {
        config.no_proxy.clear();
        for (const auto entry : entries) {
            config.no_proxy.emplace_back(entry);
        }
        const auto parsed = detail::parse_url(url);
        REQUIRE(parsed.has_value());
        return detail::proxy_bypassed(config, *parsed);
    };

    CHECK(bypasses("http://example.com/", {"*"}));
    CHECK(bypasses("http://10.1.2.3/", {"10.0.0.0/8"}));
    CHECK_FALSE(bypasses("http://11.1.2.3/", {"10.0.0.0/8"}));
    CHECK(bypasses("http://192.168.1.7:8080/", {"192.168.1.0/24"}));
    CHECK(bypasses("http://[::1]:80/", {"::1"}));
    CHECK(bypasses("http://[::1]:8080/", {"[::1]:8080"}));
    CHECK_FALSE(bypasses("http://[::1]:9090/", {"[::1]:8080"}));
    CHECK(bypasses("http://[2001:db8::1]/", {"2001:db8::/32"}));
    CHECK_FALSE(bypasses("http://[2001:db9::1]/", {"2001:db8::/32"}));

    CHECK(bypasses("http://example.com/", {"example.com"}));
    CHECK(bypasses("http://foo.example.com/", {"example.com"}));
    CHECK_FALSE(bypasses("http://badexample.com/", {"example.com"}));
    CHECK(bypasses("http://foo.example.com/", {".example.com"}));
    CHECK_FALSE(bypasses("http://example.com/", {".example.com"}));
    CHECK(bypasses("http://foo.example.com/", {"*.example.com"}));
    CHECK_FALSE(bypasses("http://example.com/", {"*.example.com"}));
    CHECK(bypasses("http://example.com:8080/", {"example.com:8080"}));
    CHECK_FALSE(bypasses("http://example.com:80/", {"example.com:8080"}));
    CHECK(bypasses("http://localhost/", {"localhost"}));
    CHECK(bypasses("http://example.com/", {"EXAMPLE.com"}));
    CHECK_FALSE(bypasses("http://10.1.2.3/", {"example.com"}));
    CHECK_FALSE(bypasses("http://example.com/", {"10.0.0.0/8"}));
}

TEST_CASE("client: plaintext proxy requests use absolute-form", "[review][client][proxy]") {
    Headers headers;
    headers.add("accept", "*/*");
    std::string request;
    CHECK(detail::build_h1_request(request, Method::Get, "/echo?q=1", "example.com:80", headers, 0, true,
                                   "http://example.com:80/echo?q=1", "Basic dXNlcjpwYXNz") == Error{});
    CHECK(request.starts_with("GET http://example.com:80/echo?q=1 HTTP/1.1\r\n"));
    CHECK(request.find("\r\nhost: example.com:80\r\n") != std::string::npos);
    CHECK(request.find("\r\nproxy-authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos);

    std::string origin;
    CHECK(detail::build_h1_request(origin, Method::Get, "/echo", "example.com", headers, 0, true) == Error{});
    CHECK(origin.starts_with("GET /echo HTTP/1.1\r\n"));

    {
        const auto url = detail::parse_url("http://example.com/upload");
        REQUIRE(url.has_value());
        ScriptedStream stream;
        auto out = stream.out;
        StreamOptions options;
        options.method = Method::Post;
        auto [ec, client] = run_result(
            detail::stream_handshake(std::move(stream), *url, options, "http://example.com/upload", "Basic dTpw"));
        CHECK(ec == Error{});
        CHECK(client != nullptr);
        CHECK(out->starts_with("POST http://example.com/upload HTTP/1.1\r\n"));
        CHECK(out->find("proxy-authorization: Basic dTpw\r\n") != std::string::npos);
    }
    {
        const auto url = detail::parse_url("http://example.com/events");
        REQUIRE(url.has_value());
        ScriptedStream stream;
        auto out = stream.out;
        stream.in = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: 0\r\n\r\n";
        SseOptions options;
        auto [ec, sse] = run_result(detail::sse_handshake(std::move(stream), *url, options, 64 * 1024,
                                                          "http://example.com/events", "Basic dTpw"));
        CHECK(ec == Error{});
        CHECK(sse != nullptr);
        CHECK(out->starts_with("GET http://example.com/events HTTP/1.1\r\n"));
        CHECK(out->find("proxy-authorization: Basic dTpw\r\n") != std::string::npos);
    }
}

TEST_CASE("client: ws, SSE and streaming dial through the configured proxy", "[review][client][proxy]") {
    corosio::io_context context{1};
    ClientConfig config;
    config.proxy.kind = ProxyKind::Http;
    config.proxy.host = "proxy.example";
    config.proxy.port = 3128;
    std::vector<std::string> resolved;
    config.resolve = [&resolved](std::string host,
                                 std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        resolved.push_back(std::move(host));
        co_return capy::results<std::vector<corosio::endpoint>>{make_error_code(std::errc::host_unreachable), {}};
    };
    Client client{context, std::move(config)};

    Error ws_ec{};
    Error sse_ec{};
    Error stream_ec{};
    auto task = [&]() -> capy::task<> {
        auto [ws_error, ws] = co_await client.open_websocket("ws://origin.example/chat");
        (void)ws;
        ws_ec = ws_error;
        auto [sse_error, sse] = co_await client.open_sse("http://origin.example/events");
        (void)sse;
        sse_ec = sse_error;
        auto [stream_error, stream] = co_await client.open_stream("http://origin.example/data");
        (void)stream;
        stream_ec = stream_error;
        context.stop();
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();

    CHECK(ws_ec == make_client_error(ClientErrc::proxy_error));
    CHECK(sse_ec == make_client_error(ClientErrc::proxy_error));
    CHECK(stream_ec == make_client_error(ClientErrc::proxy_error));
    REQUIRE(resolved.size() == 3);
    for (const auto &host : resolved) {
        CHECK(host == "proxy.example");
    }
}

TEST_CASE("client: connect_timeout bounds name resolution", "[review][client][timeout]") {
    corosio::io_context context{1};
    ClientConfig config;
    config.connect_timeout = std::chrono::milliseconds{20};
    config.resolve = [](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds{500});
        co_return capy::results<std::vector<corosio::endpoint>>{ec, {}};
    };
    Client client{context, std::move(config)};

    Error result{};
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://example.com/").send();
        (void)response;
        result = ec;
        context.stop();
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    CHECK(result == capy::cond::timeout);
}

TEST_CASE("client: tls_handshake_timeout bounds a silent peer", "[review][client][timeout]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    ClientConfig config;
    config.verify_peer = false;
    config.tls_handshake_timeout = std::chrono::milliseconds{30};
    Client client{context, config};

    Error result{};
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        (void)ec;
        co_await corosio::delay(std::chrono::milliseconds{500});
    };
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("https://127.0.0.1:" + std::to_string(port)).send();
        (void)response;
        result = ec;
        context.stop();
    };
    auto serve_task = serve();
    auto probe_task = probe();
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(probe_task));
    context.run();
    CHECK(result == capy::cond::timeout);
}

TEST_CASE("client: shutdown cancels an h2 request whose connect is still in flight", "[review][client][h2][shutdown]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    ClientConfig config;
    config.default_version = HttpVersionPolicy::Http2;
    config.resolve = [port](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds{200});
        if (ec) {
            co_return capy::results<std::vector<corosio::endpoint>>{ec, {}};
        }
        std::vector<corosio::endpoint> endpoints{corosio::endpoint{corosio::ipv4_address::loopback(), port}};
        co_return capy::results<std::vector<corosio::endpoint>>{Error{}, std::move(endpoints)};
    };
    Client client{context, std::move(config)};

    Error result{};
    bool request_done = false;
    bool accepted = false;
    bool server_done = false;
    std::size_t server_bytes = 0;

    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://race.invalid:" + std::to_string(port) + "/").send();
        (void)response;
        result = ec;
        request_done = true;
    };
    auto serve = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            server_done = true;
            co_return;
        }
        accepted = true;
        std::vector<char> buffer(256);
        auto [rec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        (void)rec;
        if (n > 0) {
            server_bytes = n;
        }
        server_done = true;
    };
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{30});
        client.shutdown();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while ((!request_done || !server_done) && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        client.shutdown();
        co_await corosio::delay(std::chrono::milliseconds{10});
        context.stop();
    };

    auto probe_task = probe();
    auto serve_task = serve();
    auto driver_task = driver();
    capy::run_async(context.get_executor())(std::move(probe_task));
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(driver_task));
    context.run();

    CHECK(request_done);
    CHECK(result == make_error_code(std::errc::connection_reset));
    CHECK(accepted);
    CHECK(server_done);
    // The socket must be dropped before an h2 preface/session is started.
    CHECK(server_bytes == 0);
}

TEST_CASE("client: an h2c upgrade also disables push in its SETTINGS", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.in = "HTTP/1.1 101 Switching Protocols\r\nconnection: Upgrade\r\nupgrade: h2c\r\n\r\n"
                "HTTP/2.0 200 OK\r\n"; // the remainder is the server preface; the frame layer will reject it
    ClientConfig config;
    (void)run_result(detail::h2c_upgrade_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));

    const auto preface = stream.out->find(h2::kH2ClientPreface);
    REQUIRE(preface != std::string::npos);
    bool push_disabled = false;
    std::size_t off = preface + h2::kH2ClientPreface.size();
    h2::H2FrameHeader frame;
    std::string_view payload;
    while (next_frame(*stream.out, off, frame, payload)) {
        if (static_cast<h2::H2FrameType>(frame.type) != h2::H2FrameType::Settings) {
            continue;
        }
        for (std::size_t pos = 0; pos + 6 <= payload.size(); pos += 6) {
            const auto id = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[pos]) << 8) |
                                                       static_cast<unsigned char>(payload[pos + 1]));
            if (id == h2::H2_SETTINGS_ENABLE_PUSH) {
                push_disabled = h2::read_u32(payload, pos + 2) == 0;
            }
        }
    }
    CHECK(push_disabled);
}

// --- redirect resolution ----------------------------------------------------

namespace {

capy::task<> fetch_body(corosio::io_context &context, Client &client, std::string url, Error &ec, std::string &body) {
    {
        auto [error, response] = co_await client.get(std::move(url)).send();
        ec = error;
        body = std::move(response.body);
    }
    client.shutdown();
    co_await corosio::delay(std::chrono::milliseconds{10});
    context.stop();
}

capy::task<> fetch_head(corosio::io_context &context, Client &client, std::string url, Error &ec, std::string &seen) {
    {
        auto [error, response] = co_await client.head(std::move(url)).send();
        ec = error;
        seen = std::string(response.headers.get("x-seen-method").value_or(""));
    }
    client.shutdown();
    co_await corosio::delay(std::chrono::milliseconds{10});
    context.stop();
}

} // namespace

TEST_CASE("client: redirect references resolve per RFC 3986", "[review][client][redirect]") {
    // Expected values match Python's urllib.parse.urljoin.
    const auto base = detail::parse_url("http://example.com/a/b/c?q=1");
    REQUIRE(base.has_value());
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"g", "http://example.com/a/b/g"},
        {"./g", "http://example.com/a/b/g"},
        {"../g", "http://example.com/a/g"},
        {"../../g", "http://example.com/g"},
        {"../../../g", "http://example.com/g"},
        {"/g", "http://example.com/g"},
        {"//other.example/x", "http://other.example/x"},
        {"?y=2", "http://example.com/a/b/c?y=2"},
        {"g?y", "http://example.com/a/b/g?y"},
        {"", "http://example.com/a/b/c?q=1"},
        {"/a/./b/../c", "http://example.com/a/c"},
        {"sub/dir/", "http://example.com/a/b/sub/dir/"},
        {"https://secure.example/z", "https://secure.example/z"},
        {"http://example.com:8080/other", "http://example.com:8080/other"},
        {"g#frag", "http://example.com/a/b/g"},
    };
    for (const auto &[reference, expected] : cases) {
        CHECK(detail::resolve_redirect_location(*base, reference) == expected);
    }
}

TEST_CASE("client: a relative redirect Location is resolved against the request URL", "[review][client][redirect]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = std::chrono::milliseconds{200};
    Server server{config};
    server.route(Method::Get, "/dir/start", [](Request &, Response &res) -> capy::task<> {
        res.status(302).header("location", "target");
        (void)co_await res.send("");
    });
    server.route(Method::Get, "/dir/target",
                 [](Request &, Response &res) -> capy::task<> { (void)co_await res.send("relative-ok"); });
    server.route(Method::Get, "/a/b/up", [](Request &, Response &res) -> capy::task<> {
        res.status(302).header("location", "../target");
        (void)co_await res.send("");
    });
    server.route(Method::Get, "/a/target",
                 [](Request &, Response &res) -> capy::task<> { (void)co_await res.send("dotdot-ok"); });
    server.route(Method::Get, "/head303", [](Request &, Response &res) -> capy::task<> {
        res.status(303).header("location", "/head-target");
        (void)co_await res.send("");
    });
    server.route(Method::Get, "/head-target", [](Request &req, Response &res) -> capy::task<> {
        res.header("x-seen-method", std::string{to_string(req.method())});
        (void)co_await res.send("");
    });
    REQUIRE_FALSE(server.start());

    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    {
        corosio::io_context context{1};
        Client client{context};
        Error ec{};
        std::string body;
        capy::run_async(context.get_executor())(fetch_body(context, client, base + "/dir/start", ec, body));
        context.run();
        CHECK(ec == Error{});
        CHECK(body == "relative-ok");
    }
    {
        corosio::io_context context{1};
        Client client{context};
        Error ec{};
        std::string body;
        capy::run_async(context.get_executor())(fetch_body(context, client, base + "/a/b/up", ec, body));
        context.run();
        CHECK(ec == Error{});
        CHECK(body == "dotdot-ok");
    }
    {
        corosio::io_context context{1};
        Client client{context};
        Error ec{};
        std::string seen;
        capy::run_async(context.get_executor())(fetch_head(context, client, base + "/head303", ec, seen));
        context.run();
        CHECK(ec == Error{});
        CHECK(seen == "HEAD");
    }

    server.stop();
}

// --- HTTP/2 streaming transport --------------------------------------------

namespace {

struct StreamOutcome {
    Error ec;
    int status = 0;
    std::string body;
    Headers trailers;
};

std::string h2_stream_head(int status, std::string_view content_length = {}) {
    std::string block = h2_status_block(status);
    if (!content_length.empty()) {
        h2::hpack_append_literal(block, "content-length", content_length);
    }
    return h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, block);
}

// Drives detail::H2StreamTransport over an in-memory h2 server: the pump runs
// on the same io_context, so response frames are consumed independently of the
// caller. start() needs the executor the pump will be posted to.
StreamOutcome drive_h2_stream(std::string server_frames, StreamOptions options = {}, ClientConfig config = {}) {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    corosio::io_context context{1};
    StreamOutcome out;
    auto task = [&]() -> capy::task<> {
        ScriptedStream scripted;
        scripted.in = std::move(server_frames);
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(scripted)), *url, std::move(options), std::move(config),
            /*end_stream=*/false);
        if (const auto ec = co_await transport->start(context)) {
            out.ec = ec;
            co_return;
        }
        if (const auto ec = co_await transport->read_head()) {
            out.ec = ec;
            co_return;
        }
        out.status = transport->head().status;
        for (;;) {
            auto [ec, chunk] = co_await transport->read_body();
            if (ec) {
                out.ec = ec;
                break;
            }
            if (chunk.eof) {
                break;
            }
            out.body += chunk.data;
        }
        out.trailers = transport->trailers();
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    return out;
}

struct DecodedOutcome {
    Error ec;
    std::string body;
    bool has_encoding = false;
    bool has_length = false;
};

DecodedOutcome read_transport_client(std::string frames, bool auto_decompress) {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    corosio::io_context context{1};
    DecodedOutcome out;
    auto task = [&]() -> capy::task<> {
        ScriptedStream scripted;
        scripted.in = std::move(frames);
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(scripted)), *url, StreamOptions{}, ClientConfig{},
            /*end_stream=*/false);
        if (const auto ec = co_await transport->start(context)) {
            out.ec = ec;
            co_return;
        }
        ClientStream client(std::move(transport), Method::Get, auto_decompress, 0, 64 * 1024);
        auto [ec, body] = co_await client.read_all();
        out.ec = ec;
        out.body = std::move(body);
        out.has_encoding = client.head().headers.contains("content-encoding");
        out.has_length = client.head().headers.contains("content-length");
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    return out;
}

} // namespace

TEST_CASE("client: h2 stream strips DATA frame padding", "[review][client][h2][stream]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200);
    // PADDED: pad length 5, two data bytes, five padding bytes.
    std::string padded;
    padded.push_back(5);
    padded += "hi";
    padded += std::string(5, '\0');
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_PADDED | h2::H2_FLAG_END_STREAM, 1,
                       padded);

    const auto outcome = drive_h2_stream(std::move(frames));
    CHECK(outcome.ec == Error{});
    CHECK(outcome.status == 200);
    CHECK(outcome.body == "hi");
}

TEST_CASE("client: h2 stream drains a stream promised by GOAWAY", "[review][client][h2][stream]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200);
    std::string goaway;
    h2::append_u32(goaway, 1); // last-stream-id: this stream may finish
    h2::append_u32(goaway, 0); // NO_ERROR
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Goaway), 0, 0, goaway);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");

    const auto outcome = drive_h2_stream(std::move(frames));
    CHECK(outcome.ec == Error{});
    CHECK(outcome.body == "hi");
}

TEST_CASE("client: h2 stream ignores ClientConfig::max_body_bytes", "[review][client][h2][stream]") {
    // Streams have no wire cap by default; read_all()/StreamOptions bound them.
    ClientConfig config;
    config.max_body_bytes = 4;
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200, "6");
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "abcdef");

    const auto outcome = drive_h2_stream(std::move(frames), StreamOptions{}, config);
    CHECK(outcome.ec == Error{});
    CHECK(outcome.body == "abcdef");
}

TEST_CASE("client: h2 stream rejects a frame for another stream", "[review][client][h2][stream]") {
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                       h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 3, h2_status_block(200));

    const auto outcome = drive_h2_stream(std::move(frames));
    CHECK(outcome.ec == std::errc::protocol_error);
}

TEST_CASE("client: h2 stream requires END_STREAM on trailers", "[review][client][h2][stream]") {
    std::string trailer_block;
    h2::hpack_append_literal(trailer_block, "x-t", "v");
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, "hi");
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, trailer_block);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "x");

    const auto outcome = drive_h2_stream(std::move(frames));
    CHECK(outcome.ec == std::errc::protocol_error);
}

TEST_CASE("client: h2 stream validates the response status", "[review][client][h2][stream]") {
    {
        // 101 has no meaning in HTTP/2 and must not become the final head.
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += h2_stream_head(101);
        CHECK(drive_h2_stream(std::move(frames)).ec == std::errc::protocol_error);
    }
    {
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += h2_stream_head(2000);
        CHECK(drive_h2_stream(std::move(frames)).ec == std::errc::protocol_error);
    }
}

TEST_CASE("client: h2 stream rejects uppercase trailer names", "[review][client][h2][stream]") {
    std::string trailer_block;
    h2::hpack_append_literal(trailer_block, "X-T", "v");
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, "hi");
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                       h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, 1, trailer_block);

    const auto outcome = drive_h2_stream(std::move(frames));
    CHECK(outcome.ec == std::errc::protocol_error);
}

TEST_CASE("client: h2 stream rejects malformed control frames", "[review][client][h2][stream]") {
    {
        // SETTINGS with the ACK flag must have an empty payload.
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), h2::H2_FLAG_ACK, 0, "x");
        frames += h2_stream_head(200);
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");
        CHECK(drive_h2_stream(std::move(frames)).ec == std::errc::protocol_error);
    }
    {
        // PRIORITY carries exactly five bytes.
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Priority), 0, 1, "1234");
        frames += h2_stream_head(200);
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, "hi");
        CHECK(drive_h2_stream(std::move(frames)).ec == std::errc::protocol_error);
    }
}

TEST_CASE("client: an h2 stream decodes the encoding the client negotiated",
          "[review][client][h2][stream][compression]") {
    const std::string plain = "streamed-body-0123456789";
    const std::string gzip = compress_all(kEncodingGzip, plain, CompressionConfig{});
    REQUIRE_FALSE(gzip.empty());

    std::string block = h2_status_block(200);
    h2::hpack_append_literal(block, "content-encoding", "gzip");
    h2::hpack_append_literal(block, "content-length", std::to_string(gzip.size()));
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, block);
    frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, 1, gzip);

    const auto decoded = read_transport_client(frames, /*auto_decompress=*/true);
    CHECK(decoded.ec == Error{});
    CHECK(decoded.body == plain);
    CHECK_FALSE(decoded.has_encoding);
    CHECK_FALSE(decoded.has_length);

    const auto raw = read_transport_client(frames, /*auto_decompress=*/false);
    CHECK(raw.ec == Error{});
    CHECK(raw.body == gzip);
}

TEST_CASE("client: h2 stream surfaces RST_STREAM error codes", "[review][client][h2][stream]") {
    const auto rst = [](std::uint32_t code) {
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        std::string payload;
        h2::append_u32(payload, code);
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, payload);
        return frames;
    };
    CHECK(drive_h2_stream(rst(h2::H2_REFUSED_STREAM)).ec == std::errc::connection_refused);
    CHECK(drive_h2_stream(rst(h2::H2_CANCEL)).ec == std::errc::operation_canceled);
    CHECK(drive_h2_stream(rst(h2::H2_ENHANCE_YOUR_CALM)).ec == std::errc::resource_unavailable_try_again);
    CHECK(drive_h2_stream(rst(h2::H2_PROTOCOL_ERROR)).ec == std::errc::protocol_error);

    // A malformed RST_STREAM (not four bytes) is a protocol error.
    std::string malformed = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    malformed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, "xy");
    CHECK(drive_h2_stream(std::move(malformed)).ec == std::errc::protocol_error);
}

TEST_CASE("client: h2 stream bounds the response head by request_timeout", "[review][client][h2][stream]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    corosio::io_context context{1};
    ClientConfig config;
    config.request_timeout = std::chrono::milliseconds{50};
    Error ec{};
    auto task = [&]() -> capy::task<> {
        ScriptedStream scripted;
        scripted.hold_reads->store(true);
        // Go arms ResponseHeaderTimeout after the request body is written, so
        // this request must end for the head budget to start. The overall
        // Client.Timeout maps to timed_out, not response_head_timeout.
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(scripted)), *url, StreamOptions{}, config,
            /*end_stream=*/true);
        if (const auto start_ec = co_await transport->start(context)) {
            ec = start_ec;
            co_return;
        }
        ec = co_await transport->read_head();
        transport->close();
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();
    CHECK(ec == make_error_code(std::errc::timed_out));
}

TEST_CASE("client: h2 read and write run concurrently", "[review][client][h2][stream][full-duplex]") {
    // Server answers 200 and sends 256 bytes but never credits the upload, so
    // the writer must stay parked while the reader drains the response (Go's
    // full-duplex model: readLoop + independent write).
    std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    frames += h2_stream_head(200);
    for (int i = 0; i < 8; ++i) {
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, std::string(32, 'r'));
    }

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    corosio::io_context context{1};
    struct Outcome {
        Error write_ec;
        std::string body;
        bool write_finished_early = false;
    };
    Outcome out;
    auto task = [&]() -> capy::task<> {
        ScriptedStream scripted;
        scripted.in = std::move(frames);
        scripted.hold_reads->store(true);
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(scripted)), *url, StreamOptions{}, ClientConfig{},
            /*end_stream=*/false);
        if (const auto ec = co_await transport->start(context)) {
            out.write_ec = ec;
            co_return;
        }
        capy::async_event write_started;
        capy::async_event write_done;
        auto writer = [&]() -> capy::task<> {
            write_started.set();
            out.write_ec = co_await transport->write(std::string(1 << 16, 'x'));
            write_done.set();
        };
        capy::run_async(context.get_executor())(writer());
        auto [started_ec] = co_await write_started.wait();
        if (started_ec) {
            out.write_ec = started_ec;
            co_return;
        }
        if (const auto ec = co_await transport->read_head()) {
            out.write_ec = ec;
            co_return;
        }
        while (out.body.size() < 256) {
            auto [ec, chunk] = co_await transport->read_body();
            if (ec) {
                break;
            }
            out.body += chunk.data;
        }
        out.write_finished_early = write_done.is_set();
        transport->close();
        (void)co_await write_done.wait();
    };
    auto body = task();
    capy::run_async(context.get_executor())(std::move(body));
    context.run();

    CHECK(out.body == std::string(256, 'r'));
    CHECK_FALSE(out.write_finished_early);
    CHECK(out.write_ec == std::errc::connection_reset);
}
