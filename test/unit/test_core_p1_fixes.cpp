#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include <simple_http/client/cookie_jar.h>
#include <simple_http/core/resolve.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/http/params.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/middleware/path.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

capy::task<capy::results<std::vector<corosio::endpoint>>> make_resolve_task(corosio::io_context &ioc) {
    return resolve_endpoints(
        ioc, ResolveFn{[](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
            co_return capy::results<std::vector<corosio::endpoint>>{Error{}, {}};
        }},
        "localhost", 80);
}

} // namespace

TEST_CASE("cookie_jar: insecure Set-Cookie cannot replace or delete Secure cookie", "[cookie][p1]") {
    CookieJar jar;
    Headers good;
    good.add("set-cookie", "sid=good; Secure; Path=/");
    jar.store("https://example.com/", good);
    Headers evil;
    evil.add("set-cookie", "sid=evil; Path=/");
    jar.store("http://example.com/", evil);
    CHECK(jar.cookie_header("https://example.com/") == "sid=good");
    Headers del;
    del.add("set-cookie", "sid=; Path=/; Max-Age=0");
    jar.store("http://example.com/", del);
    CHECK(jar.cookie_header("https://example.com/") == "sid=good");
}

TEST_CASE("real_ip merges multiple X-Forwarded-For field lines", "[middleware][p1]") {
    auto req = make_request("/", Method::Get, {{"x-forwarded-for", "1.2.3.4"}, {"x-forwarded-for", "203.0.113.9"}},
                            Body(Body::Reader{}), "10.0.0.1:5555");
    std::string seen;
    run_middleware(middleware::real_ip({"10.0.0.1"}), req, [&](Request &r, Response &res) -> Task {
        seen = r.peer_address();
        co_await res.send("ok");
    });
    CHECK(seen == "203.0.113.9");
}

TEST_CASE("strip_prefix preserves encoded '?' in path", "[middleware][path][p1]") {
    Router r;
    r.use(middleware::strip_prefix("/api"));
    std::string seen_path, seen_query;
    r.fallback([&](Request &req, Response &res) -> Task {
        seen_path = std::string(req.path());
        seen_query = std::string(req.query());
        co_await res.send("ok");
    });
    auto sink = dispatch(r, make_request("/api/a%3Fb/c"));
    CHECK(sink->last_status == 200);
    CHECK(seen_path == "/a?b/c");
    CHECK(seen_query.empty());
}

TEST_CASE("redirect_slashes percent-encodes decoded '?' in Location", "[middleware][path][p1]") {
    Router r;
    r.use(middleware::redirect_slashes());
    r.get("/a", [](Request &, Response &res) -> Task { co_await res.send(""); });
    auto sink = dispatch(r, make_request("/a%3Fb/"));
    CHECK(sink->header("location") == "/a%3Fb");
}

TEST_CASE("clean_path keeps decoded req.path for routing", "[middleware][path][p1]") {
    Router r;
    r.use(middleware::clean_path());
    std::string seen;
    r.get("/hello world", [&](Request &req, Response &res) -> Task {
        seen = std::string(req.path());
        co_await res.send("ok");
    });
    auto sink = dispatch(r, make_request("/hello%20world"));
    CHECK(sink->last_status == 200);
    CHECK(seen == "/hello world");
}

TEST_CASE("multipart stream bounds boundary-padding lookahead", "[multipart][p1]") {
    MultipartStreamParser p("X", 4, 10);
    MultipartStreamCallbacks cb;
    cb.on_part_begin = [](const MultipartPart &) { return true; };
    cb.on_part_data = [](std::string_view) { return true; };
    REQUIRE(p.feed("--X\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nabcd\r\n--X", cb));
    CHECK_FALSE(p.feed(std::string(1 << 20, ' '), cb));
}

TEST_CASE("QueryParams::parse is linear on many '&' segments", "[params][p1]") {
    std::string q;
    q.reserve(256 * 1024);
    for (int i = 0; i < 1 << 17; ++i)
        q += "a&";
    const auto t0 = std::chrono::steady_clock::now();
    auto parsed = QueryParams::parse(q);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(parsed.get_all("a").size() == static_cast<std::size_t>(1u << 17));
    CHECK(ms < 100);
}

TEST_CASE("resolve_endpoints owns its ResolveFn across lazy start", "[resolve][p1]") {
    corosio::io_context ioc{1};
    bool ok = false;
    auto run_task_body_122 = [&]() -> Task {
        auto task = make_resolve_task(ioc);
        auto [ec, endpoints] = co_await std::move(task);
        ok = !ec && endpoints.empty();
    };
    run_task(run_task_body_122());
    CHECK(ok);
}
