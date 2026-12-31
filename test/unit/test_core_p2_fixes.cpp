// Regression tests for the P2 findings in the include/ review (2026-12-16).
// Each case drives the real helper or middleware path rather than a copy.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

#include <boost/corosio/delay.hpp>

#include <simple_http/auth/jwks.h>
#include <simple_http/client/client.h>
#include <simple_http/client/cookie_jar.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/http_date.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/ip.h>
#include <simple_http/core/logging.h>
#include <simple_http/encoding/accept_encoding.h>
#include <simple_http/encoding/compression.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/http/error_body.h>
#include <simple_http/http/file_response.h>
#include <simple_http/http/multipart.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/auth/jwt.h>
#include <simple_http/middleware/detail/path.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/openapi/openapi.h>
#include <simple_http/sse/stream.h>
#include <simple_http/sse/writer.h>

#include "coro_test_support.h"
#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

// Glaze reflection needs external linkage for the reflected aggregate type.
namespace p2_test {

struct P2CustomHash {
    std::size_t operator()(const std::string &value) const noexcept { return std::hash<std::string>{}(value); }
};
struct P2CustomEq {
    bool operator()(const std::string &lhs, const std::string &rhs) const noexcept { return lhs == rhs; }
};
struct P2MapHolder {
    std::unordered_map<std::string, int, P2CustomHash, P2CustomEq> counts;
};

} // namespace p2_test

namespace {

struct AccessCapture final : LogSink {
    struct Rec {
        std::string category;
        std::string message;
        std::vector<std::pair<std::string, std::string>> attrs;
    };
    std::vector<Rec> records;

    bool enabled(LogLevel) const noexcept override { return true; }
    void log(const LogRecord &record) override {
        Rec rec{std::string{record.category}, std::string{record.message}, {}};
        for (const Attr &attr : record.attrs) {
            rec.attrs.emplace_back(std::string{attr.key}, std::string{detail::attr_text(attr)});
        }
        records.push_back(std::move(rec));
    }
};

} // namespace

TEST_CASE("p2 core: IP literals reject embedded NUL", "[p2][core][ip]") {
    const std::string text("127.0.0.1\0x", 11);
    CHECK_FALSE(detail::parse_ip(text).has_value());
    CHECK_FALSE(detail::is_ip_literal(text));
    CHECK_FALSE(detail::is_loopback(text));
}

