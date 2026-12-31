// Regression tests for the findings in CODE_REVIEW.md. Each case drives the real
// code over an in-memory stream or a Router, so it fails if the defect returns.

#include <catch2/catch_test_macros.hpp>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <atomic>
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

#include <simple_http/auth/jwks_fetch.h>
#include <simple_http/client/client.h>
#include <simple_http/core/base64.h>
#include <simple_http/core/url_parse.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/error_body.h>
#include <simple_http/http/file_response.h>

#include "coro_test_support.h"
#include <simple_http/http/multipart.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/http/upload.h>
#include <simple_http/middleware/auth/jwt.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/middleware/session.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

TEST_CASE("client: chunked size arithmetic overflow is rejected", "[review][client][h1]") {
    // size = 2^64 - 20 made `pos + size + 2` wrap and indexed out[pos + size].
    ScriptedStream stream;
    stream.in = "ffffffffffffffec\r\n";
    stream.eof_is_clean = false;

    auto result = run_result(detail::read_body(stream, std::string{}, 0, true, 1u << 20, {}));
    auto [ec, body] = std::move(result);
    CHECK(ec == std::errc::message_size);
    CHECK(body.empty());
}

TEST_CASE("client: an h1 1xx head is skipped, not returned as final", "[review][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n"
                "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    auto result = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);
    CHECK(response.body.empty());
}

TEST_CASE("client: ClientStream skips an informational head", "[review][client][stream]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 103 Early Hints\r\n\r\n"
                "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";

    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    const Error ec = run_result(client.read_head());
    CHECK(ec == Error{});
    CHECK(client.status() == 200);
}

TEST_CASE("client: an SSE handshake skips an informational head", "[review][client][sse]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 103 Early Hints\r\n\r\n"
                "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: 0\r\n\r\n";

    const auto url = detail::parse_url("http://example.com/events");
    REQUIRE(url.has_value());
    SseOptions options;
    auto result = run_result(detail::sse_handshake(std::move(stream), *url, options));
    auto [ec, sse] = std::move(result);
    CHECK(ec == Error{});
    REQUIRE(sse != nullptr);
    CHECK(sse->status() == 200);
}

TEST_CASE("client: a missing CA file is a configuration error", "[review][client][tls]") {
    corosio::tls_context tls;
    ClientConfig config;
    config.verify_peer = true;
    config.ca_file = "test/tls_certificates/definitely_missing.pem";
    CHECK(detail::configure_client_tls(tls, config) == std::errc::no_such_file_or_directory);
}

TEST_CASE("client: CR/LF in an outbound header value is refused", "[review][client][h1]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    Headers headers;
    headers.add("x-a", "b\r\nx-injected: y");
    ClientConfig config;
    auto result = run_result(detail::exchange(stream, Method::Get, *url, std::move(headers), std::string{}, config));
    auto [ec, response] = std::move(result);
    (void)response;
    CHECK(ec == std::errc::invalid_argument);
    CHECK(stream.out->find("x-injected") == std::string::npos);
}

TEST_CASE("client: h2 request body and header block are split into frames", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});                             // SETTINGS
    stream.in += h2_frame(1, 0x5, 1, std::string_view("\x88", 1)); // :status 200, END_STREAM

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    Headers headers;
    headers.add("x-big", std::string(40000, 'b'));
    const std::string body(20000, 'a');
    ClientConfig config;
    auto result = run_result(detail::h2_exchange(stream, Method::Post, *url, std::move(headers), body, config));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);

    std::size_t offset = 24; // client preface
    std::size_t data_total = 0;
    std::size_t data_frames = 0;
    bool saw_continuation = false;
    while (offset + 9 <= stream.out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(stream.out->data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const unsigned type = p[3];
        CHECK(length <= 16384);
        if (type == 0) {
            data_total += length;
            ++data_frames;
        } else if (type == 9) {
            saw_continuation = true;
        }
        offset += 9 + length;
    }
    CHECK(data_total == body.size());
    CHECK(data_frames >= 2);
    CHECK(saw_continuation);
}

TEST_CASE("client: an h2 1xx header block is not latched as final", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});
    std::string informational;
    h2::hpack_append_literal(informational, ":status", "103");
    stream.in += h2_frame(1, 0x4, 1, informational);               // 103, END_HEADERS
    stream.in += h2_frame(1, 0x5, 1, std::string_view("\x88", 1)); // 200, END_HEADERS|END_STREAM

    ClientConfig config;
    detail::H2FrameReader<ScriptedStream> reader(stream, {});
    auto result = run_result(detail::read_h2_stream1(stream, reader, config.max_header_bytes, config.max_body_bytes));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);
}

