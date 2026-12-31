// Regression tests for the 2026-12-23 include/ review fixes.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <boost/corosio/io_context.hpp>

#include "simple_http/auth/jwks.h"
#include "simple_http/client/client.h"
#include "simple_http/core/base64.h"
#include "simple_http/core/types.h"
#include "simple_http/core/url_parse.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/engine/h2/hpack_encoder.h"
#include "simple_http/http/multipart.h"
#include "simple_http/http/router.h"
#include "simple_http/http/upload.h"
#include "simple_http/middleware/auth/jwt.h"
#include "simple_http/middleware/compression.h"
#include "simple_http/middleware/cors.h"
#include "simple_http/openapi/openapi.h"
#include "simple_http/sse/stream.h"
#include "simple_http/websocket/deflate.h"

#include "coro_test_support.h"
#include "wire_test_support.h"

namespace {

using namespace simple_http;

template <typename T> T run_on(corosio::io_context &ctx, capy::task<T> task) {
    std::optional<T> result;
    auto runner = [&result, task = std::move(task)]() mutable -> capy::task<> {
        result.emplace(co_await std::move(task));
        co_return;
    };
    capy::run_async(ctx.get_executor())(runner());
    ctx.run();
    return std::move(*result);
}

std::string hs256_token(std::string_view secret, std::string_view payload_json) {
    const std::string header_json = R"({"alg":"HS256","typ":"JWT"})";
    std::string signing = base64_url_encode(header_json) + "." + base64_url_encode(payload_json);
    std::array<unsigned char, EVP_MAX_MD_SIZE> mac{};
    unsigned int mac_len = 0;
    REQUIRE(HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
                 reinterpret_cast<const unsigned char *>(signing.data()), signing.size(), mac.data(),
                 &mac_len) != nullptr);
    return signing + "." + base64_url_encode(std::string_view{reinterpret_cast<const char *>(mac.data()), mac_len});
}

} // namespace

TEST_CASE("[review-fix] url_parse rejects unbracketed IPv6 authority", "[core][unit]") {
    REQUIRE_FALSE(detail::parse_url("http://2001:db8::1/").has_value());
    REQUIRE_FALSE(detail::parse_url("http://::1/").has_value());
    REQUIRE_FALSE(detail::parse_url("http://host:1:2/").has_value());
    auto ok = detail::parse_url("http://[::1]:8080/");
    REQUIRE(ok.has_value());
    REQUIRE(ok->host == "::1");
    REQUIRE(ok->port == 8080);
}

TEST_CASE("[review-fix] url_parse preserves the authority and path contract", "[core][unit]") {
    // Explicit default ports stay in the authority used for Host/absolute-form.
    auto explicit_default = detail::parse_url("http://example.com:80/echo?q=1");
    REQUIRE(explicit_default.has_value());
    CHECK(explicit_default->scheme == "http");
    CHECK(explicit_default->host == "example.com");
    CHECK(explicit_default->port == 80);
    CHECK(explicit_default->authority == "example.com:80");
    CHECK(explicit_default->path_query == "/echo?q=1");

    // The host and path/query spelling are preserved verbatim.
    auto canonical = detail::parse_url("http://EXAMPLE.COM/Path/%7Euser?a=%2B");
    REQUIRE(canonical.has_value());
    CHECK(canonical->host == "EXAMPLE.COM");
    CHECK(canonical->authority == "EXAMPLE.COM");
    CHECK(canonical->path_query == "/Path/%7Euser?a=%2B");

    // The library's stricter URL contract still rejects userinfo, raw spaces,
    // backslashes, empty/zero ports and non-http schemes.
    REQUIRE_FALSE(detail::parse_url("http://user:pass@example.com/").has_value());
    REQUIRE_FALSE(detail::parse_url("http://example.com/a b").has_value());
    REQUIRE_FALSE(detail::parse_url("http://example.com/a\\b").has_value());
    REQUIRE_FALSE(detail::parse_url("http://example.com:/").has_value());
    REQUIRE_FALSE(detail::parse_url("http://example.com:0/").has_value());
    REQUIRE_FALSE(detail::parse_url("ftp://example.com/x").has_value());
}