TEST_CASE("p2 core: HTTP dates validate weekday, status and empty details_json", "[p2][core]") {
    CHECK_FALSE(parse_http_date("XXX, 06 Nov 1994 08:49:37 GMT").has_value());
    CHECK(parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT").has_value());
    CHECK(reason_phrase(412) == "Precondition Failed");
    CHECK(reason_phrase(425) == "Too Early");

    JsonError body;
    body.code = "x";
    body.message = "y";
    body.details_json = std::string{};
    const std::string rendered = render_json_error(body);
    CHECK(rendered.find("\"details\":}") == std::string::npos);
    CHECK(rendered == R"({"code":"x","message":"y"})");
}

TEST_CASE("p2 openapi: map schema covers custom hash/equality/allocator", "[p2][openapi]") {
    const std::string schema = openapi::schema_json<p2_test::P2MapHolder>();
    CHECK(schema.find("\"type\":\"object\"") != std::string::npos);
    CHECK(schema.find("\"additionalProperties\"") != std::string::npos);
}

TEST_CASE("p2 SSE: complete overlong lines and trailing newline handling", "[p2][sse]") {
    std::string line(SseParser::max_line_bytes + 1, 'a');
    line += "\ndata: x\n\n";
    SseParser parser;
    const auto events = parser.feed(line);
    CHECK(parser.overflowed());
    CHECK(events.empty());

    CHECK(detail::render_sse_event("line\n", "", "") == "data: line\ndata: \n\n");
}

TEST_CASE("p2 accept-encoding: multiple field lines are merged", "[p2][compression]") {
    const AcceptEncoding merged = parse_accept_encoding(std::vector<std::string_view>{"gzip;q=0", "br;q=0.8"});
    CHECK(merged.gzip == 0.0);
    CHECK(merged.br == 0.8);

    Router router;
    CompressionConfig config;
    config.min_bytes = 0;
    router.use(middleware::compression(config));
    const std::string text(128, 'a');
    router.get("/t", [&text](Request &, Response &res) -> Task {
        res.status(status::ok).content_type("text/plain");
        co_await res.send(text);
    });
    auto sink = dispatch(
        router, make_request("/t", Method::Get, {{"accept-encoding", "gzip;q=0"}, {"accept-encoding", "br;q=0.8"}}));
    CHECK(sink->header(field::content_encoding) == "br");
    CHECK(decompress_all("br", sink->last_body) == text);
}

TEST_CASE("p2 multipart: boundary parameters, header cap, preamble and cookie parsing", "[p2][multipart]") {
    CHECK(multipart_boundary(R"(multipart/form-data; note="x; boundary=evil"; boundary=real)") == "real");
    CHECK(multipart_boundary("multipart/form-data; boundary=\"a b\"") == "a b");
    CHECK_FALSE(multipart_boundary("multipart/form-data; boundary=\"abc").has_value());
    CHECK_FALSE(multipart_boundary("multipart/form-data; boundary=" + std::string(71, 'a')).has_value());
    CHECK(multipart_boundary("multipart/form-data; boundary+a").has_value() == false);

    MultipartStreamCallbacks cb;
    cb.on_part_begin = [](const MultipartPart &) { return true; };
    cb.on_part_data = [](std::string_view) { return true; };
    {
        MultipartStreamParser parser("X");
        const std::string body = "--X\r\n" + std::string(100 * 1024, 'a') + "\r\n\r\nbody\r\n--X--\r\n";
        CHECK_FALSE(parser.feed(body, cb));
    }
    {
        MultipartStreamParser parser("B", 1024 * 1024, 10);
        std::string name;
        std::string data;
        cb.on_part_begin = [&](const MultipartPart &part) {
            name = part.name;
            return true;
        };
        cb.on_part_data = [&](std::string_view chunk) {
            data.append(chunk);
            return true;
        };
        CHECK(parser.feed("preamble\r\n--B\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\n1\r\n--B--\r\n", cb));
        CHECK(parser.finish(cb));
        CHECK(name == "x");
        CHECK(data == "1");
    }

    auto req = make_request("/", Method::Get, {{"cookie", "sid=abc "}});
    CHECK(req->cookie("sid") == std::optional<std::string_view>{"abc"});
    req = make_request("/", Method::Get, {{"cookie", "sid=\"abc\" ; x=1"}});
    CHECK(req->cookie("sid") == std::optional<std::string_view>{"abc"});
    req = make_request("/", Method::Get, {{"cookie", " sid = abc ; x=1"}});
    CHECK(req->cookie("sid") == std::optional<std::string_view>{" abc"});
    req = make_request("/", Method::Get, {{"cookie", "sid; x=1"}});
    CHECK(req->cookie("sid") == std::optional<std::string_view>{""});
    std::string bad = "sid=a";
    bad.push_back('\x7f');
    req = make_request("/", Method::Get, {{"cookie", std::move(bad)}});
    CHECK_FALSE(req->cookie("sid").has_value());
}

TEST_CASE("p2 gzip: trailing zero padding split across writes decodes", "[p2][gzip]") {
    const std::string first = compress_all("gzip", "hello", CompressionConfig{});
    const std::string second = compress_all("gzip", " world", CompressionConfig{});
    {
        std::string wire = first;
        wire.append(3, '\0');
        detail::GzipDecoder decoder;
        std::string out = decoder.write(std::string_view{wire.data(), wire.size() - 1});
        out += decoder.write(std::string_view{wire.data() + wire.size() - 1, 1});
        out += decoder.finish();
        CHECK_FALSE(decoder.failed());
        CHECK(out == "hello");
    }
    {
        const std::string wire = first + std::string(2, '\0') + second;
        detail::GzipDecoder decoder;
        std::string out;
        for (const char byte : wire) {
            out += decoder.write(std::string_view{&byte, 1});
        }
        out += decoder.finish();
        CHECK_FALSE(decoder.failed());
        CHECK(out == "hello world");
    }
}

TEST_CASE("p2 timeout: replacement Content-Type does not duplicate", "[p2][middleware][timeout]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds{20}));
    router.get("/slow", [](Request &, Response &res) -> Task {
        res.content_type("application/json");
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds{500});
        if (ec) {
            co_return;
        }
        co_await res.send("late");
    });

    auto sink = dispatch(router, make_request("/slow"));
    CHECK(sink->last_status == status::gateway_timeout);
    CHECK(sink->last_body == "Gateway Timeout");
    const auto content_types = sink->last_headers.get_all(field::content_type);
    REQUIRE(content_types.size() == 1);
    CHECK(content_types.front() == "text/plain");
}

