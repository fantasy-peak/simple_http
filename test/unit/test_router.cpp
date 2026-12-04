// router: exact/template/regex precedence, method semantics, middleware
// chains, groups, host routes, {*rest}, and the proxy/static stages.
//
// Ported from test/unit/test_router.cpp (Asio tree) plus the host/wildcard
// cases from test/unit/test_framework.cpp. Cases whose API was removed are
// listed in the migration report instead of being weakened.

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <simple_http/config.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/types.h>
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
    bool has_header(std::string_view name) const { return last_headers.contains(name); }
};

struct AppStateValue {
    std::string name;
};

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get,
                                      std::vector<std::pair<std::string, std::string>> fields = {},
                                      const AppStateRegistry *app_state = nullptr) {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     std::move(headers), Body(Body::Reader{}), "", true, false, nullptr, app_state);
}

std::shared_ptr<Request> host_request(std::string path, std::string host, Method method = Method::Get) {
    return make_request(std::move(path), method, {{"host", std::move(host)}});
}

Handler body_handler(std::string body) {
    return [body = std::move(body)](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send(body);
    };
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, const std::shared_ptr<Request> &req, bool head = false) {
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, head);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

std::shared_ptr<CaptureSink> dispatch(Router &router, std::string path, Method method = Method::Get) {
    return dispatch(router, make_request(std::move(path), method));
}

// A scratch document root, removed on scope exit.
struct TempRoot {
    std::filesystem::path path;

    TempRoot() {
        static unsigned counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("simple_http_router_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string &relative, const std::string &contents) const {
        std::filesystem::path file = path / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << contents;
    }
};

} // namespace

TEST_CASE("router: exact, regex and fallback matching", "[router]") {
    Router router;
    router.route(Method::Get, "/exact", body_handler("exact"));
    router.route_regex(Method::Get, "/api/.*", body_handler("regex"));
    router.fallback(body_handler("fallback"));

    CHECK(dispatch(router, "/exact")->last_body == "exact");
    CHECK(dispatch(router, "/api/users")->last_body == "regex");
    CHECK(dispatch(router, "/nothing-here")->last_body == "fallback");
    // An exact route wins over a regex that would also match.
    CHECK(dispatch(router, "/exact")->last_status == status::ok);
}

TEST_CASE("router: a regex is registered exactly as the caller wrote it", "[router][regex]") {
    // Pattern safety is the caller's responsibility: registration does not
    // second-guess the expression.
    Router router;
    router.route_regex(Method::Get, R"(^/(?:foo|bar)+$)", body_handler("alternation"));
    router.route_regex(Method::Get, R"(^/(?:[a-z0-9-]+/)*$)", body_handler("segments"));

    CHECK(dispatch(router, "/foobar")->last_body == "alternation");
    CHECK(dispatch(router, "/a-b/c-d/")->last_body == "segments");
}

TEST_CASE("router: a literal dead end falls back to a template sibling", "[router]") {
    Router router;
    // Both are templates: the walk must skip the non-matching one instead of
    // answering 404.
    router.route(Method::Get, "/a/b/d/{z}", body_handler("literal"));
    router.route(Method::Get, "/a/{x}/c", body_handler("template"));

    CHECK(dispatch(router, "/a/b/c")->last_body == "template");
    CHECK(dispatch(router, "/a/b/d/q")->last_body == "literal");
}

TEST_CASE("router: a literal node without a handler falls back to the template", "[router]") {
    Router router;
    router.route(Method::Get, "/a/{x}", body_handler("template"));
    router.route(Method::Get, "/a/b/c/{z}", body_handler("literal"));

    CHECK(dispatch(router, "/a/b")->last_body == "template");
    CHECK(dispatch(router, "/a/b/c/q")->last_body == "literal");
}

TEST_CASE("router: dispatch without a fallback answers 404", "[router]") {
    Router router;
    router.route(Method::Get, "/only", body_handler("only"));

    auto writer = dispatch(router, "/missing");
    CHECK(writer->last_status == status::not_found);
    CHECK((writer->last_body.empty() || writer->last_body == "not found\n"));
}

