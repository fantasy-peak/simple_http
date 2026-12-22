// Unix-domain socket server/client e2e. Listener support is opt-in via
// simple_http/unix_listener.h; the client dials through dial_context.

#include <simple_http/client.h>
#include <simple_http/hijack.h>
#include <simple_http/server.h>
#include <simple_http/unix_listener.h>
#include <simple_http/websocket_upgrade.h>

#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_socket.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

std::string thread_text() {
    std::ostringstream out;
    out << std::this_thread::get_id();
    return out.str();
}

std::string unique_suffix() {
    return std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
}

struct DialProbe {
    std::string network;
    std::string address;
    int calls = 0;
};

http::DialContext unix_dial(corosio::io_context &ioc, std::string path, DialProbe *probe = nullptr) {
    return [&ioc, path = std::move(path), probe](
               std::string_view network,
               std::string_view address) -> http::capy::task<http::Result<std::unique_ptr<http::capy::any_stream>>> {
        if (probe != nullptr) {
            probe->network.assign(network);
            probe->address.assign(address);
            ++probe->calls;
        }
        std::string endpoint_path = path;
#if defined(__linux__)
        // Go net.UnixAddr convention: '@' selects the abstract namespace.
        if (!endpoint_path.empty() && endpoint_path.front() == '@') {
            endpoint_path.front() = '\0';
        }
#endif
        auto [ep_ec, endpoint] = corosio::make_local_endpoint(endpoint_path);
        if (ep_ec) {
            co_return http::Result<std::unique_ptr<http::capy::any_stream>>{ep_ec, nullptr};
        }
        corosio::local_stream_socket socket(ioc);
        auto [connect_ec] = co_await socket.connect(endpoint);
        if (connect_ec) {
            co_return http::Result<std::unique_ptr<http::capy::any_stream>>{connect_ec, nullptr};
        }
        co_return http::Result<std::unique_ptr<http::capy::any_stream>>{
            http::Error{}, std::make_unique<http::capy::any_stream>(std::move(socket))};
    };
}

bool make_stale_socket(const std::string &path) {
#if defined(_WIN32)
    (void)path;
    return false;
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const bool ok = ::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0;
    ::close(fd);
    return ok;
#endif
}

void install_routes(http::Server &server) {
    server.route(http::Method::Get, "/ping", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/plain");
        co_await res.send("pong");
    });
    server.route(http::Method::Get, "/thread", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/plain");
        co_await res.send(thread_text());
    });
    server.route(http::Method::Get, "/peer", [](http::Request &req, http::Response &res) -> http::Task {
        res.content_type("text/plain");
        co_await res.send(std::string{req.peer_address()});
    });
    server.route(http::Method::Post, "/echo", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(0);
        if (ec) {
            res.status(400);
            co_await res.send("bad");
            co_return;
        }
        co_await res.send(body);
    });
    server.route(http::Method::Post, "/upload", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(0);
        if (ec) {
            res.status(400);
            co_await res.send("bad");
            co_return;
        }
        res.content_type("text/plain");
        co_await res.send(std::to_string(body.size()));
    });
    server.route(http::Method::Get, "/events", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        co_await res.begin();
        co_await res.write("data: one\n\n");
        co_await res.finish();
    });
    server.route({http::Method::Get, http::Method::Connect}, "/ws",
                 [](http::Request &req, http::Response &res) -> http::Task {
                     if (!req.is_websocket()) {
                         res.status(426);
                         co_await res.send("expected websocket");
                         co_return;
                     }
                     auto [ec, ws] = co_await http::WebSocketUpgrade::accept(req, res);
                     if (ec || !ws) {
                         co_return;
                     }
                     for (;;) {
                         auto [read_ec, msg] = co_await ws->read();
                         if (read_ec || !msg) {
                             co_return;
                         }
                         if (co_await ws->write_text(msg->data)) {
                             co_return;
                         }
                     }
                 });
}