TEST_CASE("client: h2 response trailers complete the stream", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, std::string_view("\x88", 1)); // 200, END_HEADERS
    std::string trailers;
    h2::hpack_append_literal(trailers, "x-trailer", "v");
    stream.in += h2_frame(1, 0x5, 1, trailers); // trailers, END_HEADERS|END_STREAM

    ClientConfig config;
    detail::H2FrameReader<ScriptedStream> reader(stream, {});
    auto result = run_result(detail::read_h2_stream1(stream, reader, config.max_header_bytes, config.max_body_bytes));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);
}

TEST_CASE("h1: 100-continue is sent lazily, on the first body read", "[review][h1]") {
    SECTION("handler rejects without reading the body") {
        ScriptedStream stream;
        stream.in = "POST /t HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n";
        const auto out = stream.out;

        Router router;
        router.post("/t", [](Request &, Response &res) -> capy::task<void> {
            res.status(status::payload_too_large);
            co_await res.send("too large");
        });
        H1Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        auto task = h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
        capy::run_async(context.get_executor())(std::move(task));
        context.run();

        CHECK(out->find("100 Continue") == std::string::npos);
        CHECK(out->find("413") != std::string::npos);
    }

    SECTION("handler reads the body") {
        ScriptedStream stream;
        stream.in = "POST /t HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\nhello";
        const auto out = stream.out;

        Router router;
        router.post("/t", [](Request &req, Response &res) -> capy::task<void> {
            auto [ec, body] = co_await req.body().read_all();
            (void)ec;
            co_await res.send(body);
        });
        H1Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        corosio::io_context context{1};
        auto task = h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
        capy::run_async(context.get_executor())(std::move(task));
        context.run();

        const auto continue_pos = out->find("100 Continue");
        const auto ok_pos = out->find("200 OK");
        CHECK(continue_pos != std::string::npos);
        CHECK(ok_pos != std::string::npos);
        CHECK(continue_pos < ok_pos);
    }
}

TEST_CASE("error body: invalid UTF-8 is replaced, valid UTF-8 is kept", "[review][json]") {
    std::string out;
    simple_http::detail::json_escape_into(out, std::string_view{"\xFF", 1});
    CHECK(out == "\xEF\xBF\xBD");

    out.clear();
    simple_http::detail::json_escape_into(out, "caf\xC3\xA9");
    CHECK(out == "caf\xC3\xA9");
}

TEST_CASE("jwks fetch: plaintext non-loopback URLs are refused", "[review][jwks]") {
    corosio::io_context ioc{1};
    ClientConfig config;
    Client client{ioc, config};
    Error ec;
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [fetch_ec, body] = co_await async_fetch_jwks_json(client, "http://example.com/jwks");
        (void)body;
        ec = fetch_ec;
        done = true;
    };
    capy::run_async(ioc.get_executor())(task());
    ioc.run();
    CHECK(done);
    CHECK(ec == std::errc::invalid_argument);
}

TEST_CASE("jwks: weak RSA keys are rejected", "[review][jwks]") {
    const std::string modulus = simple_http::base64_url_encode(std::string(64, '\x01')); // 512-bit
    const std::string json = R"({"keys":[{"kty":"RSA","kid":"k","n":")" + modulus + R"(","e":"AQAB"}]})";
    CHECK_FALSE(Jwks::parse(json).has_value());
}

TEST_CASE("response: send_head_only preserves an explicit content length", "[review][response]") {
    coro_test::CaptureSink sink;
    sink.head = true;
    Response res{sink, true};
    res.status(200).header("x-a", "b");

    const Error ec = run_result(res.send_head_only(1234));
    CHECK(ec == Error{});
    CHECK(sink.begun);
    CHECK(sink.sent_bodyless);
    CHECK(sink.content_length == 1234);
    CHECK(sink.last_body.empty());
}

TEST_CASE("client: h2 max_body_bytes 0 means unlimited", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x4, 1, std::string_view("\x88", 1)); // 200, END_HEADERS
    stream.in += h2_frame(0, 0x1, 1, std::string_view("hello"));   // DATA, END_STREAM

    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;
    config.max_body_bytes = 0;
    auto result = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, "", config));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);
    CHECK(response.body == "hello");
}

TEST_CASE("client: an h2 body framing error keeps the parsed head", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});
    std::string head;
    h2::hpack_append_literal(head, ":status", "200");
    h2::hpack_append_literal(head, "content-length", "5");
    stream.in += h2_frame(1, 0x4, 1, head); // 200, END_HEADERS
    stream.in += h2_frame(0, 0x1, 1, "hi"); // DATA, END_STREAM — shorter than CL

    ClientConfig config;
    detail::H2FrameReader<ScriptedStream> reader(stream, {});
    auto result = run_result(detail::read_h2_stream1(stream, reader, config.max_header_bytes, config.max_body_bytes));
    auto [ec, response] = std::move(result);
    // Go's http2 transport hands back resp together with the body error; the
    // head must survive so callers can report the status.
    CHECK(ec == std::errc::connection_reset);
    CHECK(response.status == 200);
    CHECK(response.body == "hi");
}

