// middleware extras: recovery, timeout, compression, request_decompression, and the
// conditional-request helper.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/http/conditional.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/middleware.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    Headers last_headers;
    std::string body;
    std::vector<std::string> chunks;
    bool sent_bodyless = false;
    bool begun = false;
    bool finished = false;
    bool closed = false;
    bool head = false;

    capy::task<Error> send_head(int status_code, Headers headers, std::optional<std::size_t> content_length,
                                bool bodyless) override {
        last_status = status_code;
        last_headers = std::move(headers);
        sent_bodyless = bodyless;
        begun = true;
        if (content_length.has_value()) {
            last_headers.add_lower("content-length", std::to_string(*content_length));
        }
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        body.append(data);
        chunks.emplace_back(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        if (!last.empty()) {
            body.append(last);
            chunks.emplace_back(last);
        }
        finished = true;
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return head; }
    [[nodiscard]] bool keep_alive() const noexcept override { return !closed; }
    void close_after() noexcept override { closed = true; }

    std::string header(std::string_view name) const {
        const auto value = last_headers.get(name);
        return value.has_value() ? std::string(*value) : std::string{};
    }
    bool has_header(std::string_view name) const { return last_headers.contains(name); }
};

Body make_body(std::string wire) {
    auto payload = std::make_shared<std::string>(std::move(wire));
    auto consumed = std::make_shared<bool>(false);
    return Body([payload, consumed]() -> capy::task<Result<ReadResult>> {
        if (*consumed) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        *consumed = true;
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(*payload))};
    });
}

std::shared_ptr<Request> make_request(std::string path, std::vector<std::pair<std::string, std::string>> fields = {},
                                      Method method = Method::Get, Body body = Body(Body::Reader{})) {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     std::move(headers), std::move(body), "", true);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, const std::shared_ptr<Request> &req, bool head = false) {
    auto sink = std::make_shared<CaptureSink>();
    sink->head = head;
    Response res(*sink, head);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

Handler capture_handler(std::string &seen, std::string reply = "ok") {
    return [&seen, reply = std::move(reply)](Request &req, Response &res) -> Task {
        auto [ec, data] = co_await req.body().read_all();
        if (!ec) {
            seen = std::move(data);
        }
        res.status(status::ok);
        co_await res.send(reply);
    };
}

std::string big_text() {
    std::string body;
    for (int i = 0; i < 200; ++i) {
        body += "line of compressible text;";
    }
    return body;
}

CompressionConfig policy(std::uint64_t min_bytes = 0) {
    CompressionConfig config;
    config.enabled = true;
    config.min_bytes = min_bytes;
    return config;
}

} // namespace

// --- recovery ---------------------------------------------------------------

TEST_CASE("recovery: a throwing chain answers 500", "[middleware][recovery]") {
    Router router;
    router.use(middleware::recovery());
    router.use([](Request &, Response &, Next) -> capy::task<void> {
        throw std::runtime_error("boom");
        co_return;
    });
    bool ran = false;
    router.get("/never", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("never");
    });

    auto writer = dispatch(router, make_request("/never"));
    CHECK(ran == false);
    CHECK(writer->last_status == status::internal_server_error);
    CHECK(writer->body.empty());
    CHECK_FALSE(writer->closed);
}

TEST_CASE("recovery: a chain that throws after starting closes the response", "[middleware][recovery]") {
    Router router;
    router.use(middleware::recovery());
    router.use([](Request &, Response &res, Next) -> capy::task<void> {
        res.status(status::ok).content_type("text/plain");
        co_await res.begin();
        if (auto ec = co_await res.write("partial")) {
            co_return;
        }
        throw std::runtime_error("late");
    });

    auto writer = dispatch(router, make_request("/x"));
    CHECK(writer->last_status == status::ok);
    CHECK(writer->body == "partial");
    CHECK(writer->closed); // a partial response cannot become a 500
    CHECK_FALSE(writer->finished);
}

// --- timeout ----------------------------------------------------------------

