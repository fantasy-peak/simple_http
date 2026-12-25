// openapi: the document model + JSON emitter, per-route operation collection,
// schema generation, and the served document/Swagger UI.
//
// Ported from test/unit/test_openapi.cpp. The new renderer uses OAS 3.1.0 and
// hoists object schemas into components.schemas, so the structural assertions
// are kept and the full-document cases assert the new (deterministic) bytes.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/openapi/openapi.h>

using namespace simple_http;

// Reflected by glaze: the types need external linkage.
namespace openapi_types {

struct UserProfile {
    std::int64_t id{};
    std::string name;
};

struct CreateUserReq {
    std::string name;
    int age{};
};

struct ErrorBody {
    std::string error;
};

// Self-referential: documenting this must not recurse until the stack dies.
struct RecursiveNode {
    int value{};
    std::vector<RecursiveNode> children;
};

enum class Color { red, green, blue };

enum class Shade { light, dark };

// A type that exercises the schema keywords and standard formats.
struct RichTypes {
    std::int64_t id{};
    std::chrono::system_clock::time_point when{};
    std::set<int> tags;
    std::array<int, 3> points{};
    Shade shade{};
    struct glaze_json_schema {
        glz::schema id{
            .examples = std::vector<std::string_view>{"x"}, .format = glz::detail::defined_formats::uuid, .minimum = 1};
    };
};

struct RequiredReq {
    std::string name;
    std::optional<int> age;
};

// The common shapes the schema emitter must map to a real JSON type.
struct CommonTypes {
    Color color{};
    std::map<std::string, std::int64_t> counts;
    std::array<int, 3> triple{};
    std::variant<int, std::string> choice;
    std::shared_ptr<ErrorBody> owner;
    char letter{};
};

} // namespace openapi_types

template <> struct glz::meta<openapi_types::Shade> {
    using enum openapi_types::Shade;
    static constexpr auto value = glz::enumerate(light, dark);
};

namespace {

using openapi_types::CreateUserReq;
using openapi_types::ErrorBody;
using openapi_types::UserProfile;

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

} // namespace

TEST_CASE("openapi: the JSON emitter renders a fixed shape", "[openapi]") {
    openapi::JsonOut j;
    j.begin_object();
    j.key("openapi");
    j.str("3.0.3");
    j.key("info");
    j.begin_object();
    j.key("title");
    j.str("API");
    j.end_object();
    j.key("tags");
    j.begin_array();
    j.str("a");
    j.str("b");
    j.end_array();
    j.key("body");
    j.raw(R"({"type":"object"})"); // a schema: spliced, not quoted
    j.key("on");
    j.boolean(true);
    j.end_object();

    CHECK(std::move(j).take() ==
          R"({"openapi":"3.0.3","info":{"title":"API"},"tags":["a","b"],"body":{"type":"object"},"on":true})");
}

TEST_CASE("openapi: OpenApiSpec renders an OAS 3.1 document", "[openapi]") {
    openapi::OpenApiSpec spec;
    spec.title("petshop").version("1.0.0").server("https://api.example");
    spec.add_operation(std::vector<Method>{Method::Get}, "/pets", openapi::OperationInfo{}, "", R"({"type":"object"})");
    spec.add_operation(std::vector<Method>{Method::Post}, "/pets", openapi::OperationInfo{"create a pet", "pets"},
                       R"({"type":"object"})", R"({"type":"object"})");

    const std::string doc = spec.render_json();
    const std::string expected =
        R"({"openapi":"3.1.0","info":{"title":"petshop","version":"1.0.0"},)"
        R"("servers":[{"url":"https://api.example"}],"paths":{"/pets":{)"
        R"("get":{"responses":{"200":{"description":"OK","content":{"application/json":{"schema":{"type":"object"}}}}}},)"
        R"("post":{"tags":["pets"],"summary":"create a pet",)"
        R"("requestBody":{"required":true,"content":{"application/json":{"schema":{"type":"object"}}}},)"
        R"("responses":{"200":{"description":"OK","content":{"application/json":{"schema":{"type":"object"}}}}}}}}})";
    CHECK(doc == expected);
}

