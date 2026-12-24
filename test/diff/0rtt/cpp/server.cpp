// Minimal HTTP/3 0-RTT server for the differential suite.
//
// The handler reports whether the request was accepted as early data, so a
// client can observe both ends of the exchange. QUIC 0-RTT is enabled
// explicitly; this fixture is the C++ side of the Go/C++ cross-checks.

#include <simple_http/server/server.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

volatile std::sig_atomic_t g_stop = 0;

void request_stop(int) { g_stop = 1; }

constexpr const char *kCertChain = "test/tls_certificates/server_cert.pem";
constexpr const char *kPrivateKey = "test/tls_certificates/server_key.pem";

} // namespace

int main(int argc, char **argv) {
    const auto port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 7931);
    const bool enable_zero_rtt = argc > 2 ? std::atoi(argv[2]) != 0 : true;

    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);

    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), port);
    config.quic.enable = true;
    config.quic.port = port;
    config.quic.tls.certificate_chain_file = kCertChain;
    config.quic.tls.private_key_file = kPrivateKey;
    config.quic.endpoint.connection.enable_zero_rtt = enable_zero_rtt;

    http::Server server{config};
    server.router().get("/0rtt", [](http::Request &req, http::Response &res) -> capy::task<> {
        res.status(200).content_type("text/plain");
        co_await res.send(req.used_zero_rtt() ? "early" : "normal");
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "start failed: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("ready\n");
    std::fflush(stdout);
    while (g_stop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.stop();
    return 0;
}
