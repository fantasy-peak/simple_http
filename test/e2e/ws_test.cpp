// WebSocket upgrade + masked echo test.

#include <simple_http.h>

#include "../support/ws_test_support.h"

#include <boost/capy/io/write.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

constexpr std::string_view kKey = "dGhlIHNhbXBsZSBub25jZQ==";
constexpr std::string_view kAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

template <http::ByteStream Stream> http::capy::task<bool> write_all(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, written] = co_await stream.write_some(http::capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || written == 0) {
            co_return false;
        }
        bytes.remove_prefix(written);
    }
    co_return true;
}

template <http::ByteStream Stream> http::capy::task<bool> read_exact(Stream &stream, char *out, std::size_t size) {
    std::size_t have = 0;
    while (have < size) {
        auto [ec, n] = co_await stream.read_some(http::capy::mutable_buffer(out + have, size - have));
        if (ec || n == 0) {
            co_return false;
        }
        have += n;
    }
    co_return true;
}

template <http::ByteStream Stream>
http::capy::task<bool> read_exact_with_carry(Stream &stream, std::string &carry, char *out, std::size_t size) {
    std::size_t have = 0;
    if (!carry.empty()) {
        const std::size_t take = std::min(size, carry.size());
        std::memcpy(out, carry.data(), take);
        carry.erase(0, take);
        have = take;
    }
    while (have < size) {
        auto [ec, n] = co_await stream.read_some(http::capy::mutable_buffer(out + have, size - have));
        if (ec || n == 0) {
            co_return false;
        }
        have += n;
    }
    co_return true;
}

http::capy::task<> client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        ioc.stop();
        co_return;
    }

    std::string handshake = "GET /echo HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                            "Content-Length: 0\r\n";
    handshake += "Sec-WebSocket-Key: ";
    handshake.append(kKey);
    handshake += "\r\nSec-WebSocket-Version: 13\r\n\r\n";

    // Send a complete masked text frame in the same write as the handshake:
    // bytes already buffered after the head must reach the WebSocket.
    const std::array<unsigned char, 4> mask{0x37, 0xfa, 0x21, 0x3d};
    std::string frame;
    frame.push_back(static_cast<char>(0x81));
    frame.push_back(static_cast<char>(0x80 | 5));
    for (const unsigned char byte : mask) {
        frame.push_back(static_cast<char>(byte));
    }
    constexpr std::string_view payload = "hello";
    for (std::size_t i = 0; i < payload.size(); ++i) {
        frame.push_back(static_cast<char>(payload[i] ^ mask[i % 4]));
    }
    handshake.append(frame);
    if (!co_await write_all(socket, handshake)) {
        ioc.stop();
        co_return;
    }

    std::string response;
    char chunk[512];
    while (response.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(chunk, sizeof(chunk)));
        if (ec || n == 0) {
            ioc.stop();
            co_return;
        }
        response.append(chunk, n);
    }
    if (response.find("HTTP/1.1 101") != 0 || response.find(kAccept) == std::string::npos) {
        ioc.stop();
        co_return;
    }

    // The 101 and the echoed frame may arrive in one read; keep the tail.
    std::string carry = response.substr(response.find("\r\n\r\n") + 4);
    char header[2];
    if (!co_await read_exact_with_carry(socket, carry, header, sizeof(header))) {
        ioc.stop();
        co_return;
    }
    const std::size_t length = static_cast<unsigned char>(header[1]);
    std::string echoed(length, '\0');
    if (!co_await read_exact_with_carry(socket, carry, echoed.data(), length)) {
        ioc.stop();
        co_return;
    }

    bool echoed_ok = static_cast<unsigned char>(header[0]) == 0x81 && echoed == payload;

    // With no further traffic the server's WebSocket read timeout must close
    // the socket (a Close frame may precede EOF).
    bool closed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    for (;;) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::milliseconds{0}) {
            break;
        }
        auto [ec, n] = co_await corosio::timeout(socket.read_some(http::capy::mutable_buffer(chunk, sizeof(chunk))),
                                                 std::chrono::duration_cast<std::chrono::milliseconds>(remaining));
        if (ec == http::capy::cond::timeout) {
            break;
        }
        if (ec || n == 0) {
            closed = true;
            break;
        }
    }

    ok = echoed_ok && closed;
    ioc.stop();
}

} // namespace

int main() {
    http::ServerConfig config;
    // HTTP read_timeout does not carry across the upgrade; WS owns its frame
    // deadlines.
    config.h1_limits.read_timeout = std::chrono::milliseconds{0};
    config.h1_limits.websocket_read_timeout = std::chrono::milliseconds{300};
    http::Server server{config};
    http::ws_test::ws(server.router(), "/echo", [](http::Request &, http::WebSocket &ws) -> http::Task {
        for (;;) {
            auto [ec, message] = co_await ws.read();
            if (ec || !message.has_value()) {
                break;
            }
            const auto write_ec = message->text ? co_await ws.write_text(std::move(message->data))
                                                : co_await ws.write_binary(std::move(message->data));
            if (write_ec) {
                break;
            }
        }
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }

    corosio::io_context ioc(1);
    bool ok = false;
    http::capy::run_async(ioc.get_executor())(client(ioc, server.port(), ok));
    ioc.run();
    server.stop();

    if (!ok) {
        std::fprintf(stderr, "WebSocket test FAILED\n");
        return 1;
    }
    std::printf("WebSocket test PASSED\n");
    return 0;
}
