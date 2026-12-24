// handler/cors.h: the built-in CORS policy (assertions preserved).

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/middleware.h>

using namespace simple_http;
using middleware::CorsConfig;

namespace {

inline const std::vector<Method> any_methods{};

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;
    bool sent_bodyless = false;

    capy::task<Error> send_head(int status_code, Headers fields, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        last_status = status_code;
        last_headers = std::move(fields);
        sent_bodyless = bodyless;
        if (content_length.has_value()) {
            last_headers.add("content-length", std::to_string(*content_length));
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

struct TestRouter {
    Router router;

    void use(Middleware mw) { router.use(std::move(mw)); }
    void cors(CorsConfig cfg) { router.use(middleware::cors(std::move(cfg))); }
    void route(const std::vector<Method> &methods, std::string path, Handler handler) {
        if (methods.empty()) {
            for (const Method method : {Method::Get, Method::Post, Method::Put, Method::Delete, Method::Patch,
                                        Method::Options, Method::Head}) {
                router.add(method, path, handler);
            }
        } else {
            for (const Method method : methods) {
                router.add(method, path, handler);
            }
        }
    }
};

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get) {
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     Headers{}, Body(Body::Reader{}), "", false);
}

Handler flag_handler(bool &ran, std::string body = "real") {
    return [&ran, body = std::move(body)](Request &, Response &res) -> Task {
        ran = true;
        res.status(status::ok);
        co_await res.send(body);
    };
}

capy::task<> run_dispatch(TestRouter &router, Request &req, Response &res) {
    co_await router.router.dispatch(req, res);
}

std::shared_ptr<CaptureSink> dispatch(TestRouter &router, std::shared_ptr<Request> req) {
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, false);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

void add_origin(const std::shared_ptr<Request> &req, std::string origin = "https://app.example") {
    req->headers().add_lower("origin", std::move(origin));
}

void make_preflight(const std::shared_ptr<Request> &req, std::string method = "POST") {
    req->set_method(Method::Options);
    add_origin(req);
    req->headers().add_lower("access-control-request-method", std::move(method));
}

} // namespace

TEST_CASE("cors: a preflight is answered 204 and never reaches the route", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    make_preflight(req);
    auto writer = dispatch(router, req);

    CHECK(writer->last_status == status::no_content);
    CHECK(writer->sent_bodyless); // no framing: a body on keep-alive would desync
    CHECK(writer->last_body.empty());
    CHECK(writer->header(field::access_control_allow_origin) == "*");
    CHECK(writer->header(field::access_control_allow_methods) == "POST");
    CHECK_FALSE(writer->has_header(field::access_control_allow_credentials));
    CHECK_FALSE(ran);
}

TEST_CASE("cors: a preflight for an unregistered path is still 204", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});

    auto req = make_request("/nowhere");
    make_preflight(req);
    auto writer = dispatch(router, req);

    // The whole point: routing would have answered 404.
    CHECK(writer->last_status == status::no_content);
    CHECK(writer->header(field::access_control_allow_origin) == "*");
}

TEST_CASE("cors: a plain OPTIONS is not a preflight", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api", Method::Options);
    add_origin(req); // Origin, but no Access-Control-Request-Method
    auto writer = dispatch(router, req);

    // rs/cors only treats OPTIONS + Access-Control-Request-Method as a
    // preflight; a bare OPTIONS is an ordinary cross-origin request.
    CHECK(writer->last_status == status::ok);
    CHECK(ran);
    CHECK_FALSE(writer->sent_bodyless);
    CHECK(writer->header(field::access_control_allow_origin) == "*");
    CHECK(writer->header(field::vary) == "Origin");
}

// --- the Origin gate --------------------------------------------------------

TEST_CASE("cors: no Origin means no CORS headers", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto writer = dispatch(router, make_request("/api"));

    CHECK(ran);
    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    // rs/cors always varies on Origin, even when no grant is emitted.
    CHECK(writer->header(field::vary) == "Origin");
}

TEST_CASE("cors: an empty Origin is ignored", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});

    auto req = make_request("/api");
    add_origin(req, "");
    auto writer = dispatch(router, req);

    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
}

// --- the actual request -----------------------------------------------------