TEST_CASE("openapi: routes carrying operation descriptors register and collect schemas", "[openapi]") {
    Router router;
    router.route(
        Method::Get, "/users/{id}",
        [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("user");
        },
        openapi::doc().response<UserProfile>());
    router.route(
        Method::Post, "/users",
        [](Request &, Response &res) -> Task {
            res.status(status::created);
            co_await res.send("created");
        },
        openapi::doc()
            .request_body<CreateUserReq>()
            .response<UserProfile>()
            .summary("create a user")
            .tag("user")
            .query<std::string>("origin", {.description = "where from"})
            .error<ErrorBody>(status::bad_request, "invalid request body")
            .error<ErrorBody>(status::conflict, "name already taken"));

    // The registration is a normal route.
    CHECK(dispatch(router, "/users/{id}", Method::Get)->last_body == "user");
    CHECK(dispatch(router, "/users", Method::Post)->last_status == status::created);
    CHECK(dispatch(router, "/users", Method::Post)->last_body == "created");
    CHECK(dispatch(router, "/users", Method::Get)->last_status == status::method_not_allowed);

    const std::string doc = router.openapi().render_json();
    CHECK(doc.find(R"("/users/{id}")") != std::string::npos);
    CHECK(doc.find(R"("get")") != std::string::npos);
    CHECK(doc.find(R"("post")") != std::string::npos);
    CHECK(doc.find(R"("summary":"create a user")") != std::string::npos);
    CHECK(doc.find(R"("requestBody")") != std::string::npos);
    CHECK(doc.find(R"("parameters":[{"name":"origin","in":"query","description":"where from","schema":)") !=
          std::string::npos);
    CHECK(doc.find(R"("400":{"description":"invalid request body")") != std::string::npos);
    CHECK(doc.find(R"("409":{"description":"name already taken")") != std::string::npos);
    // Reflected object schemas are hoisted into components.schemas.
    CHECK(doc.find(R"("properties")") != std::string::npos);
    CHECK(doc.find(R"("name")") != std::string::npos);
    CHECK(doc.find(R"("age")") != std::string::npos);
}

TEST_CASE("openapi: a recursive type is documented without recursing forever", "[openapi]") {
    const std::string schema = openapi::schema_json<openapi_types::RecursiveNode>();
    CHECK(schema.find(R"("type":"object")") != std::string::npos);
    CHECK(schema.find(R"("value")") != std::string::npos);
    CHECK(schema.find(R"("children")") != std::string::npos);
    // The self-reference collapses to the permissive {} instead of expanding.
    CHECK(schema.size() < 4096);
}

TEST_CASE("openapi: enum, map, array, variant, shared_ptr and char get real schemas", "[openapi]") {
    const std::string schema = openapi::schema_json<openapi_types::CommonTypes>();
    CHECK(schema.find(R"("color":{"type":"integer","format":"int32"})") != std::string::npos);
    CHECK(schema.find(R"("counts":{"type":"object","additionalProperties":{"type":"integer","format":"int64"}})") !=
          std::string::npos);
    CHECK(schema.find(
              R"("triple":{"type":"array","items":{"type":"integer","format":"int32"},"minItems":3,"maxItems":3})") !=
          std::string::npos);
    CHECK(schema.find(R"("choice":{"anyOf":[{"type":"integer","format":"int32"},{"type":"string"}]})") !=
          std::string::npos);
    CHECK(
        schema.find(
            R"("owner":{"anyOf":[{"type":"object","properties":{"error":{"type":"string"}},"required":["error"],"additionalProperties":false},{"type":"null"}]})") !=
        std::string::npos);
    CHECK(schema.find(R"("letter":{"type":"string"})") != std::string::npos);
}

TEST_CASE("openapi: success status and multiple error responses render", "[openapi]") {
    openapi::OpenApiSpec spec;
    spec.add_operation(std::vector<Method>{Method::Post}, "/users", openapi::OperationInfo{"create", "users", 201},
                       R"({"type":"object"})", R"({"type":"object"})", {},
                       {openapi::Response{400, "invalid request body", "application/json", R"({"type":"object"})"},
                        openapi::Response{409, "name already taken", "application/json", R"({"type":"object"})"}});

    const std::string doc = spec.render_json();
    const std::string expected =
        R"({"openapi":"3.1.0","info":{"title":"API","version":"0.0.0"},"paths":{"/users":{)"
        R"("post":{"tags":["users"],"summary":"create",)"
        R"("requestBody":{"required":true,"content":{"application/json":{"schema":{"type":"object"}}}},)"
        R"("responses":{"201":{"description":"Created","content":{"application/json":{"schema":{"type":"object"}}}},)"
        R"("400":{"description":"invalid request body","content":{"application/json":{"schema":{"type":"object"}}}},)"
        R"("409":{"description":"name already taken","content":{"application/json":{"schema":{"type":"object"}}}}}}}}})";
    CHECK(doc == expected);
}

