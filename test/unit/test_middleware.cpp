// Middleware not covered by test_middleware_extras_next.cpp: request id,
// access log, basic auth, real IP, path rewrites and slash redirects. Ported
// from test/unit/test_middleware.cpp and the middleware half of test_forms.cpp.

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/logging.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/access_log.h>
#include <simple_http/middleware/middleware.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

struct CapturingSink final : LogSink {
    struct Rec {
        LogLevel level;
        std::string category;
        std::string message;
        std::vector<std::pair<std::string, std::string>> attrs;

        [[nodiscard]] std::string attr(std::string_view key) const {
            for (const auto &[name, value] : attrs) {
                if (name == key) {
                    return value;
                }
            }
            return {};
        }
    };
    std::vector<Rec> records;

    bool enabled(LogLevel) const noexcept override { return true; }

    void log(const LogRecord &record) override {
        Rec rec{record.level, std::string{record.category}, std::string{record.message}, {}};
        for (const Attr &attr : record.attrs) {
            rec.attrs.emplace_back(std::string{attr.key}, detail::attr_text(attr));
        }
        records.push_back(std::move(rec));
    }
};

struct SinkScope {
    std::shared_ptr<LogSink> previous;
    explicit SinkScope(std::shared_ptr<LogSink> sink) : previous(log_sink()) { set_log_sink(std::move(sink)); }
    ~SinkScope() { set_log_sink(std::move(previous)); }
};

} // namespace

TEST_CASE("middleware: request_id adopts, generates, echoes and publishes", "[middleware]") {
    // A client-provided id is adopted and echoed back verbatim.
    {
        Router router;
        std::string seen;
        router.use(middleware::request_id());
        router.get("/echo", [&seen](Request &req, Response &res) -> Task {
            if (const auto id = req.get_request_state<RequestId>()) {
                seen = id->value;
            }
            co_await res.status(status::ok).send("ok");
        });

        auto req = make_request("/echo", Method::Get, {{std::string{field::x_request_id}, "client-trace-1"}});
        auto sink = dispatch(router, req);
        CHECK(sink->header(field::x_request_id) == "client-trace-1");
        CHECK(seen == "client-trace-1");
    }
    // Without one, a fresh id is generated, echoed and published.
    {
        Router router;
        std::string seen;
        router.use(middleware::request_id());
        router.get("/echo", [&seen](Request &req, Response &res) -> Task {
            if (const auto id = req.get_request_state<RequestId>()) {
                seen = id->value;
            }
            co_await res.status(status::ok).send("ok");
        });

        auto sink = dispatch(router, make_request("/echo"));
        const std::string generated = sink->header(field::x_request_id);
        CHECK(generated.size() == 32); // 16 random bytes, hex
        CHECK(seen == generated);
    }
}

TEST_CASE("middleware: access_log records after the chain with the real status", "[middleware]") {
    auto sink = std::make_shared<CapturingSink>();
    CapturingSink *captured = sink.get();
    SinkScope scope{sink};

    Router router;
    router.use(middleware::access_log());
    router.get("/ok", [](Request &, Response &res) -> Task { co_await res.status(status::accepted).send("ok"); });

    dispatch(router, make_request("/ok"));
    REQUIRE(captured->records.size() == 1);
    const auto &record = captured->records.front();
    CHECK(record.level == LogLevel::Info);
    CHECK(record.category == "access");
    CHECK(record.message == "request");
    CHECK(record.attr("method") == "GET");
    CHECK(record.attr("path") == "/ok");
    CHECK(record.attr("status") == std::to_string(status::accepted));
}

TEST_CASE("middleware: basic_auth accepts the right pair and 401s the rest", "[middleware]") {
    const auto run = [](std::optional<std::string> authorization, bool &ran) {
        Router router;
        router.use(middleware::basic_auth("svc", "s3cret"));
        router.get("/secure", [&ran](Request &, Response &res) -> Task {
            ran = true;
            co_await res.status(status::ok).send("data");
        });
        std::vector<std::pair<std::string, std::string>> fields;
        if (authorization) {
            fields.emplace_back(std::string{field::authorization}, std::move(*authorization));
        }
        return dispatch(router, make_request("/secure", Method::Get, std::move(fields)));
    };

    bool ran = false;
    {
        // Missing credentials: 401 + WWW-Authenticate, and the route never runs.
        auto sink = run(std::nullopt, ran);
        CHECK(sink->last_status == status::unauthorized);
        CHECK(sink->header(field::www_authenticate).find("Basic") == 0);
        CHECK_FALSE(ran);
    }
    {
        // Correct credentials (RFC 7617: user + ":" + pass, base64).
        ran = false;
        auto sink = run("Basic " + base64_encode("svc:s3cret"), ran);
        CHECK(sink->last_status == status::ok);
        CHECK(ran);
    }
    {
        // Wrong password, and a garbage token, are both 401. The scheme name is
        // matched case-insensitively.
        ran = false;
        auto sink = run("basic " + base64_encode("svc:wrong"), ran);
        CHECK(sink->last_status == status::unauthorized);
        CHECK_FALSE(ran);
    }
    {
        ran = false;
        auto sink = run("Basic !!!not-base64!!!", ran);
        CHECK(sink->last_status == status::unauthorized);
        CHECK_FALSE(ran);
    }
}

