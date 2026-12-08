// Framework dispatch: host routing, {*rest}, typed extractors and Valid<E>
// status mapping. Ported from test/unit/test_framework.cpp against the
// coroutine Request/Response and extract<...> API.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/extract.h>
#include <simple_http/openapi.h>
#include <simple_http/request.h>
#include <simple_http/response.h>
#include <simple_http/router.h>
#include <simple_http/validation.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

// glaze derives aggregate field names from the type's mangled name, so these
// have external linkage at namespace scope.
struct FrameworkState {
    std::string name;
};

struct FrameworkUserParams {
    std::int64_t id{};
};

struct FrameworkCreateUser {
    std::string name;
    std::int64_t age{};
};

struct FrameworkListQuery {
    std::string q;
    std::int64_t page{};
};

struct FrameworkRestParams {
    std::string rest;
};

namespace simple_http {
template <> struct Validator<FrameworkCreateUser> {
    static ValidationResult validate(const FrameworkCreateUser &value) {
        ValidationResult result;
        push_if(result.errors, required_field("name", !value.name.empty()));
        push_if(result.errors, range("age", value.age, std::int64_t{1}, std::int64_t{150}));
        return result;
    }
};
} // namespace simple_http

namespace {

Handler text_handler(std::string text) {
    return [text = std::move(text)](Request &, Response &res) -> Task { co_await res.status(status::ok).send(text); };
}

std::vector<std::pair<std::string, std::string>> body_fields(std::string_view host = {}) {
    std::vector<std::pair<std::string, std::string>> fields;
    if (!host.empty()) {
        fields.emplace_back("host", std::string{host});
    }
    return fields;
}

} // namespace

TEST_CASE("framework: application state is shared, type-keyed and nullable", "[framework][state]") {
    Router router;
    router.state(std::make_shared<FrameworkState>(FrameworkState{"shared"}));
    router.get("/state", [](Request &req, Response &res) -> Task {
        const FrameworkState *state = req.app_state<FrameworkState>();
        co_await res.status(status::ok).send(state ? state->name : "missing");
    });

    CHECK(dispatch(router, make_request("/state", Method::Get, {}, Body(Body::Reader{}), "", false, router.state_ptr()))
              ->last_body == "shared");

    Router without;
    without.get("/state", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send(req.app_state<FrameworkState>() ? "present" : "missing");
    });
    CHECK(
        dispatch(without, make_request("/state", Method::Get, {}, Body(Body::Reader{}), "", false, without.state_ptr()))
            ->last_body == "missing");
}

TEST_CASE("framework: host routing uses exact, wildcard and fallback tiers", "[framework][host]") {
    Router router;
    router.get("/who", text_handler("root"));
    router.host("api.example.com", [](Router &api) { api.get("/who", text_handler("api")); });
    router.host("*.example.com", [](Router &sub) { sub.get("/who", text_handler("sub")); });
    router.host("api.example.com:8080", [](Router &port) { port.get("/who", text_handler("port")); });

    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("api.example.com")))->last_body == "api");
    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("API.EXAMPLE.COM.")))->last_body == "api");
    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("other.example.com")))->last_body == "sub");
    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("api.example.com:8080")))->last_body ==
          "port");
    // The suffix wildcard must not match the bare domain or a look-alike.
    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("example.com")))->last_body == "root");
    CHECK(dispatch(router, make_request("/who", Method::Get, body_fields("evil-example.com")))->last_body == "root");
}

TEST_CASE("framework: host child routers share application state", "[framework][host][state]") {
    Router router;
    router.state(std::make_shared<FrameworkState>(FrameworkState{"from-root"}));
    router.host("api.example.com", [](Router &api) {
        api.get("/state", [](Request &req, Response &res) -> Task {
            const FrameworkState *state = req.app_state<FrameworkState>();
            co_await res.status(status::ok).send(state ? state->name : "missing");
        });
    });

    auto sink = dispatch(router, make_request("/state", Method::Get, body_fields("api.example.com"),
                                              Body(Body::Reader{}), "", false, router.state_ptr()));
    CHECK(sink->last_body == "from-root");
}

TEST_CASE("framework: {*rest} captures the remaining path", "[framework][wildcard]") {
    Router router;
    router.get("/files/static", text_handler("static"));
    router.route({Method::Get}, "/files/{id}", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send("id=" + std::string{req.path_param("id")});
    });
    router.route({Method::Get}, "/files/{*rest}", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send("rest=" + std::string{req.path_param("rest")});
    });

    CHECK(dispatch(router, make_request("/files/static"))->last_body == "static");
    CHECK(dispatch(router, make_request("/files/42"))->last_body == "id=42");
    CHECK(dispatch(router, make_request("/files/a/b/c"))->last_body == "rest=a/b/c");

    // An empty remainder matches only when no single-segment template claims
    // the path first.
    Router rest_only;
    rest_only.route({Method::Get}, "/assets/{*rest}", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send("rest=" + std::string{req.path_param("rest")});
    });
    CHECK(dispatch(rest_only, make_request("/assets/"))->last_body == "rest=");
}