TEST_CASE("openapi: parameters and security render utoipa-style", "[openapi]") {
    openapi::OpenApiSpec spec;
    spec.security_scheme("bearer", openapi::bearer());
    spec.add_operation(std::vector<Method>{Method::Get}, "/users",
                       openapi::OperationInfo{.summary = "list users",
                                              .tag = "user",
                                              .description = "page through users",
                                              .operation_id = "listUsers",
                                              .security = {"bearer"}},
                       "", R"({"type":"object"})",
                       {openapi::query<std::string>("q", {.description = "search term"}),
                        openapi::header<std::string>("x-token", {.required = true})},
                       {openapi::resp<ErrorBody>(400, "bad request")});

    const std::string doc = spec.render_json();
    CHECK(doc.find(R"("securitySchemes":{"bearer":{"type":"http","scheme":"bearer"}})") != std::string::npos);
    CHECK(doc.find(R"("security":[{"bearer":[]}])") != std::string::npos);
    CHECK(doc.find(R"("operationId":"listUsers")") != std::string::npos);
    CHECK(doc.find(R"("parameters":[{"name":"q","in":"query","description":"search term","schema":)") !=
          std::string::npos);
    CHECK(doc.find(R"({"name":"x-token","in":"header","required":true)") != std::string::npos);
}

TEST_CASE("openapi: document and Swagger UI are served", "[openapi]") {
    Router router;
    router.route(
        Method::Get, "/users/{id}",
        [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("user");
        },
        openapi::doc().response<UserProfile>());
    router.serve_openapi("/openapi.json");
    router.serve_swagger_ui("/swagger", "/openapi.json");

    {
        auto writer = dispatch(router, "/openapi.json");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body.rfind(R"({"openapi":"3.1.0")", 0) == 0);
        CHECK(writer->last_body.find(R"("/users/{id}")") != std::string::npos);
        CHECK(writer->last_body.find(R"("properties")") != std::string::npos);
    }
    {
        auto writer = dispatch(router, "/swagger");
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body.find("SwaggerUIBundle") != std::string::npos);
        CHECK(writer->last_body.find("/openapi.json") != std::string::npos);
    }
    // Missing on the quiet paths: nothing else was registered, so 404.
    CHECK(dispatch(router, "/other")->last_status == status::not_found);

    // The reconciliation pass runs over the collected operations.
    CHECK(router.openapi().operations().size() == 1);
    router.verify_openapi();
}

TEST_CASE("openapi: duplicate path/method entries render one operation key", "[openapi]") {
    openapi::OpenApiSpec spec;
    spec.add_operation(std::vector<Method>{Method::Get}, "/dup", openapi::OperationInfo{}, "", "");
    spec.add_operation(std::vector<Method>{Method::Get}, "/dup", openapi::OperationInfo{}, "", "");

    const std::string doc = spec.render_json();
    std::size_t count = 0;
    for (std::size_t pos = 0; (pos = doc.find("\"get\":", pos)) != std::string::npos; ++pos) {
        ++count;
    }
    CHECK(count == 1);
}

TEST_CASE("openapi: non-nullable fields are required, optional fields are not", "[openapi]") {
    const std::string schema = openapi::schema_json<openapi_types::RequiredReq>();
    CHECK(schema.find(R"("required":["name"])") != std::string::npos);
    CHECK(schema.find(R"("required":["name","age"])") == std::string::npos);
    CHECK(schema.find(R"("age":{"anyOf":[{"type":"integer","format":"int32"},{"type":"null"}]})") != std::string::npos);
}

TEST_CASE("openapi: path parameters are always required", "[openapi]") {
    // OAS 3.1 rejects a path parameter without required:true, so the factory
    // cannot emit one.
    CHECK(openapi::path<std::int64_t>("id").required);
    CHECK_FALSE(openapi::query<std::string>("q").required);
}

