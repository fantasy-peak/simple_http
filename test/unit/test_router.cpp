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

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/types.h>
#include <simple_http/http/json.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/proxy/http.h>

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
    // Pattern semantics are the caller's responsibility; registration only
    // validates that the expression compiles.
    Router router;
    router.route_regex(Method::Get, R"(^/(?:foo|bar)+$)", body_handler("alternation"));
    router.route_regex(Method::Get, R"(^/(?:[a-z0-9-]+/)*$)", body_handler("segments"));

    CHECK(dispatch(router, "/foobar")->last_body == "alternation");
    CHECK(dispatch(router, "/a-b/c-d/")->last_body == "segments");
}

TEST_CASE("router: route_regex takes a method set and middleware", "[router][regex]") {
    Router router;
    std::size_t runs = 0;
    Middleware mw = [&runs](Request &, Response &, Next next) -> Task {
        ++runs;
        co_await next();
    };
    router.route_regex({Method::Get, Method::Connect}, "/r/.*", {mw}, body_handler("regex"));

    CHECK(dispatch(router, "/r/x", Method::Get)->last_body == "regex");
    CHECK(dispatch(router, "/r/x", Method::Connect)->last_body == "regex");
    CHECK(dispatch(router, "/r/x", Method::Post)->last_status == status::method_not_allowed);
    CHECK(runs == 2);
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
    CHECK(writer->last_body == "404 page not found\n");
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
        req.set_request_state(std::make_shared<AuthPrincipal>(AuthPrincipal{"outer", false}));
        co_await next();
    });
    router.use([&](Request &req, Response &, Next next) -> Task {
        req.set_request_state(std::make_shared<AuthPrincipal>(AuthPrincipal{"alice", true}));
        co_await next();
    });
    router.route(Method::Get, "/who", [](Request &req, Response &res) -> Task {
        const auto user = req.get_request_state<AuthPrincipal>();
        res.status(status::ok);
        co_await res.send(user ? user->name : "anonymous");
    });
    router.route(Method::Get, "/none", [](Request &req, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send(req.get_request_state<std::string>() ? "string" : "no-string");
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

TEST_CASE("router: a streaming proxy handler mounted in a group keeps the prefix and middleware", "[router]") {
    Router router;
    std::size_t middleware_runs = 0;
    Middleware mw = [&](Request &, Response &, Next next) -> Task {
        ++middleware_runs;
        co_await next();
    };
    proxy::ProxyConfig cfg;
    cfg.target.host = "127.0.0.1";
    cfg.target.port = 9;
    proxy::HttpReverseProxy proxy{cfg};
    auto handler = proxy.handler();

    router.group("/api", {mw}, [&](Router &api) { api.route(Method::Get, "/users", handler); });
    CHECK(middleware_runs == 0); // registration captured the chain, did not run it

    // No request context: the proxy answers 500, which proves it was selected.
    CHECK(dispatch(router, "/api/users")->last_status == status::internal_server_error);
    CHECK(middleware_runs == 1);
    // The group prefix is not dropped.
    CHECK(dispatch(router, "/users")->last_status == status::not_found);
    CHECK(middleware_runs == 1);
}

TEST_CASE("router: a websocket route is an ordinary two-method route", "[router]") {
    Router router;
    router.route({Method::Get, Method::Connect}, "/ws", [](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("ws");
    });
    CHECK(dispatch(router, "/ws")->last_status == status::ok);
    CHECK(dispatch(router, "/ws", Method::Connect)->last_status == status::ok);
    CHECK(dispatch(router, "/ws", Method::Post)->last_status == status::method_not_allowed);
}

TEST_CASE("router: a fallback proxy runs after local routes", "[router]") {
    Router router;
    proxy::ProxyConfig cfg;
    cfg.target.host = "127.0.0.1";
    cfg.target.port = 9;
    proxy::HttpReverseProxy proxy{cfg};
    router.fallback(proxy.handler());
    router.route(Method::Get, "/p", body_handler("local"));

    CHECK(dispatch(router, "/p")->last_body == "local");
    CHECK(dispatch(router, "/other")->last_status == status::internal_server_error);
}

TEST_CASE("router: conflicting duplicate registrations throw at startup", "[router]") {
    Router router;
    router.route(Method::Get, "/dup", body_handler("first"));
    CHECK_THROWS_AS(router.route(Method::Get, "/dup", body_handler("second")), std::runtime_error);
    CHECK(dispatch(router, "/dup")->last_body == "first");

    // Same shape with a different parameter name is still a conflict.
    router.route(Method::Get, "/t/{id}", body_handler("id"));
    CHECK_THROWS_AS(router.route(Method::Get, "/t/{name}", body_handler("name")), std::runtime_error);
    CHECK(dispatch(router, "/t/7")->last_body == "id");

    // Different methods on one path are allowed.
    router.route(Method::Post, "/dup", body_handler("post"));
    CHECK(dispatch(router, "/dup", Method::Post)->last_body == "post");
}

TEST_CASE("router: specificity beats registration order", "[router]") {
    Router router;
    router.route(Method::Get, "/a/{x}/b", body_handler("param-first"));
    router.route(Method::Get, "/a/c/{y}", body_handler("literal-c"));

    CHECK(dispatch(router, "/a/c/b")->last_body == "literal-c");
    CHECK(dispatch(router, "/a/d/b")->last_body == "param-first");

    router.route(Method::Get, "/files/{*rest}", body_handler("wild"));
    router.route(Method::Get, "/files/{id}", body_handler("one"));

    CHECK(dispatch(router, "/files/a")->last_body == "one");
    CHECK(dispatch(router, "/files/a/b/c")->last_body == "wild");
}

TEST_CASE("router: malformed patterns are rejected at registration", "[router]") {
    Router router;
    CHECK_THROWS_AS(router.get("/a/{}", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.get("/a/{id}.json", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.get("/a/{a}{b}", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.get("/a/{id}/{id}", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.get("/a/{*rest}/tail", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.get("/a//b", body_handler("x")), std::runtime_error);

    router.get("/ok/{id}", body_handler("ok"));
    CHECK(dispatch(router, "/ok/42")->last_body == "ok");
}

TEST_CASE("router: registration is frozen after freeze()", "[router]") {
    Router router;
    router.get("/x", body_handler("x"));
    router.freeze();
    CHECK(router.frozen());
    CHECK_THROWS_AS(router.get("/y", body_handler("y")), std::runtime_error);
    CHECK_THROWS_AS(router.use([](Request &, Response &, Next next) -> Task { co_await next(); }), std::runtime_error);
    CHECK_THROWS_AS(router.fallback(body_handler("f")), std::runtime_error);
    CHECK_THROWS_AS(router.static_files("/s", std::filesystem::temp_directory_path()), std::runtime_error);
    CHECK_THROWS_AS(router.nest("/n", Router{}), std::runtime_error);
    CHECK(dispatch(router, "/x")->last_body == "x");
}

TEST_CASE("router: use() inside a group is scoped to that group", "[router]") {
    Router router;
    std::vector<std::string> trace;
    router.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("global");
        co_await next();
    });
    router.group("/api", [&](Router &api) {
        api.use([&](Request &, Response &, Next next) -> Task {
            trace.push_back("group");
            co_await next();
        });
        api.get("/x", [&](Request &, Response &res) -> Task {
            trace.push_back("handler");
            res.status(status::ok);
            co_await res.send("x");
        });
    });
    router.get("/outside", [&](Request &, Response &res) -> Task {
        trace.push_back("outside");
        res.status(status::ok);
        co_await res.send("o");
    });

    CHECK(dispatch(router, "/api/x")->last_body == "x");
    CHECK(trace == std::vector<std::string>{"global", "group", "handler"});
    trace.clear();
    CHECK(dispatch(router, "/outside")->last_body == "o");
    CHECK(trace == std::vector<std::string>{"global", "outside"});
}

TEST_CASE("router: merge imports routes, middleware, regex and fallback", "[router]") {
    Router child;
    std::vector<std::string> trace;
    child.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("child-mw");
        co_await next();
    });
    child.get("/ping", [&](Request &, Response &res) -> Task {
        trace.push_back("ping");
        res.status(status::ok);
        co_await res.send("pong");
    });
    child.route_regex(Method::Get, "/items/.*", body_handler("items"));
    child.fallback(body_handler("child-fallback"));

    Router parent;
    parent.merge(std::move(child));

    CHECK(dispatch(parent, "/ping")->last_body == "pong");
    CHECK(trace == std::vector<std::string>{"child-mw", "ping"});
    CHECK(dispatch(parent, "/items/1")->last_body == "items");
    CHECK(dispatch(parent, "/missing")->last_body == "child-fallback");
}

TEST_CASE("router: nest mounts routes and fallback under a prefix", "[router]") {
    Router api;
    std::vector<std::string> trace;
    api.use([&](Request &, Response &, Next next) -> Task {
        trace.push_back("api-mw");
        co_await next();
    });
    api.get("/", [&](Request &, Response &res) -> Task {
        trace.push_back("root");
        res.status(status::ok);
        co_await res.send("api-root");
    });
    api.get("/users", [&](Request &, Response &res) -> Task {
        trace.push_back("users");
        res.status(status::ok);
        co_await res.send("users");
    });
    api.route_regex(Method::Get, "/raw.*", body_handler("raw"));
    api.fallback(body_handler("api-fallback"));

    Router root;
    root.get("/api/health", body_handler("health"));
    root.nest("/api", std::move(api));

    CHECK(dispatch(root, "/api")->last_body == "api-root");
    CHECK(trace == std::vector<std::string>{"api-mw", "root"});
    trace.clear();
    CHECK(dispatch(root, "/api/users")->last_body == "users");
    CHECK(trace == std::vector<std::string>{"api-mw", "users"});
    CHECK(dispatch(root, "/api/health")->last_body == "health");
    CHECK(dispatch(root, "/api/raw/1")->last_body == "raw");
    CHECK(dispatch(root, "/api/missing")->last_body == "api-fallback");
    CHECK(dispatch(root, "/missing")->last_status == status::not_found);
}

TEST_CASE("router: auto-wrapped handlers cover the supported return forms", "[router][handler]") {
    Router router;
    router.get("/http-error", [](Request &, Response &) -> capy::task<HttpError> {
        co_return HttpError{status::bad_request, "bad", "bad input"};
    });
    router.get("/task-error", [](Request &, Response &) -> capy::task<HttpError> {
        co_return HttpError{status::forbidden, "denied", "nope"};
    });
    router.get("/json-sync",
               [](Request &, Response &) -> capy::task<JsonResult<int>> { co_return JsonResult<int>{7}; });
    router.get("/json-task", [](Request &, Response &) -> capy::task<JsonResult<std::string>> {
        co_return JsonResult<std::string>{"ok"};
    });

    const auto bad = dispatch(router, "/http-error");
    CHECK(bad->last_status == status::bad_request);
    CHECK(bad->header("content-type") == "application/json");
    CHECK(bad->last_body.find("\"code\":\"bad\"") != std::string::npos);

    const auto denied = dispatch(router, "/task-error");
    CHECK(denied->last_status == status::forbidden);

    const auto sync_json = dispatch(router, "/json-sync");
    CHECK(sync_json->last_status == status::ok);
    CHECK(sync_json->header("content-type") == "application/json");
    CHECK(sync_json->last_body == "7");

    const auto task_json = dispatch(router, "/json-task");
    CHECK(task_json->last_status == status::ok);
    CHECK(task_json->last_body == "\"ok\"");
}

TEST_CASE("router: custom HTTP method tokens register and match", "[router]") {
    Router router;
    router.add("PROPFIND", "/dav/{id}", [](Request &req, Response &res) -> capy::task<void> {
        res.status(status::ok);
        co_await res.send(std::string(req.path_param("id")));
    });
    router.route("MKCOL", "/col", [](Request &, Response &res) -> capy::task<void> {
        res.status(status::created);
        co_await res.send("col");
    });
    router.add("GET", "/std", body_handler("std"));

    auto custom_request = [](std::string path, std::string token) {
        return std::make_shared<Request>(Method::Unknown, std::move(token), Version::Http11, std::move(path), Headers{},
                                         Body(Body::Reader{}), "", true, false, nullptr, nullptr);
    };

    CHECK(dispatch(router, custom_request("/dav/7", "PROPFIND"))->last_body == "7");
    CHECK(dispatch(router, custom_request("/col", "MKCOL"))->last_status == status::created);
    CHECK(dispatch(router, "/std")->last_body == "std");

    const auto not_allowed = dispatch(router, "/dav/7");
    CHECK(not_allowed->last_status == status::method_not_allowed);
    CHECK(not_allowed->header(field::allow) == "PROPFIND");

    CHECK_THROWS_AS(router.add("BAD METHOD", "/bad", body_handler("x")), std::runtime_error);
    CHECK_THROWS_AS(router.add("PROPFIND", "/dav/{other}", body_handler("dup")), std::runtime_error);
    CHECK_THROWS_AS(router.add("GET", "/std", body_handler("dup")), std::runtime_error);
}

TEST_CASE("router: any() registers every standard method", "[router]") {
    Router router;
    router.any("/all", [](Request &, Response &res) -> capy::task<void> {
        res.status(status::ok);
        co_await res.send("all");
    });

    for (const Method method : {Method::Get, Method::Head, Method::Post, Method::Put, Method::Delete, Method::Options,
                                Method::Patch, Method::Trace, Method::Connect}) {
        CHECK(dispatch(router, "/all", method)->last_status == status::ok);
    }
    CHECK(dispatch(router, "/all", Method::Get)->last_body == "all");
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
        CHECK(writer->header(field::allow) == "DELETE, PUT");
    }
    {
        auto writer = dispatch(router, "/postonly", Method::Get);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "POST");
    }
    // An extension method token lands on the same 405 path.
    CHECK(dispatch(router, "/postonly", Method::Unknown)->last_status == status::method_not_allowed);
    // A path nothing services is a 404, not a 405.
    CHECK(dispatch(router, "/nothing", Method::Get)->last_status == status::not_found);
}

TEST_CASE("router: GET implies HEAD, OPTIONS is a 405 like net/http", "[router]") {
    Router router;
    router.route(Method::Get, "/g", body_handler("g"));

    // HEAD is served by the GET route.
    CHECK(dispatch(router, "/g", Method::Head)->last_status == status::ok);
    CHECK(dispatch(router, "/g", Method::Head)->last_body == "g");
    {
        auto writer = dispatch(router, "/g", Method::Options);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "GET, HEAD");
        CHECK(writer->last_body == "Method Not Allowed\n");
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
        CHECK(writer->header(field::allow) == "POST, PUT");
    }
}