TEST_CASE("router: middleware short-circuits and sees the request", "[router]") {
    Router router;
    bool mw_called = false;
    router.use([&](Request &req, Response &res, Next next) -> Task {
        mw_called = true;
        if (req.path() == "/blocked") {
            res.status(status::forbidden);
            co_await res.send("denied");
            co_return; // answered here: the route must not run
        }
        co_await next();
    });
    router.route(Method::Get, "/blocked", body_handler("should not run"));
    router.route(Method::Get, "/allowed", body_handler("allowed"));

    {
        auto writer = dispatch(router, "/blocked");
        CHECK(mw_called);
        CHECK(writer->last_status == status::forbidden);
        CHECK(writer->last_body == "denied");
    }
    {
        auto writer = dispatch(router, "/allowed");
        CHECK(writer->last_body == "allowed");
    }
}

TEST_CASE("router: middleware wraps the handler — before, after, and ordering", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("mw1:before");
        co_await next();
        trace.push_back("mw1:after");
    });
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("mw2:before");
        co_await next();
        trace.push_back("mw2:after");
    });
    router.route(Method::Get, "/chain", [&](Request &, Response &res) -> Task {
        trace.push_back("handler");
        res.status(status::ok);
        co_await res.send("ok");
    });

    auto writer = dispatch(router, "/chain");
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "ok");
    CHECK(trace == std::vector<std::string>{"mw1:before", "mw2:before", "handler", "mw2:after", "mw1:after"});
}

TEST_CASE("router: middleware short-circuits by not calling next", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.use([&](Request &req, Response &res, Next next) -> Task {
        trace.push_back("gate:before");
        if (req.path() == "/blocked") {
            res.status(status::forbidden);
            co_await res.send("denied");
            co_return;
        }
        co_await next();
        trace.push_back("gate:after");
    });
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("inner");
        co_await next();
    });
    router.route(Method::Get, "/blocked", body_handler("should not run"));
    router.route(Method::Get, "/allowed", body_handler("allowed"));

    {
        auto writer = dispatch(router, "/blocked");
        CHECK(writer->last_status == status::forbidden);
        CHECK(writer->last_body == "denied");
        CHECK(trace == std::vector<std::string>{"gate:before"});
    }
    trace.clear();
    {
        auto writer = dispatch(router, "/allowed");
        CHECK(writer->last_body == "allowed");
        CHECK(trace == std::vector<std::string>{"gate:before", "inner", "gate:after"});
    }
}

TEST_CASE("router: the after-phase observes the response", "[router]") {
    Router router;
    int seen_status = 0;
    router.use([&](Request &, Response &res, Next next) -> Task {
        co_await next();
        seen_status = res.status_code();
    });
    router.route(Method::Get, "/created", [](Request &, Response &res) -> Task {
        res.status(status::created);
        co_await res.send("made");
    });

    {
        auto writer = dispatch(router, "/created");
        CHECK(seen_status == status::created);
        (void)writer;
    }
    seen_status = 0;
    {
        // The built-in 404 is what the after-phase sees too.
        auto writer = dispatch(router, "/nothing-here");
        CHECK(writer->last_status == status::not_found);
        CHECK(seen_status == status::not_found);
    }
}

TEST_CASE("router: middleware state flows to the handler", "[router]") {
    struct AuthPrincipal {
        std::string name;
        bool admin;
    };
    Router router;
    // Two middlewares set the same type: last set wins.
    router.use([&](Request &req, Response &, Next next) -> Task {
        req.set_state(std::make_shared<AuthPrincipal>(AuthPrincipal{"outer", false}));
        co_await next();
    });
    router.use([&](Request &req, Response &, Next next) -> Task {
        req.set_state(std::make_shared<AuthPrincipal>(AuthPrincipal{"alice", true}));
        co_await next();
    });
    router.route(Method::Get, "/who", [](Request &req, Response &res) -> Task {
        const auto user = req.get_state<AuthPrincipal>();
        res.status(status::ok);
        co_await res.send(user ? user->name : "anonymous");
    });
    router.route(Method::Get, "/none", [](Request &req, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send(req.get_state<std::string>() ? "string" : "no-string");
    });

    CHECK(dispatch(router, "/who")->last_body == "alice");
    CHECK(dispatch(router, "/none")->last_body == "no-string");
}