TEST_CASE("timeout: an unanswered chain is answered 504", "[middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(20)));
    router.get("/slow", [](Request &, Response &res) -> Task {
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds(500));
        if (ec) {
            co_return; // cancellation by the deadline
        }
        res.status(status::ok);
        co_await res.send("late");
    });

    auto writer = dispatch(router, make_request("/slow"));
    CHECK(writer->last_status == status::gateway_timeout);
    CHECK(writer->body == "Gateway Timeout");
}

TEST_CASE("timeout: a started chain is closed, not answered", "[middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(20)));
    router.get("/slow", [](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.begin();
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds(500));
        if (ec) {
            co_return;
        }
        co_await res.finish("late");
    });

    auto writer = dispatch(router, make_request("/slow"));
    CHECK(writer->last_status == status::ok);
    CHECK(writer->closed);
    CHECK_FALSE(writer->finished);
}

TEST_CASE("timeout: sets a request deadline and cancels with RequestTimeout", "[middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(20)));
    std::optional<std::chrono::steady_clock::time_point> seen_deadline;
    CancelToken seen_token;
    router.get("/slow", [&](Request &req, Response &res) -> Task {
        seen_deadline = req.deadline();
        seen_token = req.cancel_token();
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds(500));
        if (ec) {
            co_return;
        }
        res.status(status::ok);
        co_await res.send("late");
    });

    auto req = make_request("/slow");
    auto writer = dispatch(router, req);
    CHECK(writer->last_status == status::gateway_timeout);
    CHECK(writer->body == "Gateway Timeout");
    CHECK(seen_deadline.has_value());
    CHECK(seen_token.valid());
    CHECK(seen_token.cancelled());
    CHECK(seen_token.cause() == CancelReason::RequestTimeout);
    CHECK_FALSE(req->transport_cancelled());
    CHECK_FALSE(req->deadline().has_value());
}

TEST_CASE("timeout: a fast chain is untouched", "[middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(500)));
    router.get("/fast", [](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("ok");
    });

    auto writer = dispatch(router, make_request("/fast"));
    CHECK(writer->last_status == status::ok);
    CHECK(writer->body == "ok");
}

// --- compress ---------------------------------------------------------------

TEST_CASE("compress: gzip negotiation compresses a one-shot text body", "[middleware][compress]") {
    Router router;
    router.use(middleware::compression(policy()));
    const std::string text = big_text();
    router.get("/text", [&text](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.send(text);
    });

    auto writer = dispatch(router, make_request("/text", {{"accept-encoding", "gzip"}}));
    CHECK(writer->header(field::content_encoding) == "gzip");
    CHECK(writer->body.size() < text.size());
    CHECK(decompress_all("gzip", writer->body) == text);
    CHECK(value_has_token(writer->header(field::vary), "accept-encoding"));
    CHECK(writer->header(field::content_length) == std::to_string(writer->body.size()));
}

TEST_CASE("compress: brotli and q-values choose the coding", "[middleware][compress]") {
    const std::string text = big_text();
    const auto run = [&text](const std::string &accept) {
        Router router;
        router.use(middleware::compression(policy()));
        router.get("/t", [&text](Request &, Response &res) -> Task {
            res.status(status::ok).content_type("text/plain");
            co_await res.send(text);
        });
        return dispatch(router, make_request("/t", {{"accept-encoding", accept}}));
    };

    CHECK(run("br")->header(field::content_encoding) == "br");
    CHECK(decompress_all("br", run("br")->body) == text);
    // Explicit q-values win; ties go to brotli.
    CHECK(run("gzip;q=0.9, br;q=0.5")->header(field::content_encoding) == "gzip");
    CHECK(run("gzip;q=0.5, br;q=0.9")->header(field::content_encoding) == "br");
    CHECK(run("gzip;q=0, br;q=0.5")->header(field::content_encoding) == "br");
    // A q=0 coding must not be chosen, and plain identity is a pass-through.
    CHECK(run("gzip;q=0, br;q=0")->body == text);
    CHECK_FALSE(run("gzip;q=0, br;q=0")->has_header(field::content_encoding));
    CHECK_FALSE(run("identity")->has_header(field::content_encoding));
    CHECK_FALSE(run("deflate")->has_header(field::content_encoding));
    // No coding is acceptable and identity is refused: 406, not plaintext.
    CHECK(run("gzip;q=0, br;q=0, identity;q=0")->last_status == status::not_acceptable);
    // Missing Accept-Encoding means no compression.
    Router router;
    router.use(middleware::compression(policy()));
    router.get("/t", [&text](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.send(text);
    });
    CHECK_FALSE(dispatch(router, make_request("/t"))->has_header(field::content_encoding));
}