http::capy::task<> run_client(corosio::io_context &ioc, const std::string &sock_path, bool &ok) {
    http::ClientConfig config;
    DialProbe probe;
    config.dial_context = unix_dial(ioc, sock_path, &probe);
    {
        http::Client client{ioc, config};
        auto [ec, response] = co_await client.get("http://localhost/ping").send();
        if (ec || response.status != 200 || response.body != "pong") {
            std::fprintf(stderr, "h1 GET /ping: %s status=%d body=[%s]\n", ec.message().c_str(), response.status,
                         response.body.c_str());
            ok = false;
        }
        auto [pe, peer] = co_await client.get("http://localhost/peer").send();
        if (pe || peer.body.empty()) {
            std::fprintf(stderr, "h1 GET /peer: %s body=[%s]\n", pe.message().c_str(), peer.body.c_str());
            ok = false;
        }
        auto [echo_ec, echoed] = co_await client.post("http://localhost/echo").body("hello-unix").send();
        if (echo_ec || echoed.status != 200 || echoed.body != "hello-unix") {
            std::fprintf(stderr, "h1 POST /echo: %s status=%d body=[%s]\n", echo_ec.message().c_str(), echoed.status,
                         echoed.body.c_str());
            ok = false;
        }
        {
            auto [up_ec, up_response] =
                co_await client.get("http://localhost/ping").version(http::HttpVersionPolicy::Http2Upgrade).send();
            if (up_ec || up_response.status != 200 || up_response.body != "pong" ||
                up_response.version != http::Version::Http2) {
                std::fprintf(stderr, "h2c upgrade: %s status=%d version=%d body=[%s]\n", up_ec.message().c_str(),
                             up_response.status, static_cast<int>(up_response.version), up_response.body.c_str());
                ok = false;
            }
        }
        auto [stream_ec, up] =
            co_await client.open_stream("http://localhost/upload", http::StreamOptions{.method = http::Method::Post});
        if (stream_ec || !up) {
            std::fprintf(stderr, "h1 open_stream: %s\n", stream_ec.message().c_str());
            ok = false;
        } else {
            if ((co_await up->write("abc")).operator bool() || (co_await up->write("def")).operator bool() ||
                (co_await up->finish()).operator bool()) {
                ok = false;
            }
            auto [body_ec, body] = co_await up->read_all(4096);
            if (body_ec || body != "6" || up->status() != 200) {
                std::fprintf(stderr, "h1 stream upload: %s body=[%s] status=%d\n", body_ec.message().c_str(),
                             body.c_str(), up->status());
                ok = false;
            }
        }
        {
            http::StreamOptions h2_options;
            h2_options.method = http::Method::Post;
            h2_options.version = http::HttpVersionPolicy::Http2;
            auto [h2_ec, h2_up] = co_await client.open_stream("http://localhost/upload", h2_options);
            if (h2_ec || !h2_up) {
                std::fprintf(stderr, "h2 open_stream: %s\n", h2_ec.message().c_str());
                ok = false;
            } else {
                if ((co_await h2_up->write("abcd")).operator bool() || (co_await h2_up->finish()).operator bool()) {
                    ok = false;
                }
                auto [h2_body_ec, h2_body] = co_await h2_up->read_all(4096);
                if (h2_body_ec || h2_body != "4" || h2_up->status() != 200) {
                    std::fprintf(stderr, "h2 stream upload: %s body=[%s] status=%d\n", h2_body_ec.message().c_str(),
                                 h2_body.c_str(), h2_up->status());
                    ok = false;
                }
            }
        }
        {
            auto [sse_ec, events] = co_await client.open_sse("http://localhost/events");
            if (sse_ec || !events) {
                std::fprintf(stderr, "h1 open_sse: %s\n", sse_ec.message().c_str());
                ok = false;
            } else {
                auto [event_ec, event] = co_await events->read();
                auto [end_ec, end] = co_await events->read();
                if (event_ec || !event.has_value() || event->data != "one" || end_ec || end.has_value()) {
                    std::fprintf(stderr, "h1 sse: %s data=[%s] end=%s\n", event_ec.message().c_str(),
                                 event ? event->data.c_str() : "<none>", end_ec.message().c_str());
                    ok = false;
                }
            }
        }
        {
            auto [ws_ec, ws] = co_await client.open_websocket("ws://localhost/ws");
            if (ws_ec || !ws) {
                std::fprintf(stderr, "ws open: %s\n", ws_ec.message().c_str());
                ok = false;
            } else {
                const auto write_ec = co_await ws->write_text("hi-unix");
                auto [read_ec, msg] = co_await ws->read();
                if (write_ec || read_ec || !msg.has_value() || msg->data != "hi-unix") {
                    std::fprintf(stderr, "ws echo: write=%s read=%s data=[%s]\n", write_ec.message().c_str(),
                                 read_ec.message().c_str(), msg ? msg->data.c_str() : "<none>");
                    ok = false;
                }
                (void)co_await ws->close(1000);
            }
        }
    }

    {
        http::ClientConfig h2_config;
        h2_config.dial_context = unix_dial(ioc, sock_path);
        h2_config.default_version = http::HttpVersionPolicy::Http2;
        http::Client h2_client{ioc, h2_config};
        auto [h2_ec, h2_response] = co_await h2_client.get("http://localhost/ping").send();
        if (h2_ec || h2_response.status != 200 || h2_response.body != "pong" ||
            h2_response.version != http::Version::Http2) {
            std::fprintf(stderr, "h2 GET /ping: %s version=%d status=%d body=[%s]\n", h2_ec.message().c_str(),
                         static_cast<int>(h2_response.version), h2_response.status, h2_response.body.c_str());
            ok = false;
        }
    }

    {
        // keep_alive=false exercises the dedicated-connection branches.
        http::ClientConfig one_shot;
        one_shot.dial_context = unix_dial(ioc, sock_path);
        one_shot.keep_alive = false;
        http::Client client{ioc, one_shot};
        {
            auto [stream_ec, up] = co_await client.open_stream("http://localhost/upload",
                                                               http::StreamOptions{.method = http::Method::Post});
            if (stream_ec || !up) {
                std::fprintf(stderr, "dedicated open_stream: %s\n", stream_ec.message().c_str());
                ok = false;
            } else {
                if ((co_await up->write("xyz")).operator bool() || (co_await up->finish()).operator bool()) {
                    ok = false;
                }
                auto [body_ec, body] = co_await up->read_all(4096);
                if (body_ec || body != "3") {
                    std::fprintf(stderr, "dedicated stream upload: %s body=[%s]\n", body_ec.message().c_str(),
                                 body.c_str());
                    ok = false;
                }
            }
        }
        {
            auto [sse_ec, events] = co_await client.open_sse("http://localhost/events");
            if (sse_ec || !events) {
                std::fprintf(stderr, "dedicated open_sse: %s\n", sse_ec.message().c_str());
                ok = false;
            } else {
                auto [event_ec, event] = co_await events->read();
                if (event_ec || !event.has_value() || event->data != "one") {
                    ok = false;
                }
            }
        }
        auto [t1_ec, t1] = co_await client.get("http://localhost/thread").send();
        auto [t2_ec, t2] = co_await client.get("http://localhost/thread").send();
        if (t1_ec || t2_ec || t1.body.empty() || t2.body.empty() || t1.body == t2.body) {
            std::fprintf(stderr, "worker dispatch: %s/%s t1=[%s] t2=[%s]\n", t1_ec.message().c_str(),
                         t2_ec.message().c_str(), t1.body.c_str(), t2.body.c_str());
            ok = false;
        }
    }
    {
        http::ClientConfig failing;
        failing.dial_context =
            [](std::string_view,
               std::string_view) -> http::capy::task<http::Result<std::unique_ptr<http::capy::any_stream>>> {
            co_return http::Result<std::unique_ptr<http::capy::any_stream>>{
                make_error_code(std::errc::connection_refused), nullptr};
        };
        http::Client client{ioc, failing};
        auto [ec, response] = co_await client.get("http://localhost/ping").send();
        if (ec != std::errc::connection_refused || response.status != 0) {
            std::fprintf(stderr, "dial hook error propagation: %s status=%d\n", ec.message().c_str(), response.status);
            ok = false;
        }
    }
    if (probe.calls == 0 || probe.network != "tcp" || probe.address != "localhost:80") {
        std::fprintf(stderr, "dial hook probe: calls=%d network=[%s] address=[%s]\n", probe.calls,
                     probe.network.c_str(), probe.address.c_str());
        ok = false;
    }
    ioc.stop();
    co_return;
}

} // namespace