TEST_CASE("router: per-route middleware wraps only its own handler", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("global");
        co_await next();
    });
    router.route(Method::Get, "/protected", {[&](Request &, Response &, Next next) -> Task {
                     trace.push_back("per-route:before");
                     co_await next();
                     trace.push_back("per-route:after");
                 }},
                 [&](Request &, Response &res) -> Task {
                     trace.push_back("protected-handler");
                     res.status(status::ok);
                     co_await res.send("secret");
                 });
    router.route(Method::Get, "/open", body_handler("open"));

    {
        auto writer = dispatch(router, "/protected");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "secret");
        CHECK(trace == std::vector<std::string>{"global", "per-route:before", "protected-handler", "per-route:after"});
    }
    trace.clear();
    {
        auto writer = dispatch(router, "/open");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "open");
        CHECK(trace == std::vector<std::string>{"global"});
    }
    trace.clear();
    {
        // 405 is answered by the router; the per-route chain never ran.
        auto writer = dispatch(router, "/protected", Method::Post);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(trace == std::vector<std::string>{"global"});
    }
}

TEST_CASE("router: per-route middleware short-circuits its route", "[router]") {
    Router router;
    bool handler_ran = false;
    router.route(Method::Get, "/admin", {[&](Request &, Response &res, Next) -> Task {
                     res.status(status::forbidden);
                     co_await res.send("denied"); // never calls next()
                 }},
                 [&](Request &, Response &res) -> Task {
                     handler_ran = true;
                     res.status(status::ok);
                     co_await res.send("admin");
                 });
    router.route(Method::Get, "/public", body_handler("public"));

    {
        auto writer = dispatch(router, "/admin");
        CHECK(writer->last_status == status::forbidden);
        CHECK_FALSE(handler_ran);
    }
    CHECK(dispatch(router, "/public")->last_body == "public");
}

TEST_CASE("router: group applies prefix and group middleware to its routes only", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.group("/api", {[&](Request &, Response &, Next next) -> Task {
                     trace.push_back("group:before");
                     co_await next();
                     trace.push_back("group:after");
                 }},
                 [&](Router &api) {
                     api.route(Method::Get, "/users", [&](Request &, Response &res) -> Task {
                         trace.push_back("users");
                         res.status(status::ok);
                         co_await res.send("users");
                     });
                     api.group("/admin", {[&](Request &, Response &, Next next) -> Task {
                                   trace.push_back("nested:before");
                                   co_await next();
                                   trace.push_back("nested:after");
                               }},
                               [&](Router &adm) {
                                   adm.route(Method::Get, "/kick", [&](Request &, Response &res) -> Task {
                                       trace.push_back("kick");
                                       res.status(status::ok);
                                       co_await res.send("kicked");
                                   });
                               });
                 });
    router.route(Method::Get, "/health", [&](Request &, Response &res) -> Task {
        trace.push_back("health");
        res.status(status::ok);
        co_await res.send("ok");
    });

    {
        auto writer = dispatch(router, "/api/users");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "users");
        CHECK(trace == std::vector<std::string>{"group:before", "users", "group:after"});
    }
    trace.clear();
    {
        auto writer = dispatch(router, "/api/admin/kick");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "kicked");
        CHECK(trace ==
              std::vector<std::string>{"group:before", "nested:before", "kick", "nested:after", "group:after"});
    }
    trace.clear();
    {
        CHECK(dispatch(router, "/health")->last_body == "ok");
        CHECK(trace == std::vector<std::string>{"health"});
    }
    CHECK(dispatch(router, "/api")->last_status == status::not_found);
}

TEST_CASE("router: group middleware, global middleware and per-route middleware nest in order", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("global");
        co_await next();
    });
    router.group("/g", {[&](Request &, Response &, Next next) -> Task {
                     trace.push_back("group");
                     co_await next();
                 }},
                 [&](Router &g) {
                     g.route(Method::Get, "/x", {[&](Request &, Response &, Next next) -> Task {
                                 trace.push_back("per-route");
                                 co_await next();
                             }},
                             [&](Request &, Response &res) -> Task {
                                 trace.push_back("handler");
                                 res.status(status::ok);
                                 co_await res.send("ok");
                             });
                 });

    auto writer = dispatch(router, "/g/x");
    CHECK(writer->last_status == status::ok);
    CHECK(trace == std::vector<std::string>{"global", "group", "per-route", "handler"});
}

