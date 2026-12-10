// Multi-listener e2e: one Server, two listeners with different protocol and
// per-listener limits, plus listener/socket setup hooks.

#include <simple_http.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

capy::task<> run_client(corosio::io_context &ioc, std::uint16_t h1_port, std::uint16_t h2_port, bool &ok) {
    {
        http::Client client{ioc};
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(h1_port) + "/who").send();
        if (ec || response.status != 200 || response.body != "ok") {
            std::fprintf(stderr, "h1 listener failed: %s [%s]\n", ec.message().c_str(), response.body.c_str());
            ok = false;
        }
        auto [body_ec, large] = co_await client.post("http://127.0.0.1:" + std::to_string(h1_port) + "/echo")
                                    .body(std::string(32, 'x'))
                                    .send();
        if (body_ec || large.status != 413) {
            std::fprintf(stderr, "h1 per-listener limit failed: %s status=%d\n", body_ec.message().c_str(),
                         large.status);
            ok = false;
        }
    }
    {
        http::ClientConfig config;
        config.default_version = http::HttpVersionPolicy::Http2;
        http::Client client{ioc, config};
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(h2_port) + "/who").send();
        if (ec || response.status != 200 || response.body != "ok" || response.version != http::Version::Http2) {
            std::fprintf(stderr, "h2 listener failed: %s [%s]\n", ec.message().c_str(), response.body.c_str());
            ok = false;
        }
        auto [body_ec, echoed] = co_await client.post("http://127.0.0.1:" + std::to_string(h2_port) + "/echo")
                                     .body(std::string(32, 'x'))
                                     .send();
        if (body_ec || echoed.status != 200 || echoed.body.size() != 32) {
            std::fprintf(stderr, "h2 echo failed: %s status=%d\n", body_ec.message().c_str(), echoed.status);
            ok = false;
        }
    }
    ioc.stop();
    co_return;
}

#ifndef _WIN32
// A declared body above the drain tolerance must still yield a readable 413:
// the server half-closes, waits rst_avoidance_delay, then closes.
bool early_413_is_readable(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }
    constexpr std::string_view head = "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 1048576\r\n\r\n";
    if (::send(fd, head.data(), head.size(), 0) != static_cast<ssize_t>(head.size())) {
        ::close(fd);
        return false;
    }
    char buffer[256]{};
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer) - 1, 0);
    ::close(fd);
    return n > 0 && std::string_view{buffer, static_cast<std::size_t>(n)}.starts_with("HTTP/1.1 413");
}
#endif

} // namespace

int main() {
    std::atomic<int> h1_accepted{0};
    std::atomic<int> h2_accepted{0};
    bool listener_setup_called = false;

    http::TcpListenerConfig h1_listener;
    h1_listener.name = "h1";
    h1_listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    h1_listener.plaintext = http::PlaintextProtocols::Http1;
    h1_listener.h1_limits.max_body_bytes = 8;
    h1_listener.listener_setup = [&listener_setup_called](corosio::tcp_acceptor &) { listener_setup_called = true; };
    h1_listener.socket_setup = [&h1_accepted](corosio::tcp_socket &) { ++h1_accepted; };

    http::TcpListenerConfig h2_listener;
    h2_listener.name = "h2";
    h2_listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    h2_listener.plaintext = http::PlaintextProtocols::Http2;
    h2_listener.socket_setup = [&h2_accepted](corosio::tcp_socket &) { ++h2_accepted; };

    http::ServerConfig config;
    config.worker_threads = 2;
    config.listeners.push_back(h2_listener);

    http::Server server{config};
    server.listen(std::move(h1_listener));
    server.route(http::Method::Get, "/who",
                 [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    server.route(http::Method::Post, "/echo", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(0);
        if (ec) {
            res.status(http::status::bad_request);
            co_await res.send("bad");
            co_return;
        }
        co_await res.send(std::move(body));
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "start: %s\n", ec.message().c_str());
        return 1;
    }

    const auto h1_port = server.port("h1");
    const auto h2_port = server.port("h2");
    bool ok = h1_port != 0 && h2_port != 0 && h1_port != h2_port && server.port(0) == h2_port &&
              server.port(1) == h1_port && listener_setup_called;
    if (!ok) {
        std::fprintf(stderr, "listener ports/hooks: h1=%u h2=%u setup=%d\n", h1_port, h2_port,
                     listener_setup_called ? 1 : 0);
    }

    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_client(ioc, h1_port, h2_port, ok));
        ioc.run();
    }
#ifndef _WIN32
    if (!early_413_is_readable(h1_port)) {
        std::fprintf(stderr, "early 413 was not readable over the lingering close\n");
        ok = false;
    }
#endif

    // Each client reuses one connection for both requests, so each listener
    // still sees at least one accept (the h1 pool and h2 session share it).
    if (h1_accepted.load() < 1 || h2_accepted.load() < 1) {
        std::fprintf(stderr, "socket_setup calls: h1=%d h2=%d, want >= 1 each\n", h1_accepted.load(),
                     h2_accepted.load());
        ok = false;
    }

    server.stop();
    if (!ok) {
        std::fprintf(stderr, "listener tests FAILED\n");
        return 1;
    }
    std::printf("listener tests PASSED\n");
    return 0;
}
