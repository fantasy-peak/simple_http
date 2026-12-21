// Minimal fixture for the external conformance and stress suites (corosio
// tree). Ports and routes are contracts with test/external/*/run.sh.

#include <simple_http.h>

#include "../support/ws_test_support.h"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

volatile std::sig_atomic_t g_stop = 0;
void request_stop(int) { g_stop = 1; }

std::size_t query_uint(std::string_view query, std::string_view key, std::size_t fallback) {
    std::string needle{key};
    needle += '=';
    for (std::size_t pos = 0; pos < query.size();) {
        const auto amp = query.find('&', pos);
        const auto pair = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (pair.starts_with(needle)) {
            const auto value = pair.substr(needle.size());
            std::size_t out = 0;
            const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
            return ec == std::errc{} ? out : fallback;
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return fallback;
}

void register_routes(http::Router &router) {
    const std::vector<http::Method> methods{http::Method::Get,   http::Method::Head,   http::Method::Post,
                                            http::Method::Put,   http::Method::Delete, http::Method::Options,
                                            http::Method::Patch, http::Method::Trace,  http::Method::Connect};
    for (const http::Method method : methods) {
        router.add(method, "/", [](http::Request &req, http::Response &res) -> http::Task {
            auto [ec, body] = co_await req.body().read_all(0);
            co_await res.send(ec ? std::string{} : std::move(body));
        });
        router.add(method, "/world", [](http::Request &req, http::Response &res) -> http::Task {
            auto [ec, body] = co_await req.body().read_all(0);
            (void)body;
            if (ec) {
                res.status(http::status::bad_request);
                co_await res.send("read error");
                co_return;
            }
            co_await res.send(std::string(query_uint(req.query(), "n", 1024), 'a'));
        });
    }

    // Responds without reading the request body, so a probe can keep the
    // request stream open (full duplex) while the response completes.
    for (const http::Method method : {http::Method::Get, http::Method::Head}) {
        router.add(method, "/noread", [](http::Request &, http::Response &res) -> http::Task {
            res.status(http::status::ok);
            res.content_type("text/plain");
            co_await res.send("ok");
        });
    }
    router.add(http::Method::Get, "/big", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::ok);
        res.content_type("application/octet-stream");
        co_await res.send(std::string(2u * 1024u * 1024u, 'x'));
    });
    router.add(http::Method::Get, "/wait", [](http::Request &req, http::Response &res) -> http::Task {
        // Complete the response, then stay in the handler parked on the body:
        // the stream remains open with out_eof set.
        res.status(http::status::ok);
        res.content_type("text/plain");
        co_await res.send("ok");
        auto [ec, body] = co_await req.body().read();
        (void)ec;
        (void)body;
    });

    http::ws_test::ws(router, "/echo", [](http::Request &, http::WebSocket &ws) -> http::Task {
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
    });
    http::ws_test::ws(router, "/echo1k", [](http::Request &, http::WebSocket &ws) -> http::Task {
        const std::string reply(1024, 'a');
        for (;;) {
            auto [ec, message] = co_await ws.read();
            if (ec || !message.has_value()) {
                co_return;
            }
            const auto write_ec = message->text ? co_await ws.write_text(reply) : co_await ws.write_binary(reply);
            if (write_ec) {
                co_return;
            }
        }
    });
}

corosio::endpoint any(std::uint16_t port) { return corosio::endpoint(corosio::ipv4_address{}, port); }

} // namespace

int main() {
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    http::set_log_sink(http::make_stderr_sink());

    http::ServerConfig sniff_cfg;
    sniff_cfg.listen = any(7788);
    sniff_cfg.worker_threads = 4;
    sniff_cfg.h2c = true;
    // Autobahn 12.* / 13.* exercise RFC 7692 once the 101 negotiates the
    // extension; without this they are reported as UNIMPLEMENTED.
    sniff_cfg.h1_limits.websocket_compression = true;
    http::Server sniff(sniff_cfg);
    register_routes(sniff.router());

    http::ServerConfig h2c_cfg;
    h2c_cfg.listen = any(7790);
    h2c_cfg.worker_threads = 4;
    h2c_cfg.h2_only = true;
    http::Server h2c(h2c_cfg);
    register_routes(h2c.router());

    http::ServerConfig h1_cfg;
    h1_cfg.listen = any(7791);
    h1_cfg.worker_threads = 4;
    http::Server h1(h1_cfg);
    register_routes(h1.router());

    bool ok = !sniff.start() && !h2c.start() && !h1.start();
    std::cout << "conformance fixture: :7788 sniffing (ws), :7790 h2c, :7791 h1 (ok=" << ok << ")\n";

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    http::ServerConfig dual_cfg;
    dual_cfg.listen = any(7792);
    dual_cfg.worker_threads = 4;
    dual_cfg.h2c = true;
    dual_cfg.quic.enable = true;
    dual_cfg.quic.port = 7792;
    dual_cfg.quic.tls.certificate_chain_file = "./test/tls_certificates/server_cert.pem";
    dual_cfg.quic.tls.private_key_file = "./test/tls_certificates/server_key.pem";
    dual_cfg.quic.endpoint.connection.enable_zero_rtt = true;
    if (const char *timeout = std::getenv("SIMPLE_HTTP_H3_WRITE_TIMEOUT_MS")) {
        dual_cfg.quic.h3_limits.write_timeout = std::chrono::milliseconds{std::atoi(timeout)};
    }
    if (const char *timeout = std::getenv("SIMPLE_HTTP_H3_WRITE_BYTE_TIMEOUT_MS")) {
        dual_cfg.quic.h3_limits.write_byte_timeout = std::chrono::milliseconds{std::atoi(timeout)};
    }
    http::Server dual(dual_cfg);
    register_routes(dual.router());
    const bool dual_ok = !dual.start();
    std::cout << "conformance fixture: :7792 tcp+udp h3 (ok=" << dual_ok << ")\n";
    ok = ok && dual_ok;
#endif

    if (!ok) {
        return 1;
    }
    std::fflush(stdout);

    while (g_stop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    sniff.stop();
    h2c.stop();
    h1.stop();
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    dual.stop();
#endif
    return 0;
}