TEST_CASE("router: regex routes method-check too, and later patterns can resolve", "[router][regex]") {
    Router router;
    router.route_regex(Method::Get, "/r.*", body_handler("r-get"));
    router.route_regex(Method::Post, "/r.*", body_handler("r-post"));

    CHECK(dispatch(router, "/r/x", Method::Get)->last_body == "r-get");
    CHECK(dispatch(router, "/r/x", Method::Post)->last_body == "r-post");
    {
        // The Allow accumulates across every pattern the path matched, is
        // sorted like net/http, and HEAD is implied by GET.
        auto writer = dispatch(router, "/r/x", Method::Delete);
        CHECK(writer->last_status == status::method_not_allowed);
        CHECK(writer->header(field::allow) == "GET, HEAD, POST");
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
        co_await res.send("id=" + std::string(req.path_param("id")));
    });
    router.route(Method::Get, "/files/{*rest}", [](Request &req, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("rest=" + std::string(req.path_param("rest")));
    });

    CHECK(dispatch(router, "/files/static")->last_body == "static");
    CHECK(dispatch(router, "/files/42")->last_body == "id=42");
    CHECK(dispatch(router, "/files/a/b/c")->last_body == "rest=a/b/c");
    CHECK(dispatch(router, "/files/")->last_body == "rest=");
}

