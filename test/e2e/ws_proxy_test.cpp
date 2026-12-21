// WebSocket reverse proxy e2e: message relay, route precedence, group prefix,
// 404/502 paths, and the close handshake.

#include <simple_http.h>

#include <cstdio>
#include <string>
#include <utility>

#include "../support/ws_test_support.h"

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::Task echo(http::Request &, http::WebSocket &ws) {
    for (;;) {
        auto [ec, message] = co_await ws.read();
        if (ec || !message.has_value()) {
            co_return;
        }
        const auto write_ec = message->text ? co_await ws.write_text(std::move(message->data))
                                            : co_await ws.write_binary(std::move(message->data));
        if (write_ec) {
            co_return;
        }
    }
}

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

// Raw upgrade request so the pre-101 status is observable.
http::capy::task<int> raw_upgrade_status(corosio::io_context &ioc, std::uint16_t port, std::string_view path) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        co_return 0;
    }
    std::string request = "GET ";
    request += path;
    request += " HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!co_await write_all(socket, request)) {
        co_return 0;
    }
    std::string response;
    char chunk[512];
    while (response.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(chunk, sizeof(chunk)));
        if (ec || n == 0) {
            break;
        }
        response.append(chunk, n);
    }
    if (response.rfind("HTTP/1.1 ", 0) != 0) {
        co_return 0;
    }
    co_return std::stoi(response.substr(9, 3));
}

http::capy::task<std::string> raw_upgrade_response(corosio::io_context &ioc, std::uint16_t port,
                                                   std::string_view path) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        co_return {};
    }
    std::string request = "GET ";
    request += path;
    request += " HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!co_await write_all(socket, request)) {
        co_return {};
    }
    std::string response;
    char chunk[512];
    for (;;) {
        auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(chunk, sizeof(chunk)));
        if (ec || n == 0) {
            break;
        }
        response.append(chunk, n);
    }
    co_return response;
}

http::capy::task<bool> exchange(http::Client &client, std::uint16_t port, std::string path, std::string payload,
                                std::string &out, bool binary = false) {
    auto [ec, ws] = co_await client.open_websocket("ws://127.0.0.1:" + std::to_string(port) + path);
    if (ec || !ws) {
        std::fprintf(stderr, "open %s failed: %s\n", path.c_str(), ec.message().c_str());
        co_return false;
    }
    const auto write_ec = binary ? co_await ws->write_binary(payload) : co_await ws->write_text(payload);
    if (write_ec) {
        co_return false;
    }
    auto [read_ec, message] = co_await ws->read();
    if (read_ec || !message.has_value() || message->text == binary) {
        co_return false;
    }
    out = std::move(message->data);
    (void)co_await ws->close(1000);
    co_return true;
}

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t front, bool &ok) {
    http::Client client{ioc};

    std::string out;
    if (!co_await exchange(client, front, "/echo", "hello", out) || out != "hello") {
        std::fprintf(stderr, "text echo failed: [%s]\n", out.c_str());
        ok = false;
    }
    if (!co_await exchange(client, front, "/echo", std::string("\x01\x02\xff", 3), out, true) ||
        out != std::string("\x01\x02\xff", 3)) {
        std::fprintf(stderr, "binary echo failed: [%s]\n", out.c_str());
        ok = false;
    }
    // A group prefix applies to ws proxy paths.
    if (!co_await exchange(client, front, "/g/echo", "grouped", out) || out != "grouped") {
        std::fprintf(stderr, "group prefix failed: [%s]\n", out.c_str());
        ok = false;
    }
    // Local exact wins over the proxy regex.
    if (!co_await exchange(client, front, "/prec/exact", "x", out) || out != "exact:x") {
        std::fprintf(stderr, "exact precedence failed: [%s]\n", out.c_str());
        ok = false;
    }
    // The proxy beats a local ws regex on the same path.
    if (!co_await exchange(client, front, "/prec/proxy1", "probe", out) || out != "probe") {
        std::fprintf(stderr, "proxy/regex precedence failed: [%s]\n", out.c_str());
        ok = false;
    }
    // A local ws regex still serves paths the proxy does not claim.
    if (!co_await exchange(client, front, "/local/x", "y", out) || out != "regex:y") {
        std::fprintf(stderr, "local regex failed: [%s]\n", out.c_str());
        ok = false;
    }

    // Route miss: no local route and no proxy.
    {
        auto [ec, ws] = co_await client.open_websocket("ws://127.0.0.1:" + std::to_string(front) + "/nothing");
        if (!ec || ws) {
            std::fprintf(stderr, "route miss should fail the handshake\n");
            ok = false;
        }
    }

    // Upstream down: the frontend answers 502 before switching protocols.
    {
        const int status = co_await raw_upgrade_status(ioc, front, "/down");
        if (status != 502) {
            std::fprintf(stderr, "upstream down: status=%d, want 502\n", status);
            ok = false;
        }
    }

    // A chunked refusal body is decoded and re-framed with Content-Length.
    {
        const auto raw = co_await raw_upgrade_response(ioc, front, "/refuse");
        if (raw.find("HTTP/1.1 401") == std::string::npos || raw.find("refusal-body") == std::string::npos ||
            raw.find("transfer-encoding") != std::string::npos) {
            std::fprintf(stderr, "chunked refusal relay failed: [%s]\n", raw.c_str());
            ok = false;
        }
    }

    ioc.stop();
    co_return;
}

} // namespace

