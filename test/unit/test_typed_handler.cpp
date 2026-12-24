// Typed handler adapters: response-writing handlers returning HttpError,
// glaze-backed JsonResult handlers, and extract<...> integration.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/glaze_support.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/error_body.h>
#include <simple_http/http/extract.h>
#include <simple_http/http/json_handler.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/http/typed_handler.h>
#include <simple_http/middleware/recovery.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

struct TypedTestUser {
    std::int64_t id{};
    std::string name;
};

struct TypedTestCreateUser {
    std::string name;
};

namespace {

Body json_request_body(std::string wire) { return body_from(std::move(wire)); }

} // namespace

TEST_CASE("typed_handler: successful response handler passes through", "[handler][typed]") {
    Router router;
    router.get("/ok", make_typed_handler([](Request &, Response &res) -> capy::task<HttpError> {
                   res.status(status::created).content_type("text/plain");
                   co_await res.send("ok");
                   co_return HttpError{};
               }));
    const auto sink = dispatch(router, make_request("/ok"));
    CHECK(sink->last_status == status::created);
    CHECK(sink->last_body == "ok");
}

TEST_CASE("typed_handler: error renders the standard JsonError envelope", "[handler][typed]") {
    Router router;
    router.get("/missing", make_typed_handler([](Request &, Response &) -> capy::task<HttpError> {
                   co_return HttpError{status::not_found, "user_not_found", "no such user", "{\"id\":42}", true};
               }));
    const auto sink = dispatch(router, make_request("/missing"));
    CHECK(sink->last_status == status::not_found);
    CHECK(sink->last_body == "{\"code\":\"user_not_found\",\"message\":\"no such user\",\"details\":{\"id\":42}}");
    CHECK(sink->header("content-type") == "application/json");
}

TEST_CASE("typed_handler: plain details are escaped as a JSON string", "[handler][typed]") {
    Router router;
    router.get("/bad", make_typed_handler([](Request &, Response &) -> capy::task<HttpError> {
                   co_return HttpError{status::bad_request, "bad_input", "invalid", "field \"name\""};
               }));
    const auto sink = dispatch(router, make_request("/bad"));
    CHECK(sink->last_status == status::bad_request);
    CHECK(sink->last_body == "{\"code\":\"bad_input\",\"message\":\"invalid\",\"details\":\"field \\\"name\\\"\"}");
}

TEST_CASE("typed_handler: defaults and invalid status are normalized", "[handler][typed]") {
    Router router;
    router.get("/invalid", make_typed_handler([](Request &, Response &) -> capy::task<HttpError> {
                   co_return HttpError{999, {}, {}};
               }));
    const auto sink = dispatch(router, make_request("/invalid"));
    CHECK(sink->last_status == status::internal_server_error);
    CHECK(sink->last_body == "{\"code\":\"error\",\"message\":\"request failed\"}");
}

TEST_CASE("typed_handler: direct HttpError return works", "[handler][typed]") {
    Router router;
    router.get("/direct", make_typed_handler([](Request &, Response &) -> HttpError {
                   return HttpError{status::bad_request, "direct", "returned without task"};
               }));
    const auto sink = dispatch(router, make_request("/direct"));
    CHECK(sink->last_status == status::bad_request);
    CHECK(sink->last_body.find("\"code\":\"direct\"") != std::string::npos);
}

TEST_CASE("typed_handler: error responses keep handler-set headers", "[handler][typed]") {
    Router router;
    router.get("/limited", make_typed_handler([](Request &, Response &res) -> capy::task<HttpError> {
                   res.header("retry-after", "5")
                       .header("www-authenticate", "Bearer realm=\"api\"")
                       .content_type("text/plain");
                   co_return HttpError{status::too_many_requests, "rate_limited", "slow down"};
               }));
    const auto sink = dispatch(router, make_request("/limited"));
    CHECK(sink->last_status == status::too_many_requests);
    CHECK(sink->header("retry-after") == "5");
    CHECK(sink->header("www-authenticate") == "Bearer realm=\"api\"");
    CHECK(sink->header("content-type") == "application/json");
    CHECK(sink->last_headers.count("content-type") == 1);
}