TEST_CASE("[review-fix] jwt exp=0 and now==exp with zero leeway", "[jwt][unit]") {
    JwtConfig cfg;
    cfg.secret = "secret";
    cfg.require_exp = false;
    cfg.leeway = std::chrono::seconds{0};
    auto [ec, claims] = JwtVerifier(cfg).verify(hs256_token("secret", R"({"exp":0})"), 1);
    REQUIRE(ec);

    cfg.require_exp = true;
    auto [ec2, claims2] = JwtVerifier(cfg).verify(hs256_token("secret", R"({"exp":100})"), 100);
    REQUIRE(ec2);
    auto [ec3, claims3] = JwtVerifier(cfg).verify(hs256_token("secret", R"({"exp":101})"), 100);
    REQUIRE_FALSE(ec3);
}

TEST_CASE("[review-fix] jwks parse accepts non-NUL-terminated string_view", "[jwks][unit]") {
#if SIMPLE_HTTP_HAS_GLAZE
    // Exact-sized heap buffer with no NUL terminator; ASan catches OOB reads.
    std::unique_ptr<char[]> buf(new char[3]{'{', '}', ' '});
    auto parsed = Jwks::parse(std::string_view{buf.get(), 3});
    REQUIRE_FALSE(parsed.has_value());

    const std::string doc = R"({"keys":[{"kty":"oct","kid":"k","alg":"HS256","k":"c2VjcmV0"}]})";
    std::vector<char> exact(doc.begin(), doc.end());
    auto valid = Jwks::parse(std::string_view{exact.data(), exact.size()});
    REQUIRE(valid.has_value());
    REQUIRE(valid->find("k", "HS256") != nullptr);
#else
    SUCCEED();
#endif
}

TEST_CASE("[review-fix] SSE BOM ignored and overflow terminal", "[sse][unit]") {
    {
        SseParser parser;
        auto out = parser.feed("\xEF\xBB\xBF");
        auto more = parser.feed("data: hello\n\n");
        out.insert(out.end(), more.begin(), more.end());
        REQUIRE(out.size() == 1);
        REQUIRE(out[0].data == "hello");
    }
    {
        SseParser parser;
        (void)parser.feed("\xEF");
        auto out = parser.feed("\xBB\xBF"
                               "data: hi\n\n");
        REQUIRE(out.size() == 1);
        REQUIRE(out[0].data == "hi");
    }
    {
        SseParser parser;
        (void)parser.feed("data: old\n");
        const std::string huge(SseParser::max_line_bytes + 1, 'x');
        (void)parser.feed(huge);
        REQUIRE(parser.overflowed());
        REQUIRE(parser.feed("\n").empty());
        REQUIRE(parser.feed("data: later\n\n").empty());
    }
}

TEST_CASE("[review-fix] permessage-deflate truncated frames fail", "[ws][unit]") {
    WebSocketDeflater deflater(15);
    std::string compressed;
    bool compressed_flag = false;
    REQUIRE(deflater.compress("hello world hello world", compressed, false, compressed_flag));
    REQUIRE(compressed_flag);
    REQUIRE(compressed.size() > 9);

    for (const std::size_t keep : {std::size_t{9}, compressed.size() - 4, compressed.size() - 1}) {
        WebSocketInflater inflater(15);
        std::string out;
        auto st = inflater.feed(std::string_view{compressed}.substr(0, keep), out, 1024);
        if (st == WebSocketInflateStatus::Ok) {
            st = inflater.finish(out, 1024, true);
        }
        REQUIRE(st == WebSocketInflateStatus::Error);
    }

    WebSocketInflater inflater(15);
    std::string out;
    REQUIRE(inflater.feed(compressed, out, 1024) == WebSocketInflateStatus::Ok);
    REQUIRE(inflater.finish(out, 1024, true) == WebSocketInflateStatus::Ok);
    REQUIRE(out == "hello world hello world");
}

