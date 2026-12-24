// session and CSRF middleware, ported from the framework half of
// test/unit/test_framework.cpp. Driven through a real Router so the cookie,
// request-state and save ordering are exercised together.

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/session.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

TEST_CASE("framework: session creates, loads and persists server-side data", "[framework][session]") {
    auto store = std::make_shared<MemorySessionStore>();
    Router router;
    router.use(middleware::session(store, SessionConfig{.cookie_name = "sid", .secure = false}));
    router.post("/set", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        if (state == nullptr) {
            co_await res.status(status::internal_server_error).send("no session");
            co_return;
        }
        state->set("uid", "42");
        co_await res.status(status::no_content).send("");
    });
    router.get("/get", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        const auto uid = state != nullptr ? state->get("uid") : std::nullopt;
        co_await res.status(status::ok).send(uid ? std::string{*uid} : std::string{"none"});
    });
    router.get("/rotate", [](Request &req, Response &res) -> Task {
        auto *state = session(req);
        if (state != nullptr) {
            state->regenerate_id();
            state->set("uid", "99");
        }
        co_await res.status(status::ok).send("rotated");
    });

    auto first = make_request("/set", Method::Post);
    auto first_sink = dispatch(router, first);
    REQUIRE(first_sink->has_header(field::set_cookie));
    const std::string id = cookie_value(first_sink->header(field::set_cookie));
    REQUIRE_FALSE(id.empty());
    CHECK(store->size() == 1);

    auto second = make_request("/get", Method::Get, {{"cookie", "sid=" + id}});
    CHECK(dispatch(router, second)->last_body == "42");

    auto rotate = make_request("/rotate", Method::Get, {{"cookie", "sid=" + id}});
    auto rotate_sink = dispatch(router, rotate);
    const std::string rotated = last_cookie_value(*rotate_sink);
    REQUIRE_FALSE(rotated.empty());
    CHECK(rotated != id);
    // Rotation replaces the old entry instead of leaving both resolvable.
    CHECK(store->size() == 1);

    auto stale = make_request("/get", Method::Get, {{"cookie", "sid=" + id}});
    CHECK(dispatch(router, stale)->last_body == "none");

    auto fresh = make_request("/get", Method::Get, {{"cookie", "sid=" + rotated}});
    CHECK(dispatch(router, fresh)->last_body == "99");
}

TEST_CASE("framework: CSRF is a double-submit check for unsafe methods", "[framework][csrf]") {
    Router router;
    router.use(middleware::csrf(CsrfConfig{.cookie_name = "csrf", .secure = false}));
    bool submitted = false;
    router.get("/token", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send(std::string{csrf_token(req)});
    });
    router.post("/submit", [&submitted](Request &, Response &res) -> Task {
        submitted = true;
        co_await res.status(status::no_content).send("");
    });

    auto token_sink = dispatch(router, make_request("/token"));
    REQUIRE(token_sink->has_header(field::set_cookie));
    const std::string token = cookie_value(token_sink->header(field::set_cookie));
    REQUIRE_FALSE(token.empty());
    CHECK(token_sink->last_body == token);

    auto good = make_request("/submit", Method::Post, {{"cookie", "csrf=" + token}, {"x-csrf-token", token}});
    CHECK(dispatch(router, good)->last_status == status::no_content);
    CHECK(submitted);

    submitted = false;
    auto missing = make_request("/submit", Method::Post, {{"cookie", "csrf=" + token}});
    CHECK(dispatch(router, missing)->last_status == status::forbidden);
    CHECK_FALSE(submitted);

    auto wrong = make_request("/submit", Method::Post, {{"cookie", "csrf=" + token}, {"x-csrf-token", "wrong"}});
    CHECK(dispatch(router, wrong)->last_status == status::forbidden);
    CHECK_FALSE(submitted);
}

TEST_CASE("framework: CSRF exempts configured paths", "[framework][csrf]") {
    Router router;
    router.use(middleware::csrf(CsrfConfig{.exempt_paths = {"/webhook"}}));
    router.post("/webhook", [](Request &, Response &res) -> Task { co_await res.status(status::ok).send("ok"); });
    CHECK(dispatch(router, make_request("/webhook", Method::Post))->last_body == "ok");
}

TEST_CASE("framework: CSRF validates Origin/Referer like gorilla", "[framework][csrf]") {
    Router router;
    router.use(
        middleware::csrf(CsrfConfig{.cookie_name = "csrf", .secure = false, .trusted_origins = {"trusted.example"}}));
    router.get("/token", [](Request &req, Response &res) -> Task {
        co_await res.status(status::ok).send(std::string{csrf_token(req)});
    });
    router.post("/submit", [](Request &, Response &res) -> Task { co_await res.status(status::no_content).send(""); });

    auto token_sink = dispatch(router, make_request("/token", Method::Get, {{"host", "app.example"}}));
    REQUIRE(token_sink->has_header(field::set_cookie));
    const std::string token = cookie_value(token_sink->header(field::set_cookie));
    REQUIRE_FALSE(token.empty());

    const auto post = [&](std::string origin, std::string referer, bool secure = false) {
        std::vector<std::pair<std::string, std::string>> fields{
            {"host", "app.example"}, {"cookie", "csrf=" + token}, {"x-csrf-token", token}};
        if (!origin.empty()) {
            fields.emplace_back("origin", std::move(origin));
        }
        if (!referer.empty()) {
            fields.emplace_back("referer", std::move(referer));
        }
        return dispatch(router,
                        make_request("/submit", Method::Post, std::move(fields), Body(Body::Reader{}), {}, secure));
    };

    // Same-origin (plaintext) passes; a foreign Origin is rejected before the
    // token is even considered.
    CHECK(post("http://app.example", "")->last_status == status::no_content);
    {
        auto sink = post("http://evil.example", "");
        CHECK(sink->last_status == status::forbidden);
        CHECK(sink->last_body == "Forbidden - origin invalid\n");
    }
    // A configured trusted Origin passes.
    CHECK(post("http://trusted.example", "")->last_status == status::no_content);
    // Plaintext without Origin/Referer opts out (gorilla's PlaintextHTTPRequest).
    CHECK(post("", "")->last_status == status::no_content);
    // TLS requires a Referer when no Origin is present.
    {
        auto sink = post("", "", true);
        CHECK(sink->last_status == status::forbidden);
        CHECK(sink->last_body == "Forbidden - referer not supplied\n");
    }
    // TLS accepts a same-host Referer and rejects a cleartext one.
    CHECK(post("", "https://app.example/form", true)->last_status == status::no_content);
    {
        auto sink = post("", "http://app.example/form", true);
        CHECK(sink->last_status == status::forbidden);
        CHECK(sink->last_body == "Forbidden - referer invalid\n");
    }
}