TEST_CASE("client: h2 response header accumulation is bounded", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x0, 1, "x"); // HEADERS, no END_HEADERS
    for (int i = 0; i < 128; ++i) {
        stream.in += h2_frame(9, 0x0, 1, std::string(16384, 'a')); // CONTINUATION
    }

    ClientConfig config;
    config.max_header_bytes = 1024;
    detail::H2FrameReader<ScriptedStream> reader(stream, {});
    auto result = run_result(detail::read_h2_stream1(stream, reader, config.max_header_bytes, config.max_body_bytes));
    auto [ec, response] = std::move(result);
    (void)response;
    CHECK(ec == std::errc::message_size);
}

TEST_CASE("client: auto-decompression is bounded by the body cap", "[review][client]") {
    CompressionConfig compression;
    const std::string bomb(8u << 20, '\0');
    const std::string wire = compress_all("gzip", bomb, compression);
    REQUIRE(wire.size() < (64u << 10));

    ClientResponse response;
    response.status = 200;
    response.headers.add("content-encoding", "gzip");
    response.body = wire;
    const Error ec = detail::decode_response_body(response, Method::Get, 64u << 10);
    CHECK(ec == std::errc::message_size);
    // The decoded prefix replaces the raw body and the encoding headers are
    // stripped even when the decoder stops at the configured cap.
    CHECK(response.uncompressed);
    CHECK(response.body.size() == (64u << 10));
    CHECK(!response.headers.contains(field::content_encoding));
    CHECK(!response.headers.contains(field::content_length));
}

TEST_CASE("router: a host sub-router runs its own middleware", "[review][router][host]") {
    Router router;
    bool middleware_ran = false;
    bool handler_ran = false;
    router.host("api.example.com", [&](Router &api) {
        api.use([&](Request &, Response &, Next next) -> capy::task<void> {
            middleware_ran = true;
            co_await next();
        });
        api.get("/admin", [&](Request &, Response &res) -> capy::task<void> {
            handler_ran = true;
            res.status(200);
            co_await res.send("admin");
        });
    });

    auto request = make_request("/admin", Method::Get, {{"host", "api.example.com"}});
    auto sink = dispatch(router, request);
    CHECK(handler_ran);
    CHECK(middleware_ran);
    CHECK(sink->body == "admin");
}

TEST_CASE("router: ws routes keep a group prefix and inherit group middleware", "[review][router][ws]") {
    Router router;
    std::size_t middleware_runs = 0;
    bool handler_ran = false;
    Middleware middleware = [&](Request &, Response &, Next next) -> capy::task<void> {
        ++middleware_runs;
        co_await next();
    };
    router.group("/api", {middleware}, [&](Router &api) {
        api.route({Method::Get, Method::Connect}, "/chat", [&](Request &, Response &res) -> capy::task<void> {
            handler_ran = true;
            res.status(status::ok);
            co_await res.send("ws");
        });
    });

    CHECK(dispatch(router, make_request("/api/chat", Method::Get))->body == "ws");
    CHECK(handler_ran);
    CHECK(middleware_runs == 1);
    CHECK(dispatch(router, make_request("/chat", Method::Get))->status == status::not_found);
    CHECK(middleware_runs == 1);
}

TEST_CASE("router: a static symlink cannot escape into a prefix-sharing sibling", "[review][router][static]") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / ("simple_http_review_" + std::to_string(::getpid()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } cleanup{base};

    fs::remove_all(base);
    fs::create_directories(base / "root");
    fs::create_directories(base / "root2");
    {
        std::ofstream(base / "root2" / "secret.txt") << "SECRET";
    }
    std::error_code ec;
    fs::create_symlink(base / "root2" / "secret.txt", base / "root" / "link", ec);
    if (ec) {
        SUCCEED("symlinks are unavailable on this filesystem");
        return;
    }

    Router router;
    router.static_files("/static", base / "root", 1u << 20);
    CHECK(dispatch(router, make_request("/static/link", Method::Get))->body != "SECRET");

    // The SPA fallback and precompressed siblings follow symlinks too.
    std::error_code second;
    fs::create_symlink(base / "root2" / "secret.txt", base / "root" / "index.html", second);
    if (!second) {
        CHECK(dispatch(router, make_request("/static", Method::Get))->body != "SECRET");
    }
    {
        std::ofstream(base / "root" / "app.js") << "ok";
    }
    second.clear();
    fs::create_symlink(base / "root2" / "secret.txt", base / "root" / "app.js.br", second);
    if (!second) {
        auto request = make_request("/static/app.js", Method::Get, {{"accept-encoding", "br"}});
        CHECK(dispatch(router, std::move(request))->body != "SECRET");
    }
}