TEST_CASE("[review-fix] hpack list cap keeps decoding without dynamic-entry copying", "[h2][unit]") {
    simple_http::h2::HpackDecoder decoder;
    decoder.set_max_table_size(4096);
    decoder.set_max_list_size(8192);
    std::vector<simple_http::h2::HpackHeader> out;

    std::string setup;
    simple_http::h2::hpack_append_integer(setup, 0x40, 6, 0);
    simple_http::h2::hpack_append_string(setup, "x");
    simple_http::h2::hpack_append_string(setup, std::string(3800, 'v'));
    REQUIRE(decoder.decode(setup, out));
    REQUIRE(decoder.dynamic_table_size() > 3800);

    decoder.set_max_list_size(1024);
    std::string bomb(2048, static_cast<char>(0xBE)); // indexed dynamic entry 62
    out.clear();
    REQUIRE_FALSE(decoder.decode(bomb, out));
    REQUIRE(decoder.header_list_too_large());
    REQUIRE(out.empty());
}

TEST_CASE("[review-fix] multipart boundary quoting and empty filename", "[multipart][unit]") {
    MultipartForm form("a=b");
    form.field("x", "1");
    REQUIRE(form.content_type() == "multipart/form-data; boundary=\"a=b\"");
    REQUIRE(form.body().find("--a=b\r\n") != std::string::npos);

    MultipartForm files;
    files.file("upload", "", "data");
    const std::string body = files.body();
    REQUIRE(body.find("filename=\"\"") != std::string::npos);
    auto parsed = parse_multipart(body, files.boundary());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 1);
    REQUIRE((*parsed)[0].is_file);
    REQUIRE((*parsed)[0].filename.empty());
}

TEST_CASE("[review-fix] CORS Access-Control-Request-Headers is case-insensitive", "[cors][unit]") {
    auto req = coro_test::make_request("/x", Method::Options,
                                       {{"origin", "https://app.example"},
                                        {"access-control-request-method", "POST"},
                                        {"access-control-request-headers", "X-Requested-With"}});
    auto sink = coro_test::run_middleware(middleware::cors(middleware::CorsConfig{}), req);
    REQUIRE(sink->last_headers.contains("access-control-allow-origin"));
    REQUIRE(sink->last_headers.contains("access-control-allow-headers"));
}

TEST_CASE("[review-fix] compression HEAD empty body with identity;q=0", "[middleware][unit]") {
    auto run = [](bool head) {
        auto req = coro_test::make_request("/x", head ? Method::Head : Method::Get,
                                           {{"accept-encoding", "gzip;q=1, identity;q=0"}});
        return coro_test::run_middleware(
            middleware::compression(), std::move(req),
            [](Request &, Response &res) -> capy::task<> {
                res.content_type("text/plain");
                co_await res.send("");
            },
            head);
    };
    auto get_sink = run(false);
    auto head_sink = run(true);
    REQUIRE(get_sink->last_headers.contains("content-encoding"));
    REQUIRE(head_sink->last_headers.contains("content-encoding"));
}

TEST_CASE("[review-fix] compression passthrough and 406 carry Vary", "[middleware][unit]") {
    {
        auto req = coro_test::make_request("/x", Method::Get, {{"accept-encoding", "identity"}});
        auto sink = coro_test::run_middleware(middleware::compression(), std::move(req),
                                              [](Request &, Response &res) -> capy::task<> {
                                                  res.content_type("text/plain");
                                                  co_await res.send(std::string(2048, 'a'));
                                              });
        REQUIRE(sink->last_headers.contains("vary"));
    }
    {
        CompressionConfig cfg;
        cfg.enabled = true;
        cfg.brotli_quality = 5;
        auto req = coro_test::make_request("/x", Method::Get, {{"accept-encoding", "br, identity;q=0"}});
        // Disable brotli via accepting only br on a build where brotli exists is not possible;
        // use unknown coding with identity;q=0 to force 406.
        req = coro_test::make_request("/x", Method::Get, {{"accept-encoding", "zstd, identity;q=0"}});
        auto sink = coro_test::run_middleware(middleware::compression(std::move(cfg)), req);
        REQUIRE(sink->last_status == status::not_acceptable);
        REQUIRE(sink->last_headers.contains("vary"));
    }
}