TEST_CASE("typed_handler: error after response started only closes the connection", "[handler][typed]") {
    Router router;
    router.get("/partial", make_typed_handler([](Request &, Response &res) -> capy::task<HttpError> {
                   res.status(status::ok).content_type("text/plain");
                   co_await res.begin();
                   co_await res.write("partial");
                   co_return HttpError{status::conflict, "conflict", "too late"};
               }));
    const auto sink = dispatch(router, make_request("/partial"));
    CHECK(sink->last_status == status::ok);
    CHECK(sink->last_body == "partial");
    CHECK(sink->closed);
}

TEST_CASE("typed_handler: custom mapper can emit problem details", "[handler][typed]") {
    Router router;
    router.get("/problem", make_typed_handler(
                               [](Request &, Response &) -> capy::task<HttpError> {
                                   co_return HttpError{status::unprocessable_content, "validation_failed",
                                                       "request validation failed"};
                               },
                               [](Response &res, const HttpError &error) -> capy::task<Error> {
                                   ProblemDetails problem;
                                   problem.title = error.code;
                                   problem.detail = error.message;
                                   problem.instance = "/problem";
                                   co_return co_await async_write_problem(res, error.status, std::move(problem));
                               }));
    const auto sink = dispatch(router, make_request("/problem"));
    CHECK(sink->last_status == status::unprocessable_content);
    CHECK(sink->header("content-type") == "application/problem+json");
    CHECK(sink->last_body.find("\"title\":\"validation_failed\"") != std::string::npos);
    CHECK(sink->last_body.find("\"detail\":\"request validation failed\"") != std::string::npos);
}

TEST_CASE("typed_handler: move-only captures work", "[handler][typed]") {
    Router router;
    auto token = std::make_unique<int>(7);
    router.get("/move", make_typed_handler([token = std::move(token)](Request &, Response &) -> capy::task<HttpError> {
                   co_return HttpError{status::bad_request, "token", std::to_string(*token)};
               }));
    const auto sink = dispatch(router, make_request("/move"));
    CHECK(sink->last_status == status::bad_request);
    CHECK(sink->last_body.find("\"message\":\"7\"") != std::string::npos);
}

TEST_CASE("typed_handler: outer middleware still runs after the handler", "[handler][typed]") {
    Router router;
    bool after = false;
    router.use([&](Request &, Response &, Next next) -> capy::task<void> {
        co_await next();
        after = true;
    });
    router.get("/x", make_typed_handler([](Request &, Response &) -> capy::task<HttpError> {
                   co_return HttpError{status::not_found, "missing", "nothing here"};
               }));
    const auto sink = dispatch(router, make_request("/x"));
    CHECK(sink->last_status == status::not_found);
    CHECK(after);
}

TEST_CASE("typed_handler: exceptions still reach recovery", "[handler][typed]") {
    Router router;
    router.use(middleware::recovery());
    router.get("/throw", make_typed_handler([](Request &, Response &) -> capy::task<HttpError> {
                   throw std::runtime_error("boom");
                   co_return HttpError{};
               }));
    const auto sink = dispatch(router, make_request("/throw"));
    CHECK(sink->last_status == status::internal_server_error);
}

TEST_CASE("error_body: HttpError defaults and http_error_from", "[handler][typed]") {
    CHECK_FALSE(HttpError{}.failed());
    CHECK(HttpError{status::not_found}.failed());

    const auto invalid = http_error_from(std::make_error_code(std::errc::invalid_argument));
    CHECK(invalid.status == status::bad_request);
    CHECK_FALSE(invalid.message.empty());

    const auto too_large = http_error_from(std::make_error_code(std::errc::message_size), "too large");
    CHECK(too_large.status == status::payload_too_large);
    CHECK(too_large.message == "too large");

    const auto other = http_error_from(std::make_error_code(std::errc::io_error));
    CHECK(other.status == status::internal_server_error);

    const auto domain = http_error_from(std::make_error_code(std::errc::argument_out_of_domain));
    CHECK(domain.status == status::bad_request);
}