int main() {
    const std::string suffix = unique_suffix();
    const auto root = std::filesystem::temp_directory_path() / ("simple_http_unix_" + suffix);
    std::error_code dir_ec;
    std::filesystem::remove_all(root, dir_ec);
    std::filesystem::create_directories(root, dir_ec);
    const std::string sock_path = (root / "http.sock").string();

    bool ok = true;
    std::atomic<int> setups{0};

    http::ServerConfig config;
    config.worker_threads = 2;
    http::UnixListenerConfig listener;
    listener.name = "unix";
    listener.path = sock_path;
    listener.plaintext = http::PlaintextProtocols::Both;
    listener.unlink_existing = true;
    listener.listener_setup = [](corosio::local_stream_acceptor &) {};
    listener.socket_setup = [&setups](corosio::local_stream_socket &) { ++setups; };

    http::Server server{config};
    server.listen(listener);
    install_routes(server);

    if (auto ec = server.start()) {
        std::fprintf(stderr, "unix server start: %s\n", ec.message().c_str());
        return 1;
    }
    if (!std::filesystem::exists(sock_path)) {
        std::fprintf(stderr, "socket path not created: %s\n", sock_path.c_str());
        ok = false;
    }
    {
        corosio::io_context ioc{1};
        http::capy::run_async(ioc.get_executor())(run_client(ioc, sock_path, ok));
        ioc.run();
    }
    if (setups.load() < 2) {
        std::fprintf(stderr, "socket_setup calls=%d, want >= 2\n", setups.load());
        ok = false;
    }
    server.stop();
    if (std::filesystem::exists(sock_path)) {
        std::fprintf(stderr, "socket path not unlinked on stop: %s\n", sock_path.c_str());
        ok = false;
    }
    if (server.active_connections() != 0) {
        std::fprintf(stderr, "active connections after stop: %zu\n", server.active_connections());
        ok = false;
    }

    // TLS over the Unix socket works too (listener TlsConfig + https URL).
    {
        const std::string tls_path = (root / "tls.sock").string();
        http::ServerConfig tls_cfg;
        http::UnixListenerConfig tls_listener;
        tls_listener.path = tls_path;
        tls_listener.tls = http::TlsConfig{
            .certificate_chain_file = "test/tls_certificates/server_cert.pem",
            .private_key_file = "test/tls_certificates/server_key.pem",
        };
        http::Server tls_server{tls_cfg};
        tls_server.listen(tls_listener);
        tls_server.route(http::Method::Get, "/ping",
                         [](http::Request &, http::Response &res) -> http::Task { co_await res.send("pong"); });
        tls_server.route(http::Method::Get, "/hijack", [](http::Request &req, http::Response &res) -> http::Task {
            auto [ec, raw] = co_await http::hijack(req, res);
            if (ec || !raw) {
                res.status(500);
                co_await res.send("hijack unavailable");
                co_return;
            }
            const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 10\r\nconnection: close\r\n\r\nhijack-tls";
            std::size_t offset = 0;
            while (offset < reply.size()) {
                auto [write_ec, n] =
                    co_await raw->write_some(http::capy::const_buffer(reply.data() + offset, reply.size() - offset));
                if (write_ec || n == 0) {
                    break;
                }
                offset += n;
            }
        });
        if (auto ec = tls_server.start()) {
            std::fprintf(stderr, "tls unix server start: %s\n", ec.message().c_str());
            ok = false;
        } else {
            bool tls_ok = false;
            {
                corosio::io_context ioc{1};
                http::ClientConfig client_cfg;
                client_cfg.dial_context = unix_dial(ioc, tls_path);
                client_cfg.verify_peer = false;
                http::Client client{ioc, client_cfg};
                http::capy::run_async(ioc.get_executor())([&]() -> http::capy::task<> {
                    auto [ec, response] = co_await client.get("https://localhost/ping").send();
                    tls_ok = !ec && response.status == 200 && response.body == "pong";
                    if (!tls_ok) {
                        std::fprintf(stderr, "tls unix GET: %s status=%d body=[%s]\n", ec.message().c_str(),
                                     response.status, response.body.c_str());
                    }
                    auto [hijack_ec, hijacked] = co_await client.get("https://localhost/hijack").send();
                    if (!tls_ok || hijack_ec || hijacked.status != 200 || hijacked.body != "hijack-tls") {
                        std::fprintf(stderr, "tls unix hijack: %s status=%d body=[%s]\n", hijack_ec.message().c_str(),
                                     hijacked.status, hijacked.body.c_str());
                        tls_ok = false;
                    }
                    ioc.stop();
                    co_return;
                }());
                ioc.run();
            }
            if (!tls_ok) {
                ok = false;
            }
            tls_server.stop();
        }
    }

#if !defined(_WIN32)
    // Stale path: bind fails unless unlink_existing is set, then the stale file
    // is replaced and the new listener still works and cleans up on stop.
    {
        const std::string stale_path = (root / "stale.sock").string();
        if (!make_stale_socket(stale_path)) {
            std::fprintf(stderr, "could not create stale unix socket\n");
            ok = false;
        } else {
            http::ServerConfig no_unlink_cfg;
            http::UnixListenerConfig no_unlink;
            no_unlink.path = stale_path;
            no_unlink.unlink_existing = false;
            http::Server no_unlink_server{no_unlink_cfg};
            no_unlink_server.listen(no_unlink);
            if (auto ec = no_unlink_server.start(); !ec) {
                std::fprintf(stderr, "bind over stale path unexpectedly succeeded\n");
                no_unlink_server.stop();
                ok = false;
            }

            http::Server stale_server{};
            http::UnixListenerConfig stale;
            stale.unlink_existing = true;
            stale_server.listen_unix(stale_path, stale);
            stale_server.route(http::Method::Get, "/ping",
                               [](http::Request &, http::Response &res) -> http::Task { co_await res.send("pong"); });
            if (auto ec = stale_server.start()) {
                std::fprintf(stderr, "stale unlink start: %s\n", ec.message().c_str());
                ok = false;
            } else {
                bool stale_ok = true;
                {
                    corosio::io_context ioc{1};
                    http::ClientConfig client_cfg;
                    client_cfg.dial_context = unix_dial(ioc, stale_path);
                    http::Client client{ioc, client_cfg};
                    http::capy::run_async(ioc.get_executor())([&]() -> http::capy::task<> {
                        auto [ec, response] = co_await client.get("http://localhost/ping").send();
                        stale_ok = !ec && response.status == 200 && response.body == "pong";
                        ioc.stop();
                        co_return;
                    }());
                    ioc.run();
                }
                if (!stale_ok) {
                    std::fprintf(stderr, "stale unlink request failed\n");
                    ok = false;
                }
                stale_server.stop();
                if (std::filesystem::exists(stale_path)) {
                    std::fprintf(stderr, "stale socket path not unlinked on stop\n");
                    ok = false;
                }
            }
        }
    }

#if defined(__linux__)
    // Linux abstract namespace socket: no filesystem entry to unlink and the
    // peer string is the "@" placeholder.
    {
        // Go net.UnixAddr convention: a leading '@' selects the abstract
        // namespace on Linux.
        const std::string abstract_path = "@simple_http_unix_test_" + suffix;
        http::ServerConfig abs_cfg;
        http::UnixListenerConfig abs_listener;
        abs_listener.path = abstract_path;
        http::Server abs_server{abs_cfg};
        abs_server.listen(abs_listener);
        abs_server.route(http::Method::Get, "/peer", [](http::Request &req, http::Response &res) -> http::Task {
            co_await res.send(std::string{req.peer_address()});
        });
        if (auto ec = abs_server.start()) {
            std::fprintf(stderr, "abstract socket start: %s\n", ec.message().c_str());
            ok = false;
        } else {
            bool abs_ok = false;
            {
                corosio::io_context ioc{1};
                http::ClientConfig client_cfg;
                client_cfg.dial_context = unix_dial(ioc, abstract_path);
                http::Client client{ioc, client_cfg};
                http::capy::run_async(ioc.get_executor())([&]() -> http::capy::task<> {
                    auto [ec, response] = co_await client.get("http://localhost/peer").send();
                    abs_ok = !ec && response.status == 200 && response.body == "@";
                    ioc.stop();
                    co_return;
                }());
                ioc.run();
            }
            if (!abs_ok) {
                std::fprintf(stderr, "abstract socket request failed\n");
                ok = false;
            }
            abs_server.stop();
        }
    }
#endif
#endif

    std::filesystem::remove_all(root, dir_ec);
    if (!ok) {
        std::fprintf(stderr, "unix socket tests FAILED\n");
        return 1;
    }
    std::printf("unix socket tests PASSED\n");
    return 0;
}
