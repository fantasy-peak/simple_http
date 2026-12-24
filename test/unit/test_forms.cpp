// QueryParams and Request::cookie (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <utility>

#include <simple_http/http/body.h>
#include <simple_http/http/params.h>
#include <simple_http/http/request.h>

using namespace simple_http;

namespace {

Request make_request(std::string target) {
    return Request(Method::Get, "GET", Version::Http11, std::move(target), Headers{}, Body(Body::Reader{}), "", false);
}

} // namespace

TEST_CASE("proto/query: decodes pairs, plus-as-space and percent escapes", "[forms]") {
    auto q = QueryParams::parse("a=1&b=hello+world&c=%E4%B8%AD&flag");
    CHECK(q.get("a") == "1");
    CHECK(q.get("b") == "hello world");
    CHECK(q.get("c") == "\xE4\xB8\xAD");
    CHECK(q.get("flag") == "");
    CHECK_FALSE(q.get("missing").has_value());
    CHECK(q.contains("flag"));
    CHECK(q.items().size() == 4);
}

TEST_CASE("proto/query: repeated names keep every value in order", "[forms]") {
    auto q = QueryParams::parse("tag=a&tag=b&x=1&tag=c");
    CHECK(q.get("tag") == "a");
    CHECK(q.get_all("tag").size() == 3);
    CHECK(q.get_all("tag")[1] == "b");
    auto bad = QueryParams::parse("v=%zz&ok=1");
    CHECK(bad.get("v") == "%zz");
    CHECK(bad.get("ok") == "1");
    CHECK(QueryParams::parse("").empty());
    CHECK(QueryParams::parse("&").empty());
}

TEST_CASE("proto/request: cookie() picks a name from the Cookie header", "[forms]") {
    Request req = make_request("/");
    CHECK_FALSE(req.cookie("sid").has_value());
    req.headers().add_lower("cookie", "theme=dark; sid=abc123; prefs=\"a,b\"");
    CHECK(req.cookie("sid") == "abc123");
    CHECK(req.cookie("theme") == "dark");
    CHECK(req.cookie("prefs") == "a,b");
    CHECK_FALSE(req.cookie("missing").has_value());
}