TEST_CASE("compress: HEAD, no-transform, encoded and untyped bodies pass through", "[middleware][compress]") {
    const std::string text = big_text();

    SECTION("HEAD reports the encoding GET would use") {
        Router router;
        router.use(middleware::compression(policy()));
        router.get("/t", [&text](Request &, Response &res) -> Task {
            res.status(status::ok).content_type("text/plain");
            co_await res.send(text);
        });
        auto writer = dispatch(router, make_request("/t", {{"accept-encoding", "gzip"}}, Method::Head), true);
        CHECK(writer->sent_bodyless);
        CHECK(writer->header(field::content_encoding) == "gzip");
        CHECK(writer->has_header(field::content_length));
        CHECK(writer->body.empty());
    }
    SECTION("Cache-Control: no-transform") {
        Router router;
        router.use(middleware::compression(policy()));
        router.get("/t", [&text](Request &, Response &res) -> Task {
            res.status(status::ok)
                .content_type("text/plain")
                .header(std::string{field::cache_control}, "public, no-transform");
            co_await res.send(text);
        });
        auto writer = dispatch(router, make_request("/t", {{"accept-encoding", "gzip"}}));
        CHECK_FALSE(writer->has_header(field::content_encoding));
        CHECK(writer->body == text);
    }
    SECTION("already encoded by someone else") {
        Router router;
        router.use(middleware::compression(policy()));
        router.get("/t", [&text](Request &, Response &res) -> Task {
            res.status(status::ok).content_type("text/plain").header(std::string{field::content_encoding}, "br");
            co_await res.send(text);
        });
        auto writer = dispatch(router, make_request("/t", {{"accept-encoding", "gzip"}}));
        CHECK(writer->header(field::content_encoding) == "br");
        CHECK(writer->body == text);
        CHECK_FALSE(writer->has_header(field::vary));
    }
    SECTION("a body below min_bytes") {
        Router router;
        router.use(middleware::compression(policy(1024)));
        router.get("/t", [](Request &, Response &res) -> Task {
            res.status(status::ok).content_type("text/plain");
            co_await res.send("tiny");
        });
        auto writer = dispatch(router, make_request("/t", {{"accept-encoding", "gzip"}}));
        CHECK_FALSE(writer->has_header(field::content_encoding));
        CHECK(writer->body == "tiny");
    }
    SECTION("a type that is already entropy-coded") {
        Router router;
        router.use(middleware::compression(policy()));
        router.get("/t", [&text](Request &, Response &res) -> Task {
            res.status(status::ok).content_type("image/png");
            co_await res.send(text);
        });
        auto writer = dispatch(router, make_request("/t", {{"accept-encoding", "gzip"}}));
        CHECK_FALSE(writer->has_header(field::content_encoding));
        CHECK(writer->body == text);
    }
}

TEST_CASE("compress: streaming responses are compressed", "[middleware][compress]") {
    const std::string part1 = big_text();
    const std::string part2 = big_text();

    Router router;
    router.use(middleware::compression(policy()));
    router.get("/stream", [&](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.begin();
        co_await res.write(part1);
        co_await res.finish(part2);
    });

    auto writer = dispatch(router, make_request("/stream", {{"accept-encoding", "gzip"}}));
    CHECK(writer->begun);
    CHECK(writer->finished);
    CHECK(writer->header(field::content_encoding) == "gzip");
    // A streamed length is unknown, so no Content-Length may be asserted.
    CHECK_FALSE(writer->has_header(field::content_length));
    for (const auto &chunk : writer->chunks) {
        CHECK_FALSE(chunk.empty()); // an empty h1 chunk would end the body early
    }
    CHECK(decompress_all("gzip", writer->body) == part1 + part2);
}