#if SIMPLE_HTTP_HAS_GLAZE

TEST_CASE("typed_handler: json handler serializes a success value", "[handler][typed][json]") {
    Router router;
    router.get("/user",
               make_json_handler<TypedTestUser>([](Request &, Response &) -> capy::task<JsonResult<TypedTestUser>> {
                   co_return TypedTestUser{7, "ada"};
               }));
    const auto sink = dispatch(router, make_request("/user"));
    CHECK(sink->last_status == status::ok);
    CHECK(sink->header("content-type") == "application/json");
    CHECK(sink->last_body.find("\"id\":7") != std::string::npos);
    CHECK(sink->last_body.find("\"name\":\"ada\"") != std::string::npos);
}

TEST_CASE("typed_handler: json handler honors status and result status", "[handler][typed][json]") {
    Router router;
    router.post("/created", make_json_handler<TypedTestUser>(
                                [](Request &, Response &) -> capy::task<JsonResult<TypedTestUser>> {
                                    co_return TypedTestUser{1, "one"};
                                },
                                status::created));
    const auto created = dispatch(router, make_request("/created", Method::Post));
    CHECK(created->last_status == status::created);

    router.post("/override", make_json_handler<TypedTestUser>(
                                 [](Request &, Response &) -> capy::task<JsonResult<TypedTestUser>> {
                                     co_return JsonResult<TypedTestUser>{TypedTestUser{2, "two"}, status::accepted};
                                 },
                                 status::created));
    const auto accepted = dispatch(router, make_request("/override", Method::Post));
    CHECK(accepted->last_status == status::accepted);
}

TEST_CASE("typed_handler: json handler preserves handler-set headers and content type", "[handler][typed][json]") {
    Router router;
    router.post("/headers", make_json_handler<TypedTestUser>(
                                [](Request &, Response &res) -> capy::task<JsonResult<TypedTestUser>> {
                                    res.header("x-custom", "yes").content_type("application/json; charset=utf-8");
                                    res.header("location", "/users/1");
                                    co_return TypedTestUser{1, "one"};
                                },
                                status::created));
    const auto sink = dispatch(router, make_request("/headers", Method::Post));
    CHECK(sink->last_status == status::created);
    CHECK(sink->header("x-custom") == "yes");
    CHECK(sink->header("location") == "/users/1");
    CHECK(sink->header("content-type") == "application/json; charset=utf-8");
}

TEST_CASE("typed_handler: json handler maps errors through the mapper", "[handler][typed][json]") {
    Router router;
    router.get("/fail",
               make_json_handler<TypedTestUser>([](Request &, Response &) -> capy::task<JsonResult<TypedTestUser>> {
                   co_return HttpError{status::conflict, "exists", "already there"};
               }));
    const auto sink = dispatch(router, make_request("/fail"));
    CHECK(sink->last_status == status::conflict);
    CHECK(sink->last_body == "{\"code\":\"exists\",\"message\":\"already there\"}");
}

TEST_CASE("typed_handler: json handler error keeps handler-set headers", "[handler][typed][json]") {
    Router router;
    router.get("/fail",
               make_json_handler<TypedTestUser>([](Request &, Response &res) -> capy::task<JsonResult<TypedTestUser>> {
                   res.header("x-error-source", "handler");
                   co_return HttpError{status::conflict, "exists", "already there"};
               }));
    const auto sink = dispatch(router, make_request("/fail"));
    CHECK(sink->last_status == status::conflict);
    CHECK(sink->header("x-error-source") == "handler");
    CHECK(sink->header("content-type") == "application/json");
}

TEST_CASE("typed_handler: empty JsonResult is an internal error", "[handler][typed][json]") {
    Router router;
    router.get("/empty",
               make_json_handler<TypedTestUser>([](Request &, Response &) -> capy::task<JsonResult<TypedTestUser>> {
                   co_return JsonResult<TypedTestUser>::fail(HttpError{});
               }));
    const auto sink = dispatch(router, make_request("/empty"));
    CHECK(sink->last_status == status::internal_server_error);
    CHECK(sink->last_body.find("\"code\":\"missing_result_value\"") != std::string::npos);
}