TEST_CASE("[review-fix] static files trailing slash directory index and Vary", "[static][unit]") {
    const auto root = std::filesystem::temp_directory_path() / "simple_http_review_static_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sub");
    {
        std::ofstream out(root / "sub/index.html", std::ios::binary);
        out << "sub-index";
    }
    {
        std::ofstream out(root / "a.txt", std::ios::binary);
        out << "plain";
    }
    {
        std::ofstream out(root / "a.txt.gz", std::ios::binary);
        out << "encoded";
    }
    Router router;
    router.static_files("/static", root);

    auto slash = coro_test::dispatch(router, coro_test::make_request("/static/sub/"));
    REQUIRE(slash->last_status == 200);
    REQUIRE(slash->last_body == "sub-index");

    auto identity = coro_test::dispatch(
        router, coro_test::make_request("/static/a.txt", Method::Get, {{"accept-encoding", "identity"}}));
    REQUIRE(identity->last_status == 200);
    REQUIRE(identity->last_headers.contains("vary"));
    std::filesystem::remove_all(root);
}

TEST_CASE("[review-fix] client 1xx responses share max_header_bytes budget", "[client][unit]") {
    std::string payload;
    for (int i = 0; i < 20; ++i) {
        payload += "HTTP/1.1 100 Continue\r\n\r\n";
    }
    payload += "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
    next_test::OneShotServer server{payload};
    corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.max_header_bytes = 128;
    Client client{ioc, cfg};
    auto [ec, resp] = run_on(ioc, client.get("http://127.0.0.1:" + std::to_string(server.port()) + "/").send());
    REQUIRE(ec == make_error_code(std::errc::message_size));
}

TEST_CASE("[review-fix] h2c 101 requires Connection: Upgrade", "[client][unit]") {
    next_test::OneShotServer server{"HTTP/1.1 101 Switching Protocols\r\nupgrade: h2c\r\n\r\n"};
    corosio::io_context ioc{1};
    Client client{ioc, ClientConfig{}};
    auto [ec, resp] = run_on(ioc, client.get("http://127.0.0.1:" + std::to_string(server.port()) + "/")
                                      .version(HttpVersionPolicy::Http2Upgrade)
                                      .send());
    REQUIRE(ec == make_error_code(std::errc::protocol_error));
}

TEST_CASE("[review-fix] manual cookie removal is case-sensitive", "[client][unit]") {
    std::string cookie = "SID=manual; keep=1";
    detail::erase_manual_cookie(cookie, "sid");
    REQUIRE(cookie == "SID=manual; keep=1");
    detail::erase_manual_cookie(cookie, "SID");
    REQUIRE(cookie == "keep=1");
}

#if SIMPLE_HTTP_ENABLE_HTTP3
TEST_CASE("[review-fix] h3 client connect_timeout bounds DNS resolution", "[h3][unit]") {
    corosio::io_context ioc{1};
    h3::H3ClientConfig cfg;
    cfg.connect_timeout = std::chrono::milliseconds{50};
    cfg.resolve = [](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        auto [delay_ec] = co_await corosio::delay(std::chrono::milliseconds{250});
        co_return capy::results<std::vector<corosio::endpoint>>{delay_ec, {}};
    };
    const auto start = std::chrono::steady_clock::now();
    auto [ec, resp] = run_on(ioc, h3::exchange(ioc, "example.test", 443, h3::H3Request{}, cfg));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(ec == make_error_code(std::errc::timed_out));
    REQUIRE(elapsed < std::chrono::milliseconds{200});
}
#endif