TEST_CASE("cors: an actual request gets the headers and the route still runs", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    add_origin(req);
    auto writer = dispatch(router, req);

    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "real");
    CHECK(ran);
    CHECK(writer->header(field::access_control_allow_origin) == "*");
    // rs/cors always varies on Origin, even for "*".
    CHECK(writer->header(field::vary) == "Origin");
    CHECK_FALSE(writer->has_header(field::access_control_allow_credentials));
}

TEST_CASE("cors: an allowlist mirrors the origin and adds Vary", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://app.example"}});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    add_origin(req);
    auto writer = dispatch(router, req);

    CHECK(ran);
    // Mirrored, not "*": the answer now depends on the request's Origin.
    CHECK(writer->header(field::access_control_allow_origin) == "https://app.example");
    CHECK(writer->header(field::vary) == "Origin");
}

TEST_CASE("cors: origin matching is case-insensitive", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://App.Example"}});

    auto req = make_request("/api");
    add_origin(req, "https://app.example");
    auto writer = dispatch(router, req);

    CHECK(writer->has_header(field::access_control_allow_origin));
}

TEST_CASE("cors: several allowed origins each mirror the one that matched", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://a.example", "https://b.example"}});

    {
        auto req = make_request("/api");
        add_origin(req, "https://b.example"); // the second entry, not the first
        auto writer = dispatch(router, req);
        // Still mirrored, never "*": with a list, the answer depends on which
        // origin asked, so a shared cache has to be told.
        CHECK(writer->header(field::access_control_allow_origin) == "https://b.example");
        CHECK(writer->header(field::vary) == "Origin");
    }
    {
        auto req = make_request("/api");
        add_origin(req, "https://c.example"); // on neither list
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_allow_origin));
    }
}

TEST_CASE("cors: an unlisted origin gets no headers but the route still runs", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://app.example"}});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    add_origin(req, "https://evil.example");
    auto writer = dispatch(router, req);

    // CORS is a browser gate, not authorization — the request is served, and the
    // browser is the one that rejects the reply.
    CHECK(ran);
    CHECK(writer->last_status == status::ok);
    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    CHECK(writer->header(field::vary) == "Origin");
}

TEST_CASE("cors: a disallowed-origin preflight is 204 without headers", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://app.example"}});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    req->set_method(Method::Options);
    add_origin(req, "https://evil.example");
    req->headers().add_lower("access-control-request-method", "POST");
    auto writer = dispatch(router, req);

    // Answered here rather than handed to routing: a 404 would read as a broken
    // server for an OPTIONS the browser made on purpose.
    CHECK(writer->last_status == status::no_content);
    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    CHECK_FALSE(ran);
}

TEST_CASE("cors: credentials with an empty allowlist fails closed", "[cors]") {
    // Reflecting an arbitrary Origin together with credentials is the classic
    // "any site can read authenticated responses" misconfiguration. An empty
    // allowlist cannot express a safe credential policy, so no CORS headers
    // are emitted at all.
    TestRouter router;
    router.cors(CorsConfig{.allow_credentials = true});

    auto req = make_request("/api");
    add_origin(req, "https://example.com");
    auto writer = dispatch(router, req);

    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    CHECK_FALSE(writer->has_header(field::access_control_allow_credentials));
}

TEST_CASE("cors: a * entry with credentials fails closed", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"*"}, .allow_credentials = true});

    auto req = make_request("/api");
    add_origin(req, "https://example.com");
    auto writer = dispatch(router, req);

    // Mirroring any origin next to credentials would grant every site
    // credentialed access; rs/cors' "*" is rejected by browsers instead.
    CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    CHECK_FALSE(writer->has_header(field::access_control_allow_credentials));

    // A preflight gets Vary only, with no grant headers, like the empty-list case.
    auto preflight = make_request("/api");
    make_preflight(preflight);
    auto blocked = dispatch(router, preflight);
    CHECK(blocked->last_status == status::no_content);
    CHECK_FALSE(blocked->has_header(field::access_control_allow_origin));
    CHECK_FALSE(blocked->has_header(field::access_control_allow_methods));
}

TEST_CASE("cors: an actual extension method matches the configured list", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://app.example"}, .allow_methods = {"PURGE"}});
    bool ran = false;
    router.router.add(Method::Unknown, "/api", flag_handler(ran));

    auto req = make_request("/api", Method::Unknown);
    req->set_method_token("PURGE");
    add_origin(req);
    auto writer = dispatch(router, req);

    // Compared on the raw token; to_string(Method::Unknown) would be empty.
    CHECK(ran);
    CHECK(writer->header(field::access_control_allow_origin) == "https://app.example");
}

