// Reproduction tests for the second follow-up batch of the 2026-12-15 review.
// Each test encodes expected behavior and fails before the corresponding fix.

#ifndef _WIN32
#endif

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/client/client.h>
#include <simple_http/engine/h2/hpack_decoder.h>
#include <simple_http/engine/h2/hpack_encoder.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace std::chrono_literals;
using namespace simple_http::review_test;

namespace {

bool run_with_watchdog(corosio::io_context &context, std::chrono::milliseconds limit,
                       std::function<capy::task<>()> body) {
    bool finished = false;
    auto runner = [&]() -> capy::task<> {
        co_await body();
        finished = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(limit);
        if (!finished) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(runner());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return finished;
}

std::string h2_status_block(int status) {
    std::string block;
    h2::hpack_append_literal(block, ":status", std::to_string(status));
    return block;
}

std::vector<h2::HpackHeader> h2_request_headers(std::string_view wire) {
    std::size_t offset = 0;
    if (wire.starts_with(h2::kH2ClientPreface)) {
        offset = h2::kH2ClientPreface.size();
    }
    std::string block;
    bool got_block = false;
    while (offset + h2::kH2FrameHeaderSize <= wire.size()) {
        h2::H2FrameHeader header;
        if (!h2::parse_frame_header(wire.substr(offset, h2::kH2FrameHeaderSize), header)) {
            break;
        }
        if (offset + h2::kH2FrameHeaderSize + header.length > wire.size()) {
            break;
        }
        const std::string_view payload{wire.data() + offset + h2::kH2FrameHeaderSize, header.length};
        offset += h2::kH2FrameHeaderSize + header.length;
        const auto type = static_cast<h2::H2FrameType>(header.type);
        if (header.stream_id == 1 && (type == h2::H2FrameType::Headers || type == h2::H2FrameType::Continuation)) {
            block.append(payload);
            if ((header.flags & h2::H2_FLAG_END_HEADERS) != 0) {
                got_block = true;
                break;
            }
        }
    }
    if (!got_block) {
        return {};
    }
    h2::HpackDecoder decoder;
    std::vector<h2::HpackHeader> fields;
    if (!decoder.decode(block, fields)) {
        return {};
    }
    return fields;
}

std::optional<std::string_view> find_field(const std::vector<h2::HpackHeader> &fields, std::string_view name) {
    for (const auto &field : fields) {
        if (field.name == name) {
            return std::string_view{field.value};
        }
    }
    return std::nullopt;
}

capy::task<bool> write_all(corosio::tcp_socket &socket, std::string_view data) {
    while (!data.empty()) {
        auto [ec, written] = co_await socket.write_some(capy::const_buffer(data.data(), data.size()));
        if (ec || written == 0) {
            co_return false;
        }
        data.remove_prefix(written);
    }
    co_return true;
}

} // namespace

TEST_CASE("batch2: HTTP proxy CONNECT includes the default https port", "[review][client][proxy]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::uint16_t proxy_port = acceptor.local_endpoint().port();

    std::string captured;
    auto serve = [&]() -> capy::task<> {
        auto [accept_ec, peer] = co_await acceptor.accept();
        if (accept_ec) {
            co_return;
        }
        std::array<char, 4096> buffer{};
        while (captured.find("\r\n\r\n") == std::string::npos) {
            auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return;
            }
            captured.append(buffer.data(), n);
        }
        (void)co_await write_all(peer, "HTTP/1.1 502 Bad Gateway\r\ncontent-length: 0\r\n\r\n");
        co_return;
    };

    ClientConfig config;
    config.verify_peer = false;
    config.proxy.kind = ProxyKind::Http;
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy_port;
    config.resolve = [](std::string, std::uint16_t port) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        co_return capy::results<std::vector<corosio::endpoint>>{
            Error{}, {corosio::endpoint{corosio::ipv4_address::loopback(), port}}};
    };
    Client client{context, std::move(config)};

    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("https://example.com/").send();
        (void)ec;
        (void)response;
        (void)client.shutdown();
        context.stop();
        co_return;
    };

    auto serve_task = serve();
    auto probe_task = probe();
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(probe_task));
    context.run();

    CHECK(captured.starts_with("CONNECT example.com:443 HTTP/1.1\r\n"));
    CHECK(captured.find("\r\nhost: example.com:443\r\n") != std::string::npos);
}

TEST_CASE("batch2: request_timeout keeps a parsed response head on a body error", "[review][client][timeout]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::uint16_t port = acceptor.local_endpoint().port();

    auto serve = [&]() -> capy::task<> {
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
        (void)co_await write_all(peer, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\nx-marker: yes\r\n\r\nshort");
        co_return;
    };

    ClientConfig config;
    config.request_timeout = 1000ms;
    Client client{context, std::move(config)};

    Error result_ec{};
    ClientResponse result;
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/").send();
        result_ec = ec;
        result = std::move(response);
        (void)client.shutdown();
        context.stop();
        co_return;
    };

    auto serve_task = serve();
    auto probe_task = probe();
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(probe_task));
    context.run();

    CHECK(result_ec != Error{});
    CHECK(result.status == 200);
    CHECK(result.headers.get("x-marker").value_or("") == "yes");
}

