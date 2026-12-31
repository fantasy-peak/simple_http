// Regression tests for the 2026-12-24 include/ review (review.txt pipeline).
// Each case is focused on one confirmed defect and runs fast without network
// unless explicitly marked as a protocol integration case.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <unistd.h>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>

#include "coro_test_support.h"
#include "review_test_support.h"
#include <simple_http/client/client.h>
#include <simple_http/client/detail/h1_body_reader.h>
#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/ip.h>
#include <simple_http/core/url_encoding.h>
#include <simple_http/core/url_path.h>
#include <simple_http/detail/observer_runtime.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/engine/h1/parser.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/multipart.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/openapi/openapi.h>
#include <simple_http/proxy/http.h>
#include <simple_http/proxy/websocket_tunnel.h>
#include <simple_http/sse/stream.h>

using namespace simple_http;

namespace review_2026_12_24_types {

struct SimpleJson {
    std::string name;
    int age{};
};

struct NullableRequired {
    std::string name;
    std::optional<int> note;
};

struct WeirdTypes {
    std::u8string text;
    std::pair<int, std::string> pair_value;
};

} // namespace review_2026_12_24_types

using namespace review_2026_12_24_types;

template <> struct glz::meta<NullableRequired> {
    using T = NullableRequired;
    static constexpr auto value = glz::object("name", &T::name, "note", &T::note);
    static constexpr bool requires_key(std::string_view key, bool nullable) {
        if (key == "note") {
            return true;
        }
        return !nullable;
    }
};

// --- core / parsing -----------------------------------------------------------

TEST_CASE("review 2026-12-24: parse_peer_port handles bare IPv6", "[review][core]") {
    CHECK(detail::parse_peer_port("::1") == 0);
    CHECK(detail::parse_peer_port("2001:db8::80") == 0);
    CHECK(detail::parse_peer_port("[::1]:8080") == 8080);
    CHECK(detail::parse_peer_port("127.0.0.1:9000") == 9000);
    CHECK(detail::parse_peer_port("@unix") == 0);
}

TEST_CASE("review 2026-12-24: is_loopback recognizes IPv4-mapped loopback", "[review][core]") {
    CHECK(detail::is_loopback("::ffff:127.0.0.1"));
    CHECK(detail::is_loopback("::ffff:127.1.2.3"));
    CHECK_FALSE(detail::is_loopback("::ffff:128.0.0.1"));
    CHECK(detail::is_loopback("::1"));
}

TEST_CASE("review 2026-12-24: brotli decoder rejects trailing garbage", "[review][compression]") {
    CompressionConfig config;
    auto encoder = make_encoder("br", config);
    REQUIRE(encoder != nullptr);
    std::string packed = encoder->write("hello world hello world");
    packed += encoder->finish();
    auto decoder = make_decoder("br");
    REQUIRE(decoder != nullptr);
    const std::string out = decoder->write(packed + "GARBAGE");
    CHECK(out.size() <= std::string_view{"hello world hello world"}.size());
    CHECK(decoder->failed());

    auto decoder2 = make_decoder("br");
    REQUIRE(decoder2 != nullptr);
    CHECK(decoder2->write(packed) == "hello world hello world");
    CHECK_FALSE(decoder2->failed());
    (void)decoder2->write("GARBAGE");
    CHECK(decoder2->failed());
}

TEST_CASE("review 2026-12-24: decoder helpers accept case-insensitive and x-gzip aliases", "[review][compression]") {
    CompressionConfig config;
    const std::string gz = compress_all("gzip", "hello", config);
    CHECK(decompress_all("GZIP", gz) == "hello");
    CHECK(decompress_all("x-gzip", gz) == "hello");
    const std::string br = compress_all("br", "hello", config);
    CHECK(decompress_all("Br", br) == "hello");
}

TEST_CASE("review 2026-12-24: normalized path keeps percent-encoded UTF-8 target", "[review][path]") {
    auto req = coro_test::make_request("/caf%C3%A9");
    PathError err = PathError::None;
    auto normalized = decode_and_normalize(req->path(), err);
    REQUIRE(normalized.has_value());
    req->set_normalized_path(*normalized);
    CHECK(req->target() == "/caf%C3%A9");
}

TEST_CASE("review 2026-12-24: h1 parser rejects extra CR before CRLFCRLF", "[review][h1]") {
    h1::H1Parser parser;
    parser.feed("GET / HTTP/1.1\r\r\n\r\n");
    CHECK(parser.parse_head() != h1::H1Parser::State::Done);
}

