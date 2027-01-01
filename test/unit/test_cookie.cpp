// Response cookie model/serialization and the Response::set_cookie/clear_cookie
// API (http/cookie.h).

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>

#include <simple_http/core/http_field.h>
#include <simple_http/http/cookie.h>
#include <simple_http/http/response.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

TEST_CASE("http/cookie: ResponseCookie serializes attributes in wire order", "[cookie]") {
    ResponseCookie cookie;
    cookie.name = "sid";
    cookie.value = "abc123";
    cookie.path = "/";
    cookie.domain = "example.com";
    cookie.expires_unix = 784111777;
    cookie.http_only = true;
    cookie.secure = true;
    cookie.same_site = SameSite::Lax;
    cookie.partitioned = true;

    const auto value = format_set_cookie(cookie);
    REQUIRE(value.has_value());
    CHECK(*value == "sid=abc123; Path=/; Domain=example.com; Expires=Sun, 06 Nov 1994 08:49:37 GMT; "
                    "HttpOnly; Secure; SameSite=Lax; Partitioned");
}

TEST_CASE("http/cookie: max_age and SameSite serialization", "[cookie]") {
    ResponseCookie cookie;
    cookie.name = "n";
    cookie.value = "v";
    cookie.max_age = std::chrono::seconds{60};
    auto value = format_set_cookie(cookie);
    REQUIRE(value.has_value());
    CHECK(value->find("; Max-Age=60") != std::string::npos);
    CHECK(value->find("; Expires=") != std::string::npos);

    cookie.max_age = std::chrono::seconds{-1};
    value = format_set_cookie(cookie);
    REQUIRE(value.has_value());
    CHECK(*value == "n=v; Expires=Thu, 01 Jan 1970 00:00:01 GMT; Max-Age=0");

    cookie.max_age = std::chrono::seconds{0};
    cookie.expires_unix = 784111777;
    cookie.same_site = SameSite::None;
    value = format_set_cookie(cookie);
    REQUIRE(value.has_value());
    CHECK(*value == "n=v; Expires=Sun, 06 Nov 1994 08:49:37 GMT; SameSite=None");

    cookie.expires_unix.reset();
    cookie.same_site = SameSite::Strict;
    value = format_set_cookie(cookie);
    REQUIRE(value.has_value());
    CHECK(*value == "n=v; SameSite=Strict");
}

TEST_CASE("http/cookie: invalid names, values and attributes fail closed", "[cookie]") {
    ResponseCookie cookie;
    cookie.name = "bad name";
    cookie.value = "1";
    CHECK_FALSE(format_set_cookie(cookie).has_value());

    cookie.name = "sid";
    cookie.value = "a;b";
    CHECK_FALSE(format_set_cookie(cookie).has_value());

    cookie.value = "ok";
    cookie.path = "/; Domain=evil.example";
    CHECK_FALSE(format_set_cookie(cookie).has_value());

    cookie.path = "/";
    cookie.domain = "evil.example\r\nx: y";
    CHECK_FALSE(format_set_cookie(cookie).has_value());

    cookie.domain = "has space.example";
    CHECK_FALSE(format_set_cookie(cookie).has_value());
}

TEST_CASE("http/cookie: Response set_cookie and clear_cookie", "[cookie]") {
    CaptureSink sink;
    Response res(sink, false);

    const auto ok = res.set_cookie(ResponseCookie{.name = "sid", .value = "1", .path = "/"});
    CHECK(ok == Error{});
    const auto cleared = res.clear_cookie("sid", "/");
    CHECK(cleared == Error{});

    const auto values = res.headers().get_all(field::set_cookie);
    REQUIRE(values.size() == 2);
    CHECK(values[0] == "sid=1; Path=/");
    CHECK(values[1] == "sid=; Path=/; Expires=Thu, 01 Jan 1970 00:00:01 GMT; Max-Age=0");

    const auto bad = res.set_cookie(ResponseCookie{.name = "bad name", .value = "1"});
    CHECK(bad == make_error_code(std::errc::invalid_argument));
    CHECK(res.headers().get_all(field::set_cookie).size() == 2);
}