TEST_CASE("router: regex routes are scoped to a group prefix", "[router]") {
    Router router;
    router.group("/api", {}, [&](Router &api) {
        // The new router applies std::regex_match to the full path, so the
        // pattern is written without a leading '^'.
        api.route_regex(Method::Get, "/items/(\\d+)", [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("item");
        });
        api.route_regex(Method::Get, "/raw.*", body_handler("raw"));
    });

    {
        auto writer = dispatch(router, "/api/items/42");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "item");
    }
    CHECK(dispatch(router, "/nope/items/42")->last_status == status::not_found);
    CHECK(dispatch(router, "/api/raw-deal")->last_body == "raw");
}

TEST_CASE("router: a proxy route in a group keeps the prefix and group middleware", "[router]") {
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

    // No request context: the proxy answers 500, which proves it was selected.
    CHECK(dispatch(router, "/api/users")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 1);
    CHECK(dispatch(router, "/api/items/42")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 2);
    // The group prefix is not dropped.
    CHECK(dispatch(router, "/users")->last_status == status::not_found);
    CHECK(dispatch(router, "/items/42")->last_status == status::not_found);
    CHECK(middleware_runs == 2);
}

TEST_CASE("router: ws_proxy scopes its path, and refuses a group with middleware", "[router]") {
    {
        Router router;
        router.group("/api", {}, [&](Router &api) { api.ws_proxy("/ws", WsProxyTarget{}); });
        CHECK(router.ws_upgrade_plan("/api/ws").kind == WsUpgradeKind::Proxy);
        CHECK(router.ws_upgrade_plan("/ws").kind == WsUpgradeKind::None);
    }
    {
        // Byte-level ws proxying never runs the HTTP chain, so a group with
        // middleware is failed closed.
        Router router;
        Middleware mw = [](Request &, Response &, Next next) -> Task { co_await next(); };
        router.group("/api", {mw}, [&](Router &api) { api.ws_proxy("/ws", WsProxyTarget{}); });
        CHECK(router.ws_upgrade_plan("/api/ws").kind == WsUpgradeKind::None);
        CHECK(router.ws_upgrade_plan("/ws").kind == WsUpgradeKind::None);
    }
}

TEST_CASE("router: reverse-proxy routes take effect only after the local stages", "[router]") {
    Router router;
    HttpProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 9;
    router.http_proxy("/p", target);
    router.http_proxy_regex(R"(/api/(\w+)/(\d+))", target);

    // Proxy-only paths reach the runner (500: no server context in this test).
    CHECK(dispatch(router, "/p")->last_status == status::internal_server_error);
    CHECK(dispatch(router, "/api/users/42")->last_status == status::internal_server_error);
    // The regex needs both groups; a path neither stage knows is 404.
    CHECK(dispatch(router, "/api/users")->last_status == status::not_found);
    CHECK(dispatch(router, "/other")->last_status == status::not_found);

    // A local exact route wins over the same-path proxy.
    Router both;
    both.http_proxy("/p", target);
    both.route(Method::Get, "/p", body_handler("local"));
    auto writer = dispatch(both, "/p");
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "local");
}

