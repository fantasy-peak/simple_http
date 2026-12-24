// secure_headers: baseline, router-generated errors, HSTS on TLS, overrides.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/middleware.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int status = 0;
    Headers headers;
    std::string body;
    bool bodyless = false;

    capy::task<Error> send_head(int status_code, Headers fields, std::optional<std::size_t> content_length,
                                bool is_bodyless) override {
        status = status_code;
        headers = std::move(fields);
        bodyless = is_bodyless;
        if (content_length.has_value()) {
            headers.add("content-length", std::to_string(*content_length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        body.append(last);
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}

    std::string header(std::string_view name) const {
        const auto value = headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
    bool has_header(std::string_view name) const { return headers.contains(name); }
};

Request make_request(std::string path, Method method = Method::Get, bool secure = false) {
    return Request(method, std::string(to_string(method)), Version::Http11, std::move(path), Headers{},
                   Body(Body::Reader{}), "", false, secure);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

void dispatch(Router &router, Request req, CaptureSink &sink) {
    Response res(sink, false);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, req, res));
    context.run();
}

} // namespace

TEST_CASE("secure headers: the defensive baseline rides every response", "[secure_headers]") {
    Router router;
    router.use(middleware::secure_headers());
    router.get("/ok", [](Request &, Response &response) -> Task {
        response.status(status::ok);
        co_await response.send("ok");
    });

    CaptureSink sink;
    dispatch(router, make_request("/ok"), sink);
    CHECK(sink.header(field::x_frame_options) == "DENY");
    CHECK(sink.header(field::x_content_type_options) == "nosniff");
    CHECK(sink.header(field::referrer_policy) == "strict-origin-when-cross-origin");
    CHECK_FALSE(sink.has_header(field::content_security_policy));
    CHECK_FALSE(sink.has_header(field::strict_transport_security));
    CHECK_FALSE(sink.has_header(field::x_xss_protection));
}

TEST_CASE("secure headers: the router's own 404/405 answers get them too", "[secure_headers]") {
    Router router;
    router.use(middleware::secure_headers());
    router.get("/only", [](Request &, Response &response) -> Task {
        response.status(status::ok);
        co_await response.send("ok");
    });

    {
        CaptureSink sink;
        dispatch(router, make_request("/missing"), sink);
        CHECK(sink.status == status::not_found);
        CHECK(sink.header(field::x_frame_options) == "DENY");
    }
    {
        CaptureSink sink;
        dispatch(router, make_request("/only", Method::Post), sink);
        CHECK(sink.status == status::method_not_allowed);
        CHECK(sink.header(field::x_frame_options) == "DENY");
    }
}

TEST_CASE("secure headers: HSTS is written only over TLS and only when configured", "[secure_headers]") {
    Router router;
    middleware::SecureHeadersConfig cfg;
    cfg.hsts_max_age = std::chrono::seconds{31536000};
    cfg.hsts_include_subdomains = true;
    cfg.hsts_preload = true;
    router.use(middleware::secure_headers(cfg));
    router.get("/ok", [](Request &, Response &response) -> Task {
        response.status(status::ok);
        co_await response.send("ok");
    });

    {
        CaptureSink sink;
        dispatch(router, make_request("/ok"), sink);
        CHECK_FALSE(sink.has_header(field::strict_transport_security));
    }
    {
        CaptureSink sink;
        dispatch(router, make_request("/ok", Method::Get, true), sink);
        CHECK(sink.header(field::strict_transport_security) == "max-age=31536000; includeSubDomains; preload");
    }
}

TEST_CASE("secure headers: a configured policy is emitted, and a handler overrides with replace_header",
          "[secure_headers]") {
    Router router;
    middleware::SecureHeadersConfig cfg;
    cfg.content_security_policy = "default-src 'self'";
    cfg.frame_options = "SAMEORIGIN";
    cfg.x_xss_protection = "1; mode=block";
    router.use(middleware::secure_headers(cfg));
    router.get("/override", [](Request &, Response &response) -> Task {
        response.replace_header(std::string(field::x_frame_options), "DENY");
        response.status(status::ok);
        co_await response.send("ok");
    });

    CaptureSink sink;
    dispatch(router, make_request("/override"), sink);
    CHECK(sink.header(field::content_security_policy) == "default-src 'self'");
    CHECK(sink.header(field::x_xss_protection) == "1; mode=block");
    CHECK(sink.header(field::x_frame_options) == "DENY");
    CHECK(sink.headers.count(field::x_frame_options) == 1);
}
