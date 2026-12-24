// HTTP/3 client end-to-end test (corosio tree).
//
// Boots the coroutine h3 server on an ephemeral loopback port and drives it
// with the coroutine Client in Http3 mode: GET, POST echo, a bodyless 204,
// ticket-cache plumbing and a 0-RTT request that reuses the first ticket.

#include <simple_http/client/client.h>
#include <simple_http/server/server.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stop_token>
#include <string>
#include <system_error>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

std::atomic<bool> g_late_done{false};
std::atomic<bool> g_late_ec_ok{false};
std::atomic<std::size_t> g_late_body_size{0};

constexpr const char *kCertChain = "test/tls_certificates/server_cert.pem";
constexpr const char *kPrivateKey = "test/tls_certificates/server_key.pem";

http::ServerConfig make_config(std::uint16_t quic_port = 0) {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.quic.enable = true;
    config.quic.port = quic_port;
    config.quic.tls.certificate_chain_file = kCertChain;
    config.quic.tls.private_key_file = kPrivateKey;
    return config;
}

void add_routes(http::Server &server) {
    server.router().get("/hello", [](http::Request &, http::Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("hello h3");
    });
    server.router().post("/echo", [](http::Request &req, http::Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read_all();
        if (ec) {
            res.status(400);
            co_await res.send("bad body");
            co_return;
        }
        res.status(200).content_type("text/plain");
        co_await res.send(std::move(body));
    });
    server.router().get("/empty", [](http::Request &, http::Response &res) -> capy::task<void> {
        res.status(204);
        co_await res.send({});
    });
    // Server-side proof that the request really arrived as early data.
    server.router().get("/early", [](http::Request &req, http::Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send(req.used_zero_rtt() ? "early" : "normal");
    });
    // Read the request body after the response/stream has completed: the
    // buffered body must survive the QUIC stream closing.
    server.router().post("/late", [](http::Request &req, http::Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
        co_await corosio::delay(std::chrono::milliseconds{200});
        auto [ec, body] = co_await req.body().read_all();
        g_late_ec_ok.store(!ec);
        g_late_body_size.store(body.size());
        g_late_done.store(true);
    });
}

http::ClientConfig make_client_config() {
    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http3;
    config.verify_peer = false;
    return config;
}

// Single-use and expiry semantics of the per-Client ticket cache. Runs before
// the network exchange so a failure is unambiguous.
int test_session_cache() {
    int failures = 0;
    http::h3::SessionCache cache;

    http::h3::SessionEntry entry;
    entry.transport_params = {0x01, 0x02, 0x03};
    entry.expires = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    cache.put("https://example.test:443", entry);

    auto got = cache.take("https://example.test:443");
    if (!got || got->transport_params != entry.transport_params) {
        std::fprintf(stderr, "session cache: take did not return the entry\n");
        ++failures;
    }
    if (cache.take("https://example.test:443").has_value() || cache.size() != 0) {
        std::fprintf(stderr, "session cache: entry was not single-use\n");
        ++failures;
    }

    http::h3::SessionEntry expired;
    expired.expires = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    cache.put("https://expired.test:443", expired);
    if (cache.take("https://expired.test:443").has_value()) {
        std::fprintf(stderr, "session cache: expired entry was returned\n");
        ++failures;
    }
    return failures;
}