#if SIMPLE_HTTP_HAS_GLAZE
namespace openapi_review_types {
enum class PlainColor { red = 0, green = 1, blue = 2 };
struct WithPlainEnum {
    PlainColor c{};
};

struct HiddenField {
    int a{};
    int b{};
};

struct SteadyHolder {
    std::chrono::steady_clock::time_point t{};
};
struct SystemHolder {
    std::chrono::system_clock::time_point t{};
};
struct TagHolder {
    std::array<char, 4> tag{'a', 'b', 'c', 'd'};
};
struct GlobalAnnotated {
    int x{};
};
} // namespace openapi_review_types

using namespace openapi_review_types;

template <> struct glz::meta<HiddenField> {
    using T = HiddenField;
    static constexpr auto value = glz::object("a", &T::a, "b", &T::b);
    static constexpr bool skip(std::string_view key, const glz::meta_context &ctx) {
        return ctx.op == glz::operation::serialize && key == "b";
    }
};

template <> struct glz::json_schema<GlobalAnnotated> {
    glz::schema x{.description = "desc x"};
};

TEST_CASE("[review-fix] OpenAPI schema follows Glaze wire encodings", "[openapi][unit]") {
    const auto enum_written = glz::write_json(WithPlainEnum{PlainColor::green}).value();
    const auto enum_schema = openapi::schema_json<WithPlainEnum>();
    REQUIRE(enum_written == R"({"c":1})");
    REQUIRE(enum_schema.find("\"integer\"") != std::string::npos);
    REQUIRE(enum_schema.find("\"string\"") == std::string::npos);

    REQUIRE(glz::write_json(HiddenField{1, 2}).value() == R"({"a":1})");
    const auto hidden_schema = openapi::schema_json<HiddenField>();
    REQUIRE(hidden_schema.find("\"b\"") == std::string::npos);

    const auto steady_written = glz::write_json(SteadyHolder{}).value();
    const auto steady_schema = openapi::schema_json<SteadyHolder>();
    REQUIRE(steady_written.find("\"t\":\"") == std::string::npos);
    REQUIRE(steady_written.find("\"t\":") != std::string::npos);
    REQUIRE(steady_schema.find("date-time") == std::string::npos);
    REQUIRE((steady_schema.find("integer") != std::string::npos || steady_schema.find("number") != std::string::npos));
    REQUIRE(openapi::schema_json<SystemHolder>().find("date-time") != std::string::npos);

    REQUIRE(glz::write_json(TagHolder{}).value() == R"({"tag":"abcd"})");
    const auto tag_schema = openapi::schema_json<TagHolder>();
    REQUIRE(tag_schema.find("\"string\"") != std::string::npos);
    REQUIRE(tag_schema.find("\"array\"") == std::string::npos);

    REQUIRE(openapi::schema_json<GlobalAnnotated>().find("desc x") != std::string::npos);
}
#endif

#if defined(_WIN32)
TEST_CASE("[review-fix] windows failed upload removes temp file", "[upload][unit]") {
    corosio::io_context ioc{1};
    auto dir = std::filesystem::temp_directory_path() / "simple_http_review_upload_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto target = dir / "out.bin";
    auto body = Body([]() -> capy::task<Result<ReadResult>> {
        co_return Result<ReadResult>{make_error_code(std::errc::connection_reset), ReadResult{}};
    });
    auto req = coro_test::make_request("/up", Method::Post, {}, std::move(body));
    auto result = run_on(ioc, async_read_body_to_file(*req, target.string()));
    REQUIRE(result.has_value() == false);
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        REQUIRE(entry.path().filename().string().find(".tmp.") == std::string::npos);
    }
    std::filesystem::remove_all(dir);
}
#endif
