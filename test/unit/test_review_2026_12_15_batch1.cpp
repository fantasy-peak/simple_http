// Reproduction tests for the first follow-up batch of the 2026-12-15 review.
// Each test encodes expected behavior and fails before the corresponding fix.

#ifndef _WIN32
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <simple_http/cookie_jar.h>
#include <simple_http/core/http_status.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/request.h>
#include <simple_http/response.h>
#include <simple_http/router.h>
#include <simple_http/websocket_reverse_proxy.h>
#include <simple_http/websocket_upgrade.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

struct TempRoot {
    std::filesystem::path path;

    TempRoot() {
        static unsigned counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("simple_http_batch1_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string &relative, const std::string &contents) const {
        std::filesystem::path file = path / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << contents;
    }
};

class CaptureCapability final : public UpgradeCapability {
  public:
    std::function<bool(const Request &)> check_origin;
    bool captured = false;

    capy::task<Result<std::unique_ptr<PreparedUpgrade>>> prepare(const Request &, Response &,
                                                                 const WebSocketUpgradeOptions &options) override {
        check_origin = options.check_origin;
        captured = true;
        co_return Result<std::unique_ptr<PreparedUpgrade>>{make_error_code(WebSocketErrc::already_started), nullptr};
    }
};

class ProxySink final : public ResponseSink {
  public:
    CaptureCapability *capability = nullptr;

    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
    [[nodiscard]] UpgradeCapability *upgrade_capability() noexcept override { return capability; }
};

std::shared_ptr<review_test::CaptureSink> dispatch_with_head(Router &router, std::shared_ptr<Request> req, bool head) {
    auto capture = std::make_shared<review_test::CaptureSink>();
    capture->head = head;
    Response res(*capture, head);
    auto task = [&]() -> capy::task<> { co_await router.dispatch(*req, res); };
    run_void(task());
    return capture;
}

} // namespace

TEST_CASE("batch1: CSRF exemption does not accept a traversal-shaped path", "[review][csrf][security]") {
    Router router;
    router.use(middleware::csrf(CsrfConfig{.exempt_paths = {"/webhooks/"}}));
    bool handler_ran = false;
    router.route_regex(Method::Post, "/webhooks/.*", [&handler_ran](Request &, Response &res) -> capy::task<void> {
        handler_ran = true;
        res.status(status::ok);
        co_await res.send("ok");
    });

    for (const char *target : {"/webhooks/../admin", "/webhooks/%2e%2e/admin"}) {
        INFO("target: " << target);
        const auto writer = dispatch(router, make_request(target, Method::Post));
        // Router rejects the malformed/traversal target before middleware runs.
        CHECK(writer->status == status::bad_request);
        CHECK_FALSE(handler_ran);
    }
}

TEST_CASE("batch1: WebSocket proxy guard keeps the default Origin check", "[review][ws][proxy][security]") {
    CaptureCapability capability;
    ProxySink sink;
    sink.capability = &capability;
    Response res(sink, false);

    WebSocketReverseProxyTarget target;
    bool guard_result = true;
    target.guard = [&guard_result](const Request &) { return guard_result; };
    const Handler handler = make_websocket_reverse_proxy(target);

    Headers headers;
    headers.add("host", "good.example");
    headers.add("origin", "https://evil.example");
    Request req(Method::Get, "GET", Version::Http11, "/ws", std::move(headers), Body(Body::Reader{}), "", true);
    req.set_websocket(true);
    run_void(handler(req, res));

    REQUIRE(capability.captured);
    REQUIRE(capability.check_origin);
    CHECK_FALSE(capability.check_origin(req));

    // Same-origin still reaches the guard; a rejecting guard still denies.
    Headers same_headers;
    same_headers.add("host", "good.example");
    same_headers.add("origin", "https://good.example");
    Request same(Method::Get, "GET", Version::Http11, "/ws", std::move(same_headers), Body(Body::Reader{}), "", true);
    same.set_websocket(true);
    CHECK(capability.check_origin(same));
    guard_result = false;
    CHECK_FALSE(capability.check_origin(same));
}

TEST_CASE("batch1: invalid reverse-proxy regex fails at registration", "[review][router][proxy]") {
    Router router;
    HttpReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 9;
    CHECK_THROWS_AS(router.http_reverse_proxy_regex("/api/(.*", target), std::runtime_error);
}

TEST_CASE("batch1: static failures do not leave representation headers", "[review][router][static]") {
    TempRoot root;
    root.write("app.js", "console.log('app');");
    root.write("app.js.br", "0123456789abcdefghij");
    root.write("app.js.gz", "0123456789abcdefghij");

    SECTION("oversized precompressed sibling falls through cleanly") {
        Router router;
        router.static_files("/", root.path, 10);
        const auto writer = dispatch(router, make_request("/app.js", Method::Get, {{"accept-encoding", "br"}}));
        CHECK(writer->status == status::not_found);
        CHECK_FALSE(writer->headers.contains(field::content_encoding));
        CHECK_FALSE(writer->headers.contains(field::vary));
    }

    SECTION("416 does not advertise an encoded body") {
        Router router;
        router.static_files("/", root.path, 1024);
        const auto writer = dispatch(
            router, make_request("/app.js", Method::Get, {{"accept-encoding", "br"}, {"range", "bytes=999-"}}));
        CHECK(writer->status == status::range_not_satisfiable);
        CHECK_FALSE(writer->headers.contains(field::content_encoding));
    }
}

TEST_CASE("batch1: Cookie Domain trailing dots cannot widen scope", "[review][cookie][security]") {
    CookieJar jar;
    Headers first;
    first.add("set-cookie", std::string{"x=1; Domain=com..; Path=/"});
    jar.store("http://evil.com./", first);
    CHECK(jar.cookie_header("http://victim.com./").empty());

    Headers second;
    second.add("set-cookie", std::string{"y=1; Domain=example.com.; Path=/"});
    jar.store("http://example.com./", second);
    CHECK(jar.cookie_header("http://other.example.com./").empty());
}

TEST_CASE("batch1: ETag middleware returns 304 for conditional HEAD", "[review][middleware][etag]") {
    Router router;
    router.use(middleware::etag());
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(status::ok);
        res.content_type("text/plain");
        co_await res.send("hello");
    });

    const auto get = dispatch_with_head(router, make_request("/x", Method::Get), false);
    REQUIRE(get->status == status::ok);
    const auto etag = get->headers.get(field::etag);
    REQUIRE(etag.has_value());

    const auto conditional_head =
        dispatch_with_head(router, make_request("/x", Method::Head, {{"if-none-match", std::string{*etag}}}), true);
    CHECK(conditional_head->status == status::not_modified);
    CHECK(conditional_head->body.empty());
    CHECK(conditional_head->headers.get(field::etag) == etag);

    const auto plain_head = dispatch_with_head(router, make_request("/x", Method::Head), true);
    CHECK(plain_head->status == status::ok);
    CHECK(plain_head->headers.get(field::etag) == etag);
}