TEST_CASE("cors: options_success_status 0 defaults to 204", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.options_success_status = 0});

    auto req = make_request("/api");
    make_preflight(req);
    CHECK(dispatch(router, req)->last_status == status::no_content);
}

// --- what the preflight advertises ------------------------------------------

TEST_CASE("cors: a method outside allow_methods aborts the grant", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_methods = {"GET", "POST"}});

    {
        auto req = make_request("/api");
        make_preflight(req, "DELETE"); // not configured: the whole grant is withheld
        auto writer = dispatch(router, req);
        CHECK(writer->last_status == status::no_content);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
        CHECK_FALSE(writer->has_header(field::access_control_allow_methods));
    }
    {
        auto req = make_request("/api");
        make_preflight(req, "POST");
        auto writer = dispatch(router, req);
        // rs/cors echoes the requested method, never the configured list.
        CHECK(writer->header(field::access_control_allow_methods) == "POST");
    }
}

TEST_CASE("cors: the echoed request-method is validated", "[cors]") {

    {
        TestRouter router;
        router.cors(CorsConfig{});
        auto req = make_request("/api");
        make_preflight(req, "POST");
        CHECK(dispatch(router, req)->header(field::access_control_allow_methods) == "POST");
    }
    {
        TestRouter router;
        router.cors(CorsConfig{});
        auto req = make_request("/api");
        make_preflight(req, "BAD METHOD"); // a space is not a tchar
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_allow_methods));
    }
    {
        TestRouter router;
        router.cors(CorsConfig{});
        auto req = make_request("/api");
        make_preflight(req, std::string(64, 'A')); // over the 32-byte echo cap
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_allow_methods));
    }
}

TEST_CASE("cors: default allow_headers accepts the Fetch-safelisted names", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});

    {
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", "accept, content-type");
        auto writer = dispatch(router, req);
        // rs/cors echoes the request's names, not its configured defaults.
        CHECK(writer->header(field::access_control_allow_headers) == "accept, content-type");
        CHECK(writer->header(field::access_control_allow_origin) == "*");
    }
    {
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", "x-a, x-b");
        auto writer = dispatch(router, req);
        // An unlisted name fails the whole preflight, not just its echo.
        CHECK_FALSE(writer->has_header(field::access_control_allow_headers));
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
        CHECK(writer->last_status == status::no_content);
    }
}

TEST_CASE("cors: an any-header echo is bounded", "[cors]") {
    const std::string huge(4096, 'a');

    {
        TestRouter router;
        router.cors(CorsConfig{.allow_headers = {"*"}});
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", huge);
        auto writer = dispatch(router, req);
        // The grant stands; only the over-cap echo is dropped, so the browser
        // rejects the preflight it could not otherwise bound.
        CHECK(writer->last_status == status::no_content);
        CHECK(writer->header(field::access_control_allow_origin) == "*");
        CHECK_FALSE(writer->has_header(field::access_control_allow_headers));
    }
    {
        TestRouter router;
        router.cors(CorsConfig{.allow_headers = {"*"}, .max_echoed_request_headers = 8192});
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", huge);
        CHECK(dispatch(router, req)->header(field::access_control_allow_headers) == huge);
    }
}

TEST_CASE("cors: a configured allow_headers list is enforced", "[cors]") {

    {
        TestRouter router;
        router.cors(CorsConfig{.allow_headers = {"x-token"}});
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", "x-token");
        CHECK(dispatch(router, req)->header(field::access_control_allow_headers) == "x-token");
    }
    {
        TestRouter router;
        router.cors(CorsConfig{.allow_headers = {"x-token"}});
        auto req = make_request("/api");
        make_preflight(req);
        req->headers().add_lower("access-control-request-headers", "x-token, authorization");
        // One unlisted name fails the whole list: a preflight is all-or-nothing.
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_allow_headers));
    }
}

TEST_CASE("cors: expose_headers appears on an actual response only", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.expose_headers = {"x-total", "x-request-id"}});

    {
        auto req = make_request("/api");
        add_origin(req);
        auto writer = dispatch(router, req);
        CHECK(writer->header(field::access_control_expose_headers) == "X-Total, X-Request-Id");
    }
    {
        auto req = make_request("/api");
        make_preflight(req);
        // The preflight has no response body for the browser to read headers off.
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_expose_headers));
    }
}