TEST_CASE("middleware: real_ip trusts forwarded headers only from a trusted peer", "[middleware]") {
    const auto resolve = [](std::string peer, std::vector<std::pair<std::string, std::string>> fields,
                            std::vector<std::string> trusted) {
        auto req = make_request("/", Method::Get, std::move(fields), Body(Body::Reader{}), std::move(peer));
        std::string seen;
        auto sink = run_middleware(middleware::real_ip(std::move(trusted)), req,
                                   [&seen](Request &request, Response &res) -> Task {
                                       seen = std::string{request.peer_address()};
                                       co_await res.status(status::ok).send("ok");
                                   });
        REQUIRE(sink->last_status == status::ok);
        return seen;
    };

    const std::vector<std::string> trusted{"10.0.0.0/8"};
    // A direct, untrusted peer cannot speak for anyone else.
    CHECK(resolve("127.0.0.1:4444", {{"x-real-ip", "1.2.3.4"}}, trusted) == "127.0.0.1:4444");
    CHECK(resolve("127.0.0.1:4444", {{"x-forwarded-for", "1.2.3.4"}}, trusted) == "127.0.0.1:4444");
    // An empty trust list means "trust no proxy" (fail closed).
    CHECK(resolve("127.0.0.1:4444", {{"x-real-ip", "1.2.3.4"}}, {}) == "127.0.0.1:4444");

    // From a trusted proxy, X-Real-IP wins...
    CHECK(resolve("10.1.2.3:4444", {{"x-real-ip", "1.2.3.4"}}, trusted) == "1.2.3.4");
    // ...otherwise XFF is walked right-to-left and the first non-proxy is the
    // client.
    CHECK(resolve("10.1.2.3:4444", {{"x-forwarded-for", "1.2.3.4, 10.0.0.5"}}, trusted) == "1.2.3.4");
    CHECK(resolve("10.1.2.3:4444", {{"x-forwarded-for", "1.2.3.4, 8.8.8.8"}}, trusted) == "8.8.8.8");

    // X-Real-IP outranks XFF even when both are present.
    CHECK(resolve("10.1.2.3:4444", {{"x-real-ip", "9.9.9.9"}, {"x-forwarded-for", "1.2.3.4"}}, trusted) == "9.9.9.9");
    // An unparsable X-Real-IP falls through to XFF.
    CHECK(resolve("10.1.2.3:4444", {{"x-real-ip", "not-an-ip"}, {"x-forwarded-for", "1.2.3.4"}}, trusted) == "1.2.3.4");
}

// S5: `Location: //evil.example` is a scheme-relative URL, so a request target
// beginning with "//" (or "/\", which WHATWG parsers treat as "//") would turn
// redirect_slashes() into an open redirect. Such targets must be passed through.
TEST_CASE("middleware: redirect_slashes cannot emit a scheme-relative Location", "[middleware][security]") {
    const auto terminal = [](Request &, Response &res) -> Task { co_await res.status(status::ok).send("handled"); };
    for (const std::string target : {std::string{"//evil.example/"}, std::string{"/\\evil.example/"}}) {
        auto sink = run_middleware(middleware::redirect_slashes(), make_request(target), terminal);
        INFO(target);
        CHECK(sink->header(field::location).empty());
        CHECK(sink->last_status == status::ok);
    }
}

TEST_CASE("middleware: redirect_slashes redirects the slash form and leaves the root alone", "[middleware]") {
    Router router;
    router.use(middleware::redirect_slashes());
    router.get("/pets", [](Request &, Response &res) -> Task { co_await res.status(status::ok).send("pets"); });

    {
        auto sink = dispatch(router, make_request("/pets/?q=1"));
        CHECK(sink->last_status == status::moved_permanently);
        CHECK(sink->header(field::location) == "/pets?q=1"); // query preserved
    }
    {
        // The canonical form reaches the route; the root is not redirected.
        auto sink = dispatch(router, make_request("/pets"));
        CHECK(sink->last_status == status::ok);
        auto root = dispatch(router, make_request("/"));
        CHECK(root->last_status == status::not_found);
    }
}

TEST_CASE("middleware: clean_path normalizes and rejects traversal", "[middleware]") {
    Router router;
    router.use(middleware::clean_path());
    router.get("/a/b", [](Request &, Response &res) -> Task { co_await res.status(status::ok).send("ab"); });

    {
        // Double slashes and dot segments collapse; the clean target reaches the
        // route and the request itself is rewritten.
        auto req = make_request("/a//./b");
        auto sink = dispatch(router, req);
        CHECK(sink->last_status == status::ok);
        CHECK(req->path() == "/a/b");
    }
    {
        // ".." segments are refused with a 400 before they can reach anything.
        auto sink = dispatch(router, make_request("/a/../etc/passwd"));
        CHECK(sink->last_status == status::bad_request);
    }
    {
        // A canonical path passes through untouched and keeps its query.
        auto req = make_request("/a/b?q=1");
        auto sink = dispatch(router, req);
        CHECK(sink->last_status == status::ok);
        CHECK(req->query() == "q=1");
    }
}

TEST_CASE("middleware: strip_prefix re-mounts a sub-application at its root", "[middleware]") {
    Router router;
    router.use(middleware::strip_prefix("/api"));
    router.get("/users", [](Request &, Response &res) -> Task { co_await res.status(status::ok).send("users"); });

    {
        auto req = make_request("/api/users?page=2");
        auto sink = dispatch(router, req);
        CHECK(sink->last_status == status::ok);
        CHECK(sink->last_body == "users");
        CHECK(req->path() == "/users");
        CHECK(req->query() == "page=2");
    }
    {
        // The bare prefix maps to "/".
        auto sink = dispatch(router, make_request("/api"));
        CHECK(sink->last_status == status::not_found);
    }
    {
        // Outside the prefix (including a look-alike segment), the request is
        // left untouched.
        auto req = make_request("/health");
        dispatch(router, req);
        CHECK(req->path() == "/health");

        auto lookalike = make_request("/apix/users");
        dispatch(router, lookalike);
        CHECK(lookalike->path() == "/apix/users");
    }
}