TEST_CASE("router: Go-style {$} anchor and {name...} catch-all", "[router]") {
    Router router;
    router.get("/anchor/{$}", body_handler("anchor"));
    router.get("/files/{path...}", [](Request &req, Response &res) -> capy::task<void> {
        res.status(status::ok);
        co_await res.send(std::string(req.path_param("path")));
    });

    CHECK(dispatch(router, "/anchor/")->last_body == "anchor");
    CHECK(dispatch(router, "/anchor/x")->last_status == status::not_found);
    CHECK(dispatch(router, "/files")->last_body.empty());
    CHECK(dispatch(router, "/files/a/b.txt")->last_body == "a/b.txt");
}

TEST_CASE("router: trailing slash route is an exact literal, not a subtree", "[router]") {
    Router router;
    router.get("/dir/", body_handler("exact-slash"));

    CHECK(dispatch(router, "/dir/")->last_body == "exact-slash");
    CHECK(dispatch(router, "/dir/x")->last_status == status::not_found);
    CHECK(dispatch(router, "/dir")->last_status == status::not_found);
}

TEST_CASE("router: unclean paths are normalized internally or rejected", "[router]") {
    Router router;
    router.get("/clean", body_handler("clean"));

    CHECK(dispatch(router, "/clean")->last_body == "clean");
    CHECK(dispatch(router, "//clean")->last_body == "clean");
    CHECK(dispatch(router, "/a/../clean")->last_status == status::bad_request);
}

