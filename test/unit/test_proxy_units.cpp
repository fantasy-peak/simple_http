// reverse proxy: the Router's exact/regex proxy stages and the WebSocket proxy
// lookup/rewrite. Selection is observed by dispatching: with no request context
// the HTTP runner fails closed with 500, which proves the route was chosen.
//
// The old test_proxy_units.cpp exercised client-side proxy URL/env/CONNECT
// helpers that the coroutine client does not have; those cases are retired in
// the migration report.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <simple_http/config.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http_proxy.h>
#include <simple_http/request.h>
#include <simple_http/response.h>
#include <simple_http/router.h>
#include <simple_http/ws_proxy.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;
    bool sent_bodyless = false;

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        last_status = status_code;
        last_headers = std::move(headers);
        sent_bodyless = bodyless;
        if (content_length.has_value()) {
            last_headers.add_lower("content-length", std::to_string(*content_length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        last_body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        last_body.append(last);
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}

    std::string header(std::string_view name) const {
        const auto value = last_headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
};

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get) {
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     Headers{}, Body(Body::Reader{}), "", true);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, std::string path, Method method = Method::Get) {
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, false);
    auto req = make_request(std::move(path), method);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

Handler local_handler(std::string body) {
    return [body = std::move(body)](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send(body);
    };
}

} // namespace

TEST_CASE("proxy: exact and regex routes are selected after the local stages", "[proxy]") {
    Router router;
    HttpProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 9;
    router.http_proxy("/p", target);
    router.http_proxy_regex(R"(/api/(\w+)/(\d+))", target);

    // Proxy-only paths reach the runner (500: the unit request has no server
    // context, so the runner fails closed before dialing).
    CHECK(dispatch(router, "/p")->last_status == status::internal_server_error);
    CHECK(dispatch(router, "/api/users/42")->last_status == status::internal_server_error);
    // The regex needs both groups; a path neither stage knows is 404.
    CHECK(dispatch(router, "/api/users")->last_status == status::not_found);
    CHECK(dispatch(router, "/other")->last_status == status::not_found);

    // Nginx-style precedence: a local exact route wins over the same-path proxy.
    Router both;
    both.http_proxy("/p", target);
    both.route(Method::Get, "/p", local_handler("local"));
    auto writer = dispatch(both, "/p");
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "local");
}

TEST_CASE("proxy: a group keeps its prefix and middleware on proxy routes", "[proxy]") {
    Router router;
    std::size_t middleware_runs = 0;
    Middleware mw = [&](Request &, Response &, Next next) -> Task {
        ++middleware_runs;
        co_await next();
    };
    HttpProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 9;

    router.group("/api", {mw}, [&](Router &api) {
        api.http_proxy("/users", target);
        api.http_proxy_regex(R"(/items/(\w+))", target);
    });
    CHECK(middleware_runs == 0); // registration captured the chain, did not run it

    CHECK(dispatch(router, "/api/users")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 1);
    CHECK(dispatch(router, "/api/items/42")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 2);

    // The prefix is not dropped: the un-prefixed paths never reach the proxy
    // or its group chain.
    CHECK(dispatch(router, "/users")->last_status == status::not_found);
    CHECK(dispatch(router, "/items/42")->last_status == status::not_found);
    CHECK(middleware_runs == 2);
}

TEST_CASE("proxy: websocket exact and regex routes and their rewrite", "[proxy][ws]") {
    Router router;
    WsProxyTarget exact;
    exact.host = "127.0.0.1";
    exact.port = 7788;
    exact.rewrite_path = "/chat";
    exact.resolve = [](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        co_return capy::results<std::vector<corosio::endpoint>>{Error{}, {}};
    };
    router.ws_proxy("/wsproxy", exact);

    WsProxyTarget templated;
    templated.host = "127.0.0.1";
    templated.port = 7789;
    templated.rewrite_path = "/$1";
    router.ws_proxy_regex(R"(/proxy/(.*))", templated);

    auto plan = router.ws_upgrade_plan("/wsproxy");
    REQUIRE(plan.kind == WsUpgradeKind::Proxy);
    REQUIRE(plan.proxy.has_value());
    CHECK(plan.proxy->port == 7788);
    CHECK(plan.proxy->rewrite_path == "/chat");
    CHECK(static_cast<bool>(plan.proxy->resolve)); // route lookup keeps the DNS hook

    auto other = router.ws_upgrade_plan("/proxy/chat");
    REQUIRE(other.kind == WsUpgradeKind::Proxy);
    REQUIRE(other.proxy.has_value());
    CHECK(other.proxy->port == 7789);
    CHECK(other.proxy->rewrite_path == "/chat");
    CHECK(router.ws_upgrade_plan("/nope").kind == WsUpgradeKind::None);
}

TEST_CASE("proxy: a ws_proxy inside a group with middleware is refused", "[proxy][ws][security]") {
    Router router;
    Middleware mw = [](Request &, Response &, Next next) -> Task { co_await next(); };
    router.group("/api", {mw}, [&](Router &api) { api.ws_proxy("/ws", WsProxyTarget{}); });

    // Byte-level ws proxying never runs the HTTP chain, so the registration is
    // dropped rather than silently skipping the group's auth.
    CHECK(router.ws_upgrade_plan("/api/ws").kind == WsUpgradeKind::None);
    CHECK(router.ws_upgrade_plan("/ws").kind == WsUpgradeKind::None);
}