TEST_CASE("cors: max_age is sent only on a preflight, and only when set", "[cors]") {

    {
        TestRouter router;
        router.cors(CorsConfig{});
        auto req = make_request("/api");
        make_preflight(req);
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_max_age));
    }
    {
        TestRouter router;
        router.cors(CorsConfig{.max_age = std::chrono::seconds{600}});
        auto req = make_request("/api");
        make_preflight(req);
        CHECK(dispatch(router, req)->header(field::access_control_max_age) == "600");
    }
    {
        TestRouter router;
        router.cors(CorsConfig{.max_age = std::chrono::seconds{600}});
        auto req = make_request("/api");
        add_origin(req);
        CHECK_FALSE(dispatch(router, req)->has_header(field::access_control_max_age));
    }
    {
        // rs/cors: a negative MaxAge forces an explicit "0".
        TestRouter router;
        router.cors(CorsConfig{.max_age = std::chrono::seconds{-1}});
        auto req = make_request("/api");
        make_preflight(req);
        CHECK(dispatch(router, req)->header(field::access_control_max_age) == "0");
    }
}

TEST_CASE("cors: options_passthrough lets the route answer a preflight", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.options_passthrough = true});
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    make_preflight(req);
    auto writer = dispatch(router, req);

    CHECK(ran);
    CHECK(writer->last_status == status::ok);
    CHECK(writer->header(field::access_control_allow_origin) == "*");
    CHECK(writer->header(field::vary).find("Access-Control-Request-Method") != std::string_view::npos);
}

TEST_CASE("cors: options_success_status sets the preflight status", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.options_success_status = status::ok});

    auto req = make_request("/api");
    make_preflight(req);
    CHECK(dispatch(router, req)->last_status == status::ok);
}

TEST_CASE("cors: private-network preflights are granted when enabled", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_private_network = true});

    auto req = make_request("/api");
    make_preflight(req);
    req->headers().add_lower("access-control-request-private-network", "true");
    auto writer = dispatch(router, req);

    CHECK(writer->header(field::access_control_allow_private_network) == "true");
    CHECK(writer->header(field::vary).find("Access-Control-Request-Private-Network") != std::string_view::npos);
}

// --- injection mechanics ----------------------------------------------------

TEST_CASE("cors: each header is injected exactly once", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://app.example"}, .allow_credentials = true});

    auto req = make_request("/api");
    add_origin(req);
    auto writer = dispatch(router, req);

    // Response::header appends, so a second injection would show up as a second
    // field — which browsers reject outright for Access-Control-Allow-Origin.
    CHECK(writer->last_headers.count(field::access_control_allow_origin) == 1);
    CHECK(writer->last_headers.count(field::vary) == 1);
}

TEST_CASE("cors: the headers reach a built-in 404", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{});

    auto req = make_request("/nowhere");
    add_origin(req);
    auto writer = dispatch(router, req);

    CHECK(writer->last_status == status::not_found);
    CHECK(writer->header(field::access_control_allow_origin) == "*");
}

TEST_CASE("cors: a subdomain wildcard accepts any number of leading labels", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"https://*.example.com"}});
    bool route_ran = false;
    router.route(any_methods, "/api", flag_handler(route_ran, "real"));

    {
        // A single leading label matches; the origin is mirrored (not "*") and
        // Vary: Origin is set, because the reply depends on which subdomain hit.
        auto req = make_request("/api");
        add_origin(req, "https://app.example.com");
        auto writer = dispatch(router, req);
        CHECK(writer->header(field::access_control_allow_origin) == "https://app.example.com");
        CHECK(writer->has_header(field::vary));
        CHECK(route_ran);
    }
    route_ran = false;
    {
        // Several leading labels match too.
        auto req = make_request("/api");
        add_origin(req, "https://a.b.example.com");
        auto writer = dispatch(router, req);
        CHECK(writer->header(field::access_control_allow_origin) == "https://a.b.example.com");
    }
    {
        // The bare domain is not a subdomain: no CORS headers, route still runs.
        auto req = make_request("/api");
        add_origin(req, "https://example.com");
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
        CHECK(route_ran);
    }
    {
        // A scheme outside the pattern is rejected even with a matching host.
        auto req = make_request("/api");
        add_origin(req, "http://app.example.com");
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    }
    for (const char *origin : {"https://evil-example.com", "https://notexample.com"}) {
        // Look-alike hosts that merely *end* in "example.com" are not
        // subdomains: the wildcard matches whole leading labels, so the label
        // immediately before the suffix must be a dot.
        auto req = make_request("/api");
        add_origin(req, origin);
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    }
}