TEST_CASE("compress: compress_streamed=false leaves a stream alone", "[middleware][compress]") {
    const std::string part1 = big_text();
    auto config = policy();
    config.compress_streamed = false;

    Router router;
    router.use(middleware::compression(config));
    router.get("/stream", [&part1](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.begin();
        co_await res.write(part1);
        co_await res.finish();
    });

    auto writer = dispatch(router, make_request("/stream", {{"accept-encoding", "gzip"}}));
    CHECK_FALSE(writer->has_header(field::content_encoding));
    CHECK(writer->body == part1);
}

TEST_CASE("compress: excluded paths and a skip predicate opt out", "[middleware][compress]") {
    const std::string text = big_text();
    CompressionConfig config = policy();
    config.excluded_paths = {"/health", "/assets/"};
    Router router;
    router.use(middleware::compression(config));
    router.get("/health", [&text](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.send(text);
    });
    CHECK_FALSE(
        dispatch(router, make_request("/health", {{"accept-encoding", "gzip"}}))->has_header(field::content_encoding));

    Router skipped;
    skipped.use(middleware::compression(policy(), [](const Request &req) { return req.path() == "/events"; }));
    skipped.get("/events", [&text](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.send(text);
    });
    CHECK_FALSE(
        dispatch(skipped, make_request("/events", {{"accept-encoding", "gzip"}}))->has_header(field::content_encoding));
}

// --- request_decompression -----------------------------------------------------

TEST_CASE("request_decompression: gzip and br roundtrip, headers removed", "[middleware][decompress]") {
    for (const std::string coding : {"gzip", "br"}) {
        const std::string text = "decoded by the middleware: " + coding;
        const std::string wire = compress_all(coding, text, CompressionConfig{});

        Router router;
        std::string seen;
        router.use(middleware::request_decompression());
        router.post("/x", capture_handler(seen));

        auto req = make_request("/x", {{"content-encoding", coding}, {"content-length", std::to_string(wire.size())}},
                                Method::Post, make_body(wire));
        auto writer = dispatch(router, req);
        CHECK(seen == text);
        CHECK(writer->last_status == status::ok);
        CHECK_FALSE(req->header(field::content_encoding).has_value());
        CHECK_FALSE(req->header(field::content_length).has_value());
    }
}

TEST_CASE("request_decompression: unsupported coding is 415 before the handler", "[middleware][decompress]") {
    Router router;
    bool ran = false;
    router.use(middleware::request_decompression());
    router.post("/x", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });

    auto writer = dispatch(router, make_request("/x", {{"content-encoding", "deflate"}}, Method::Post));
    CHECK_FALSE(ran);
    CHECK(writer->last_status == status::unsupported_media_type);
    CHECK(writer->header(field::accept_encoding) == "gzip, br");
}

TEST_CASE("request_decompression: a coding list is refused", "[middleware][decompress]") {
    Router router;
    bool ran = false;
    router.use(middleware::request_decompression());
    router.post("/x", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });

    auto writer =
        dispatch(router, make_request("/x", {{"content-encoding", "gzip"}, {"content-encoding", "br"}}, Method::Post));
    CHECK_FALSE(ran);
    CHECK(writer->last_status == status::unsupported_media_type);
}

TEST_CASE("request_decompression: the decoded-size budget is enforced", "[middleware][decompress]") {
    const std::string text(2 * 1024 * 1024, 'x');
    const std::string wire = compress_all("gzip", text, CompressionConfig{});

    Router router;
    bool ran = false;
    router.use(middleware::request_decompression(RequestDecompressionConfig{.max_decoded_bytes = 1024}));
    router.post("/x", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });

    auto writer = dispatch(router, make_request("/x", {{"content-encoding", "gzip"}}, Method::Post, make_body(wire)));
    CHECK_FALSE(ran);
    CHECK(writer->last_status == status::payload_too_large);
}

TEST_CASE("request_decompression: a malformed stream is 400", "[middleware][decompress]") {
    Router router;
    bool ran = false;
    router.use(middleware::request_decompression());
    router.post("/x", [&ran](Request &, Response &res) -> Task {
        ran = true;
        co_await res.send("ok");
    });

    auto writer = dispatch(
        router, make_request("/x", {{"content-encoding", "gzip"}}, Method::Post, make_body("definitely not gzip")));
    CHECK_FALSE(ran);
    CHECK(writer->last_status == status::bad_request);
}

