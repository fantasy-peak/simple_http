// Regression tests for the four P1 server findings in
// review_server_2026-12-06.md. Each case drives the real session or Server.

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>

#include <simple_http/detail/h2_session.h>
#include <simple_http/engine/h2/hpack_decode.h>
#include <simple_http/server.h>

#include <boost/capy/ex/run_async.hpp>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

int connect_loopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string read_until_close(int fd) {
    std::string out;
    char buffer[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            break;
        }
        out.append(buffer, static_cast<std::size_t>(n));
    }
    return out;
}

// Returns the first HEADERS payload for `stream_id`, or empty when absent.
std::string h2_headers_payload(std::string_view out, std::uint32_t stream_id) {
    std::size_t offset = 0;
    while (offset + 9 <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const auto type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
        if (offset + 9 + length > out.size()) {
            return {};
        }
        if (type == 1 && id == stream_id) {
            return std::string(out.substr(offset + 9, length));
        }
        offset += 9 + length;
    }
    return {};
}

} // namespace

TEST_CASE("server: h2c sniff answers a short HTTP/1.0 request", "[review][server][h1][h2c]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.0\r\n\r\n";
    stream.hold_reads->store(true); // the client waits for the response

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    TcpListenerConfig config;
    config.plaintext = PlaintextProtocols::Both;
    config.h1_limits.idle_timeout = std::chrono::milliseconds{300};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto task = simple_http::plain_session(std::move(stream), router, config, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    CHECK(out->find("HTTP/1.0 200") != std::string::npos);
}

TEST_CASE("server: h2 local reset wakes a parked body reader", "[review][server][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true); // keep the connection alive after the frames

    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/x");
    h2::hpack_append_literal(block, ":authority", "example.com");
    h2::hpack_append_literal(block, "content-length", "100");

    std::string input = std::string(h2::kH2ClientPreface);
    input += h2_frame(4, 0, 0, {});      // SETTINGS
    input += h2_frame(1, 0x4, 1, block); // HEADERS, END_HEADERS
    std::string increment;
    h2::append_u32(increment, 0x7FFFFFFFU);
    input += h2_frame(8, 0, 1, increment); // WU overflows the send window -> local reset
    stream.in = std::move(input);

    std::atomic<bool> woke{false};
    std::error_code body_ec;
    Router router;
    router.post("/x", [&woke, &body_ec](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all();
        body_ec = ec;
        woke.store(true);
        res.status(200);
        co_await res.send("");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    bool woke_at_deadline = false;
    std::stop_source stop;
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{400});
        woke_at_deadline = woke.load();
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
        co_return;
    };
    auto session_task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor(), stop.get_token())(std::move(session_task));
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(woke_at_deadline);
    if (woke_at_deadline) {
        CHECK(body_ec == std::errc::operation_canceled);
    }
}

TEST_CASE("server: h1 response advertises Alt-Svc when QUIC is enabled", "[review][server][h1][alt-svc]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = std::chrono::milliseconds{100};
    config.quic.enable = true;
    config.quic.port = 0;
    config.quic.tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    config.quic.tls.private_key_file = "test/tls_certificates/server_key.pem";

    Server server{config};
    server.router().get("/hello", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("hello");
    });
    REQUIRE(server.start() == Error{});
    const std::uint16_t quic_port = server.quic_port();
    REQUIRE(quic_port != 0);

    const int fd = connect_loopback(server.port());
    REQUIRE(fd >= 0);
    constexpr std::string_view request = "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    REQUIRE(::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size()));
    const std::string response = read_until_close(fd);
    ::close(fd);
    server.stop();

    INFO("response: " << response);
    const std::string expected = "alt-svc: h3=\":" + std::to_string(quic_port) + "\"";
    CHECK(response.find(expected) != std::string::npos);
}

TEST_CASE("server: h2 response advertises Alt-Svc when configured", "[review][server][h2][alt-svc]") {
    ScriptedStream stream;

    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/hello");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});      // SETTINGS
    stream.in += h2_frame(1, 0x5, 1, block); // HEADERS, END_STREAM | END_HEADERS

    Router router;
    router.get("/hello", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("hello");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.alt_svc = R"(h3=":4443"; ma=3600)";

    corosio::io_context context{1};
    const auto out = stream.out;
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    h2::HpackDecoder decoder;
    std::vector<h2::HpackHeader> fields;
    REQUIRE(decoder.decode(h2_headers_payload(*out, 1), fields));
    bool advertised = false;
    for (const auto &field : fields) {
        advertised = advertised || (field.name == "alt-svc" && field.value == limits.alt_svc);
    }
    CHECK(advertised);
}

TEST_CASE("server: TLS handshake timeout releases the connection", "[review][server][tls]") {
    ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = std::chrono::milliseconds{100};
    config.tls = TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
        .handshake_timeout = std::chrono::milliseconds{150},
    };

    Server server{config};
    server.router().get("/hello", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("hello");
    });
    REQUIRE(server.start() == Error{});

    const int fd = connect_loopback(server.port());
    REQUIRE(fd >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds{700});
    const std::size_t active = server.active_connections();
    ::close(fd);
    server.stop();

    CHECK(active == 0);
}
