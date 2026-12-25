// Reproductions for the 2026-12-22 review commits (streaming pool, Unix
// sockets, Hijacker, dial_context, OTel/observer). Each case asserts the
// intended behavior and is expected to fail before its fix.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include "review_test_support.h"
#include <simple_http.h>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace http = simple_http;
using namespace std::chrono_literals;

namespace {

#if !defined(_WIN32)
int connect_loopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{5, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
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

// Sends the whole request and reads until the response head is complete (or
// the peer closes). Bounded by the socket receive timeout.
std::string raw_request(std::uint16_t port, std::string_view request) {
    const int fd = connect_loopback(port);
    if (fd < 0) {
        return {};
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t n = ::send(fd, request.data() + offset, request.size() - offset, 0);
        if (n <= 0) {
            break;
        }
        offset += static_cast<std::size_t>(n);
    }
    std::string response;
    char buf[4096];
    while (response.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        response.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return response;
}

std::string lower(std::string_view value) {
    std::string out(value);
    for (auto &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}
#endif

} // namespace

TEST_CASE("client pool: idle connection in send pool does not starve open_stream", "[review2026-12-22][pool]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error send_ec{};
    http::Error stream_ec{};
    bool stream_done = false;
    bool timed_out = false;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.max_connections_per_host = 1;
        http::Client client(ioc, client_config);

        auto [ec, response] = co_await client.get(base + "/x").send();
        send_ec = ec;
        REQUIRE(response.status == 200);

        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        auto [stream_err, stream] = co_await client.open_stream(base + "/x", options);
        stream_ec = stream_err;
        if (!stream_err && stream) {
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                stream_ec = read_ec;
            } else {
                CHECK(body == "ok");
            }
        }
        stream_done = true;
        ioc.stop();
        co_return;
    };
    auto watchdog = [&]() -> http::Task {
        co_await http::corosio::delay(500ms);
        if (!stream_done) {
            timed_out = true;
            ioc.stop();
        }
    };
    http::capy::run_async(ioc.get_executor())(task());
    http::capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    CHECK_FALSE(timed_out);
    CHECK(stream_done);
    CHECK(send_ec == http::Error{});
    CHECK(stream_ec == http::Error{});
    server.stop();
}

TEST_CASE("client pool: per-host idle cap is shared across send and stream pools", "[review2026-12-22][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    int accepted_after_two = 0;
    int accepted_after_concurrent = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.max_connections_per_host = 4;
        client_config.max_idle_connections_per_host = 1;
        http::Client client(ioc, client_config);

        auto [ec1, r1] = co_await client.get(base + "/x").send();
        if (ec1 || r1.status != 200) {
            error = ec1 ? ec1 : make_error_code(std::errc::protocol_error);
        }
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        {
            auto [ec2, stream] = co_await client.open_stream(base + "/x", options);
            if (ec2 || !stream) {
                error = ec2 ? ec2 : make_error_code(std::errc::connection_reset);
            } else {
                (void)co_await stream->finish();
                auto [read_ec, body] = co_await stream->read_all(4096);
                if (read_ec || body != "ok") {
                    error = read_ec ? read_ec : make_error_code(std::errc::protocol_error);
                }
            }
        }
        accepted_after_two = accepted.load();

        http::capy::async_event done;
        int remaining = 2;
        auto finish_one = [&] {
            if (--remaining == 0) {
                done.set();
            }
        };
        auto send_task = [&]() -> http::Task {
            auto [se, sr] = co_await client.get(base + "/x").send();
            if (se || sr.status != 200) {
                error = se ? se : make_error_code(std::errc::protocol_error);
            }
            finish_one();
        };
        auto stream_task = [&]() -> http::Task {
            auto [se, st] = co_await client.open_stream(base + "/x", options);
            if (se || !st) {
                error = se ? se : make_error_code(std::errc::connection_reset);
            } else {
                (void)co_await st->finish();
                auto [re, body] = co_await st->read_all(4096);
                if (re || body != "ok") {
                    error = re ? re : make_error_code(std::errc::protocol_error);
                }
            }
            finish_one();
        };
        http::capy::run_async(ioc.get_executor())(send_task());
        http::capy::run_async(ioc.get_executor())(stream_task());
        co_await done.wait();
        accepted_after_concurrent = accepted.load();
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(accepted_after_two == 2);
    // One idle connection is kept per origin across both pools; the concurrent
    // pair reuses one and dials one fresh.
    CHECK(accepted_after_concurrent == 3);
    server.stop();
}

TEST_CASE("client pool: stale idle streaming connection is not reused for POST", "[review2026-12-22][pool][stream]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.h1_limits.idle_timeout = 50ms;
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    server.router().post("/x", [](http::Request &req, http::Response &res) -> http::Task {
        (void)co_await req.body().read_all();
        co_await res.send("posted");
    });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string post_body;
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        http::StreamOptions get_options;
        get_options.method = http::Method::Get;
        get_options.version = http::HttpVersionPolicy::Http11;
        {
            auto [gec, stream] = co_await client.open_stream(base + "/x", get_options);
            if (gec || !stream) {
                error = gec ? gec : make_error_code(std::errc::connection_reset);
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [rec, body] = co_await stream->read_all(4096);
            if (rec || body != "ok") {
                error = rec ? rec : make_error_code(std::errc::protocol_error);
            }
        }
        co_await http::corosio::delay(250ms); // server idle timeout closes the pooled socket
        http::StreamOptions post_options;
        post_options.method = http::Method::Post;
        post_options.version = http::HttpVersionPolicy::Http11;
        auto [pec, post_stream] = co_await client.open_stream(base + "/x", post_options);
        if (pec || !post_stream) {
            error = pec ? pec : make_error_code(std::errc::connection_reset);
            ioc.stop();
            co_return;
        }
        if (auto wec = co_await post_stream->write("hello"); wec) {
            error = wec;
            ioc.stop();
            co_return;
        }
        if (auto fec = co_await post_stream->finish(); fec) {
            error = fec;
            ioc.stop();
            co_return;
        }
        auto [rec, body] = co_await post_stream->read_all(4096);
        if (rec) {
            error = rec;
        }
        post_body = std::move(body);
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(post_body == "posted");
    server.stop();
}

TEST_CASE("client pool: request_timeout covers waiting for a streaming slot", "[review2026-12-22][pool][stream]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error second_ec{};
    bool second_done = false;
    bool timed_out = false;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.max_connections_per_host = 1;
        http::Client client(ioc, client_config);
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        auto [first_ec, first] = co_await client.open_stream(base + "/x", options);
        if (first_ec || !first) {
            second_ec = first_ec;
            second_done = true;
            ioc.stop();
            co_return;
        }
        http::StreamOptions timed;
        timed.method = http::Method::Get;
        timed.version = http::HttpVersionPolicy::Http11;
        timed.request_timeout = 100ms;
        auto [ec, stream] = co_await client.open_stream(base + "/x", timed);
        second_ec = ec;
        second_done = true;
        ioc.stop();
        co_return;
    };
    auto watchdog = [&]() -> http::Task {
        co_await http::corosio::delay(600ms);
        if (!second_done) {
            timed_out = true;
            ioc.stop();
        }
    };
    http::capy::run_async(ioc.get_executor())(task());
    http::capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();

    CHECK_FALSE(timed_out);
    CHECK(second_done);
    CHECK(second_ec == make_error_code(std::errc::timed_out));
    server.stop();
}

TEST_CASE("client stream: max request_timeout does not overflow into immediate timeout", "[review2026-12-22][stream]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string body;
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_timeout = std::chrono::milliseconds::max();
        auto [ec, stream] = co_await client.open_stream(base + "/x", options);
        if (ec || !stream) {
            error = ec ? ec : make_error_code(std::errc::connection_reset);
            ioc.stop();
            co_return;
        }
        (void)co_await stream->finish();
        auto [rec, data] = co_await stream->read_all(4096);
        error = rec;
        body = std::move(data);
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(body == "ok");
    server.stop();
}

TEST_CASE("client dial_context: nullptr through a proxy maps to connection_reset", "[review2026-12-22][client][dial]") {
    http::corosio::io_context ioc(1);
    http::Error error{};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.proxy.kind = http::ProxyKind::Http;
        client_config.proxy.host = "127.0.0.1";
        client_config.proxy.port = 1;
        client_config.dial_context = [](std::string_view,
                                        std::string_view) -> http::capy::task<http::Result<http::ClientByteStream>> {
            co_return http::Result<http::ClientByteStream>{http::Error{}, http::ClientByteStream{}};
        };
        http::Client client(ioc, client_config);
        auto [ec, response] = co_await client.get("http://example.com/").send();
        (void)response;
        error = ec;
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == make_error_code(std::errc::connection_reset));
}