// --- additional client framing / limits ------------------------------------

TEST_CASE("client: ClientStream classifies Transfer-Encoding by token", "[review][client][stream]") {
    // `xchunked` is not the chunked coding; treating it as one accepted a
    // request/response pair another reader would frame differently.
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: xchunked\r\n\r\n"
                "5\r\nhello\r\n0\r\n\r\n";
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto result = run_result(client.read_all());
    auto [ec, body] = std::move(result);
    CHECK(ec == std::errc::protocol_error);
    CHECK(body.empty());
}

TEST_CASE("client: ClientStream reports a transport error in EOF framing", "[review][client][stream]") {
    ScriptedStream stream;
    stream.in = "hello";
    stream.eof_is_clean = false; // a reset, not a clean close
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto result = run_result(client.read_all());
    auto [ec, body] = std::move(result);
    CHECK(ec == std::errc::connection_reset);
}

TEST_CASE("client: ClientStream bounds a chunked size line", "[review][client][stream]") {
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(1u << 20, 'a');
    ClientStream client(capy::any_stream(std::move(stream)), Method::Get, false);
    auto result = run_result(client.read_all());
    auto [ec, body] = std::move(result);
    CHECK(ec == std::errc::protocol_error); // a line limit, not EOF after 1 MiB
}

TEST_CASE("client: SSE chunked framing bounds a size line", "[review][client][sse]") {
    ScriptedStream stream;
    stream.in = std::string(1u << 20, 'a');
    SseStream sse(capy::any_stream(std::move(stream)), SseStream::Mode::chunked, 0, 200, Headers{}, {});
    auto result = run_result(sse.read());
    auto [ec, event] = std::move(result);
    CHECK(ec == std::errc::protocol_error);
    CHECK_FALSE(event.has_value());
}

TEST_CASE("client: Content-Length must be a strict decimal and appear once", "[review][client][h1]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ClientConfig config;

    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nContent-Length: 5junk\r\n\r\nhello";
        auto result = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
        auto [ec, response] = std::move(result);
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }
    {
        ScriptedStream stream;
        stream.in = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nhi";
        auto result = run_result(detail::exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
        auto [ec, response] = std::move(result);
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }
}

TEST_CASE("router: a failed template match leaves no route parameters", "[review][router]") {
    Router router;
    router.route(Method::Get, "/{a}/literal", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("template");
    });
    std::string leaked;
    router.fallback([&leaked](Request &req, Response &res) -> capy::task<void> {
        leaked = std::string(req.path_param("a"));
        res.status(404);
        co_await res.send("fallback");
    });

    auto sink = dispatch(router, make_request("/x/other", Method::Get));
    CHECK(sink->body == "fallback");
    CHECK(leaked.empty());
}

TEST_CASE("router: an invalid regex pattern throws at registration", "[review][router]") {
    Router router;
    CHECK_THROWS_AS(router.route_regex(Method::Get, "/(a+",
                                       [](Request &, Response &res) -> capy::task<void> {
                                           res.status(200);
                                           co_await res.send("ok");
                                       }),
                    std::runtime_error);
}

TEST_CASE("multipart: a boundary that cannot be serialized is refused", "[review][multipart]") {
    CHECK_THROWS_AS(MultipartForm{"a;b"}, std::invalid_argument);
}

namespace {

Body body_from(std::string payload) {
    struct State {
        std::string data;
        bool sent{false};
    };
    auto state = std::make_shared<State>(State{std::move(payload), false});
    return Body([state]() -> capy::task<Result<ReadResult>> {
        if (state->sent) {
            co_return Result<ReadResult>{Error{}, ReadResult::end()};
        }
        state->sent = true;
        co_return Result<ReadResult>{Error{}, ReadResult::chunk(std::move(state->data))};
    });
}

class RecordingStore final : public SessionStore {
  public:
    int saves = 0;
    std::unordered_map<std::string, SessionData> data;

    capy::task<LoadResult> load(std::string_view id) override {
        std::optional<SessionData> out;
        if (const auto it = data.find(std::string{id}); it != data.end()) {
            out = it->second;
        }
        co_return LoadResult{Error{}, std::move(out)};
    }
    capy::task<Error> save(std::string_view id, SessionData value) override {
        ++saves;
        data[std::string{id}] = std::move(value);
        co_return Error{};
    }
    capy::task<Error> destroy(std::string_view id) override {
        data.erase(std::string{id});
        co_return Error{};
    }
};

std::string last_set_cookie_value(const CaptureSink &sink) {
    const auto values = sink.headers.get_all("set-cookie");
    if (values.empty()) {
        return {};
    }
    const std::string_view header = values.back();
    const std::size_t eq = header.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const std::size_t semi = header.find(';', eq + 1);
    return std::string{header.substr(eq + 1, semi == std::string_view::npos ? std::string_view::npos : semi - eq - 1)};
}

std::string hs256_token(std::string_view header, std::string_view payload, std::string_view secret) {
    const std::string input = base64_url_encode(header) + "." + base64_url_encode(payload);
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest, &length);
    return input + "." +
           base64_url_encode(
               std::string_view{reinterpret_cast<const char *>(digest), static_cast<std::size_t>(length)});
}

} // namespace

