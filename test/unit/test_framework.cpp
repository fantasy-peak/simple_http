// Framework dispatch: host routing, {*rest}, typed extractors and Valid<E>
// status mapping. Ported from test/unit/test_framework.cpp against the
// coroutine Request/Response and extract<...> API.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_status.h>
#include <simple_http/detail/form.h>
#include <simple_http/http/extract.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/http/validation.h>
#include <simple_http/middleware/body_limit.h>
#include <simple_http/openapi/openapi.h>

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

    struct glaze_json_schema {
        glz::schema name{.minLength = 1};
        glz::schema age{.minimum = 1, .maximum = 150};
    };
};

struct FrameworkListQuery {
    std::string q;
    std::int64_t page{};
};

struct FrameworkOptionalQuery {
    std::string q;
    std::optional<int> page;
    std::optional<std::string> filter;
};

struct FrameworkOptionalPath {
    std::int64_t id{};
    std::optional<int> extra;
};

struct FrameworkOptionalViewQuery {
    std::optional<std::string_view> f;
};

struct FrameworkOptionalStringQuery {
    std::optional<std::string> f;
};

// std::optional must not hide non-owning view fields from the compile-time guard.
static_assert(detail::has_non_owning_view_fields<FrameworkOptionalViewQuery>(),
              "std::optional<std::string_view> must be rejected as non-owning");
static_assert(!detail::has_non_owning_view_fields<FrameworkOptionalStringQuery>(),
              "std::optional<std::string> is owning and must stay accepted");

struct FrameworkRestParams {
    std::string rest;
};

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
                 extract<Path<FrameworkUserParams>, State<FrameworkState>>(
                     [](const FrameworkUserParams &params, const std::shared_ptr<FrameworkState> &state, Request &,
                        Response &res) -> Task {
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
                       [](const std::shared_ptr<FrameworkState> &, Request &, Response &) -> Task { co_return; }));
    CHECK(dispatch(no_state, make_request("/state"))->last_status == status::internal_server_error);
}

TEST_CASE("framework: Path/Query structs support std::optional fields", "[framework][extract]") {
    Router router;
    router.route({Method::Get}, "/search",
                 extract<Query<FrameworkOptionalQuery>>(
                     [](const FrameworkOptionalQuery &query, Request &, Response &res) -> Task {
                         const std::string page = query.page ? std::to_string(*query.page) : std::string{"none"};
                         const std::string filter = query.filter ? "[" + *query.filter + "]" : std::string{"none"};
                         co_await res.status(status::ok).send(query.q + ":" + page + ":" + filter);
                     }));
    router.route(
        {Method::Get}, "/users/{id}",
        extract<Path<FrameworkOptionalPath>>([](const FrameworkOptionalPath &path, Request &, Response &res) -> Task {
            co_await res.status(status::ok)
                .send(std::to_string(path.id) + ":" + (path.extra ? std::to_string(*path.extra) : "none"));
        }));
    router.route(
        {Method::Get}, "/users/{id}/{extra}",
        extract<Path<FrameworkOptionalPath>>([](const FrameworkOptionalPath &path, Request &, Response &res) -> Task {
            co_await res.status(status::ok)
                .send(std::to_string(path.id) + ":" + (path.extra ? std::to_string(*path.extra) : "none"));
        }));

    // Optional query fields may be absent, present, or present-but-empty.
    CHECK(dispatch(router, make_request("/search?q=hello"))->last_body == "hello:none:none");
    CHECK(dispatch(router, make_request("/search?q=hello&page=2"))->last_body == "hello:2:none");
    CHECK(dispatch(router, make_request("/search?q=hello&filter="))->last_body == "hello:none:[]");

    // Missing required fields and invalid present optional values still fail.
    CHECK(dispatch(router, make_request("/search?page=2"))->last_status == status::bad_request);
    CHECK(dispatch(router, make_request("/search?q=hello&page=abc"))->last_status == status::bad_request);

    // Optional path fields work through the same params parser.
    CHECK(dispatch(router, make_request("/users/42"))->last_body == "42:none");
    CHECK(dispatch(router, make_request("/users/42/7"))->last_body == "42:7");
    CHECK(dispatch(router, make_request("/users/42/not-an-int"))->last_status == status::bad_request);
}