TEST_CASE("typed_handler: json handler accepts direct return and custom mapper", "[handler][typed][json]") {
    Router router;
    router.get("/direct",
               make_json_handler<TypedTestUser>(
                   [](Request &, Response &) -> JsonResult<TypedTestUser> { return TypedTestUser{9, "direct"}; },
                   [](Response &res, const HttpError &error) -> capy::task<Error> {
                       ProblemDetails problem;
                       problem.title = error.code;
                       problem.detail = error.message;
                       co_return co_await async_write_problem(res, error.status, std::move(problem));
                   }));
    const auto ok = dispatch(router, make_request("/direct"));
    CHECK(ok->last_status == status::ok);
    CHECK(ok->last_body.find("\"name\":\"direct\"") != std::string::npos);

    router.get("/fail", make_json_handler<TypedTestUser>(
                            [](Request &, Response &) -> JsonResult<TypedTestUser> {
                                return HttpError{status::conflict, "exists", "already there"};
                            },
                            [](Response &res, const HttpError &error) -> capy::task<Error> {
                                ProblemDetails problem;
                                problem.title = error.code;
                                problem.detail = error.message;
                                co_return co_await async_write_problem(res, error.status, std::move(problem));
                            }));
    const auto failed = dispatch(router, make_request("/fail"));
    CHECK(failed->last_status == status::conflict);
    CHECK(failed->header("content-type") == "application/problem+json");
    CHECK(failed->last_body.find("\"title\":\"exists\"") != std::string::npos);
}

TEST_CASE("typed_handler: extract composes with JsonResult and errors", "[handler][typed][json]") {
    Router router;
    router.post("/users", extract<Json<TypedTestCreateUser>>([](TypedTestCreateUser in, Request &,
                                                                Response &) -> capy::task<JsonResult<TypedTestUser>> {
                    if (in.name.empty()) {
                        co_return HttpError{status::unprocessable_content, "invalid_name", "name is required"};
                    }
                    co_return TypedTestUser{3, in.name};
                }));

    const auto ok = dispatch(router, make_request("/users", Method::Post, {{"content-type", "application/json"}},
                                                  json_request_body("{\"name\":\"grace\"}")));
    CHECK(ok->last_status == status::ok);
    CHECK(ok->last_body.find("\"name\":\"grace\"") != std::string::npos);

    const auto bad_input = dispatch(router, make_request("/users", Method::Post, {{"content-type", "application/json"}},
                                                         json_request_body("{\"name\":\"\"}")));
    CHECK(bad_input->last_status == status::unprocessable_content);
    CHECK(bad_input->last_body.find("\"code\":\"invalid_name\"") != std::string::npos);

    const auto invalid_json = dispatch(
        router, make_request("/users", Method::Post, {{"content-type", "application/json"}}, json_request_body("{")));
    CHECK(invalid_json->last_status == status::bad_request);
    CHECK(invalid_json->last_body.find("\"code\":\"invalid_json\"") != std::string::npos);
}

TEST_CASE("typed_handler: extract composes with response-style HttpError", "[handler][typed]") {
    Router router;
    router.get("/hdr", extract<Header<std::string, "x-test">>(
                           [](std::string value, Request &, Response &res) -> capy::task<HttpError> {
                               if (value != "ok") {
                                   co_return HttpError{status::forbidden, "forbidden", "bad header"};
                               }
                               res.status(status::ok);
                               co_await res.send("yes");
                               co_return HttpError{};
                           }));
    const auto bad = dispatch(router, make_request("/hdr", Method::Get, {{"x-test", "no"}}));
    CHECK(bad->last_status == status::forbidden);
    CHECK(bad->last_body.find("\"code\":\"forbidden\"") != std::string::npos);

    const auto good = dispatch(router, make_request("/hdr", Method::Get, {{"x-test", "ok"}}));
    CHECK(good->last_status == status::ok);
    CHECK(good->last_body == "yes");
}

#endif // SIMPLE_HTTP_HAS_GLAZE