TEST_CASE("jwt: trailing junk after the signature is rejected", "[review][jwt]") {
    const std::string header = R"({"alg":"HS256","typ":"JWT"})";
    const std::string payload = R"({"sub":"alice","exp":)" + std::to_string(now_unix() + 3600) + "}";
    const std::string token = hs256_token(header, payload, "secret");

    JwtConfig config;
    config.algorithms = {"HS256"};
    config.secret = "secret";
    const JwtVerifier verifier(config);
    auto result = verifier.verify(token + "!", now_unix());
    auto [ec, claims] = std::move(result);
    (void)claims;
    CHECK(ec == make_error_code(JwtErrc::malformed));
}

TEST_CASE("basic auth: trailing junk after the credential is rejected", "[review][basic-auth]") {
    Router router;
    router.use(middleware::basic_auth("user", "pass"));
    router.get("/x", [](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        co_await res.send("ok");
    });

    std::string credential = "Basic " + base64_encode("user:pass") + "!";
    auto sink = dispatch(router, make_request("/x", Method::Get, {{"authorization", std::move(credential)}}));
    CHECK(sink->status == 401);
}

TEST_CASE("h1: a non-std exception from a handler still produces 500", "[review][h1][server]") {
    ScriptedStream stream;
    stream.in = "GET /boom HTTP/1.1\r\nHost: example.com\r\n\r\n";

    Router router;
    router.get("/boom", [](Request &, Response &) -> capy::task<void> {
        throw 42; // not std::exception
        co_return;
    });

    H1Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    const auto out = stream.out; // session takes the stream by value
    bool escaped = false;
    auto runner = [&]() -> capy::task<> {
        try {
            co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
        } catch (int) {
            escaped = true;
        }
    };
    auto task = runner();
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    CHECK_FALSE(escaped);
    CHECK(out->find("500") != std::string::npos);
}

TEST_CASE("session: rolling refreshes the server-side expiry", "[review][session]") {
    auto store = std::make_shared<RecordingStore>();
    SessionConfig config;
    config.cookie_name = "sid";
    config.rolling = true;
    config.max_age = std::chrono::seconds{3600};
    config.secure = false;

    Router router;
    router.use(middleware::session(store, config));
    router.get("/write", [](Request &req, Response &res) -> capy::task<void> {
        if (auto *s = session(req)) {
            s->set("uid", "42");
        }
        res.status(200);
        co_await res.send("ok");
    });
    router.get("/read", [](Request &req, Response &res) -> capy::task<void> {
        std::string uid;
        if (const auto *s = session(req)) {
            if (const auto value = s->get("uid")) {
                uid = std::string(*value);
            }
        }
        res.status(200);
        co_await res.send(uid);
    });

    auto first = dispatch(router, make_request("/write", Method::Get));
    const std::string id = last_set_cookie_value(*first);
    REQUIRE_FALSE(id.empty());
    CHECK(store->saves == 1);

    auto second = dispatch(router, make_request("/read", Method::Get, {{"cookie", "sid=" + id}}));
    CHECK(second->body == "42");
    // A rolling session must be persisted again so its server-side expiry moves.
    CHECK(store->saves == 2);
}

TEST_CASE("multipart stream: a boundary-like string inside data is data", "[review][multipart]") {
    // "\r\n--X" followed by "wo" is not a delimiter (RFC 2046 requires CRLF or
    // "--" after the boundary token); it must be delivered as part data.
    const std::string body = "--X\r\n"
                             "Content-Disposition: form-data; name=\"f\"\r\n"
                             "\r\n"
                             "hello\r\n--Xworld\r\n"
                             "tail\r\n--X--\r\n";

    MultipartStreamParser parser("X");
    std::string data;
    bool ended = false;
    MultipartStreamCallbacks callbacks;
    callbacks.on_part_data = [&data](std::string_view chunk) {
        data.append(chunk);
        return true;
    };
    callbacks.on_part_end = [&ended] { ended = true; };

    REQUIRE(parser.feed(body, callbacks));
    REQUIRE(parser.finish(callbacks));
    CHECK(data == "hello\r\n--Xworld\r\ntail");
    CHECK(ended);
}