TEST_CASE("framework: missing required non-optional fields fail extraction", "[framework][extract]") {
    Router router;
    router.route(
        {Method::Get}, "/required-query",
        extract<Query<FrameworkListQuery>>([](const FrameworkListQuery &query, Request &, Response &res) -> Task {
            co_await res.status(status::ok).send(query.q + ":" + std::to_string(query.page));
        }));
    router.route(
        {Method::Post}, "/required-form",
        extract<Form<FrameworkCreateUser>>([](const FrameworkCreateUser &user, Request &, Response &res) -> Task {
            co_await res.status(status::created).send(user.name + ":" + std::to_string(user.age));
        }));
    router.route(
        {Method::Get}, "/required-path/{id}",
        extract<Path<FrameworkUserParams>>([](const FrameworkUserParams &params, Request &, Response &res) -> Task {
            co_await res.status(status::ok).send(std::to_string(params.id));
        }));
    // A route with no capture still uses Path<T>: the required field is absent.
    router.route(
        {Method::Get}, "/required-path",
        extract<Path<FrameworkUserParams>>([](const FrameworkUserParams &params, Request &, Response &res) -> Task {
            co_await res.status(status::ok).send(std::to_string(params.id));
        }));

    const auto query_missing_page = dispatch(router, make_request("/required-query?q=x"));
    CHECK(query_missing_page->last_status == status::bad_request);
    CHECK(query_missing_page->last_body.find("invalid_query") != std::string::npos);
    const auto query_missing_q = dispatch(router, make_request("/required-query?page=2"));
    CHECK(query_missing_q->last_status == status::bad_request);
    CHECK(query_missing_q->last_body.find("invalid_query") != std::string::npos);
    CHECK(dispatch(router, make_request("/required-query?q=x&page=2"))->last_body == "x:2");

    auto form_no_age = make_request("/required-form", Method::Post, {}, body_from("name=ada"));
    const auto form_missing_age_result = dispatch(router, form_no_age);
    CHECK(form_missing_age_result->last_status == status::bad_request);
    CHECK(form_missing_age_result->last_body.find("invalid_form") != std::string::npos);
    auto form_no_name = make_request("/required-form", Method::Post, {}, body_from("age=36"));
    CHECK(dispatch(router, form_no_name)->last_status == status::bad_request);
    auto form_ok = make_request("/required-form", Method::Post, {}, body_from("name=ada&age=36"));
    CHECK(dispatch(router, form_ok)->last_body == "ada:36");

    const auto path_missing = dispatch(router, make_request("/required-path"));
    CHECK(path_missing->last_status == status::bad_request);
    CHECK(path_missing->last_body.find("invalid_path") != std::string::npos);
    CHECK(dispatch(router, make_request("/required-path/7"))->last_body == "7");
}

TEST_CASE("framework: extract values accept const-ref and by-value handler forms", "[framework][extract]") {
    Router router;
    router.get("/const-ref",
               extract<Header<std::string, "x-msg">>([](const std::string &msg, Request &, Response &res) -> Task {
                   co_await res.status(status::ok).send(msg + ":ref");
               }));
    router.get("/by-value",
               extract<Header<std::string, "x-msg">>([](std::string msg, Request &, Response &res) -> Task {
                   msg += ":owned";
                   co_await res.status(status::ok).send(std::move(msg));
               }));
    auto non_const_ref = [](std::string &, Request &, Response &) -> Task { co_return; };
    static_assert(!detail::is_extract_handler<decltype(non_const_ref), std::tuple<std::string>>::value);

    CHECK(dispatch(router, make_request("/const-ref", Method::Get, {{"x-msg", "hello"}}))->last_body == "hello:ref");
    CHECK(dispatch(router, make_request("/by-value", Method::Get, {{"x-msg", "hello"}}))->last_body == "hello:owned");
}