TEST_CASE("server observer: h1 one-shot response still drains chunked body before the head",
          "[review2026-12-22][observer][h1]") {
#if !defined(_WIN32)
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.h1_limits.drain_limit_bytes = 1024;
    config.listeners.push_back(std::move(listener));
    config.observer = std::make_shared<http::ServerObserver>();
    http::Server server{std::move(config)};
    server.router().post("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());

    std::string body = std::string(2048, 'a');
    std::string request = "POST /x HTTP/1.1\r\nhost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n" + [&] {
        std::string s = "800\r\n";
        s += body;
        s += "\r\n0\r\n\r\n";
        return s;
    }();
    const std::string response = lower(raw_request(server.port(), request));
    CHECK(response.starts_with("http/1.1 200"));
    CHECK(response.find("\r\nconnection: close\r\n") != std::string::npos);
    server.stop();
#endif
}

TEST_CASE("server observer: path string_views stay valid after a handler rewrites the path",
          "[review2026-12-22][observer][router]") {
    struct RecordingObserver final : http::ServerObserver {
        std::string start_path;
        std::string finish_path;
        bool on_server_start(http::ServerExchangeInfo &info) override {
            start_path = std::string(info.path);
            return true;
        }
        void on_server_finish(const http::ServerExchangeInfo &info, const http::ServerExchangeResult &) override {
            finish_path = std::string(info.path);
        }
    };
    auto observer = std::make_shared<RecordingObserver>();
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    config.observer = observer;
    http::Server server{std::move(config)};
    const std::string long_path = "/" + std::string(200, 'a');
    server.router().get(long_path, [](http::Request &req, http::Response &res) -> http::Task {
        req.set_normalized_path("/" + std::string(200, 'b'));
        co_await res.send("ok");
    });
    REQUIRE(!server.start());

    const std::string response =
        raw_request(server.port(), "GET " + long_path + " HTTP/1.1\r\nhost: 127.0.0.1\r\nconnection: close\r\n\r\n");
    CHECK(response.starts_with("HTTP/1.1 200"));
    server.stop(); // join workers before reading observer state
    CHECK(observer->start_path == long_path);
    CHECK(observer->finish_path == long_path);
}

TEST_CASE("server observer: OPTIONS * is still observed", "[review2026-12-22][observer][router]") {
    struct CountObserver final : http::ServerObserver {
        std::atomic<int> starts{0};
        std::atomic<int> finishes{0};
        bool on_server_start(http::ServerExchangeInfo &) override {
            starts.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        void on_server_finish(const http::ServerExchangeInfo &, const http::ServerExchangeResult &) override {
            finishes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    auto observer = std::make_shared<CountObserver>();
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    config.observer = observer;
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());

    const std::string response =
        raw_request(server.port(), "OPTIONS * HTTP/1.1\r\nhost: 127.0.0.1\r\nconnection: close\r\n\r\n");
    CHECK(response.starts_with("HTTP/1.1 200"));
    server.stop(); // join workers before reading observer state
    CHECK(observer->starts.load(std::memory_order_relaxed) == 1);
    CHECK(observer->finishes.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("server observer: peer_port is populated from the peer address", "[review2026-12-22][observer]") {
    struct PeerObserver final : http::ServerObserver {
        std::uint16_t peer_port = 0;
        bool on_server_start(http::ServerExchangeInfo &info) override {
            peer_port = info.peer_port;
            return true;
        }
    };
    auto observer = std::make_shared<PeerObserver>();
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    config.observer = observer;
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());

    const std::string response =
        raw_request(server.port(), "GET /x HTTP/1.1\r\nhost: 127.0.0.1\r\nconnection: close\r\n\r\n");
    CHECK(response.starts_with("HTTP/1.1 200"));
    CHECK(observer->peer_port != 0);
    server.stop();
}

namespace {

struct RecordingClientObserver final : http::ClientObserver {
    int wrote_request = 0;
    int put_idle_conn = 0;
    int got_conn = 0;
    int got_conn_reused = 0;
    bool finished = false;
    http::Error finish_error{};
    bool finish_cancelled = false;
    http::Version finish_version = http::Version::Http11;
    bool finish_reused = false;

    void on_got_conn(const http::ClientExchangeInfo &info, bool reused) override {
        (void)info;
        ++got_conn;
        if (reused) {
            ++got_conn_reused;
        }
    }
    void on_put_idle_conn(const http::ClientExchangeInfo &, http::Error) override { ++put_idle_conn; }
    void on_wrote_request(const http::ClientExchangeInfo &, http::Error) override { ++wrote_request; }
    void on_exchange_finish(const http::ClientExchangeInfo &info, const http::ClientExchangeResult &result) override {
        finished = true;
        finish_error = result.error;
        finish_cancelled = result.cancelled;
        finish_version = result.version;
        finish_reused = info.reused_connection;
    }
};

} // namespace

TEST_CASE("client stream h2: wrote_request is reported once per exchange", "[review2026-12-22][observer][h2]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    config.h2_only = true;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.plaintext = http::PlaintextProtocols::Http2;
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    auto observer = std::make_shared<RecordingClientObserver>();
    http::Error error{};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.enable_http2 = true;
        client_config.observer = observer;
        http::Client client(ioc, client_config);
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        auto [ec, stream] = co_await client.open_stream(base + "/x", options);
        if (ec || !stream) {
            error = ec ? ec : make_error_code(std::errc::connection_reset);
            ioc.stop();
            co_return;
        }
        (void)co_await stream->finish();
        auto [read_ec, body] = co_await stream->read_all(4096);
        error = read_ec;
        if (!read_ec && body != "ok") {
            error = make_error_code(std::errc::protocol_error);
        }
        stream.reset();
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(observer->finished);
    CHECK(observer->wrote_request == 1);
    server.stop();
}

TEST_CASE("client observation: request_timeout finishes the exchange with timed_out",
          "[review2026-12-22][observer][timeout]") {
    http::ServerConfig config;
    config.shutdown_grace = 100ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/slow", [](http::Request &, http::Response &res) -> http::Task {
        co_await http::corosio::delay(300ms);
        co_await res.send("slow");
    });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    auto observer = std::make_shared<RecordingClientObserver>();
    http::Error error{};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.observer = observer;
        client_config.request_timeout = 50ms;
        http::Client client(ioc, client_config);
        auto [ec, response] = co_await client.get(base + "/slow").send();
        (void)response;
        error = ec;
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::capy::cond::timeout);
    REQUIRE(observer->finished);
    CHECK(observer->finish_error == make_error_code(std::errc::timed_out));
    server.stop();
}

TEST_CASE("server observation: finishes before the post-handler body drain", "[review2026-12-22][observer][h1]") {
#if !defined(_WIN32)
    struct FinishObserver final : http::ServerObserver {
        std::atomic<bool> finished{false};
        std::atomic<int> on_finish{0};
        void on_server_finish(const http::ServerExchangeInfo &, const http::ServerExchangeResult &) override {
            finished.store(true);
            ++on_finish;
        }
    };
    auto observer = std::make_shared<FinishObserver>();
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    config.observer = observer;
    http::Server server{std::move(config)};
    server.router().post("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());

    const int fd = connect_loopback(server.port());
    REQUIRE(fd >= 0);
    const std::string head =
        "POST /x HTTP/1.1\r\nhost: 127.0.0.1\r\ncontent-length: 100000\r\nconnection: close\r\n\r\nabc";
    std::size_t off = 0;
    while (off < head.size()) {
        const ssize_t n = ::send(fd, head.data() + off, head.size() - off, 0);
        REQUIRE(n > 0);
        off += static_cast<std::size_t>(n);
    }
    std::array<char, 512> buf{};
    const ssize_t got = ::recv(fd, buf.data(), buf.size(), 0);
    REQUIRE(got > 0);
    std::this_thread::sleep_for(150ms);
    const bool finished_early = observer->finished.load();
    ::close(fd);

    CHECK(finished_early);
    server.stop();
#endif
}

TEST_CASE("client observation: H2 reuse is reported and TLS failure emits no got_conn",
          "[review2026-12-22][observer]") {
    SECTION("h2 reused flag") {
        http::ServerConfig config;
        config.shutdown_grace = 200ms;
        config.h2_only = true;
        http::TcpListenerConfig listener;
        listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
        listener.plaintext = http::PlaintextProtocols::Http2;
        config.listeners.push_back(std::move(listener));
        http::Server server{std::move(config)};
        server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
        REQUIRE(!server.start());
        const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

        http::corosio::io_context ioc(1);
        auto observer = std::make_shared<RecordingClientObserver>();
        http::Error error{};
        bool first_reused = true;
        bool second_reused = false;
        auto task = [&]() -> http::Task {
            http::ClientConfig client_config;
            client_config.enable_http2 = true;
            client_config.observer = observer;
            http::Client client(ioc, client_config);
            auto [ec1, r1] = co_await client.get(base + "/x").version(http::HttpVersionPolicy::Http2).send();
            first_reused = observer->finish_reused;
            observer->finished = false;
            observer->finish_reused = false;
            auto [ec2, r2] = co_await client.get(base + "/x").version(http::HttpVersionPolicy::Http2).send();
            second_reused = observer->finish_reused;
            error = ec1 ? ec1 : ec2;
            (void)r1;
            (void)r2;
            ioc.stop();
            co_return;
        };
        http::capy::run_async(ioc.get_executor())(task());
        ioc.run();
        CHECK(error == http::Error{});
        CHECK_FALSE(first_reused);
        CHECK(second_reused);
        server.stop();
    }
    SECTION("wss got_conn waits for TLS") {
        http::ServerConfig config;
        config.shutdown_grace = 200ms;
        http::TcpListenerConfig listener;
        listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
        http::TlsConfig tls;
        tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
        tls.private_key_file = "test/tls_certificates/server_key.pem";
        listener.tls = std::move(tls);
        config.listeners.push_back(std::move(listener));
        http::Server server{std::move(config)};
        server.router().get("/ws", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
        REQUIRE(!server.start());
        const std::string url = "wss://127.0.0.1:" + std::to_string(server.port()) + "/ws";

        http::corosio::io_context ioc(1);
        auto observer = std::make_shared<RecordingClientObserver>();
        http::Error error{};
        int got_conn = 0;
        auto task = [&]() -> http::Task {
            http::ClientConfig client_config;
            client_config.observer = observer;
            client_config.verify_peer = true;
            http::Client client(ioc, client_config);
            auto [ec, ws] = co_await client.open_websocket(url);
            (void)ws;
            error = ec;
            got_conn = observer->got_conn;
            ioc.stop();
            co_return;
        };
        http::capy::run_async(ioc.get_executor())(task());
        ioc.run();
        CHECK(error != http::Error{});
        CHECK(got_conn == 0);
        server.stop();
    }
}

TEST_CASE("client observation: pooled send reports put_idle_conn and reused_connection",
          "[review2026-12-22][observer][pool]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    auto observer = std::make_shared<RecordingClientObserver>();
    http::Error error{};
    bool second_reused = false;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.observer = observer;
        http::Client client(ioc, client_config);
        auto [ec1, r1] = co_await client.get(base + "/x").send();
        (void)r1;
        observer->finished = false;
        observer->finish_reused = false;
        auto [ec2, r2] = co_await client.get(base + "/x").send();
        second_reused = observer->finish_reused;
        (void)r2;
        error = ec1 ? ec1 : ec2;
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();
    CHECK(error == http::Error{});
    CHECK(observer->put_idle_conn >= 2);
    CHECK(second_reused);
    server.stop();
}

TEST_CASE("client stream observation: read_all limit failure finishes with message_size",
          "[review2026-12-22][observer][stream]") {
    http::ServerConfig config;
    config.shutdown_grace = 200ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    auto observer = std::make_shared<RecordingClientObserver>();
    http::Error error{};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.observer = observer;
        http::Client client(ioc, client_config);
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        auto [ec, stream] = co_await client.open_stream(base + "/x", options);
        if (ec || !stream) {
            error = ec;
            ioc.stop();
            co_return;
        }
        (void)co_await stream->finish();
        auto [read_ec, body] = co_await stream->read_all(2);
        (void)body;
        error = read_ec;
        stream.reset();
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();
    CHECK(error == make_error_code(std::errc::message_size));
    REQUIRE(observer->finished);
    CHECK(observer->finish_error == make_error_code(std::errc::message_size));
    server.stop();
}

TEST_CASE("client observation: requested H2 version is visible when dialing fails", "[review2026-12-22][observer]") {
    http::ServerConfig config;
    config.shutdown_grace = 100ms;
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    server.stop();

    http::corosio::io_context ioc(1);
    auto observer = std::make_shared<RecordingClientObserver>();
    http::Error error{};
    http::Version version = http::Version::Http11;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.observer = observer;
        client_config.default_version = http::HttpVersionPolicy::Http2;
        http::Client client(ioc, client_config);
        auto [ec, response] = co_await client.get(base + "/x").send();
        (void)response;
        error = ec;
        if (observer->finished) {
            version = observer->finish_version;
        }
        ioc.stop();
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();
    CHECK(error != http::Error{});
    REQUIRE(observer->finished);
    CHECK(version == http::Version::Http2);
}

TEST_CASE("hijack tunnel: close clears pending bytes and rejects further IO", "[review2026-12-22][hijack]") {
    simple_http::review_test::ScriptedStream stream;
    simple_http::h1::H1TunnelStream<simple_http::review_test::ScriptedStream> tunnel(stream, "TAIL",
                                                                                     std::chrono::milliseconds{0});
    tunnel.close();
    REQUIRE(stream.cancel_requested->load());
    std::array<char, 8> buf{};
    auto task = [&]() -> http::Task {
        auto [rec, n] = co_await tunnel.read_some(http::capy::mutable_buffer(buf.data(), buf.size()));
        CHECK(static_cast<bool>(rec));
        CHECK(n == 0);
        auto [wec, wn] = co_await tunnel.write_some(http::capy::const_buffer("x", 1));
        CHECK(static_cast<bool>(wec));
        CHECK(wn == 0);
        co_return;
    };
    http::corosio::io_context ioc(1);
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();
}

TEST_CASE("hijack tunnel: pending bytes are delivered before an expired read deadline", "[review2026-12-22][hijack]") {
    simple_http::review_test::ScriptedStream stream;
    simple_http::h1::H1TunnelStream<simple_http::review_test::ScriptedStream> tunnel(stream, "HEAD",
                                                                                     std::chrono::milliseconds{0});
    REQUIRE(!tunnel.set_read_deadline(std::chrono::steady_clock::now() - std::chrono::seconds{1}));
    std::array<char, 8> buf{};
    std::size_t got = 0;
    auto task = [&]() -> http::Task {
        auto [ec, n] = co_await tunnel.read_some(http::capy::mutable_buffer(buf.data(), buf.size()));
        CHECK_FALSE(static_cast<bool>(ec));
        got = n;
        co_return;
    };
    http::corosio::io_context ioc(1);
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();
    CHECK(got == 4);
    CHECK(std::string_view(buf.data(), got) == "HEAD");
}

namespace {

struct HangingTlsStream {
    void cancel() noexcept {}

    boost::capy::task<boost::capy::results<std::size_t>> read_some(boost::capy::mutable_buffer) {
        co_return boost::capy::results<std::size_t>{make_error_code(std::errc::operation_not_supported), 0};
    }
    boost::capy::task<boost::capy::results<std::size_t>> write_some(boost::capy::const_buffer) {
        co_return boost::capy::results<std::size_t>{make_error_code(std::errc::operation_not_supported), 0};
    }
    boost::capy::task<boost::capy::results<>> shutdown() {
        auto [ec] = co_await http::corosio::delay(std::chrono::seconds{5});
        co_return boost::capy::results<>{ec};
    }
};

} // namespace

TEST_CASE("hijack tunnel: TLS shutdown is bounded when the peer never answers close_notify",
          "[review2026-12-22][hijack]") {
    HangingTlsStream stream;
    simple_http::h1::H1TunnelStream<HangingTlsStream> tunnel(stream, {}, std::chrono::milliseconds{0});
    http::Error shutdown_ec{};
    bool done = false;
    http::corosio::io_context ioc(1);
    auto task = [&]() -> http::Task {
        shutdown_ec = co_await tunnel.shutdown(true, true);
        done = true;
        ioc.stop();
        co_return;
    };
    auto watchdog = [&]() -> http::Task {
        co_await http::corosio::delay(1s);
        if (!done) {
            ioc.stop();
        }
        co_return;
    };
    http::capy::run_async(ioc.get_executor())(task());
    http::capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    CHECK(done);
    CHECK(shutdown_ec == make_error_code(std::errc::timed_out));
}

TEST_CASE("client byte stream keeps the concrete tcp_socket alternative and cancel", "[review2026-12-22][tls]") {
    http::corosio::io_context ioc(1);
    http::ClientByteStream stream{http::corosio::tcp_socket(ioc)};
    REQUIRE(stream.socket() != nullptr);
    static_assert(boost::capy::Stream<http::ClientByteStream>);
    static_assert(std::is_move_constructible_v<http::ClientByteStream>);
    static_assert(!std::is_copy_constructible_v<http::ClientByteStream>);
    auto erased = std::move(stream).into_any();
    REQUIRE(erased.has_value());
}
