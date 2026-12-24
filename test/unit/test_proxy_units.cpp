// Streaming reverse proxy: request planning/header policy and route binding
// (unit level; wire behaviour is covered by test/e2e/proxy_test.cpp).

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http_reverse_proxy.h>
#include <simple_http/request.h>
#include <simple_http/response.h>
#include <simple_http/router.h>
#include <simple_http/websocket_reverse_proxy.h>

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

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get, Headers headers = {},
                                      std::string peer = "203.0.113.9:5555") {
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     std::move(headers), Body(Body::Reader{}), std::move(peer), true);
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

proxy::ProxyConfig make_config() {
    proxy::ProxyConfig cfg;
    cfg.target.host = "backend.invalid";
    cfg.target.port = 8080;
    return cfg;
}

} // namespace

TEST_CASE("proxy: request planning filters hop-by-hop headers and authors forwarding fields", "[proxy]") {
    Headers headers;
    headers.add("host", "front.example");
    headers.add("connection", "keep-alive, x-drop");
    headers.add("keep-alive", "timeout=5");
    headers.add("x-drop", "gone");
    headers.add("x-test", "kept");
    headers.add("x-forwarded-for", "198.51.100.1");
    headers.add("content-length", "5");
    auto req = make_request("/old?a=1", Method::Post, headers);

    auto cfg = make_config();
    cfg.rewrite_path = "/new";
    auto plan = detail::proxy_plan_request(*req, cfg);
    CHECK_FALSE(plan.ec);
    CHECK(plan.path_query == "/new?a=1");
    CHECK(plan.has_body);
    CHECK(plan.request_content_length == 5);
    CHECK_FALSE(plan.headers.contains("x-drop"));
    CHECK_FALSE(plan.headers.contains("keep-alive"));
    CHECK_FALSE(plan.headers.contains("connection"));
    CHECK_FALSE(plan.headers.contains("content-length"));
    CHECK(plan.headers.get("x-test") == std::optional<std::string_view>{"kept"});
    CHECK(plan.headers.get("host") == std::optional<std::string_view>{"backend.invalid:8080"});
    CHECK(plan.headers.get("x-forwarded-for") == std::optional<std::string_view>{"203.0.113.9"});
    CHECK(plan.headers.get("x-forwarded-host") == std::optional<std::string_view>{"front.example"});
    CHECK(plan.headers.get("x-forwarded-proto") == std::optional<std::string_view>{"http"});

    cfg.forwarded = proxy::ForwardedPolicy::Append;
    auto appended = detail::proxy_plan_request(*req, cfg);
    CHECK(appended.headers.get("x-forwarded-for") == std::optional<std::string_view>{"198.51.100.1, 203.0.113.9"});

    cfg.forwarded = proxy::ForwardedPolicy::Rewrite;
    cfg.preserve_host = true;
    auto preserved = detail::proxy_plan_request(*req, cfg);
    CHECK(preserved.headers.get("host") == std::optional<std::string_view>{"front.example"});
}

TEST_CASE("proxy: duplicate or malformed Content-Length rejects the plan", "[proxy]") {
    Headers headers;
    headers.add("content-length", "1");
    headers.add("content-length", "2");
    auto req = make_request("/x", Method::Post, headers);
    auto plan = detail::proxy_plan_request(*req, make_config());
    CHECK(plan.ec == make_error_code(std::errc::protocol_error));
}

TEST_CASE("proxy: the streaming proxy handler is an ordinary route", "[proxy]") {
    Router router;
    std::size_t middleware_runs = 0;
    Middleware mw = [&](Request &, Response &, Next next) -> Task {
        ++middleware_runs;
        co_await next();
    };
    proxy::HttpReverseProxy proxy{make_config()};
    auto handler = proxy.handler();
    router.group("/api", {mw}, [&](Router &api) { api.route(Method::Get, "/p", handler); });

    // No server context: fail closed with 500, proving the route + middleware ran.
    CHECK(dispatch(router, "/api/p")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 1);
    CHECK(dispatch(router, "/p")->last_status == status::not_found);
    CHECK(middleware_runs == 1);
}

TEST_CASE("proxy: the WebSocket reverse proxy is a normal route, scoped by its group", "[proxy][ws]") {
    Router router;
    std::size_t middleware_runs = 0;
    Middleware mw = [&](Request &, Response &, Next next) -> Task {
        ++middleware_runs;
        co_await next();
    };
    router.group("/api", {mw}, [&](Router &api) {
        api.route({Method::Get, Method::Connect}, "/ws", make_websocket_reverse_proxy(WebSocketReverseProxyTarget{}));
    });

    // The mock sink has no upgrade capability, so the handler answers 501.
    CHECK(dispatch(router, "/api/ws")->last_status == status::not_implemented);
    CHECK(middleware_runs == 1);
    CHECK(dispatch(router, "/ws")->last_status == status::not_found);
    CHECK(middleware_runs == 1);
}
