// proto/: Headers and Request value semantics (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <utility>

#include <simple_http/http/body.h>
#include <simple_http/http/request.h>
#include <simple_http/proto/headers.h>

using namespace simple_http;

namespace {

Request make_request(std::string target) {
    return Request(Method::Get, "GET", Version::Http11, std::move(target), Headers{}, Body(Body::Reader{}), "", false);
}

} // namespace

TEST_CASE("proto/headers: lookup is case-insensitive, storage is lowercased", "[proto]") {
    Headers h;
    h.add("Content-Type", "text/plain");
    h.add("X-Trace", "abc");

    CHECK(h.size() == 2);
    CHECK(h.fields()[0].first == "content-type");
    CHECK(h.get("content-type") == "text/plain");
    CHECK(h.get("CONTENT-TYPE") == "text/plain");
    CHECK(h.get("Content-Type") == "text/plain");
    CHECK(h.contains("x-trace"));
    CHECK_FALSE(h.contains("x-missing"));
    CHECK_FALSE(h.get("content").has_value());
}

TEST_CASE("proto/headers: order, duplicates and clearing", "[proto]") {
    Headers h;
    h.add_lower("a", "1");
    h.add_lower("b", "2");
    h.add_lower("a", "3");

    std::string seen;
    for (const auto &[name, value] : h)
        seen += name + "=" + value + ";";
    CHECK(seen == "a=1;b=2;a=3;");
    CHECK(h.get("a") == "1");

    h.clear();
    CHECK(h.empty());
    CHECK(h.size() == 0);
}

TEST_CASE("proto/headers: lookup folds ASCII case and nothing else", "[proto]") {
    Headers h;
    h.add("Content-Length", "12");
    CHECK(h.get("content-length").has_value());
    CHECK(h.get("CONTENT-LENGTH").has_value());
    CHECK_FALSE(h.get("content-lengths").has_value());
    CHECK_FALSE(h.get("content_lengt").has_value());

    Headers high;
    high.add("\xC3\xA9", "v");
    CHECK(high.get("\xC3\xA9").has_value());
    CHECK_FALSE(high.get("\xC3").has_value());
}

TEST_CASE("proto/request: target splitting and method tokens", "[proto]") {
    Request req = make_request("/");

    req.set_target("/a/b?c=d&e=f");
    CHECK(req.target() == "/a/b?c=d&e=f");
    CHECK(req.path() == "/a/b");
    CHECK(req.query() == "c=d&e=f");

    req.set_target("/only");
    CHECK(req.path() == "/only");
    CHECK(req.query().empty());

    req.set_target("/odd?");
    CHECK(req.path() == "/odd");
    CHECK(req.query().empty());

    req.set_target("/q?a?b");
    CHECK(req.path() == "/q");
    CHECK(req.query() == "a?b");

    req.set_method_token("PROPFIND");
    CHECK(req.method() == Method::Unknown);
    CHECK(req.method_token() == "PROPFIND");
    req.set_method_token("POST");
    CHECK(req.method() == Method::Post);
}

TEST_CASE("proto/request: typed state survives a move", "[proto]") {
    Request source = make_request("/x");
    source.set_request_state(std::make_shared<std::string>("principal"));
    source.set_request_state(std::make_shared<int>(42));

    Request moved{std::move(source)};
    REQUIRE(moved.get_request_state<std::string>() != nullptr);
    CHECK(*moved.get_request_state<std::string>() == "principal");
    REQUIRE(moved.get_request_state<int>() != nullptr);
    CHECK(*moved.get_request_state<int>() == 42);

    Request assigned = make_request("/");
    assigned = std::move(moved);
    REQUIRE(assigned.get_request_state<std::string>() != nullptr);
    CHECK(*assigned.get_request_state<std::string>() == "principal");
    CHECK(assigned.target() == "/x");
}