TEST_CASE("request: cancel without an executor runs the handler inline", "[review][request]") {
    auto request = make_request("/cancel", Method::Get);
    bool ran = false;
    request->set_cancel_handler([&ran] { ran = true; });

    request->cancel();

    CHECK(request->cancelled());
    CHECK(ran);
}

TEST_CASE("gzip: concatenated members split across writes decode", "[review][encoding]") {
    CompressionConfig config;
    const std::string first = compress_all("gzip", "hello", config);
    const std::string second = compress_all("gzip", " world", config);
    REQUIRE_FALSE(first.empty());
    REQUIRE_FALSE(second.empty());

    detail::GzipDecoder decoder;
    std::string out = decoder.write(first);
    out += decoder.write(second);
    out += decoder.finish();
    CHECK_FALSE(decoder.failed());
    CHECK(out == "hello world");
}

TEST_CASE("file response: size comes from the opened file", "[review][file]") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / ("simple_http_review_file_" + std::to_string(::getpid()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } cleanup{base};
    fs::remove_all(base);
    fs::create_directories(base);
    {
        std::ofstream(base / "body.txt") << "hello";
    }

    {
        CaptureSink sink;
        Response response(sink, false);
        const Error ec = run_result(async_send_file(response, (base / "body.txt").string()));
        CHECK(ec == Error{});
        CHECK(sink.body == "hello");
        CHECK(sink.content_length == 5);
    }
    {
        CaptureSink sink;
        Response response(sink, false);
        const Error ec = run_result(async_send_file(response, base.string()));
        CHECK(ec == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("upload: the temporary file is created and renamed", "[review][upload]") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / ("simple_http_review_upload_" + std::to_string(::getpid()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } cleanup{base};
    fs::remove_all(base);
    fs::create_directories(base);

    auto request = make_request("/upload", Method::Get);
    request->body() = body_from("payload");
    auto [ec, written] = run_result(async_read_body_to_file(*request, (base / "out.bin").string()));
    CHECK(ec == Error{});
    CHECK(written == 7);
    std::ifstream input(base / "out.bin", std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    CHECK(contents == "payload");

    auto missing = make_request("/upload", Method::Get);
    missing->body() = body_from("x");
    auto [missing_ec, ignored] = run_result(async_read_body_to_file(*missing, (base / "missing" / "out.bin").string()));
    CHECK(missing_ec == std::errc::no_such_file_or_directory);
    (void)ignored;
}

TEST_CASE("h2: a reset wakes a writer parked on flow control", "[review][h2][server]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/big");
    h2::hpack_append_literal(block, ":authority", "example.com");
    const std::string settings = h2_frame(4, 0, 0, {});
    const std::string headers = h2_frame(1, 0x4, 1, block);
    std::string reset_payload(4, '\0');
    reset_payload[3] = 8; // CANCEL
    const std::string reset = h2_frame(3, 0, 1, reset_payload);

    stream.in = std::string(h2::kH2ClientPreface) + settings + headers + reset;
    // Deliver the head in the first read; gate the RST until the handler has
    // written a full send window (65535) and is parked.
    stream.max_read = h2::kH2ClientPreface.size() + settings.size() + headers.size();
    stream.read_gate_after_bytes = std::make_shared<std::size_t>(stream.max_read);
    stream.read_after_out_bytes = std::make_shared<std::size_t>(65535);

    std::atomic<bool> handler_done{false};
    Router router;
    router.post("/big", [&handler_done](Request &, Response &res) -> capy::task<void> {
        res.status(200);
        res.header("content-type", "text/plain");
        co_await res.begin();
        co_await res.write(std::string(200000, 'x'));
        handler_done.store(true);
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{300};
    bool woke_early = false;
    corosio::io_context context{1};
    auto observer = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{100});
        woke_early = handler_done.load();
    };
    auto session_task = h2::session(std::move(stream), router, limits, "peer", context);
    auto observer_task = observer();
    capy::run_async(context.get_executor())(std::move(session_task));
    capy::run_async(context.get_executor())(std::move(observer_task));
    context.run();

    CHECK(woke_early);
}

TEST_CASE("h2: outbound buffering pauses reads at the high-water mark", "[review][h2][server]") {
    ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);

    const std::string settings = h2_frame(4, 0, 0, {});
    std::string input = std::string(h2::kH2ClientPreface) + settings;
    const std::size_t ping_count = (3u << 20) / 17 + 1; // ~3 MiB of PINGs
    for (std::size_t i = 0; i < ping_count; ++i) {
        input += h2_frame(6, 0, 0, std::string(8, 'p'));
    }
    stream.in = std::move(input);

    const auto gate = stream.write_gate;
    const auto bytes = stream.bytes_read;
    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    std::size_t sampled = 0;
    corosio::io_context context{1};
    auto observer = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{1});
        sampled = *bytes;
        gate->store(true);
    };
    auto session_task = h2::session(std::move(stream), router, limits, "peer", context);
    auto observer_task = observer();
    capy::run_async(context.get_executor())(std::move(session_task));
    capy::run_async(context.get_executor())(std::move(observer_task));
    context.run();

    CHECK(sampled <= (2u << 20) + (256u << 10));
}