TEST_CASE("p2 access_log: snapshots original path and logs missing response as 500", "[p2][middleware][log]") {
    auto capture = std::make_shared<AccessCapture>();
    AccessCapture *records = capture.get();
    const auto previous = log_sink();
    set_log_sink(capture);

    Router router;
    router.use(middleware::access_log());
    router.use(middleware::strip_prefix("/api"));
    router.get("/ok", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    router.get("/none", [](Request &, Response &) -> Task { co_return; });

    auto ok = dispatch(router, make_request("/api/ok"));
    CHECK(ok->last_status == status::ok);
    auto none = dispatch(router, make_request("/api/none"));
    CHECK(none->last_status == status::internal_server_error);

    set_log_sink(previous);
    REQUIRE(records->records.size() == 2);
    CHECK(records->records[0].category == "access");
    std::string path;
    std::string status_attr;
    for (const auto &[key, value] : records->records[0].attrs) {
        if (key == "path") {
            path = value;
        } else if (key == "status") {
            status_attr = value;
        }
    }
    CHECK(path == "/api/ok");
    CHECK(status_attr == "200");

    status_attr.clear();
    for (const auto &[key, value] : records->records[1].attrs) {
        if (key == "status") {
            status_attr = value;
        }
    }
    CHECK(status_attr == "500");
}

TEST_CASE("p2 cookie jar: cookie-date Expires and capacity checks preserve old cookies", "[p2][cookie]") {
    CookieJar jar;
    Headers set;
    set.add("set-cookie", "sid=1; Path=/");
    jar.store("https://example.com/", set);
    Headers del;
    del.add("set-cookie", "sid=; Path=/; Expires=Thu, 01-Jan-1970 00:00:00 GMT");
    jar.store("https://example.com/", del);
    CHECK(jar.cookie_header("https://example.com/").empty());

    CookieJar full;
    Headers many;
    for (std::size_t i = 0; i < CookieJar::kMaxCookies; ++i) {
        many.add("set-cookie", "c" + std::to_string(i) + "=v; Path=/");
    }
    full.store("https://example.com/", many);
    REQUIRE(full.size() == CookieJar::kMaxCookies);

    Headers oversized;
    oversized.add("set-cookie", "c0=" + std::string(5000, 'x') + "; Path=/");
    full.store("https://example.com/", oversized);
    CHECK(full.size() == CookieJar::kMaxCookies);
    CHECK(full.cookie_header("https://example.com/").find("c0=v") != std::string::npos);

    Headers replace;
    replace.add("set-cookie", "c0=new; Path=/");
    full.store("https://example.com/", replace);
    CHECK(full.size() == CookieJar::kMaxCookies);
    CHECK(full.cookie_header("https://example.com/").find("c0=new") != std::string::npos);
}

TEST_CASE("p2 jwt: crit/trailing JSON rejection and JWKS key type filtering", "[p2][jwt][jwks]") {
    JwtConfig config;
    config.algorithms = {"HS256"};
    config.secret = "secret";
    JwtVerifier verifier{config};
    const std::string payload = R"({"sub":"x","exp":9999999999})";

    const auto check_malformed = [&](std::string_view header_json, std::string_view payload_json) {
        const std::string token = base64_url_encode(header_json) + "." + base64_url_encode(payload_json) + ".AA";
        auto [ec, claims] = verifier.verify(token, 1000);
        CHECK(ec == make_error_code(JwtErrc::malformed));
    };
    check_malformed(R"({"alg":"HS256","crit":["exp"]})", payload);
    check_malformed(R"({"alg":"HS256"} garbage)", payload);
    check_malformed(R"({"alg":"HS256"})", payload + " garbage");

    const std::string oct = R"({"keys":[{"kty":"oct","kid":"k1","k":"AQID"}]})";
    auto jwks = Jwks::parse(oct);
    REQUIRE(jwks.has_value());
    CHECK(jwks->find("k1", "HS256") != nullptr);
    CHECK(jwks->find("k1", "RS256") == nullptr);
    CHECK(jwks->find("k1", "ES256") == nullptr);
    CHECK_FALSE(Jwks::parse(oct + " trailing").has_value());
}

TEST_CASE("p2 file response: existing representation headers are replaced", "[p2][file]") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / ("simple_http_p2_file_" + std::to_string(::getpid()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } cleanup{base};
    fs::remove_all(base);
    fs::create_directories(base);
    const fs::path file = base / "hello.txt";
    {
        std::ofstream out(file);
        out << "hello";
    }

    CaptureSink sink;
    Response response(sink, false);
    response.header(field::content_type, "application/custom");
    response.header(field::accept_ranges, "custom");
    const Error ec = review_test::run_result(async_send_file(response, file.string()));
    CHECK_FALSE(ec);
    const auto content_types = sink.last_headers.get_all(field::content_type);
    REQUIRE(content_types.size() == 1);
    CHECK(content_types.front() == "application/custom");
    const auto ranges = sink.last_headers.get_all(field::accept_ranges);
    REQUIRE(ranges.size() == 1);
    CHECK(ranges.front() == "bytes");
}

TEST_CASE("p2 client: invalid scheme/method token rejected and custom method serialized", "[p2][client]") {
    bool ws_rejected = false;
    bool token_rejected = false;
    auto run_task_body_376 = [&]() -> Task {
        corosio::io_context ioc{1};
        Client client{ioc};
        {
            auto [ec, response] = co_await client.get("ws://example.com/").send();
            (void)response;
            ws_rejected = ec == std::errc::invalid_argument;
        }
        {
            RequestOptions options;
            options.method_token = "BAD TOKEN";
            auto [ec, response] =
                co_await client.send(Method::Get, "http://example.com/", Headers{}, std::string{}, options);
            (void)response;
            token_rejected = ec == std::errc::invalid_argument;
        }
    };
    run_task(run_task_body_376());
    CHECK(ws_rejected);
    CHECK(token_rejected);

    std::string request;
    const Error ec = detail::build_h1_request(request, Method::Get, "/upload", "example.com", Headers{}, 0, true, {},
                                              {}, "PROPFIND");
    CHECK_FALSE(ec);
    CHECK(request.starts_with("PROPFIND /upload HTTP/1.1\r\n"));
}