int main() {
    http::Server backend;
    http::ws_test::ws(backend.router(), "/echo", echo);
    backend.router().get("/refuse", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::unauthorized).content_type("text/plain");
        co_await res.begin();
        co_await res.write("refusal-");
        co_await res.finish("body");
    });
    if (auto ec = backend.start()) {
        std::fprintf(stderr, "backend start: %s\n", ec.message().c_str());
        return 1;
    }

    const std::uint16_t backend_port = backend.port();
    http::Server front;
    const http::WebSocketReverseProxyTarget target{
        .host = "127.0.0.1",
        .port = backend_port,
        .rewrite_path = "/echo",
    };
    front.router().route({http::Method::Get, http::Method::Connect}, "/echo",
                         http::make_websocket_reverse_proxy(target));
    front.router().group("/g", {}, [target](http::Router &router) {
        router.route({http::Method::Get, http::Method::Connect}, "/echo", http::make_websocket_reverse_proxy(target));
    });
    // Exact routes win over regex; among regex routes registration order wins,
    // so the proxy regex is registered before the local one.
    front.router().route({http::Method::Get, http::Method::Connect}, "/prec/exact",
                         http::ws_test::upgrade_handler([](http::Request &, http::WebSocket &ws) -> http::Task {
                             auto [ec, message] = co_await ws.read();
                             if (!ec && message.has_value()) {
                                 (void)co_await ws.write_text("exact:" + message->data);
                             }
                         }));
    front.router().route_regex({http::Method::Get, http::Method::Connect}, "/prec/.*",
                               http::make_websocket_reverse_proxy(target));
    front.router().route_regex({http::Method::Get, http::Method::Connect}, "/prec/.*",
                               http::ws_test::upgrade_handler([](http::Request &, http::WebSocket &ws) -> http::Task {
                                   auto [ec, message] = co_await ws.read();
                                   if (!ec && message.has_value()) {
                                       (void)co_await ws.write_text("regex:" + message->data);
                                   }
                               }));
    http::ws_test::ws_regex(front.router(), "/local/.*", [](http::Request &, http::WebSocket &ws) -> http::Task {
        auto [ec, message] = co_await ws.read();
        if (!ec && message.has_value()) {
            (void)co_await ws.write_text("regex:" + message->data);
        }
    });
    front.router().route({http::Method::Get, http::Method::Connect}, "/down",
                         http::make_websocket_reverse_proxy(http::WebSocketReverseProxyTarget{
                             .host = "127.0.0.1", .port = 1, .rewrite_path = "/echo"}));
    front.router().route({http::Method::Get, http::Method::Connect}, "/refuse",
                         http::make_websocket_reverse_proxy(http::WebSocketReverseProxyTarget{
                             .host = "127.0.0.1", .port = backend_port, .rewrite_path = "/refuse"}));
    if (auto ec = front.start()) {
        std::fprintf(stderr, "front start: %s\n", ec.message().c_str());
        backend.stop();
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, front.port(), ok));
        ioc.run();
    }
    front.stop();
    backend.stop();

    if (!ok) {
        std::fprintf(stderr, "ws proxy test FAILED\n");
        return 1;
    }
    std::printf("ws proxy test PASSED\n");
    return 0;
}