TEST_CASE("request_decompression: excluded paths and identity stay raw", "[middleware][decompress]") {
    const std::string text = "proxy passthrough";
    const std::string wire = compress_all("gzip", text, CompressionConfig{});

    SECTION("excluded path") {
        Router router;
        std::string seen;
        router.use(middleware::request_decompression(RequestDecompressionConfig{.excluded_paths = {"/proxy/"}}));
        router.post("/proxy/up", capture_handler(seen));
        auto req = make_request("/proxy/up", {{"content-encoding", "gzip"}}, Method::Post, make_body(wire));
        dispatch(router, req);
        CHECK(seen == wire);
        CHECK(req->header(field::content_encoding).value_or("") == "gzip");
    }
    SECTION("identity") {
        Router router;
        std::string seen;
        router.use(middleware::request_decompression());
        router.post("/x", capture_handler(seen));
        auto req = make_request("/x", {{"content-encoding", "identity"}}, Method::Post, make_body(text));
        dispatch(router, req);
        CHECK(seen == text);
        CHECK(req->header(field::content_encoding).value_or("") == "identity");
    }
}

TEST_CASE("request_decompression: brotli can be disabled", "[middleware][decompress]") {
    const std::string wire = compress_all("br", "brotli body", CompressionConfig{});
    Router router;
    router.use(middleware::request_decompression(RequestDecompressionConfig{.gzip = true, .brotli = false}));
    router.post("/x", [](Request &, Response &res) -> Task { co_await res.send("ok"); });

    auto writer = dispatch(router, make_request("/x", {{"content-encoding", "br"}}, Method::Post, make_body(wire)));
    CHECK(writer->last_status == status::unsupported_media_type);
    CHECK(writer->header(field::accept_encoding) == "gzip");
}

// --- conditionals -----------------------------------------------------------

namespace {

std::shared_ptr<CaptureSink> run_conditional(const std::shared_ptr<Request> &req, const std::string &etag) {
    Router router;
    Handler handler = [etag](Request &request, Response &res) -> Task {
        if (co_await maybe_not_modified(request, res, etag, 1700000000)) {
            co_return;
        }
        res.status(status::ok).content_type("text/plain");
        co_await res.send("body");
    };
    router.get("/doc", handler);
    router.post("/doc", handler); // the POST case must reach the handler, not 405
    return dispatch(router, req);
}

} // namespace

TEST_CASE("conditionals: If-None-Match answers 304 and sets validators", "[middleware][conditionals]") {
    const auto etag = make_etag(1700000000, 100, "id");

    {
        auto writer = run_conditional(make_request("/doc", {{"if-none-match", etag}}), etag);
        CHECK(writer->last_status == status::not_modified);
        CHECK(writer->sent_bodyless);
        CHECK(writer->body.empty());
        CHECK(writer->header(field::etag) == etag);
    }
    {
        // A different validator: the 200 path, with the validators staged.
        auto writer = run_conditional(make_request("/doc", {{"if-none-match", "\"other\""}}), etag);
        CHECK(writer->last_status == status::ok);
        CHECK(writer->body == "body");
        CHECK(writer->header(field::etag) == etag);
        CHECK(writer->header(field::last_modified) == http_date(1700000000));
    }
    {
        // "*" matches anything current.
        auto writer = run_conditional(make_request("/doc", {{"if-none-match", "*"}}), etag);
        CHECK(writer->last_status == status::not_modified);
    }
    {
        // Weak comparison: the W/ prefix is ignored on either side.
        auto writer = run_conditional(make_request("/doc", {{"if-none-match", "W/" + etag}}), etag);
        CHECK(writer->last_status == status::not_modified);
    }
}

TEST_CASE("conditionals: If-Modified-Since and non-GET skip", "[middleware][conditionals]") {
    const auto etag = make_etag(1700000000, 100, "id");

    {
        auto writer =
            run_conditional(make_request("/doc", {{"if-modified-since", http_date(1700000000 + 5000)}}), etag);
        CHECK(writer->last_status == status::not_modified);
    }
    {
        // The resource is newer than the client's stamp: modified.
        auto writer = run_conditional(make_request("/doc", {{"if-modified-since", http_date(1600000000)}}), etag);
        CHECK(writer->last_status == status::ok);
    }
    {
        // A POST must never be answered 304 by If-None-Match.
        auto writer = run_conditional(make_request("/doc", {{"if-none-match", etag}}, Method::Post), etag);
        CHECK(writer->last_status == status::ok);
        CHECK(writer->body == "body");
    }
}

