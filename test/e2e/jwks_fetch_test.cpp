// JWKS fetch e2e: success body, non-2xx mapping, the body cap, and the
// context+config overload. The server and the client use separate io_contexts.

#include <simple_http.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

constexpr std::string_view jwks_body = R"({"keys":[{"kty":"oct","kid":"test","alg":"HS256","k":"c2VjcmV0"}]})";

capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::Client client{ioc};
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto [ec1, body1] = co_await http::async_fetch_jwks_json(client, base + "/jwks");
    if (ec1 || body1 != std::string(jwks_body)) {
        std::fprintf(stderr, "fetch failed: %s [%s]\n", ec1.message().c_str(), body1.c_str());
        ok = false;
    }

    auto [ec2, body2] = co_await http::async_fetch_jwks_json(client, base + "/missing");
    if (ec2 != std::errc::protocol_error || !body2.empty()) {
        std::fprintf(stderr, "404 mapping failed: %s\n", ec2.message().c_str());
        ok = false;
    }

    auto [ec3, body3] = co_await http::async_fetch_jwks_json(client, base + "/error");
    if (ec3 != std::errc::protocol_error || !body3.empty()) {
        std::fprintf(stderr, "500 mapping failed: %s\n", ec3.message().c_str());
        ok = false;
    }

    auto [ec4, body4] = co_await http::async_fetch_jwks_json(client, base + "/big", 1024);
    if (ec4 != std::errc::message_size) {
        std::fprintf(stderr, "body cap failed: %s (%zu bytes)\n", ec4.message().c_str(), body4.size());
        ok = false;
    }

    auto [ec5, body5] = co_await http::async_fetch_jwks_json(ioc, http::ClientConfig{}, base + "/jwks");
    if (ec5 || body5 != std::string(jwks_body)) {
        std::fprintf(stderr, "context overload failed: %s [%s]\n", ec5.message().c_str(), body5.c_str());
        ok = false;
    }

    ioc.stop();
    co_return;
}

} // namespace

int main() {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    http::Server server{config};
    server.router()
        .get("/jwks",
             [](http::Request &req, http::Response &res) -> http::Task {
                 const auto accept = req.header("accept");
                 if (!accept.has_value() || accept->find("application/json") == std::string_view::npos) {
                     res.status(400);
                     co_await res.send("missing accept");
                     co_return;
                 }
                 res.content_type("application/json");
                 co_await res.send(std::string(jwks_body));
             })
        .get("/missing",
             [](http::Request &, http::Response &res) -> http::Task {
                 res.status(404);
                 co_await res.send("not found");
             })
        .get("/error",
             [](http::Request &, http::Response &res) -> http::Task {
                 res.status(500);
                 co_await res.send("boom");
             })
        .get("/big",
             [](http::Request &, http::Response &res) -> http::Task { co_await res.send(std::string(4096, 'x')); });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), ok));
        ioc.run();
    }
    server.stop();

    if (!ok) {
        std::fprintf(stderr, "jwks fetch tests FAILED\n");
        return 1;
    }
    std::printf("jwks fetch tests PASSED\n");
    return 0;
}