TEST_CASE("batch2: h2 request uses an explicit Host as :authority", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in +=
        h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                 static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, h2_status_block(200));
    const auto out = stream.out;

    Headers headers;
    headers.add("host", "override.example");
    auto result = run_result(detail::h2_exchange(stream, Method::Get, *url, headers, std::string{}, ClientConfig{}));
    auto [ec, response] = std::move(result);
    (void)response;
    REQUIRE(ec == Error{});

    const auto fields = h2_request_headers(*out);
    REQUIRE_FALSE(fields.empty());
    const auto authority = find_field(fields, ":authority");
    REQUIRE(authority.has_value());
    CHECK(*authority == "override.example");
    CHECK_FALSE(find_field(fields, "host").has_value());
}

TEST_CASE("batch2: h2 request header names stay lowercase", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in +=
        h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                 static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, h2_status_block(200));
    const auto out = stream.out;

    Headers headers;
    headers.add("X-Trace-Id", "abc");
    auto result = run_result(detail::h2_exchange(stream, Method::Get, *url, headers, std::string{}, ClientConfig{}));
    auto [ec, response] = std::move(result);
    (void)response;
    REQUIRE(ec == Error{});

    const auto fields = h2_request_headers(*out);
    REQUIRE_FALSE(fields.empty());
    const auto trace = find_field(fields, "x-trace-id");
    REQUIRE(trace.has_value());
    CHECK(*trace == "abc");
}

TEST_CASE("batch2: one-shot h2 enforces the decoded header list limit", "[review][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    std::string block = h2_status_block(200);
    h2::hpack_append_literal(block, "x-big", std::string(200, 'a'));
    ClientConfig config;
    config.max_header_bytes = block.size(); // compressed block fits; decoded field list does not

    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                          static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, block);

    auto result = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    auto [ec, response] = std::move(result);
    CHECK(ec == std::errc::protocol_error);
    CHECK(response.status == 0);
}

TEST_CASE("batch2: h2 frame reader head budget is an absolute deadline", "[review][client][h2][timeout]") {
    ScriptedStream stream;
    stream.in = std::string(100, 'x');
    stream.max_read = 1; // ~1ms per byte: each read is under budget, total is not

    detail::H2FrameReader<ScriptedStream> reader(stream, {}, 30ms, 0ms);
    auto result = run_result(reader.read_exact(100));
    auto [ec, data] = std::move(result);
    CHECK(ec == make_client_error(ClientErrc::response_head_timeout));
    CHECK(data.empty());
}

TEST_CASE("batch2: h2c upgrade head read honors response_header_timeout", "[review][client][h2][timeout]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true);

    ClientConfig config;
    config.response_header_timeout = 30ms;

    corosio::io_context context{1};
    Error result{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] =
            co_await detail::h2c_upgrade_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config);
        (void)response;
        result = ec;
        done = true;
        co_return;
    };
    const bool finished = run_with_watchdog(context, 500ms, task);

    CHECK(finished);
    CHECK(done);
    CHECK(result == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("batch2: h2 stream control writes honor write_byte_timeout", "[review][client][h2][stream][timeout]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    SECTION("SETTINGS ACK") {
        ScriptedStream scripted;
        scripted.write_gate = std::make_shared<std::atomic<bool>>(true);
        scripted.hold_reads->store(true);
        const auto gate = scripted.write_gate;
        const auto feed = scripted.feed;

        ClientConfig config;
        config.write_byte_timeout = 30ms;

        corosio::io_context context{1};
        Error result{};
        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto transport = std::make_shared<detail::H2StreamTransport>(
                std::make_unique<capy::any_stream>(std::move(scripted)), *url, StreamOptions{}, config,
                /*end_stream=*/true);
            if (const auto start_ec = co_await transport->start(context)) {
                result = start_ec;
                done = true;
                co_return;
            }
            gate->store(false);
            feed->append(h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {}));
            result = co_await transport->read_head();
            done = true;
            transport->close();
            co_return;
        };
        const bool finished = run_with_watchdog(context, 500ms, task);

        CHECK(finished);
        CHECK(done);
        CHECK(result == std::errc::timed_out);
    }

    SECTION("WINDOW_UPDATE on consume") {
        ScriptedStream scripted;
        scripted.write_gate = std::make_shared<std::atomic<bool>>(true);
        scripted.hold_reads->store(true);
        const auto gate = scripted.write_gate;
        const auto feed = scripted.feed;

        ClientConfig config;
        config.write_byte_timeout = 30ms;

        corosio::io_context context{1};
        Error result{};
        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto transport = std::make_shared<detail::H2StreamTransport>(
                std::make_unique<capy::any_stream>(std::move(scripted)), *url, StreamOptions{}, config,
                /*end_stream=*/true);
            if (const auto start_ec = co_await transport->start(context)) {
                result = start_ec;
                done = true;
                co_return;
            }
            gate->store(false);
            feed->append(h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {}));
            feed->append(h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                                  static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS), 1, h2_status_block(200)));
            feed->append(h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, "hello"));
            if (const auto head_ec = co_await transport->read_head()) {
                result = head_ec;
                done = true;
                co_return;
            }
            auto [body_ec, chunk] = co_await transport->read_body();
            result = body_ec;
            if (!result && chunk.data == "hello") {
                // The stream's WINDOW_UPDATE is queued on the session's control
                // writer; its write timeout closes the session and surfaces on
                // the next read.
                auto [next_ec, next] = co_await transport->read_body();
                (void)next;
                result = next_ec;
            }
            done = true;
            transport->close();
            co_return;
        };
        const bool finished = run_with_watchdog(context, 500ms, task);

        CHECK(finished);
        CHECK(done);
        CHECK(result == std::errc::timed_out);
    }
}