capy::task<> run_client(http::Client &client, const std::string &base, int &failures) {
    auto [get_ec, get_response] = co_await client.get(base + "/hello").send();
    if (get_ec || get_response.status != 200 || get_response.version != http::Version::Http3 ||
        get_response.body != "hello h3") {
        std::fprintf(stderr, "GET failed: %s status=%d body=%s\n", get_ec.message().c_str(), get_response.status,
                     get_response.body.c_str());
        ++failures;
    }

    auto [post_ec, post_response] = co_await client.post(base + "/echo").body("over h3").send();
    if (post_ec || post_response.status != 200 || post_response.body != "over h3") {
        std::fprintf(stderr, "POST failed: %s status=%d body=%s\n", post_ec.message().c_str(), post_response.status,
                     post_response.body.c_str());
        ++failures;
    }

    auto [late_ec, late_response] = co_await client.post(base + "/late").body(std::string(1024, 'x')).send();
    if (late_ec || late_response.status != 200 || late_response.body != "ok") {
        std::fprintf(stderr, "POST /late failed: %s status=%d body=%s\n", late_ec.message().c_str(),
                     late_response.status, late_response.body.c_str());
        ++failures;
    }
    for (int i = 0; i < 100 && !g_late_done.load(); ++i) {
        co_await corosio::delay(std::chrono::milliseconds{10});
    }
    if (!g_late_done.load() || !g_late_ec_ok.load() || g_late_body_size.load() != 1024) {
        std::fprintf(stderr, "late request body after response was lost: done=%d ec_ok=%d size=%zu\n",
                     g_late_done.load() ? 1 : 0, g_late_ec_ok.load() ? 1 : 0, g_late_body_size.load());
        ++failures;
    }

    auto [empty_ec, empty_response] = co_await client.get(base + "/empty").send();
    if (empty_ec || empty_response.status != 204 || !empty_response.body.empty()) {
        std::fprintf(stderr, "204 failed: %s status=%d body=%s\n", empty_ec.message().c_str(), empty_response.status,
                     empty_response.body.c_str());
        ++failures;
    }

    // The GETs above completed a TLS handshake, so the Client has cached a
    // session ticket for this origin. Opting in reuses it as early data.
    auto [early_ec, early_response] = co_await client.get_zero_rtt(base + "/early").send();
    if (early_ec || early_response.status != 200 || early_response.body != "early" || !early_response.used_zero_rtt) {
        std::fprintf(stderr, "0-RTT GET failed: %s status=%d used_zero_rtt=%d body=%s\n", early_ec.message().c_str(),
                     early_response.status, early_response.used_zero_rtt ? 1 : 0, early_response.body.c_str());
        ++failures;
    }

    // 0-RTT is limited to safe methods; a POST opt-in is rejected before dial.
    auto [bad_ec, bad_response] = co_await client.post(base + "/echo").body("x").allow_zero_rtt().send();
    if (bad_ec != std::errc::invalid_argument) {
        std::fprintf(stderr, "0-RTT POST was not rejected: %s status=%d\n", bad_ec.message().c_str(),
                     bad_response.status);
        ++failures;
    }

    // HEAD is the other method allowed as early data.
    auto [plain_head_ec, plain_head] = co_await client.head(base + "/hello").send();
    if (plain_head_ec || plain_head.status != 200) {
        std::fprintf(stderr, "plain HEAD failed: %s status=%d\n", plain_head_ec.message().c_str(), plain_head.status);
        ++failures;
    }
    auto [head_ec, head_response] = co_await client.head_zero_rtt(base + "/hello").send();
    if (head_ec || head_response.status != 200 || !head_response.body.empty() || !head_response.used_zero_rtt) {
        std::fprintf(stderr, "0-RTT HEAD failed: %s status=%d used_zero_rtt=%d body=%s\n", head_ec.message().c_str(),
                     head_response.status, head_response.used_zero_rtt ? 1 : 0, head_response.body.c_str());
        ++failures;
    }

    // A plain request after the 0-RTT one still works (fresh ticket cached).
    auto [again_ec, again_response] = co_await client.get(base + "/hello").send();
    if (again_ec || again_response.status != 200 || again_response.body != "hello h3" || again_response.used_zero_rtt) {
        std::fprintf(stderr, "post-0-RTT GET failed: %s status=%d used_zero_rtt=%d\n", again_ec.message().c_str(),
                     again_response.status, again_response.used_zero_rtt ? 1 : 0);
        ++failures;
    }
}

// The cached ticket came from a different server instance, so its ticket key
// cannot be decrypted: the peer completes a full handshake and rejects early
// data. The client must report zero_rtt_rejected rather than replay.
capy::task<> run_rejection(http::Client &client, const std::string &base, int &failures) {
    auto [ec, response] = co_await client.get_zero_rtt(base + "/hello").send();
    if (!http::is_client_error(ec, http::ClientErrc::zero_rtt_rejected)) {
        std::fprintf(stderr, "0-RTT rejection was not reported: %s status=%d used_zero_rtt=%d\n", ec.message().c_str(),
                     response.status, response.used_zero_rtt ? 1 : 0);
        ++failures;
    }
}

