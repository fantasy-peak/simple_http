// HTTP/3 server end-to-end test (corosio tree).
//
// Boots a real QUIC listener on an ephemeral loopback port, serves one GET and
// one POST echo, and drives an aioquic reference client against it. The client
// is the oracle: PASS is printed only when both exchanges completed over a real
// HTTP/3 connection.

#include <simple_http/server/server.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/wait.h>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

constexpr const char *kCertChain = "test/tls_certificates/server_cert.pem";
constexpr const char *kPrivateKey = "test/tls_certificates/server_key.pem";

http::ServerConfig make_config() {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);

    config.quic.enable = true;
    config.quic.port = 0;
    config.quic.tls.certificate_chain_file = kCertChain;
    config.quic.tls.private_key_file = kPrivateKey;
    config.quic.endpoint.connection.enable_zero_rtt = true;
    return config;
}

int run_client(std::uint16_t port) {
    const std::string command = "test/.venv/bin/python test/e2e/h3_client_aioquic.py " + std::to_string(port);
    const int rc = std::system(command.c_str());
    if (rc == -1) {
        return -1;
    }
    if (WIFEXITED(rc)) {
        return WEXITSTATUS(rc);
    }
    return -1;
}

} // namespace

int main() {
    http::Server server{make_config()};
    server.router().get("/hello", [](http::Request &, http::Response &res) -> http::capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("hello h3");
    });
    server.router().post("/echo", [](http::Request &req, http::Response &res) -> http::capy::task<void> {
        auto [ec, body] = co_await req.body().read_all();
        if (ec) {
            res.status(400).content_type("text/plain");
            co_await res.send("bad body\n");
            co_return;
        }
        res.status(200).content_type("text/plain");
        co_await res.send(std::move(body));
    });
    server.router().get("/empty", [](http::Request &, http::Response &res) -> http::capy::task<void> {
        res.status(204);
        co_await res.send({});
    });
    // Starts a response larger than the initial stream window and returns
    // without finishing it: the client cancels it, and the connection must
    // survive for the other streams.
    server.router().get("/half", [](http::Request &, http::Response &res) -> http::capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.begin();
        co_await res.write(std::string(1u << 20, 'x'));
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    const std::uint16_t port = server.quic_port();
    if (port == 0) {
        std::fprintf(stderr, "QUIC endpoint did not bind\n");
        server.stop();
        return 1;
    }
    std::printf("H3_PORT=%u\n", static_cast<unsigned>(port));
    std::fflush(stdout);

    const int rc = run_client(port);
    server.stop();

    if (rc != 0) {
        std::fprintf(stderr, "HTTP/3 server test FAILED (client rc=%d)\n", rc);
        return 1;
    }
    std::printf("HTTP/3 server PASS\n");
    return 0;
}