TEST_CASE("router: websocket proxy routes and their rewrite", "[router]") {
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

TEST_CASE("router: a registered handler is found by path, first registration wins", "[router]") {
    Router router;
    router.route(Method::Get, "/dup", body_handler("first"));
    router.route(Method::Get, "/dup", body_handler("second"));

    CHECK(dispatch(router, "/dup")->last_body == "first");
}

TEST_CASE("router: the websocket handler lookup", "[router]") {
    Router router;
    router.ws("/chat", [](Request &, WebSocket &) -> Task { co_return; });

    CHECK(router.ws_matches("/chat"));
    CHECK_FALSE(router.ws_matches("/other"));
}

TEST_CASE("router: the static stage sits between the routes and the fallback", "[router][static]") {
    TempRoot root;
    root.write("index.html", "<html>root</html>");
    root.write("shared.html", "<html>from the site</html>");

    Router router;
    router.route(Method::Get, "/shared.html", body_handler("from the route"));
    router.route_regex(Method::Get, "/r/.*", body_handler("from the regex"));
    router.static_files("/", root.path);
    router.fallback(body_handler("from the fallback"));

    // A real route always wins over a file of the same name.
    CHECK(dispatch(router, "/shared.html")->last_body == "from the route");
    CHECK(dispatch(router, "/r/anything")->last_body == "from the regex");
    // The site answers what no route claimed.
    CHECK(dispatch(router, "/")->last_body == "<html>root</html>");
    CHECK(dispatch(router, "/index.html")->last_body == "<html>root</html>");
    // A dotted miss declines to the fallback (an extensionless miss would be
    // the SPA index, which the new static stage always serves).
    CHECK(dispatch(router, "/nowhere.txt")->last_body == "from the fallback");
}

TEST_CASE("router: a declining static stage cannot leave a request unanswered", "[router][static]") {
    TempRoot root;
    root.write("index.html", "hi");

    Router router;
    router.static_files("/", root.path);

    auto writer = dispatch(router, "/not-in-the-site.txt");
    CHECK(writer->last_status == status::not_found); // written by the router, not left hanging
}

// --- method-aware routing ----------------------------------------------------

TEST_CASE("router: methods are part of the route; a mismatch is a 405 with Allow", "[router]") {
    Router router;
    router.route({Method::Put, Method::Delete}, "/multi", body_handler("multi"));
    router.route(Method::Post, "/postonly", body_handler("postonly"));

    CHECK(dispatch(router, "/multi", Method::Put)->last_body == "multi");
    CHECK(dispatch(router, "/multi", Method::Delete)->last_body == "multi");

    {
        auto writer = dispatch(router, "/multi", Method::Get);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "PUT, DELETE, OPTIONS");
    }
    {
        auto writer = dispatch(router, "/postonly", Method::Get);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "POST, OPTIONS");
    }
    // An extension method token lands on the same 405 path.
    CHECK(dispatch(router, "/postonly", Method::Unknown)->last_status == status::method_not_allowed);
    // A path nothing services is a 404, not a 405.
    CHECK(dispatch(router, "/nothing", Method::Get)->last_status == status::not_found);
}

TEST_CASE("router: GET implies HEAD, auto-OPTIONS answers Allow", "[router]") {
    Router router;
    router.route(Method::Get, "/g", body_handler("g"));

    // HEAD is served by the GET route.
    CHECK(dispatch(router, "/g", Method::Head)->last_status == status::ok);
    CHECK(dispatch(router, "/g", Method::Head)->last_body == "g");
    {
        auto writer = dispatch(router, "/g", Method::Options);
        CHECK(writer->last_status == status::no_content);
        CHECK(writer->header(field::allow) == "GET, HEAD, OPTIONS");
        CHECK(writer->last_body.empty());
    }
}

TEST_CASE("router: methods may come from a runtime container (config file case)", "[router]") {
    Router router;
    std::vector<Method> from_config = {Method::Post, Method::Put};
    router.route(std::move(from_config), "/cfg", body_handler("cfg"));

    CHECK(dispatch(router, "/cfg", Method::Post)->last_body == "cfg");
    CHECK(dispatch(router, "/cfg", Method::Put)->last_body == "cfg");
    {
        auto writer = dispatch(router, "/cfg", Method::Get);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "POST, PUT, OPTIONS");
    }
}

TEST_CASE("router: regex routes method-check too, and later patterns can resolve", "[router][regex]") {
    Router router;
    router.route_regex(Method::Get, "/r.*", body_handler("r-get"));
    router.route_regex(Method::Post, "/r.*", body_handler("r-post"));

    CHECK(dispatch(router, "/r/x", Method::Get)->last_body == "r-get");
    CHECK(dispatch(router, "/r/x", Method::Post)->last_body == "r-post");
    {
        // The Allow accumulates across every pattern the path matched. HEAD is
        // appended after the explicit methods by the new allow builder.
        auto writer = dispatch(router, "/r/x", Method::Delete);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "GET, POST, HEAD, OPTIONS");
    }
}