// --- HTTP/2 server ---------------------------------------------------------

TEST_CASE("h2: CONTINUATION frames are bounded by the header limit", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x0, 1, "x"); // HEADERS, no END_HEADERS
    for (int i = 0; i < 32; ++i) {
        stream.in += h2_frame(9, 0x0, 1, std::string(16000, 'a'));
    }

    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.max_header_list_size = 1024;
    const auto out = stream.out;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    bool goaway_calm = false;
    std::size_t offset = 0;
    while (offset + 9 <= out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const unsigned type = p[3];
        if (type == 7 && length >= 8) {
            const auto code = h2::read_u32(std::string_view{out->data() + offset + 13, 4}, 0);
            goaway_calm = goaway_calm || code == h2::H2_ENHANCE_YOUR_CALM;
        }
        offset += 9 + length;
    }
    CHECK(goaway_calm);
}

TEST_CASE("h2: max_body_bytes bounds the request body", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/x");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(1, 0x4, 1, block);
    stream.in += h2_frame(0, 0x1, 1, std::string(1000, 'b'));

    Router router;
    std::size_t received = 0;
    router.post("/x", [&received](Request &req, Response &res) -> capy::task<void> {
        auto [ec, data] = co_await req.body().read_all();
        (void)ec;
        received = data.size();
        res.status(200);
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.max_body_bytes = 16;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
    CHECK(received <= limits.max_body_bytes);
}

TEST_CASE("h2: bytes past Content-Length never reach the handler", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/y");
    h2::hpack_append_literal(block, ":authority", "example.com");
    h2::hpack_append_literal(block, "content-length", "5");
    stream.in += h2_frame(1, 0x4, 1, block);
    stream.in += h2_frame(0, 0x1, 1, std::string(100, 'c'));
    for (int i = 0; i < 512; ++i) {
        stream.in += h2_frame(6, 0, 0, std::string(8, 'p')); // keep the connection reading
    }

    Router router;
    std::size_t received = 0;
    router.post("/y", [&received](Request &req, Response &res) -> capy::task<void> {
        auto [ec, chunk] = co_await req.body().read();
        (void)ec;
        received = chunk.data.size();
        res.status(200);
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    stream.max_read = 9; // interleave the dispatch pump with frame handling
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
    CHECK(received <= 5);
}

TEST_CASE("h2: an oversized decoded header list resets only the stream", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    // Repeated indexed ":method: GET": a small block that decodes to a huge
    // list (1000 bytes < the 2*limit compressed cap, 42000 bytes decoded).
    stream.in += h2_frame(1, 0x4, 1, std::string(1000, '\x82'));

    Router router;
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    limits.max_header_list_size = 4096;
    const auto out = stream.out;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    bool goaway = false;
    bool rst_calm = false;
    std::size_t offset = 0;
    while (offset + 9 <= out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const unsigned type = p[3];
        if (type == 7) {
            goaway = true;
        } else if (type == 3 && length >= 4) {
            const auto code = h2::read_u32(std::string_view{out->data() + offset + 9, 4}, 0);
            rst_calm = rst_calm || code == h2::H2_ENHANCE_YOUR_CALM;
        }
        offset += 9 + length;
    }
    CHECK_FALSE(goaway);
    CHECK(rst_calm);
}

TEST_CASE("h2: te: trailers is accepted", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/t");
    h2::hpack_append_literal(block, ":authority", "example.com");
    h2::hpack_append_literal(block, "te", "trailers");
    stream.in += h2_frame(1, 0x5, 1, block); // END_HEADERS|END_STREAM
    for (int i = 0; i < 64; ++i) {
        stream.in += h2_frame(6, 0, 0, std::string(8, 'p'));
    }

    Router router;
    bool ran = false;
    router.post("/t", [&ran](Request &, Response &res) -> capy::task<void> {
        ran = true;
        res.status(200);
        co_await res.send("ok");
    });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    stream.max_read = 9;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
    CHECK(ran);
}

TEST_CASE("h2: trailers split across CONTINUATION are accepted", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/t");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(1, 0x4, 1, block); // END_HEADERS, no END_STREAM

    std::string trailers;
    h2::hpack_append_literal(trailers, "x-trailer", "v");
    REQUIRE(trailers.size() > 1);
    stream.in += h2_frame(1, 0x1, 1, trailers.substr(0, 1)); // END_STREAM, no END_HEADERS
    stream.in += h2_frame(9, 0x4, 1, trailers.substr(1));    // END_HEADERS

    Router router;
    bool ran = false;
    std::string seen;
    router.post("/t", [&](Request &req, Response &res) -> capy::task<void> {
        (void)co_await req.body().read_all();
        seen = std::string{req.trailers().get("x-trailer").value_or("")};
        ran = true;
        res.status(200);
        co_await res.send("ok");
    });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
    CHECK(ran);
    CHECK(seen == "v");
}

TEST_CASE("h2: DATA padding is returned to both flow-control windows", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/pad");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(1, 0x4, 1, block);
    // PADDED|END_STREAM: one pad-length byte + 100 padding, no data.
    std::string padded(101, '\0');
    padded[0] = static_cast<char>(100);
    stream.in += h2_frame(0, 0x9, 1, padded);

    Router router;
    router.post("/pad", [](Request &req, Response &res) -> capy::task<void> {
        (void)co_await req.body().read_all();
        res.status(200);
        co_await res.send("ok");
    });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    const auto out = stream.out;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    bool credited = false;
    std::size_t offset = 0;
    while (offset + 9 <= out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        if (p[3] == 8 /* WINDOW_UPDATE */ && length == 4 && p[5] == 0 && p[6] == 0 && p[7] == 0 && p[8] == 0) {
            const auto increment = h2::read_u32(std::string_view{out->data() + offset + 9, 4}, 0);
            credited = credited || increment == 101;
        }
        offset += 9 + length;
    }
    CHECK(credited);
}

TEST_CASE("client: a large h2 upload waits for flow-control credit", "[review][client][h2]") {
    ScriptedStream stream;
    stream.in = h2_frame(4, 0, 0, {});                    // server SETTINGS
    stream.in += h2_frame(8, 0, 0, std::string(4, '\0')); // placeholder, replaced below
    // WINDOW_UPDATE(0, 200000) and WINDOW_UPDATE(1, 200000).
    stream.in.clear();
    stream.in = h2_frame(4, 0, 0, {});
    std::string conn_inc(4, '\0');
    conn_inc[0] = 0;
    conn_inc[1] = 0x03;
    conn_inc[2] = 0x0D;
    conn_inc[3] = 0x40; // 200000
    stream.in += h2_frame(8, 0, 0, conn_inc);
    stream.in += h2_frame(8, 0, 1, conn_inc);
    stream.in += h2_frame(1, 0x5, 1, std::string_view("\x88", 1)); // :status 200, END_STREAM

    const auto url = detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());
    const std::string body(200000, 'u');
    ClientConfig config;
    const auto counters = std::make_pair(stream.read_calls, stream.bytes_before_first_read);
    auto result = run_result(detail::h2_exchange(stream, Method::Post, *url, Headers{}, body, config));
    auto [ec, response] = std::move(result);
    CHECK(ec == Error{});
    CHECK(response.status == 200);
    // Default connection window is 65535: the client must block and read the
    // window update before pushing the whole 200000-byte body.
    CHECK(*counters.first >= 1);
    CHECK(*counters.second <= 65535 + 1024);
}

TEST_CASE("h2: an early response returns unread connection credit", "[review][h2][server]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "POST");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/early");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in += h2_frame(1, 0x4, 1, block); // no END_STREAM
    stream.in += h2_frame(0, 0x0, 1, std::string(1000, 'd'));
    for (int i = 0; i < 512; ++i) {
        stream.in += h2_frame(6, 0, 0, std::string(8, 'p'));
    }

    Router router;
    bool ran = false;
    router.post("/early", [&ran](Request &, Response &res) -> capy::task<void> {
        ran = true;
        res.status(401); // answer without reading the body
        co_await res.send("no");
    });
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    // Deliver SETTINGS + HEADERS + DATA in one read so the body is queued before
    // the dispatch pump can run the handler; the PINGs remain for later reads so
    // the pump gets a turn before EOF teardown.
    stream.max_read = 1200;
    const auto out = stream.out;
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();

    bool credited = false;
    std::size_t offset = 0;
    while (offset + 9 <= out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out->data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        if (p[3] == 8 && length == 4 && p[5] == 0 && p[6] == 0 && p[7] == 0 && p[8] == 0) {
            const auto increment = h2::read_u32(std::string_view{out->data() + offset + 9, 4}, 0);
            credited = credited || increment == 1000;
        }
        offset += 9 + length;
    }
    CHECK(ran);
    CHECK(credited);
}

TEST_CASE("app state: frozen registry ignores late writes", "[review][state]") {
    AppStateRegistry registry;
    auto first = std::make_shared<int>(1);
    registry.set(first);
    registry.freeze();

    auto second = std::make_shared<int>(2);
    registry.set(second);
    CHECK(registry.get<int>() == first);
}