TEST_CASE("openapi: a multi-method descriptor gets unique operationIds and drops CONNECT", "[openapi]") {
    openapi::OpenApiSpec spec;
    openapi::OperationInfo shared;
    shared.operation_id = "shared";
    spec.add_operation({Method::Get, Method::Post}, "/a", shared, "", "");
    openapi::OperationInfo websocket;
    websocket.operation_id = "ws";
    spec.add_operation({Method::Get, Method::Connect}, "/ws", websocket, "", "");

    const std::string doc = spec.render_json();
    CHECK(doc.find(R"("operationId":"shared_get")") != std::string::npos);
    CHECK(doc.find(R"("operationId":"shared_post")") != std::string::npos);
    CHECK(doc.find(R"("operationId":"shared")") == std::string::npos);
    CHECK(doc.find(R"("operationId":"ws")") != std::string::npos);
    CHECK(doc.find(R"("connect")") == std::string::npos);
}

TEST_CASE("openapi: annotations and standard type formats reach the schema", "[openapi]") {
    const std::string schema = openapi::schema_json<openapi_types::RichTypes>();
    CHECK(schema.find(R"("id":{"type":"integer","examples":["x"],"format":"uuid","minimum":1})") != std::string::npos);
    CHECK(schema.find(R"("when":{"type":"string","format":"date-time"})") != std::string::npos);
    CHECK(schema.find(R"("tags":{"type":"array","uniqueItems":true,"items":{"type":"integer","format":"int32"}})") !=
          std::string::npos);
    CHECK(schema.find(
              R"("points":{"type":"array","items":{"type":"integer","format":"int32"},"minItems":3,"maxItems":3})") !=
          std::string::npos);
    // The enum's wire values come from glz::meta.
    CHECK(schema.find(R"("shade":{"type":"string","enum":["light","dark"]})") != std::string::npos);
}

TEST_CASE("openapi: components are named after their C++ types", "[openapi]") {
    Router router;
    router.route(
        Method::Get, "/rich",
        [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("rich");
        },
        openapi::doc().response<openapi_types::RichTypes>().error<ErrorBody>(status::bad_request, "bad"));

    const std::string doc = router.openapi().render_json();
    // namespace-qualified types keep their glaze name, normalized for OAS keys.
    CHECK(doc.find(R"("openapi_types.RichTypes":{)") != std::string::npos);
    CHECK(doc.find(R"("openapi_types.ErrorBody":{)") != std::string::npos);
    CHECK(doc.find(R"("$ref":"#/components/schemas/openapi_types.RichTypes")") != std::string::npos);
    CHECK(doc.find(R"("$ref":"#/components/schemas/openapi_types.ErrorBody")") != std::string::npos);
}

TEST_CASE("openapi: nest and merge carry child operations under the prefix", "[openapi][router]") {
    Router child;
    child.route(
        Method::Get, "/users/{id}",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("user");
        },
        openapi::doc().operation_id("getUser").summary("get a user"));
    Router merged;
    merged.route(
        Method::Get, "/ping",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("pong");
        },
        openapi::doc().operation_id("ping"));
    merged.merge(std::move(child));

    Router parent;
    parent.route(
        Method::Get, "/health",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("ok");
        },
        openapi::doc().operation_id("health"));
    Router nested;
    nested.route(
        Method::Get, "/items/{itemId}",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("item");
        },
        openapi::doc().operation_id("getItem"));
    parent.nest("/api", std::move(nested));

    const std::string doc = parent.openapi().render_json();
    CHECK(doc.find(R"("/health")") != std::string::npos);
    CHECK(doc.find(R"("/api/items/{itemId}")") != std::string::npos);
    CHECK(doc.find(R"("operationId":"getItem")") != std::string::npos);

    const std::string merged_doc = merged.openapi().render_json();
    CHECK(merged_doc.find(R"("/ping")") != std::string::npos);
    CHECK(merged_doc.find(R"("/users/{id}")") != std::string::npos);
    CHECK(merged_doc.find(R"("operationId":"getUser")") != std::string::npos);
}

TEST_CASE("openapi: Go catch-all and end anchor normalize to OAS paths", "[openapi][router]") {
    Router router;
    router.route(
        Method::Get, "/files/{path...}",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("file");
        },
        openapi::doc().operation_id("getFile"));
    router.route(
        Method::Get, "/anchor/{$}",
        [](Request &, Response &res) -> capy::task<void> {
            res.status(status::ok);
            co_await res.send("anchor");
        },
        openapi::doc().operation_id("anchorRoot"));

    const std::string doc = router.openapi().render_json();
    CHECK(doc.find(R"("/files/{path}")") != std::string::npos);
    CHECK(doc.find(R"("/anchor/")") != std::string::npos);
    CHECK(doc.find(R"("operationId":"getFile")") != std::string::npos);
    CHECK(doc.find(R"("operationId":"anchorRoot")") != std::string::npos);
}
