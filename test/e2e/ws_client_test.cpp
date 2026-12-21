// Client WebSocket upgrade test (ws:// and wss://).

#include <simple_http.h>

#include "../support/ws_test_support.h"

#include <cstdio>
#include <memory>
#include <string>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, bool tls, bool &ok) {
    http::ClientConfig config;
    config.verify_peer = false;
    http::Client client(ioc, std::move(config));

    const std::string url = std::string(tls ? "wss://" : "ws://") + "127.0.0.1:" + std::to_string(port) + "/echo";
    auto [ec, ws] = co_await client.open_websocket(url);
    if (ec || !ws) {
        std::fprintf(stderr, "open_websocket failed: %s\n", ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    if (auto write_ec = co_await ws->write_text("hello")) {
        std::fprintf(stderr, "ws write failed: %s\n", write_ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [read_ec, message] = co_await ws->read();
    ok = !read_ec && message.has_value() && message->text && message->data == "hello";
    if (!ok) {
        std::fprintf(stderr, "ws read failed: %s\n", read_ec.message().c_str());
    }
    (void)co_await ws->close(1000);
    ioc.stop();
}

http::Task echo(http::Request &, http::WebSocket &ws) {
    for (;;) {
        auto [ec, message] = co_await ws.read();
        if (ec || !message.has_value()) {
            co_return;
        }
        if (message->text) {
            if (co_await ws.write_text(std::move(message->data))) {
                co_return;
            }
        } else {
            if (co_await ws.write_binary(std::move(message->data))) {
                co_return;
            }
        }
    }
}

} // namespace

int main() {
    http::Server server;
    http::ws_test::ws(server.router(), "/echo", echo);
    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        return 1;
    }
    bool plain = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), false, plain));
        ioc.run();
    }
    server.stop();
    if (!plain) {
        std::fprintf(stderr, "ws client test FAILED\n");
        return 1;
    }

    http::ServerConfig tls_config;
    tls_config.tls = http::TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
    };
    http::Server tls_server(std::move(tls_config));
    http::ws_test::ws(tls_server.router(), "/echo", echo);
    if (auto ec = tls_server.start()) {
        std::fprintf(stderr, "tls server: %s\n", ec.message().c_str());
        return 1;
    }
    bool secure = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, tls_server.port(), true, secure));
        ioc.run();
    }
    tls_server.stop();
    if (!secure) {
        std::fprintf(stderr, "wss client test FAILED\n");
        return 1;
    }

    std::printf("ws client tests PASSED\n");
    return 0;
}