TEST_CASE("cors: a scheme-less wildcard accepts any scheme", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{.allow_origins = {"*.example.com"}});

    for (const char *origin : {"https://app.example.com", "http://a.b.example.com"}) {
        auto req = make_request("/api");
        add_origin(req, origin);
        auto writer = dispatch(router, req);
        CHECK(writer->header(field::access_control_allow_origin) == origin);
    }
    {
        auto req = make_request("/api");
        add_origin(req, "https://example.com"); // bare domain still not a subdomain
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
    }
}

TEST_CASE("cors: allow_origin_fn replaces the origin list", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{
        .allow_origins = {"https://listed.example"},
        .allow_origin_fn = [](std::string_view origin) { return origin.ends_with(".internal"); },
    });
    bool route_ran = false;
    router.route(any_methods, "/api", flag_handler(route_ran, "real"));

    {
        // The fn accepts an origin the list does not.
        auto req = make_request("/api");
        add_origin(req, "https://svc.internal");
        auto writer = dispatch(router, req);
        CHECK(writer->header(field::access_control_allow_origin) == "https://svc.internal");
        CHECK(route_ran);
    }
    route_ran = false;
    {
        // rs/cors ignores allow_origins when a predicate is set.
        auto req = make_request("/api");
        add_origin(req, "https://listed.example");
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
        CHECK(route_ran);
    }
    route_ran = false;
    {
        // Neither accepts it: no CORS headers, route still runs.
        auto req = make_request("/api");
        add_origin(req, "https://evil.example");
        auto writer = dispatch(router, req);
        CHECK_FALSE(writer->has_header(field::access_control_allow_origin));
        CHECK(route_ran);
    }
    route_ran = false;
    {
        // A preflight for an fn-accepted origin is answered with the fn's
        // decision reflected.
        auto req = make_request("/api");
        req->set_method(Method::Options);
        req->headers().add_lower("origin", "https://svc.internal");
        req->headers().add_lower("access-control-request-method", "POST");
        auto writer = dispatch(router, req);
        CHECK(writer->last_status == status::no_content);
        CHECK(writer->header(field::access_control_allow_origin) == "https://svc.internal");
        CHECK_FALSE(route_ran);
    }
}

TEST_CASE("cors: a preflight varies on the echoed request method and headers", "[cors]") {
    TestRouter router;
    router.cors(CorsConfig{}); // default: echo the request's method/headers
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    make_preflight(req);
    req->headers().add_lower("access-control-request-headers", "x-token");
    auto writer = dispatch(router, req);

    const std::string vary{writer->header(field::vary)};
    CHECK(vary.find("Access-Control-Request-Method") != std::string_view::npos);
    CHECK(vary.find("Access-Control-Request-Headers") != std::string_view::npos);
}

TEST_CASE("cors: a refused-origin preflight varies on Origin", "[cors]") {
    TestRouter router;
    CorsConfig cfg;
    cfg.allow_origins = {"https://allowed.example"};
    router.cors(cfg);
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    req->set_method(Method::Options);
    add_origin(req, "https://evil.example");
    req->headers().add_lower("access-control-request-method", "POST");
    auto writer = dispatch(router, req);

    CHECK(writer->last_status == status::no_content);
    const std::string vary{writer->header(field::vary)};
    CHECK(vary.find("Origin") != std::string_view::npos);
}

TEST_CASE("cors: a predicate-only policy mirrors the origin and adds Vary", "[cors][security]") {
    TestRouter router;
    CorsConfig cfg;
    cfg.allow_origin_fn = [](std::string_view) { return true; };
    router.cors(cfg);
    bool ran = false;
    router.route(any_methods, "/api", flag_handler(ran));

    auto req = make_request("/api");
    add_origin(req);
    auto writer = dispatch(router, req);

    CHECK(ran);
    // The predicate decides per origin, so the answer is origin-dependent:
    // "*" (and no Vary) would say "every origin, cacheable for everyone".
    CHECK(writer->header(field::access_control_allow_origin) == "https://app.example");
    CHECK(writer->header(field::vary) == "Origin");
}