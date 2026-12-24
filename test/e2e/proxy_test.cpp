// Reverse proxy e2e: exact/regex proxy routes, response relay, and the custom
// ResolveFn hook (the backend is addressed by a name that only the hook knows).

#include <simple_http.h>

#include <atomic>
#include <cstdio>
#include <string>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

struct AppState {
    std::string name;
};

capy::task<> run_client(corosio::io_context &ioc, std::uint16_t front_port, bool &ok) {
    http::Client client{ioc};
    const std::string base = "http://127.0.0.1:" + std::to_string(front_port);

    auto [ec1, r1] = co_await client.get(base + "/up").send();
    if (ec1 || r1.status != 200 || r1.body != "backend") {
        std::fprintf(stderr, "proxy exact failed: %s [%s]\n", ec1.message().c_str(), r1.body.c_str());
        ok = false;
    }
    auto [ec2, r2] = co_await client.get(base + "/api/x").send();
    if (ec2 || r2.status != 200 || r2.body != "backend") {
        std::fprintf(stderr, "proxy regex failed: %s [%s]\n", ec2.message().c_str(), r2.body.c_str());
        ok = false;
    }
    auto [ec3, r3] = co_await client.get(base + "/api/ping").send();
    if (ec3 || r3.status != 200 || r3.body != "pong" || !r3.header("x-group")) {
        std::fprintf(stderr, "group route failed: %s [%s]\n", ec3.message().c_str(), r3.body.c_str());
        ok = false;
    }
    auto [ec4, r4] = co_await client.get(base + "/v1/up2").send();
    if (ec4 || r4.status != 200 || r4.body != "backend" || !r4.header("x-group")) {
        std::fprintf(stderr, "group proxy failed: %s [%s]\n", ec4.message().c_str(), r4.body.c_str());
        ok = false;
    }
    auto [ec6, r6] = co_await client.get(base + "/dup").send();
    if (ec6 || r6.status != 200 || r6.headers.get_all("set-cookie").size() != 2) {
        std::fprintf(stderr, "duplicate set-cookie failed: %s count=%zu\n", ec6.message().c_str(),
                     r6.headers.get_all("set-cookie").size());
        ok = false;
    }
    auto [ec5, r5] = co_await client.get(base + "/mw").send();
    if (ec5 || r5.status != 200 || r5.body != "petshop" || !r5.header("x-route")) {
        std::fprintf(stderr, "route middleware failed: %s [%s]\n", ec5.message().c_str(), r5.body.c_str());
        ok = false;
    }
    ioc.stop();
    co_return;
}

} // namespace

int main() {
    http::ServerConfig backend_cfg;
    backend_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    http::Server backend{backend_cfg};
    backend.router()
        .get("/hello", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("backend"); })
        .get("/dup-cookie", [](http::Request &, http::Response &res) -> http::Task {
            // Two identical Set-Cookie fields are both meaningful to a browser.
            res.header("set-cookie", "sid=abc; Path=/");
            res.header("set-cookie", "sid=abc; Path=/");
            co_await res.send("dup");
        });
    if (auto ec = backend.start()) {
        std::fprintf(stderr, "backend start: %s\n", ec.message().c_str());
        return 1;
    }

    std::atomic<int> resolve_calls{0};
    const auto backend_port = backend.port();
    http::ResolveFn resolve =
        [&resolve_calls, backend_port](std::string host,
                                       std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        ++resolve_calls;
        if (host != "backend.invalid") {
            co_return capy::results<std::vector<corosio::endpoint>>{std::make_error_code(std::errc::host_unreachable),
                                                                    {}};
        }
        co_return capy::results<std::vector<corosio::endpoint>>{
            http::Error{}, {corosio::endpoint(corosio::ipv4_address::loopback(), backend_port)}};
    };

    http::ServerConfig front_cfg;
    front_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    http::Server front{front_cfg};
    http::proxy::ProxyConfig target;
    target.target.host = "backend.invalid";
    target.target.resolve = resolve;
    target.rewrite_path = "/hello";
    http::proxy::ProxyConfig dup_target = target;
    dup_target.rewrite_path = "/dup-cookie";
    http::proxy::HttpReverseProxy up_proxy{target};
    http::proxy::HttpReverseProxy dup_proxy{dup_target};
    front.router().route(http::Method::Get, "/up", up_proxy.handler());
    front.router().route(http::Method::Get, "/dup", dup_proxy.handler());
    front.router().route_regex(http::Method::Get, "/api/.*", up_proxy.handler());

    const http::Middleware tag = [](http::Request &, http::Response &res, http::Next next) -> http::Task {
        res.header("x-group", "yes");
        co_await next();
    };
    front.router().group("/api", {tag}, [](http::Router &router) {
        router.get("/ping", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("pong"); });
    });
    front.router().group("/v1", {tag}, [&up_proxy](http::Router &router) {
        router.route(http::Method::Get, "/up2", up_proxy.handler());
    });
    front.state(std::make_shared<AppState>(AppState{"petshop"}));
    front.router().route(http::Method::Get, "/mw",
                         {[](http::Request &, http::Response &res, http::Next next) -> http::Task {
                             res.header("x-route", "yes");
                             co_await next();
                         }},
                         [](http::Request &req, http::Response &res) -> http::Task {
                             const auto *state = req.app_state<AppState>();
                             co_await res.send(state != nullptr ? state->name : "missing");
                         });
    if (auto ec = front.start()) {
        std::fprintf(stderr, "front start: %s\n", ec.message().c_str());
        backend.stop();
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_client(ioc, front.port(), ok));
        ioc.run();
    }
    // One pooled upstream Client per proxy object and worker: /up, /api/* and
    // /v1/up2 share up_proxy (1 dial); /dup has its own config (1 dial).
    if (resolve_calls != 2) {
        std::fprintf(stderr, "ResolveFn calls: %d, want 2\n", resolve_calls.load());
        ok = false;
    }

    front.stop();
    backend.stop();
    if (!ok) {
        std::fprintf(stderr, "proxy tests FAILED\n");
        return 1;
    }
    std::printf("proxy tests PASSED\n");
    return 0;
}