TEST_CASE("review 2026-12-24: h1 response parser rejects bare CR in status line", "[review][h1]") {
    h1::H1ResponseParser parser;
    parser.feed("HTTP/1.1 200 OK\rX: y\r\nContent-Length: 0\r\n\r\n");
    CHECK(parser.parse_head() == h1::H1ResponseParser::State::Error);
}

TEST_CASE("review 2026-12-24: H1BodyReader bounds trailers without output Headers", "[review][h1]") {
    struct MemorySource {
        std::string data;
        std::size_t offset{0};
        capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer) {
            const std::size_t n = std::min(buffer.size(), data.size() - offset);
            if (n == 0) {
                co_return std::tuple<Error, std::size_t>{Error{}, 0};
            }
            std::memcpy(buffer.data(), data.data() + offset, n);
            offset += n;
            co_return std::tuple<Error, std::size_t>{Error{}, n};
        }
    };
    std::string wire = "5\r\nhello\r\n0\r\n";
    for (int i = 0; i < 1000; ++i) {
        wire += "x: y\r\n";
    }
    MemorySource source{std::move(wire)};
    auto task = [&]() -> capy::task<Error> {
        detail::H1BodyReader reader;
        reader.configure(detail::H1BodyReader::Mode::chunked, 0);
        for (;;) {
            auto [ec, chunk] = co_await reader.read(source, 1024, 1024, nullptr);
            if (ec) {
                co_return ec;
            }
            if (chunk.eof) {
                co_return Error{};
            }
        }
    };
    CHECK(review_test::run_result(task()) == std::errc::message_size);
}

TEST_CASE("review 2026-12-24: multipart rejects duplicate Content-Disposition and basenames filename",
          "[review][multipart]") {
    const std::string body = "--b\r\nContent-Disposition: form-data; name=\"safe\"\r\n"
                             "Content-Disposition: form-data; name=\"evil\"\r\n\r\nhi\r\n--b--\r\n";
    CHECK_FALSE(parse_multipart(body, "b").has_value());

    MultipartPart part;
    bool error = false;
    multipart_detail::parse_part_head("Content-Disposition: form-data; name=\"f\"; filename=\"../../etc/passwd\"\r\n",
                                      part, &error);
    CHECK_FALSE(error);
    CHECK(part.filename == "passwd");
}

TEST_CASE("review 2026-12-24: SSE max-length line with split CRLF is not overflow", "[review][sse]") {
    std::string line(SseParser::max_line_bytes, 'a');
    SseParser parser;
    line.push_back('\r');
    (void)parser.feed(line);
    CHECK_FALSE(parser.overflowed());
    (void)parser.feed("\n");
    CHECK_FALSE(parser.overflowed());
}

TEST_CASE("review 2026-12-24: compression respects no-transform in any Cache-Control field", "[review][compression]") {
    Headers headers;
    headers.add(field::content_type, "text/plain");
    headers.add(field::cache_control, "public");
    headers.add(field::cache_control, "no-transform");
    CompressionConfig config;
    config.enabled = true;
    config.respect_no_transform = true;
    CHECK_FALSE(CompressingSink::response_eligible(200, headers, config));
}

TEST_CASE("review 2026-12-24: compression flush drains buffered response for hijack", "[review][compression]") {
    coro_test::CaptureSink inner;
    CompressionConfig config;
    config.enabled = true;
    config.min_bytes = 1;
    config.max_buffer_bytes = 1024 * 1024;
    CompressingSink sink(inner, config, "gzip");
    Response res(sink, false);
    std::string body;
    for (int i = 0; i < 200; ++i) {
        body += "compressible line;";
    }
    res.header(field::content_type, "text/plain");
    auto task = [&]() -> capy::task<Error> {
        if (auto ec = co_await res.begin(body.size())) {
            co_return ec;
        }
        if (auto ec = co_await res.write(body)) {
            co_return ec;
        }
        co_return co_await res.flush();
    };
    REQUIRE(review_test::run_result(task()) == Error{});
    CHECK(inner.begun);
    CHECK_FALSE(inner.last_body.empty());
}

// --- router / proxy -----------------------------------------------------------