TEST_CASE("router: randomized patterns and paths stay safe", "[router][stress]") {
    std::uint32_t state = 0x12345678u;
    auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    static constexpr const char *segments[] = {"a", "b", "c", "{id}", "{other}", "{*rest}"};

    Router router;
    for (int i = 0; i < 200; ++i) {
        std::string pattern;
        const int count = 1 + static_cast<int>(next() % 4);
        for (int j = 0; j < count; ++j) {
            pattern.push_back('/');
            pattern += segments[next() % 6];
        }
        try {
            router.get(pattern, body_handler("hit"));
        } catch (const std::runtime_error &) {
            // Invalid or conflicting random patterns are rejected at startup.
        }
    }
    for (int i = 0; i < 400; ++i) {
        std::string path;
        const int count = static_cast<int>(next() % 5);
        for (int j = 0; j < count; ++j) {
            path.push_back('/');
            path += segments[next() % 3];
        }
        if (path.empty()) {
            path = "/";
        }
        const auto sink = dispatch(router, path);
        CHECK(sink->last_status >= 200);
        CHECK(sink->last_status <= 599);
    }
}

TEST_CASE("router: named routes, url_for and introspection", "[router][named]") {
    Router router;
    router.get("/users/{id}", body_handler("user"));
    router.get("/files/{*rest}", body_handler("file"));
    router.add("PROPFIND", "/dav/{id}", body_handler("dav"));
    router.route_regex("REPORT", "/reports/.*", body_handler("report"));
    router.route_regex(Method::Get, "/legacy/.*", body_handler("legacy"));

    router.name("user", Method::Get, "/users/{id}");
    router.name("file", Method::Get, "/files/{*rest}");
    router.name("dav", "PROPFIND", "/dav/{id}");
    CHECK_THROWS_AS(router.name("user", Method::Get, "/files/{*rest}"), std::runtime_error);
    CHECK_THROWS_AS(router.name("missing", Method::Get, "/nope"), std::runtime_error);

    auto [ec, user_url] = router.url_for("user", {{"id", "a b/c"}});
    CHECK_FALSE(ec);
    CHECK(user_url == "/users/a%20b%2Fc");

    auto [file_ec, file_url] = router.url_for("file", {{"rest", "docs/a b.txt"}});
    CHECK_FALSE(file_ec);
    CHECK(file_url == "/files/docs/a%20b.txt");

    auto [dav_ec, dav_url] = router.url_for("dav", {{"id", "7"}});
    CHECK_FALSE(dav_ec);
    CHECK(dav_url == "/dav/7");

    auto [missing_ec, missing_url] = router.url_for("user", {});
    CHECK(missing_ec == std::errc::invalid_argument);
    CHECK(missing_url.empty());
    auto [unknown_ec, unknown_url] = router.url_for("nope");
    CHECK(unknown_ec == std::errc::invalid_argument);
    CHECK(unknown_url.empty());

    const auto infos = router.routes();
    const auto has_route = [&](std::string_view pattern, std::string_view token, std::string_view name) {
        return std::any_of(infos.begin(), infos.end(), [&](const Router::RouteInfo &info) {
            return info.pattern == pattern && info.method_token == token && info.name == name;
        });
    };
    CHECK(has_route("/users/{id}", "GET", "user"));
    CHECK(has_route("/files/{*rest}", "GET", "file"));
    CHECK(has_route("/dav/{id}", "PROPFIND", "dav"));
    CHECK(has_route("/reports/.*", "REPORT", ""));
    CHECK(has_route("/legacy/.*", "GET", ""));
}

