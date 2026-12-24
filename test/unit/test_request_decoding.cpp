// Request decoding: Content-Encoding parsing, the decoded-size boundary and the
// request_decompression bookkeeping. Ported from test/unit/test_request_decoding.cpp.
// The old Body read-side decoder (enable_decoding/pull provider) was not carried
// into the coroutine Body; the middleware now decodes into a replacement Body.

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/http/body.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/middleware.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

std::string packed(std::string_view encoding, std::string_view body) {
    return compress_all(encoding, body, CompressionConfig{});
}

Handler capture_handler(std::string &seen) {
    return [&seen](Request &req, Response &res) -> Task {
        auto [ec, data] = co_await req.body().read_all();
        if (!ec) {
            seen = std::move(data);
        }
        co_await res.status(status::ok).send("ok");
    };
}

} // namespace

TEST_CASE("request decoding: Content-Encoding parsing", "[request-decoding]") {
    CHECK(parse_content_coding("gzip") == ContentCoding::Gzip);
    CHECK(parse_content_coding("GZIP") == ContentCoding::Gzip);
    CHECK(parse_content_coding(" x-gzip ") == ContentCoding::Gzip);
    CHECK(parse_content_coding("br") == ContentCoding::Brotli);
    CHECK(parse_content_coding("identity") == ContentCoding::Identity);
    CHECK(parse_content_coding("") == ContentCoding::Unsupported);
    CHECK(parse_content_coding("deflate") == ContentCoding::Unsupported);
    CHECK(parse_content_coding("gzip, br") == ContentCoding::Unsupported);
}

TEST_CASE("request decoding: the decoded-size budget is inclusive at the cap", "[request-decoding]") {
    const std::string text(1000, 'a');
    const std::string wire = packed("gzip", text);

    {
        Router router;
        std::string seen;
        router.use(middleware::request_decompression(RequestDecompressionConfig{.max_decoded_bytes = 1000}));
        router.post("/x", capture_handler(seen));
        auto req = make_request("/x", Method::Post, {{"content-encoding", "gzip"}}, body_from(wire));
        auto sink = dispatch(router, req);
        CHECK(sink->last_status == status::ok);
        CHECK(seen == text);
    }
    {
        Router router;
        bool ran = false;
        router.use(middleware::request_decompression(RequestDecompressionConfig{.max_decoded_bytes = 999}));
        router.post("/x", [&ran](Request &, Response &res) -> Task {
            ran = true;
            co_await res.send("ok");
        });
        auto req = make_request("/x", Method::Post, {{"content-encoding", "gzip"}}, body_from(wire));
        auto sink = dispatch(router, req);
        CHECK_FALSE(ran);
        CHECK(sink->last_status == status::payload_too_large);
    }
}

TEST_CASE("request decoding: stale representation headers are removed", "[request-decoding]") {
    Router router;
    std::string seen;
    router.use(middleware::request_decompression());
    router.post("/x", capture_handler(seen));

    const std::string text = "decoded by the middleware";
    const std::string wire = packed("gzip", text);
    auto req = make_request("/x", Method::Post,
                            {{"content-encoding", "gzip"},
                             {"content-length", std::to_string(wire.size())},
                             {"content-md5", "stale"},
                             {"content-digest", "sha-256=stale"}},
                            body_from(wire));
    dispatch(router, req);
    CHECK(seen == text);
    CHECK_FALSE(req->header(field::content_encoding).has_value());
    CHECK_FALSE(req->header(field::content_length).has_value());
    CHECK_FALSE(req->header("content-md5").has_value());
    CHECK_FALSE(req->header("content-digest").has_value());
}

TEST_CASE("request decoding: a skip predicate leaves the body raw", "[request-decoding]") {
    Router router;
    std::string seen;
    router.use(middleware::request_decompression({}, [](const Request &req) { return req.path() == "/proxy/up"; }));
    router.post("/proxy/up", capture_handler(seen));

    const std::string text = "proxy passthrough";
    const std::string wire = packed("gzip", text);
    auto req = make_request("/proxy/up", Method::Post, {{"content-encoding", "gzip"}}, body_from(wire));
    dispatch(router, req);
    CHECK(seen == wire);
    CHECK(req->header(field::content_encoding).value_or("") == "gzip");
}

TEST_CASE("request decoding: a body read error is 400 before the handler", "[request-decoding]") {
    Router router;
    bool ran = false;
    router.use(middleware::request_decompression());
    router.post("/x", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });

    auto req = make_request("/x", Method::Post, {{"content-encoding", "gzip"}},
                            body_then_error("wire", make_error_code(std::errc::io_error)));
    auto sink = dispatch(router, req);
    CHECK_FALSE(ran);
    CHECK(sink->last_status == status::bad_request);
}

TEST_CASE("request decoding: bounded decoder stops at the budget", "[request-decoding]") {
    const std::string text(256 * 1024, 'z');
    const std::string wire = packed("gzip", text);
    auto decoder = make_decoder("gzip");
    REQUIRE(decoder != nullptr);
    auto bounded = decoder->write_bounded(wire, 1024);
    CHECK(bounded.limit_exceeded);
    CHECK(bounded.data.size() <= 1024);
}
