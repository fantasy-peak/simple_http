// rate_limit middleware: 429 + Retry-After, per-key isolation (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/rate_limit.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string last_body;

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool) override {
        last_status = status_code;
        last_headers = std::move(headers);
        if (content_length.has_value()) {
            last_headers.add("content-length", std::to_string(*content_length));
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

Request make_request(std::string peer, std::string path) {
    return Request(Method::Get, "GET", Version::Http11, std::move(path), Headers{}, Body(Body::Reader{}),
                   std::move(peer), false);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, Request req) {
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, false);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, req, res));
    context.run();
    return sink;
}

} // namespace

TEST_CASE("rate limit: a refused request is 429 and never reaches the route", "[rate_limit]") {
    Router router;
    auto bucket = middleware::make_token_bucket(/*rate=*/0.01, /*burst=*/1);
    router.use(middleware::rate_limit(bucket));
    bool handler_ran = false;
    router.get("/work", [&handler_ran](Request &, Response &res) -> Task {
        handler_ran = true;
        res.status(status::ok);
        co_await res.send("done");
    });

    {
        auto writer = dispatch(router, make_request("peer-a", "/work"));
        CHECK(writer->last_status == status::ok);
        CHECK(handler_ran);
    }
    handler_ran = false;
    {
        auto writer = dispatch(router, make_request("peer-b", "/work"));
        CHECK(writer->last_status == status::too_many_requests);
        CHECK(writer->header(field::retry_after) == "100");
        CHECK_FALSE(handler_ran);
    }
}

TEST_CASE("rate limit: per-key middleware limits each key separately", "[rate_limit]") {
    Router router;
    auto limiter = std::make_shared<middleware::RateLimiter>(0.01, 1);
    router.use(middleware::rate_limit(limiter));
    bool ran = false;
    router.get("/w", [&ran](Request &, Response &res) -> Task {
        ran = true;
        res.status(status::ok);
        co_await res.send("ok");
    });

    {
        auto writer = dispatch(router, make_request("203.0.113.7", "/w"));
        CHECK(writer->last_status == status::ok);
    }
    {
        auto writer = dispatch(router, make_request("203.0.113.7", "/w"));
        CHECK(writer->last_status == status::too_many_requests);
    }
    {
        auto writer = dispatch(router, make_request("203.0.113.9", "/w"));
        CHECK(writer->last_status == status::ok);
        CHECK(ran);
    }
}
