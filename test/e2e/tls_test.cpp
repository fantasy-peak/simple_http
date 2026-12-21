// TLS end-to-end test: coroutine server + corosio OpenSSL client.

#include <simple_http.h>

#include <boost/capy/io/write.hpp>

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace coro = simple_http;
namespace corosio = boost::corosio;

namespace {

coro::capy::task<> client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    corosio::tls_context context;
    (void)context.set_verify_mode(corosio::tls_verify_mode::none);
    if (context.set_alpn({"http/1.1"})) {
        ioc.stop();
        co_return;
    }

    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        ioc.stop();
        co_return;
    }

    corosio::openssl_stream tls(std::move(socket), context);
    if (auto [ec] = co_await tls.handshake(corosio::tls_role::client); ec) {
        ioc.stop();
        co_return;
    }
    if (tls.alpn_protocol() != "http/1.1") {
        ioc.stop();
        co_return;
    }

    constexpr std::string_view request = "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    if (auto [ec, written] = co_await coro::capy::write(tls, coro::capy::const_buffer(request.data(), request.size()));
        ec || written != request.size()) {
        ioc.stop();
        co_return;
    }

    std::string response;
    char buffer[4096];
    for (;;) {
        auto [ec, n] = co_await tls.read_some(coro::capy::mutable_buffer(buffer, sizeof(buffer)));
        if (ec) {
            break;
        }
        response.append(buffer, n);
    }

    ok = response.find("HTTP/1.1 200 OK") == 0 && response.find("hello") != std::string::npos;
    (void)co_await tls.shutdown();
    ioc.stop();
}

} // namespace

int main() {
    coro::ServerConfig config;
    config.tls = coro::TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
    };
    coro::Server server(std::move(config));
    server.router().get(
        "/hello", [](coro::Request &, coro::Response &response) -> coro::Task { co_await response.send("hello"); });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "TLS server start failed: %s\n", ec.message().c_str());
        return 1;
    }

    corosio::io_context ioc(1);
    bool ok = false;
    coro::capy::run_async(ioc.get_executor())(client(ioc, server.port(), ok));
    ioc.run();
    server.stop();

    if (!ok) {
        std::fprintf(stderr, "TLS test FAILED\n");
        return 1;
    }
    std::printf("TLS test PASSED\n");
    return 0;
}