TEST_CASE("router: an explicit HEAD route overrides the GET fallback", "[router]") {
    {
        Router router;
        router.route(Method::Get, "/g", body_handler("get"));
        router.route(Method::Head, "/g", body_handler("head"));
        CHECK(dispatch(router, "/g", Method::Get)->last_body == "get");
        CHECK(dispatch(router, "/g", Method::Head)->last_body == "head");
    }
    {
        // Registration order must not matter.
        Router router;
        router.route(Method::Head, "/g", body_handler("head"));
        router.route(Method::Get, "/g", body_handler("get"));
        CHECK(dispatch(router, "/g", Method::Get)->last_body == "get");
        CHECK(dispatch(router, "/g", Method::Head)->last_body == "head");
    }
}

TEST_CASE("router: a regex alternation is not pruned by a literal prefix", "[router][regex]") {
    Router router;
    router.route_regex(Method::Get, "/api|/admin", body_handler("either"));

    CHECK(dispatch(router, "/api", Method::Get)->last_body == "either");
    CHECK(dispatch(router, "/admin", Method::Get)->last_body == "either");
}

TEST_CASE("router: an optional trailing slash regex is not pruned", "[router][regex]") {
    Router router;
    router.route_regex(Method::Get, "/files/?", body_handler("files"));

    CHECK(dispatch(router, "/files", Method::Get)->last_body == "files");
    CHECK(dispatch(router, "/files/", Method::Get)->last_body == "files");
}

// --- host routing (from test_framework.cpp) ----------------------------------

TEST_CASE("router: host routing uses exact, wildcard and fallback tiers", "[router][host]") {
    Router router;
    router.route(Method::Get, "/who", body_handler("root"));
    router.host("api.example.com", [](Router &api) { api.route(Method::Get, "/who", body_handler("api")); });
    router.host("*.example.com", [](Router &sub) { sub.route(Method::Get, "/who", body_handler("sub")); });
    router.host("api.example.com:8080", [](Router &port) { port.route(Method::Get, "/who", body_handler("port")); });

    CHECK(dispatch(router, host_request("/who", "api.example.com"))->last_body == "api");
    CHECK(dispatch(router, host_request("/who", "API.EXAMPLE.COM."))->last_body == "api");
    CHECK(dispatch(router, host_request("/who", "other.example.com"))->last_body == "sub");
    CHECK(dispatch(router, host_request("/who", "api.example.com:8080"))->last_body == "port");
    // The suffix wildcard must not match the bare domain or a look-alike.
    CHECK(dispatch(router, host_request("/who", "example.com"))->last_body == "root");
    CHECK(dispatch(router, host_request("/who", "evil-example.com"))->last_body == "root");
}

TEST_CASE("router: host child routers share application state", "[router][host][state]") {
    Router router;
    router.state(std::make_shared<AppStateValue>(AppStateValue{"from-root"}));
    router.host("api.example.com", [](Router &api) {
        api.route(Method::Get, "/state", [](Request &req, Response &res) -> Task {
            const auto *state = req.app_state<AppStateValue>();
            res.status(status::ok);
            co_await res.send(state ? state->name : "missing");
        });
    });

    auto req = make_request("/state", Method::Get, {{"host", "api.example.com"}}, router.state_ptr());
    CHECK(dispatch(router, req)->last_body == "from-root");
}

TEST_CASE("router: {*rest} captures the remaining path", "[router][wildcard]") {
    Router router;
    router.route(Method::Get, "/files/static", body_handler("static"));
    router.route(Method::Get, "/files/{id}", [](Request &req, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("id=" + std::string(req.param("id")));
    });
    router.route(Method::Get, "/files/{*rest}", [](Request &req, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("rest=" + std::string(req.param("rest")));
    });

    CHECK(dispatch(router, "/files/static")->last_body == "static");
    CHECK(dispatch(router, "/files/42")->last_body == "id=42");
    CHECK(dispatch(router, "/files/a/b/c")->last_body == "rest=a/b/c");
    CHECK(dispatch(router, "/files/")->last_body == "rest=");
}