TEST_CASE("review 2026-12-24: host route specificity beats registration order", "[review][router]") {
    Router router;
    std::string winner;
    router.host("*.example.com", [&](Router &sub) {
        sub.get("/", [&](Request &, Response &res) -> capy::task<void> {
            winner = "wildcard";
            co_await res.send("wildcard");
        });
    });
    router.host("api.example.com", [&](Router &sub) {
        sub.get("/", [&](Request &, Response &res) -> capy::task<void> {
            winner = "exact";
            co_await res.send("exact");
        });
    });
    auto req = coro_test::make_request("/", Method::Get, {{"host", "api.example.com"}});
    (void)coro_test::dispatch(router, req);
    CHECK(winner == "exact");
}

TEST_CASE("review 2026-12-24: static SPA fallback handles trailing slash", "[review][static]") {
    const auto root = std::filesystem::temp_directory_path() / ("simple_http_spa_" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    std::ofstream(root / "index.html") << "spa index";
    Router router;
    router.static_files("/spa/", root);
    auto resp = coro_test::dispatch(router, coro_test::make_request("/spa/link/"));
    CHECK(resp->last_status == 200);
    CHECK(resp->last_body == "spa index");
    std::filesystem::remove_all(root, ec);
}

TEST_CASE("review 2026-12-24: proxy join path avoids double slash", "[review][proxy]") {
    CHECK(detail::proxy_join_path("/", "/foo") == "/foo");
    CHECK(detail::proxy_join_path("/", "/") == "/");
    CHECK(detail::proxy_join_path("/backend/", "/api") == "/backend/api");
}

TEST_CASE("review 2026-12-24: proxy base_path keeps encoded path and drops X-Real-IP", "[review][proxy]") {
    proxy::ProxyConfig cfg;
    cfg.target.host = "up.test";
    cfg.target.base_path = "/backend";
    auto req = coro_test::make_request("/api/%252e%252e/secret", Method::Get, {{"x-real-ip", "10.0.0.1"}});
    auto plan = detail::proxy_plan_request(*req, cfg);
    CHECK(plan.path_query == "/backend/api/%252e%252e/secret");
    CHECK_FALSE(plan.headers.contains(field::x_real_ip));
}

TEST_CASE("review 2026-12-24: websocket tunnel sends upstream GET and strips X-Real-IP", "[review][proxy][ws]") {
    WebSocketReverseProxyTarget target;
    target.host = "up.test";
    auto req = coro_test::make_request("/chat", Method::Connect, {{"host", "front.test"}, {"x-real-ip", "10.0.0.1"}});
    const std::string head = detail::build_websocket_tunnel_head(*req, target, "/chat", "key", "websocket", false);
    CHECK(head.starts_with("GET /chat HTTP/1.1\r\n"));
    CHECK(head.find("x-real-ip") == std::string::npos);
}

// --- h1 session / sink --------------------------------------------------------

TEST_CASE("review 2026-12-24: h1 streaming Content-Length short body fails and closes", "[review][h1][framing]") {
    review_test::ScriptedStream stream;
    h1::H1Sink<review_test::ScriptedStream> sink(stream, Version::Http11, false, true);
    Response res(sink, false);
    auto task = [&]() -> capy::task<Error> {
        if (auto ec = co_await res.begin(10)) {
            co_return ec;
        }
        if (auto ec = co_await res.write("abc")) {
            co_return ec;
        }
        co_return co_await res.finish();
    };
    CHECK(review_test::run_result(task()) == std::errc::message_size);
    CHECK_FALSE(sink.keep_alive());
}

TEST_CASE("review 2026-12-24: h1 streaming Content-Length overlong body fails", "[review][h1][framing]") {
    review_test::ScriptedStream stream;
    h1::H1Sink<review_test::ScriptedStream> sink(stream, Version::Http11, false, true);
    Response res(sink, false);
    auto task = [&]() -> capy::task<Error> {
        if (auto ec = co_await res.begin(10)) {
            co_return ec;
        }
        co_return co_await res.write("0123456789A");
    };
    CHECK(review_test::run_result(task()) == std::errc::message_size);
    CHECK_FALSE(sink.keep_alive());
}

TEST_CASE("review 2026-12-24: h1 chunked body over max_body_bytes gets 413", "[review][h1][server]") {
    review_test::ScriptedStream stream;
    stream.in = "POST /x HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                "A\r\n0123456789\r\n0\r\n\r\n";
    const auto out = stream.out;
    H1Limits limits;
    limits.max_body_bytes = 8;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.read_timeout = std::chrono::milliseconds{0};
    limits.read_header_timeout = std::chrono::milliseconds{0};
    limits.write_timeout = std::chrono::milliseconds{0};
    limits.write_byte_timeout = std::chrono::milliseconds{0};
    Router router;
    router.post("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });
    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h1::session(std::move(stream), router, limits, "peer"); };
    capy::run_async(context.get_executor())(session());
    context.run();
    CHECK(out->find("HTTP/1.1 413") != std::string::npos);
}

TEST_CASE("review 2026-12-24: h2 server rejects zero-length CONTINUATION flood", "[review][h2][server]") {
    review_test::ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += review_test::h2_frame(4, 0, 0, {}); // SETTINGS
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/x");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += review_test::h2_frame(1, 0x1, 1, block); // HEADERS END_STREAM, no END_HEADERS
    for (int i = 0; i < 64; ++i) {
        stream.in += review_test::h2_frame(9, 0, 1, {}); // empty CONTINUATION
    }
    const auto out = stream.out;
    Router router;
    router.get("/x", [](Request &, Response &res) -> capy::task<void> { co_await res.send("ok"); });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    capy::run_async(context.get_executor())(session());
    context.run();
    bool saw_goaway = false;
    for (std::size_t offset = 0; offset + 9 <= out->size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (p[3] == 7) {
            saw_goaway = true;
        }
        offset += 9 + length;
    }
    CHECK(saw_goaway);
}

// --- OpenAPI -----------------------------------------------------------------

TEST_CASE("review 2026-12-24: OpenAPI schema adds additionalProperties false", "[review][openapi]") {
    const std::string schema = openapi::schema_json<SimpleJson>();
    CHECK(schema.find("\"additionalProperties\":false") != std::string::npos);
}

TEST_CASE("review 2026-12-24: OpenAPI honors nullable meta required and maps u8string/pair", "[review][openapi]") {
    const std::string required_schema = openapi::schema_json<NullableRequired>();
    CHECK(required_schema.find("\"required\":[\"name\",\"note\"]") != std::string::npos);
    const std::string weird = openapi::schema_json<WeirdTypes>();
    CHECK(weird.find("\"text\":{\"type\":\"string\"}") != std::string::npos);
    CHECK(weird.find("\"pair_value\":{\"type\":\"array\"") != std::string::npos);
}

TEST_CASE("review 2026-12-24: OpenAPI JSON writer emits valid UTF-8 and finite numbers", "[review][openapi]") {
    openapi::JsonOut j;
    j.begin_object();
    j.key("bad");
    j.str("caf\xe9");
    j.key("upper");
    j.number(std::numeric_limits<double>::infinity());
    j.key("lower");
    j.number(std::numeric_limits<double>::quiet_NaN());
    j.end_object();
    const std::string out = std::move(j).take();
    CHECK(out.find('\xE9') == std::string::npos);
    CHECK(out.find(":inf") == std::string::npos);
    CHECK(out.find(":nan") == std::string::npos);
}

TEST_CASE("review 2026-12-24: OpenAPI normalizes catch-all paths and validates params", "[review][openapi]") {
    openapi::OpenApiSpec spec;
    openapi::Operation op;
    op.response<SimpleJson>(200).operation_id("getFiles");
    op.path_param<int>("wrong");
    openapi::record_operation(spec, op, {Method::Get}, "/files/{*rest}");
    const std::string rendered = spec.render_json();
    CHECK(rendered.find("/files/{rest}") != std::string::npos);
    CHECK(rendered.find("{*rest}") == std::string::npos);
    CHECK(rendered.find("\"name\":\"wrong\"") == std::string::npos);
    CHECK(rendered.find("\"name\":\"rest\"") != std::string::npos);
}

TEST_CASE("review 2026-12-24: OpenAPI operationIds unique and Get0RTT/Connect handled", "[review][openapi]") {
    openapi::OpenApiSpec spec;
    openapi::Operation op;
    op.response<SimpleJson>(200).operation_id("same");
    openapi::record_operation(spec, op, {Method::Get}, "/a");
    openapi::record_operation(spec, op, {Method::Get}, "/b");
    const std::string rendered = spec.render_json();
    CHECK(rendered.find("\"operationId\":\"same\"") != std::string::npos);
    CHECK(rendered.find("\"operationId\":\"same_2\"") != std::string::npos);

    openapi::OpenApiSpec spec2;
    openapi::Operation op2;
    op2.response<SimpleJson>(200).operation_id("get0");
    openapi::record_operation(spec2, op2, {Method::Get, Method::Get0RTT}, "/g");
    openapi::Operation op3;
    op3.response<SimpleJson>(200);
    openapi::record_operation(spec2, op3, {Method::Connect}, "/ws");
    const std::string rendered2 = spec2.render_json();
    CHECK(rendered2.find("\"operationId\":\"get0\"") != std::string::npos);
    CHECK(rendered2.find("get0_get") == std::string::npos);
    CHECK(rendered2.find("\"/ws\"") == std::string::npos);
}

// --- client / proxy lifecycle -------------------------------------------------

TEST_CASE("review 2026-12-24: buffered client decode refuses duplicate Content-Encoding",
          "[review][client][compression]") {
    CompressionConfig config;
    const std::string body = compress_all("gzip", compress_all("gzip", "hello", config), config);
    ClientResponse response;
    response.status = 200;
    response.body = body;
    response.headers.add(field::content_encoding, "gzip");
    response.headers.add(field::content_encoding, "gzip");
    const Error ec = detail::decode_response_body(response, Method::Get, 1 << 20);
    CHECK(ec == Error{});
    CHECK(response.body == body);
    CHECK(response.headers.count(field::content_encoding) == 2);
}

TEST_CASE("review 2026-12-24: open_stream rejects invalid method_token and host_header", "[review][client][stream]") {
    corosio::io_context context{1};
    ClientConfig cfg;
    Client client{context, cfg};
    Error method_ec{};
    Error host_ec{};
    auto task = [&]() -> capy::task<> {
        StreamOptions bad_method;
        bad_method.method_token = "GET / HTTP/1.1\r\nX-Evil: 1";
        auto [ec1, stream1] = co_await client.open_stream("http://127.0.0.1:9/", std::move(bad_method));
        method_ec = ec1;
        StreamOptions bad_host;
        bad_host.host_header = "a\r\nInjected: b";
        auto [ec2, stream2] = co_await client.open_stream("http://127.0.0.1:9/", std::move(bad_host));
        host_ec = ec2;
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    context.run();
    CHECK(method_ec == std::errc::invalid_argument);
    CHECK(host_ec == std::errc::invalid_argument);
}

TEST_CASE("review 2026-12-24: proxy shutdown keeps in-flight transport alive", "[review][proxy][lifecycle]") {
    struct State {
        bool entered{false};
        bool release{false};
        bool shutdown_called{false};
        bool destroyed_early{false};
    };
    struct BlockingTransport final : proxy::ProxyTransport {
        std::shared_ptr<State> state;
        explicit BlockingTransport(std::shared_ptr<State> s) : state(std::move(s)) {}
        ~BlockingTransport() override {
            if (!state->release) {
                state->destroyed_early = true;
            }
        }
        capy::task<Result<std::unique_ptr<ClientStream>>> open_stream(std::string, StreamOptions) override {
            state->entered = true;
            while (!state->release) {
                co_await corosio::delay(std::chrono::milliseconds{1});
            }
            co_return Result<std::unique_ptr<ClientStream>>{make_error_code(std::errc::connection_reset), nullptr};
        }
        void shutdown() noexcept override { state->shutdown_called = true; }
    };

    auto state = std::make_shared<State>();
    proxy::ProxyConfig cfg;
    cfg.target.host = "up.test";
    cfg.transport_factory = [state](corosio::io_context &) -> std::unique_ptr<proxy::ProxyTransport> {
        return std::make_unique<BlockingTransport>(state);
    };
    proxy::HttpReverseProxy proxy{cfg};
    const Handler handler = proxy.handler();

    corosio::io_context context{1};
    Headers headers;
    headers.add(field::host, "front.test");
    Request req(Method::Get, "GET", Version::Http11, "/x", std::move(headers), Body(Body::Reader{}), "127.0.0.1", true,
                false, &context);
    coro_test::CaptureSink sink;
    Response res(sink, false);
    auto handler_task = [&]() -> capy::task<> { co_await handler(req, res); };
    auto shutdown_task = [&]() -> capy::task<> {
        while (!state->entered) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        proxy.shutdown();
        state->release = true;
        co_return;
    };
    capy::run_async(context.get_executor())(handler_task());
    capy::run_async(context.get_executor())(shutdown_task());
    context.run();
    CHECK(state->shutdown_called);
    CHECK_FALSE(state->destroyed_early);
}