TEST_CASE("framework: Header and Cookie extractors parse typed values", "[framework][extract]") {
    Router router;
    router.route({Method::Get}, "/headers",
                 extract<Header<int, "x-page">, Cookie<std::string, "sid">>(
                     [](int page, const std::string &sid, Request &, Response &res) -> Task {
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

TEST_CASE("framework: body_limit middleware caps cumulative body reads", "[framework][extract]") {
    Router router;
    router.route({Method::Post}, "/limited-text", std::vector<Middleware>{middleware::body_limit(5)},
                 extract<Text>([](const std::string &body, Request &, Response &res) -> Task {
                     co_await res.status(status::ok).send(body);
                 }));
    router.route(
        {Method::Post}, "/limited-json", std::vector<Middleware>{middleware::body_limit(5)},
        extract<Json<FrameworkCreateUser>>([](const FrameworkCreateUser &user, Request &, Response &res) -> Task {
            co_await res.status(status::created).send(user.name);
        }));
    router.route({Method::Post}, "/limited-stream", std::vector<Middleware>{middleware::body_limit(3)},
                 [](Request &req, Response &res) -> Task {
                     std::string received;
                     for (;;) {
                         auto [ec, chunk] = co_await req.body().read();
                         if (ec) {
                             co_await res.status(status::payload_too_large).send(ec.message());
                             co_return;
                         }
                         if (chunk.eof) {
                             break;
                         }
                         received += chunk.data;
                     }
                     co_await res.status(status::ok).send(std::move(received));
                 });
    router.route({Method::Post}, "/unlimited", std::vector<Middleware>{middleware::body_limit(0)},
                 extract<Bytes>([](const std::string &body, Request &, Response &res) -> Task {
                     co_await res.status(status::ok).send(body);
                 }));

    CHECK(dispatch(router, make_request("/limited-text", Method::Post, {}, body_from("abcde")))->last_body == "abcde");
    auto too_large = dispatch(router, make_request("/limited-text", Method::Post, {}, body_from("abcdef")));
    CHECK(too_large->last_status == status::payload_too_large);
    CHECK(too_large->last_body.find("invalid_body") != std::string::npos);

    auto json_too_large =
        dispatch(router, make_request("/limited-json", Method::Post, {}, body_from(R"({"name":"a","age":1})")));
    CHECK(json_too_large->last_status == status::payload_too_large);

    CHECK(dispatch(router, make_request("/limited-stream", Method::Post, {}, body_chunks({"ab", "c"})))->last_body ==
          "abc");
    auto stream_too_large =
        dispatch(router, make_request("/limited-stream", Method::Post, {}, body_chunks({"ab", "cd"})));
    CHECK(stream_too_large->last_status == status::payload_too_large);
    CHECK(stream_too_large->last_body == make_error_code(std::errc::message_size).message());

    CHECK(dispatch(router, make_request("/unlimited", Method::Post, {}, body_from(std::string(64, 'x'))))->last_body ==
          std::string(64, 'x'));
}

TEST_CASE("framework: body_limit counts replayed form body once", "[framework][extract]") {
    Router router;
    router.route({Method::Post}, "/form", std::vector<Middleware>{middleware::body_limit(10)},
                 [](Request &req, Response &res) -> Task {
                     auto [form_ec, form] = co_await detail::read_urlencoded_form_body(req, 1024);
                     if (form_ec) {
                         co_await res.status(status::bad_request).send("read");
                         co_return;
                     }
                     CHECK(form.fields.size() == 2);
                     auto [ec, raw] = co_await req.body().read_all();
                     if (ec) {
                         co_await res.status(status::payload_too_large).send(ec.message());
                         co_return;
                     }
                     co_await res.status(status::ok).send(raw);
                 });

    auto replayed =
        dispatch(router, make_request("/form", Method::Post, {{"content-type", "application/x-www-form-urlencoded"}},
                                      body_from("a=b&c=d")));
    CHECK(replayed->last_status == status::ok);
    CHECK(replayed->last_body == "a=b&c=d");
}

TEST_CASE("framework: body_limit counts decoded bytes after replace_reader", "[framework][extract]") {
    const auto decompress_like = [](Request &req, Response &, Next next) -> Task {
        auto [ec, wire] = co_await req.body().read_all();
        if (ec) {
            co_return;
        }
        struct Replay {
            std::string data;
            bool sent{false};
        };
        auto state = std::make_shared<Replay>(Replay{"abc", false});
        req.body().replace_reader([state]() -> capy::task<Result<ReadResult>> {
            if (state->sent) {
                co_return Result<ReadResult>{Error{}, ReadResult::end()};
            }
            state->sent = true;
            co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
        });
        co_await next();
    };

    for (const bool limit_outer : {true, false}) {
        Router router;
        std::vector<Middleware> chain;
        if (limit_outer) {
            chain = {middleware::body_limit(10), decompress_like};
        } else {
            chain = {decompress_like, middleware::body_limit(10)};
        }
        router.route({Method::Post}, "/decoded", std::move(chain),
                     extract<Text>([](const std::string &body, Request &, Response &res) -> Task {
                         co_await res.status(status::ok).send(body);
                     }));
        auto decoded = dispatch(router, make_request("/decoded", Method::Post, {}, body_from("wire8byt")));
        CHECK(decoded->last_status == status::ok);
        CHECK(decoded->last_body == "abc");
    }
}

TEST_CASE("framework: Text/Bytes extract raw request bodies", "[framework][extract]") {
    static_assert(detail::is_body_extractor<Text>::value);
    static_assert(detail::is_body_extractor<Bytes>::value);
    Router router;
    router.route({Method::Post}, "/text", extract<Text>([](const std::string &body, Request &, Response &res) -> Task {
                     co_await res.status(status::ok).send(body);
                 }));
    router.route({Method::Post}, "/bytes",
                 extract<Bytes>([](const std::string &body, Request &, Response &res) -> Task {
                     co_await res.status(status::ok).send(body);
                 }));

    CHECK(dispatch(router, make_request("/text", Method::Post, {}, body_from("hello")))->last_body == "hello");
    CHECK(dispatch(router, make_request("/text", Method::Post, {}, body_from("")))->last_body == "");

    auto invalid_text =
        dispatch(router, make_request("/text", Method::Post, {}, body_from(std::string{"\xC0\xAF", 2})));
    CHECK(invalid_text->last_status == status::bad_request);
    CHECK(invalid_text->last_body.find("invalid_utf8") != std::string::npos);

    const std::string raw{"a\0b\xFF", 4};
    auto bytes = dispatch(router, make_request("/bytes", Method::Post, {}, body_from(raw)));
    CHECK(bytes->last_status == status::ok);
    CHECK(bytes->last_body == raw);

    auto too_large = dispatch(router, make_request("/bytes", Method::Post, {},
                                                   body_then_error("x", make_error_code(std::errc::message_size))));
    CHECK(too_large->last_status == status::payload_too_large);
    auto read_error = dispatch(
        router, make_request("/text", Method::Post, {}, body_then_error("x", make_error_code(std::errc::io_error))));
    CHECK(read_error->last_status == status::bad_request);
}

TEST_CASE("framework: Json/Form extractors consume the body once", "[framework][extract][json]") {
    Router router;
    router.route(
        {Method::Post}, "/json",
        extract<Json<FrameworkCreateUser>>([](const FrameworkCreateUser &user, Request &, Response &res) -> Task {
            co_await res.status(status::created).send(user.name + ":" + std::to_string(user.age));
        }));
    router.route(
        {Method::Post}, "/form",
        extract<Form<FrameworkCreateUser>>([](const FrameworkCreateUser &user, Request &, Response &res) -> Task {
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

TEST_CASE("framework: Valid<E> turns a validation failure into 422 with details", "[framework][validation]") {
    Router router;
    router.route({Method::Post}, "/users",
                 extract<Valid<Json<FrameworkCreateUser>>>(
                     [](const FrameworkCreateUser &user, Request &, Response &res) -> Task {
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