// Server shutdown must cancel an active HTTP/3 handler with ServerShutdown,
// distinct from a peer reset. close() stops taking new work immediately and
// closes the QUIC connection, whose close callback maps to ServerShutdown.
int test_server_stop_reason() {
    std::atomic<bool> started{false};
    std::atomic<bool> observed{false};
    std::atomic<http::CancelReason> observed_reason{http::CancelReason::None};
    http::Server server{make_config()};
    server.router().get("/wait", [&](http::Request &req, http::Response &) -> capy::task<void> {
        std::stop_callback callback{req.cancel_token().stop_token(), [&] {
                                        observed_reason.store(req.cancel_reason());
                                        observed.store(true);
                                    }};
        started.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!req.cancelled() && std::chrono::steady_clock::now() < deadline) {
            (void)co_await corosio::delay(std::chrono::milliseconds{5});
        }
    });
    if (auto ec = server.start()) {
        std::fprintf(stderr, "stop-reason server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    const std::uint16_t port = server.quic_port();
    if (port == 0) {
        std::fprintf(stderr, "stop-reason QUIC endpoint did not bind\n");
        server.stop();
        return 1;
    }

    corosio::io_context ioc(1);
    http::ClientConfig cfg = make_client_config();
    cfg.response_header_timeout = std::chrono::milliseconds{300};
    http::Client client{ioc, std::move(cfg)};
    http::CancelToken token = http::CancelToken::root();
    const std::string url = "https://127.0.0.1:" + std::to_string(port) + "/wait";
    bool request_done = false;
    int failures = 0;
    auto request_task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(url).cancel_token(token).send();
        (void)ec;
        (void)response;
        request_done = true;
        client.shutdown();
    };
    auto closer_task = [&]() -> capy::task<> {
        for (int i = 0; i < 1000 && !started.load(); ++i) {
            (void)co_await corosio::delay(std::chrono::milliseconds{1});
        }
        if (!started.load()) {
            ++failures;
        }
        server.close();
        (void)co_await corosio::delay(std::chrono::milliseconds{50});
        token.cancel(http::CancelReason::CallerCanceled);
        for (int i = 0; i < 1000 && !request_done; ++i) {
            (void)co_await corosio::delay(std::chrono::milliseconds{1});
        }
        if (!request_done) {
            ioc.stop();
        }
    };
    capy::run_async(ioc.get_executor())(request_task());
    capy::run_async(ioc.get_executor())(closer_task());
    ioc.run();

    if (!observed.load() || observed_reason.load() != http::CancelReason::ServerShutdown) {
        std::fprintf(stderr, "server stop reason mismatch: observed=%d reason=%s\n", observed.load() ? 1 : 0,
                     std::string(http::to_string(observed_reason.load())).c_str());
        ++failures;
    }
    if (!request_done) {
        std::fprintf(stderr, "server stop request did not return\n");
        ++failures;
    }
    return failures;
}

} // namespace

int main() {
    http::Server server{make_config()};
    add_routes(server);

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

    corosio::io_context ioc(1);
    int failures = test_session_cache();
    http::Client client{ioc, make_client_config()};
    const std::string base = "https://127.0.0.1:" + std::to_string(port);
    capy::run_async(ioc.get_executor())(run_client(client, base, failures));
    ioc.run();
    server.stop();

    // A fresh server instance has new TLS ticket keys, so the ticket cached
    // above is stale: early data must be rejected, not replayed.
    http::Server rejecting_server{make_config(port)};
    add_routes(rejecting_server);
    if (auto ec = rejecting_server.start()) {
        std::fprintf(stderr, "rejecting server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    capy::run_async(ioc.get_executor())(run_rejection(client, base, failures));
    ioc.run();
    rejecting_server.stop();

    failures += test_server_stop_reason();

    if (failures != 0) {
        std::fprintf(stderr, "HTTP/3 client test FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("HTTP/3 client PASS\n");
    return 0;
}