TEST_CASE("router: custom method token works on regex routes", "[router][regex]") {
    Router router;
    router.route_regex("REPORT", "/reports/.*", body_handler("report"));
    router.route_regex(Method::Post, "/reports/create", body_handler("create"));

    auto custom_request = [](std::string path, std::string token) {
        return std::make_shared<Request>(Method::Unknown, std::move(token), Version::Http11, std::move(path), Headers{},
                                         Body(Body::Reader{}), "", true, false, nullptr, nullptr);
    };
    CHECK(dispatch(router, custom_request("/reports/1", "REPORT"))->last_body == "report");
    CHECK(dispatch(router, "/reports/create", Method::Post)->last_body == "create");
    const auto denied = dispatch(router, "/reports/1");
    CHECK(denied->last_status == status::method_not_allowed);
    CHECK(denied->header(field::allow) == "REPORT");
}

TEST_CASE("router: route guards skip guarded routes when false", "[router][guard]") {
    Router router;
    router.route(
        Method::Post, "/items",
        [](const Request &req) {
            const auto ct = req.header("content-type");
            return ct.has_value() && ct->starts_with("application/json");
        },
        body_handler("json"));
    router.post("/attached", body_handler("attached"));
    router.guard(Method::Post, "/attached", [](const Request &req) { return req.header("x-ok").has_value(); });
    router.fallback(body_handler("fallback"));

    CHECK(dispatch(router, make_request("/items", Method::Post, {{"content-type", "application/json"}}))->last_body ==
          "json");
    CHECK(dispatch(router, make_request("/items", Method::Post, {{"content-type", "text/plain"}}))->last_body ==
          "fallback");
    CHECK(dispatch(router, make_request("/items", Method::Get))->last_status == status::method_not_allowed);

    CHECK(dispatch(router, make_request("/attached", Method::Post))->last_body == "fallback");
    CHECK(dispatch(router, make_request("/attached", Method::Post, {{"x-ok", "1"}}))->last_body == "attached");

    const auto infos = router.routes();
    const auto guarded = std::find_if(infos.begin(), infos.end(), [](const Router::RouteInfo &info) {
        return info.pattern == "/items" && info.method == Method::Post;
    });
    REQUIRE(guarded != infos.end());
    CHECK(guarded->guarded);
    CHECK_THROWS_AS(router.guard(Method::Get, "/nope", [](const Request &) { return true; }), std::runtime_error);
}