TEST_CASE("middleware: etag generates a strong content validator", "[middleware][etag]") {
    Router router;
    router.use(middleware::etag());
    router.get("/x", [](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("hello");
    });

    auto first = dispatch(router, make_request("/x"));
    REQUIRE(first->last_status == status::ok);
    REQUIRE(first->has_header("etag"));
    const std::string etag = first->header("etag");
    CHECK(etag.starts_with("\""));
    CHECK_FALSE(etag.starts_with("W/"));

    auto second = dispatch(router, make_request("/x", {{"if-none-match", etag}}));
    CHECK(second->last_status == status::not_modified);
    CHECK(second->body.empty());
}

TEST_CASE("middleware: etag honours weak mode and an existing validator", "[middleware][etag]") {
    {
        Router router;
        router.use(middleware::etag({.weak = true}));
        router.get("/x", [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("hello");
        });
        auto writer = dispatch(router, make_request("/x"));
        REQUIRE(writer->has_header("etag"));
        CHECK(writer->header("etag").starts_with("W/"));
    }
    {
        Router router;
        router.use(middleware::etag());
        router.get("/x", [](Request &, Response &res) -> Task {
            res.header("etag", "\"custom\"");
            res.status(status::ok);
            co_await res.send("hello");
        });
        auto writer = dispatch(router, make_request("/x"));
        CHECK(writer->header("etag") == "\"custom\"");
    }
}

TEST_CASE("middleware: etag gives HEAD the validator GET would", "[middleware][etag]") {
    Router router;
    router.use(middleware::etag());
    router.get("/x", [](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("hello");
    });

    auto get = dispatch(router, make_request("/x"));
    REQUIRE(get->has_header("etag"));
    const std::string etag = get->header("etag");

    auto head = dispatch(router, make_request("/x", {}, Method::Head), true);
    CHECK(head->sent_bodyless);
    CHECK(head->body.empty());
    CHECK(head->header("etag") == etag);
}

TEST_CASE("middleware: etag 304 drops representation metadata", "[middleware][etag]") {
    Router router;
    router.use(middleware::etag());
    router.get("/x", [](Request &, Response &res) -> Task {
        res.header("content-encoding", "gzip");
        res.header("last-modified", "Thu, 01 Jan 1970 00:00:00 GMT");
        res.status(status::ok);
        co_await res.send("hello");
    });

    auto first = dispatch(router, make_request("/x"));
    REQUIRE(first->has_header("etag"));

    auto second = dispatch(router, make_request("/x", {{"if-none-match", first->header("etag")}}));
    CHECK(second->last_status == status::not_modified);
    CHECK(second->body.empty());
    CHECK(second->header("etag") == first->header("etag"));
    // Go's writeNotModified drops these (Last-Modified only when an ETag exists).
    CHECK_FALSE(second->has_header("content-type"));
    CHECK_FALSE(second->has_header("content-length"));
    CHECK_FALSE(second->has_header("content-encoding"));
    CHECK_FALSE(second->has_header("last-modified"));
}

TEST_CASE("middleware: etag leaves streamed and oversized responses alone", "[middleware][etag]") {
    {
        Router router;
        router.use(middleware::etag());
        router.get("/stream", [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.begin();
            co_await res.write("a");
            co_await res.finish("b");
        });
        auto writer = dispatch(router, make_request("/stream"));
        CHECK_FALSE(writer->has_header("etag"));
        CHECK(writer->body == "ab");
    }
    {
        Router router;
        router.use(middleware::etag({.max_bytes = 2}));
        router.get("/x", [](Request &, Response &res) -> Task {
            res.status(status::ok);
            co_await res.send("hello");
        });
        auto writer = dispatch(router, make_request("/x"));
        CHECK_FALSE(writer->has_header("etag"));
        CHECK(writer->body == "hello");
    }
}
