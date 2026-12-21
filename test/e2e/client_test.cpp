// HTTP/1.1 client tests against the coroutine server (plaintext + TLS).

#include <simple_http.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, bool use_tls, bool &ok) {
    http::ClientConfig client_config;
    client_config.verify_peer = false;
    http::Client client(ioc, std::move(client_config));
    const std::string base = (use_tls ? "https://" : "http://") + std::string("127.0.0.1:") + std::to_string(port);

    auto [ec1, r1] = co_await client.get(base + "/hello").send();
    if (ec1 || !r1.ok() || r1.body != "hello") {
        std::fprintf(stderr, "get failed: %s body=[%s]\n", ec1.message().c_str(), r1.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [ec2, r2] = co_await client.post(base + "/echo").content_type("text/plain").body("abc").send();
    if (ec2 || !r2.ok() || r2.body != "abc") {
        std::fprintf(stderr, "post failed: %s body=[%s]\n", ec2.message().c_str(), r2.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [ec3, r3] = co_await client.get(base + "/stream").send();
    if (ec3 || !r3.ok() || r3.body != "ab") {
        std::fprintf(stderr, "stream failed: %s body=[%s]\n", ec3.message().c_str(), r3.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [ec5, r5] = co_await client.get(base + "/cookie/set").send();
    auto [ec6, r6] = co_await client.get(base + "/cookie/check").send();
    if (ec5 || ec6 || r6.body != "yes") {
        std::fprintf(stderr, "cookie failed: %s/%s body=[%s]\n", ec5.message().c_str(), ec6.message().c_str(),
                     r6.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [ec4, r4] = co_await client.get(base + "/redirect").send();
    if (ec4 || !r4.ok() || r4.body != "hello") {
        std::fprintf(stderr, "redirect failed: %s body=[%s]\n", ec4.message().c_str(), r4.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }

    ok = true;
    ioc.stop();
}

http::capy::task<> run_h2_client(corosio::io_context &ioc, std::uint16_t port, bool use_tls, bool &ok) {
    http::ClientConfig config;
    config.enable_http2 = true;
    config.verify_peer = false;
    http::Client client(ioc, std::move(config));
    const std::string base = (use_tls ? "https://" : "http://") + std::string("127.0.0.1:") + std::to_string(port);

    auto [ec1, r1] = co_await client.get(base + "/hello").send();
    if (ec1 || !r1.ok() || r1.body != "hello") {
        std::fprintf(stderr, "h2 get failed: %s body=[%s]\n", ec1.message().c_str(), r1.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [ec2, r2] = co_await client.post(base + "/echo").body("abc").send();
    if (ec2 || !r2.ok() || r2.body != "abc") {
        std::fprintf(stderr, "h2 post failed: %s body=[%s]\n", ec2.message().c_str(), r2.body.c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    // Larger than the default 65535-byte flow-control window: the client must
    // read WINDOW_UPDATE frames while uploading.
    const std::string big(200000, 'u');
    auto [ec3, r3] = co_await client.post(base + "/echo").body(big).send();
    if (ec3 || !r3.ok() || r3.body != big) {
        std::fprintf(stderr, "h2 large post failed: %s body_size=%zu\n", ec3.message().c_str(), r3.body.size());
        ok = false;
        ioc.stop();
        co_return;
    }
    ok = true;
    ioc.stop();
}

http::capy::task<> run_bad_ca(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::ClientConfig config;
    config.verify_peer = true;
    config.ca_file = "test/tls_certificates/does_not_exist.pem";
    http::Client client(ioc, std::move(config));
    auto [ec, response] = co_await client.get("https://127.0.0.1:" + std::to_string(port) + "/hello").send();
    (void)response;
    // A missing CA file is a configuration error, reported before any handshake.
    ok = ec == std::errc::no_such_file_or_directory;
    ioc.stop();
}

http::capy::task<> run_retry(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::ClientConfig config;
    config.retry_statuses = {503};
    http::Client client(ioc, std::move(config));
    auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/retry").send();
    ok = !ec && response.ok() && response.body == "ok";
    ioc.stop();
}

// Serial requests must share one keep-alive connection: the server side counts
// accepts, so a fresh dial per request shows up as more than one.
http::capy::task<> run_keep_alive(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::Client client(ioc, http::ClientConfig{});
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/hello";
    for (int i = 0; i < 5; ++i) {
        auto [ec, response] = co_await client.get(url).send();
        if (ec || !response.ok() || response.body != "hello") {
            std::fprintf(stderr, "keep-alive request %d failed: %s body=[%s]\n", i, ec.message().c_str(),
                         response.body.c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
    }
    ok = true;
    ioc.stop();
}

// A keep-alive connection the server closed while idle must be retried on a
// fresh connection for idempotent requests.
http::capy::task<> run_stale_retry(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::Client client(ioc, http::ClientConfig{});
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/hello";
    auto [first_ec, first] = co_await client.get(url).send();
    if (first_ec || first.body != "hello") {
        ok = false;
        ioc.stop();
        co_return;
    }
    co_await corosio::delay(std::chrono::milliseconds{200});
    auto [second_ec, second] = co_await client.get(url).send();
    ok = !second_ec && second.status == 200 && second.body == "hello";
    if (!ok) {
        std::fprintf(stderr, "stale connection retry failed: %s\n", second_ec.message().c_str());
    }
    ioc.stop();
}

} // namespace

int main() {
    http::ServerConfig config;
    std::atomic<int> accepted{0};
    http::TcpListenerConfig listener;
    listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server(std::move(config));
    std::atomic<int> retry_count{0};
    server.router()
        .get("/retry",
             [&retry_count](http::Request &, http::Response &response) -> http::Task {
                 if (retry_count.fetch_add(1) == 0) {
                     response.status(503).header("retry-after", "0");
                     co_await response.send("busy");
                     co_return;
                 }
                 co_await response.send("ok");
             })
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .post("/echo",
              [](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, body] = co_await request.body().read_all(1u << 20);
                  if (ec) {
                      response.status(400);
                      co_await response.send("bad");
                      co_return;
                  }
                  co_await response.send(std::move(body));
              })
        .get("/stream",
             [](http::Request &, http::Response &response) -> http::Task {
                 co_await response.begin();
                 co_await response.write("a");
                 co_await response.finish("b");
             })
        .get("/redirect",
             [](http::Request &, http::Response &response) -> http::Task {
                 response.status(302).header("location", "/hello");
                 co_await response.send("");
             })
        .get("/cookie/set",
             [](http::Request &, http::Response &response) -> http::Task {
                 response.header("set-cookie", "sid=abc; Path=/");
                 co_await response.send("set");
             })
        .get("/cookie/check", [](http::Request &request, http::Response &response) -> http::Task {
            const auto cookie = request.header("cookie");
            co_await response.send(cookie.has_value() && cookie->find("sid=abc") != std::string_view::npos ? "yes"
                                                                                                           : "no");
        });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        return 1;
    }

    bool plain_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), false, plain_ok));
        ioc.run();
    }
    bool retry_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_retry(ioc, server.port(), retry_ok));
        ioc.run();
    }
    bool stale_ok = false;
    {
        http::ServerConfig stale_config;
        stale_config.h1_limits.idle_timeout = std::chrono::milliseconds{100};
        http::Server stale_server(std::move(stale_config));
        stale_server.router().get(
            "/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); });
        if (auto ec = stale_server.start()) {
            std::fprintf(stderr, "stale server: %s\n", ec.message().c_str());
            return 1;
        }
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_stale_retry(ioc, stale_server.port(), stale_ok));
        ioc.run();
        stale_server.stop();
    }

    bool keep_alive_ok = false;
    {
        const int before = accepted.load();
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_keep_alive(ioc, server.port(), keep_alive_ok));
        ioc.run();
        const int dialed = accepted.load() - before;
        keep_alive_ok = keep_alive_ok && dialed == 1;
        if (!keep_alive_ok) {
            std::fprintf(stderr, "keep-alive dialed %d connections, want 1\n", dialed);
        }
    }
    server.stop();
    if (!plain_ok || !retry_ok || !stale_ok || !keep_alive_ok) {
        std::fprintf(stderr, "plaintext client test FAILED\n");
        return 1;
    }

    http::ServerConfig tls_config;
    tls_config.tls = http::TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
    };
    http::Server tls_server(std::move(tls_config));
    tls_server.router()
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .post("/echo",
              [](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, body] = co_await request.body().read_all(1u << 20);
                  if (ec) {
                      response.status(400);
                      co_await response.send("bad");
                      co_return;
                  }
                  co_await response.send(std::move(body));
              })
        .get("/stream",
             [](http::Request &, http::Response &response) -> http::Task {
                 co_await response.begin();
                 co_await response.write("a");
                 co_await response.finish("b");
             })
        .get("/redirect",
             [](http::Request &, http::Response &response) -> http::Task {
                 response.status(302).header("location", "/hello");
                 co_await response.send("");
             })
        .get("/cookie/set",
             [](http::Request &, http::Response &response) -> http::Task {
                 response.header("set-cookie", "sid=abc; Path=/");
                 co_await response.send("set");
             })
        .get("/cookie/check", [](http::Request &request, http::Response &response) -> http::Task {
            const auto cookie = request.header("cookie");
            co_await response.send(cookie.has_value() && cookie->find("sid=abc") != std::string_view::npos ? "yes"
                                                                                                           : "no");
        });
    if (auto ec = tls_server.start()) {
        std::fprintf(stderr, "tls server: %s\n", ec.message().c_str());
        return 1;
    }
    bool tls_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, tls_server.port(), true, tls_ok));
        ioc.run();
    }
    bool bad_ca_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_bad_ca(ioc, tls_server.port(), bad_ca_ok));
        ioc.run();
    }
    tls_server.stop();
    if (!bad_ca_ok) {
        std::fprintf(stderr, "TLS bad-ca client test FAILED\n");
        return 1;
    }
    if (!tls_ok) {
        std::fprintf(stderr, "TLS client test FAILED\n");
        return 1;
    }

    // h2c prior knowledge.
    http::ServerConfig h2_config;
    h2_config.h2c = true;
    std::atomic<int> h2_accepted{0};
    http::TcpListenerConfig h2_listener;
    h2_listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    h2_listener.plaintext = http::PlaintextProtocols::Both;
    h2_listener.socket_setup = [&h2_accepted](corosio::tcp_socket &) { h2_accepted.fetch_add(1); };
    h2_config.listeners.push_back(std::move(h2_listener));
    http::Server h2_server(std::move(h2_config));
    h2_server.router()
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .post("/echo", [](http::Request &request, http::Response &response) -> http::Task {
            auto [ec, body] = co_await request.body().read_all(1u << 20);
            if (ec) {
                response.status(400);
                co_await response.send("bad");
                co_return;
            }
            co_await response.send(std::move(body));
        });
    if (auto ec = h2_server.start()) {
        std::fprintf(stderr, "h2 server: %s\n", ec.message().c_str());
        return 1;
    }
    bool h2_ok = false;
    int h2_dials = 0;
    {
        const int before = h2_accepted.load();
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_h2_client(ioc, h2_server.port(), false, h2_ok));
        ioc.run();
        h2_dials = h2_accepted.load() - before;
    }
    h2_server.stop();
    if (!h2_ok || h2_dials != 1) {
        std::fprintf(stderr, "h2c client test FAILED (dials=%d, want 1)\n", h2_dials);
        return 1;
    }

    // TLS + ALPN h2.
    http::ServerConfig h2_tls_config;
    h2_tls_config.h2c = true;
    h2_tls_config.tls = http::TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
        .alpn_http2 = true,
    };
    http::Server h2_tls_server(std::move(h2_tls_config));
    h2_tls_server.router()
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .post("/echo", [](http::Request &request, http::Response &response) -> http::Task {
            auto [ec, body] = co_await request.body().read_all(1u << 20);
            if (ec) {
                response.status(400);
                co_await response.send("bad");
                co_return;
            }
            co_await response.send(std::move(body));
        });
    if (auto ec = h2_tls_server.start()) {
        std::fprintf(stderr, "h2 tls server: %s\n", ec.message().c_str());
        return 1;
    }
    bool h2_tls_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_h2_client(ioc, h2_tls_server.port(), true, h2_tls_ok));
        ioc.run();
    }
    h2_tls_server.stop();
    if (!h2_tls_ok) {
        std::fprintf(stderr, "h2 TLS client test FAILED\n");
        return 1;
    }

    std::printf("client tests PASSED\n");
    return 0;
}