TEST_CASE("framework: Path/Query/State extractors run before the handler", "[framework][extract]") {
    Router router;
    router.route({Method::Get}, "/users/{id}",
                 extract<Path<FrameworkUserParams>, State<FrameworkState>>([](const FrameworkUserParams &params,
                                                                              std::shared_ptr<FrameworkState> state,
                                                                              Request &, Response &res) -> Task {
                     co_await res.status(status::ok).send(std::to_string(params.id) + ":" + state->name);
                 }));
    router.route(
        {Method::Get}, "/list",
        extract<Query<FrameworkListQuery>>([](const FrameworkListQuery &query, Request &, Response &res) -> Task {
            co_await res.status(status::ok).send(query.q + ":" + std::to_string(query.page));
        }));

    auto with_state = make_request("/users/42");
    with_state->set_request_state(std::make_shared<FrameworkState>(FrameworkState{"state"}));
    CHECK(dispatch(router, with_state)->last_body == "42:state");
    CHECK(dispatch(router, make_request("/list?q=x&page=2"))->last_body == "x:2");

    // A missing or unparsable path capture is a 400, and the handler is not
    // entered.
    auto missing_state = make_request("/users/42");
    CHECK(dispatch(router, missing_state)->last_status == status::internal_server_error);
    CHECK(dispatch(router, make_request("/users/not-an-int"))->last_status == status::bad_request);
    CHECK(dispatch(router, make_request("/list?q=x"))->last_status == status::bad_request);

    // The State extractor is a configuration error when the type is absent.
    Router no_state;
    no_state.route({Method::Get}, "/state",
                   extract<State<FrameworkState>>(
                       [](std::shared_ptr<FrameworkState>, Request &, Response &) -> Task { co_return; }));
    CHECK(dispatch(no_state, make_request("/state"))->last_status == status::internal_server_error);
}

TEST_CASE("framework: Header and Cookie extractors parse typed values", "[framework][extract]") {
    Router router;
    router.route({Method::Get}, "/headers",
                 extract<Header<int, "x-page">, Cookie<std::string, "sid">>(
                     [](int page, std::string sid, Request &, Response &res) -> Task {
                         co_await res.status(status::ok).send(std::to_string(page) + ":" + sid);
                     }));

    auto req = make_request("/headers", Method::Get, {{"x-page", "3"}, {"cookie", "sid=abc"}});
    CHECK(dispatch(router, req)->last_body == "3:abc");

    // Missing and unparsable values are 400 before the handler.
    auto missing = make_request("/headers", Method::Get, {{"cookie", "sid=abc"}});
    CHECK(dispatch(router, missing)->last_status == status::bad_request);
    auto bad = make_request("/headers", Method::Get, {{"x-page", "not-a-number"}, {"cookie", "sid=abc"}});
    CHECK(dispatch(router, bad)->last_status == status::bad_request);
    auto no_cookie = make_request("/headers", Method::Get, {{"x-page", "3"}});
    CHECK(dispatch(router, no_cookie)->last_status == status::bad_request);
}

TEST_CASE("framework: Json/Form extractors consume the body once", "[framework][extract][json]") {
    Router router;
    router.route({Method::Post}, "/json",
                 extract<Json<FrameworkCreateUser>>([](FrameworkCreateUser user, Request &, Response &res) -> Task {
                     co_await res.status(status::created).send(user.name + ":" + std::to_string(user.age));
                 }));
    router.route({Method::Post}, "/form",
                 extract<Form<FrameworkCreateUser>>([](FrameworkCreateUser user, Request &, Response &res) -> Task {
                     co_await res.status(status::created).send(user.name + ":" + std::to_string(user.age));
                 }));

    auto json = make_request("/json", Method::Post, {}, body_from(R"({"name":"ada","age":36})"));
    CHECK(dispatch(router, json)->last_body == "ada:36");

    auto form = make_request("/form", Method::Post, {}, body_from("name=ada&age=36"));
    CHECK(dispatch(router, form)->last_body == "ada:36");

    auto bad = make_request("/json", Method::Post, {}, body_from("{not json"));
    CHECK(dispatch(router, bad)->last_status == status::bad_request);

    auto bad_form = make_request("/form", Method::Post, {}, body_from("name=ada&age=not-a-number"));
    CHECK(dispatch(router, bad_form)->last_status == status::bad_request);
}

TEST_CASE("framework: Valid<E> turns a Validator failure into 422 with details", "[framework][validation]") {
    Router router;
    router.route(
        {Method::Post}, "/users",
        extract<Valid<Json<FrameworkCreateUser>>>([](FrameworkCreateUser user, Request &, Response &res) -> Task {
            co_await res.status(status::created).send(user.name);
        }));

    auto ok = make_request("/users", Method::Post, {}, body_from(R"({"name":"ada","age":36})"));
    CHECK(dispatch(router, ok)->last_status == status::created);

    auto bad = make_request("/users", Method::Post, {}, body_from(R"({"name":"ada","age":0})"));
    auto sink = dispatch(router, bad);
    CHECK(sink->last_status == status::unprocessable_content);
    CHECK(sink->last_body.find("validation_failed") != std::string::npos);
    CHECK(sink->last_body.find("age") != std::string::npos);
}

TEST_CASE("framework: a catch-all route still validates its OpenAPI path params", "[framework][wildcard][openapi]") {
    Router router;
    router.route({Method::Get}, "/files/{*rest}", text_handler("ok"),
                 openapi::doc().path_params<FrameworkRestParams>());
    router.verify_openapi();
    // Registration validates {name} against the Params fields; a mismatch is
    // skipped. If this route registered, dispatch reaches its handler.
    CHECK(dispatch(router, make_request("/files/a/b"))->last_body == "ok");
}
