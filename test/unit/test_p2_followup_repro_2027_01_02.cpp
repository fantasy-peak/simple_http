// Reproduction tests for the remaining P2 findings. Each case asserts the
// expected (correct) behaviour so it fails before the fix and passes after.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#if !defined(_WIN32)
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#endif

#include <simple_http.h>
#include <simple_http/auth/detail/remote_jwks.h>
#include <simple_http/client/detail/h2_protocol.h>
#include <simple_http/client/detail/h2_session.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/middleware/body_limit.h>
#include <simple_http/middleware/compression.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/middleware/request_decompression.h>
#include <simple_http/quic/connection.h>
#if !defined(_WIN32)
#include <simple_http/server/unix_listener.h>
#endif

#include "coro_test_support.h"
#include "review_test_support.h"

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

// Reflected by glaze: the type needs external linkage.
namespace openapi_types {

struct OpenApiReq {
    int a{};
};

} // namespace openapi_types

namespace {

class OneShotSink final : public http::ResponseSink {
  public:
    int finish_calls = 0;

    capy::task<http::Error> send_head(int, http::Headers, std::optional<std::size_t>, bool) override {
        co_return http::Error{};
    }
    capy::task<http::Error> write_body(std::string_view) override { co_return http::Error{}; }
    capy::task<http::Error> finish_body(std::string_view, http::Headers) override {
        ++finish_calls;
        co_return make_error_code(std::errc::operation_not_supported);
    }
    [[nodiscard]] bool finish_body_needed() const noexcept override { return false; }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
};

struct StaleTransport final : http::proxy::ProxyTransport {
    int opens = 0;
    capy::task<http::Result<std::unique_ptr<http::ClientStream>>> open_stream(std::string,
                                                                              http::StreamOptions) override {
        ++opens;
        co_return http::Result<std::unique_ptr<http::ClientStream>>{make_error_code(std::errc::connection_reset),
                                                                    nullptr};
    }
};

http::CompressionConfig compression_policy() {
    http::CompressionConfig cfg;
    cfg.enabled = true;
    return cfg;
}

} // namespace

TEST_CASE("followup p2: ForwardingSink forwards finish_body_needed", "[p2][followup]") {
    OneShotSink inner;
    http::ForwardingSink forward{inner};
    http::Response res{forward, false};
    http::Error ec{};
    http::coro_test::run_task([&]() -> http::Task { ec = co_await res.send("hello"); }());
    CHECK_FALSE(ec);
    CHECK(inner.finish_calls == 0);
}

TEST_CASE("followup p2: uri-template accepts non-ASCII literals", "[p2][followup]") {
    using enum glz::detail::defined_formats;
    CHECK(http::detail::validate_format_value(uri_template, "/caf\xC3\xA9/{id}"));
    CHECK_FALSE(http::detail::validate_format_value(uri_template, "/x/{id\xC3\xA9}"));
}

TEST_CASE("followup p2: app_state ignores mutation after freeze", "[p2][followup]") {
    http::Router frozen_state;
    frozen_state.freeze_state();
    CHECK_NOTHROW(frozen_state.state(std::make_shared<int>(1)));
    CHECK(frozen_state.state_ptr()->get<int>() == nullptr);

    http::Router frozen_router;
    frozen_router.state(std::make_shared<int>(2));
    REQUIRE(frozen_router.state_ptr()->get<int>() != nullptr);
    CHECK(*frozen_router.state_ptr()->get<int>() == 2);
    frozen_router.freeze();
    CHECK_NOTHROW(frozen_router.state(std::make_shared<int>(3)));
    CHECK(*frozen_router.state_ptr()->get<int>() == 2);
}

TEST_CASE("followup p2: h1 rejects unsupported Expect with 417", "[p2][followup]") {
    using namespace http::review_test;
    ScriptedStream stream;
    stream.in = "POST /c HTTP/1.1\r\nHost: x\r\nExpect: foo\r\nContent-Length: 5\r\n\r\n";
    const auto out = stream.out;
    http::Router router;
    bool entered = false;
    router.post("/c", [&entered](http::Request &, http::Response &res) -> http::Task {
        entered = true;
        res.status(200);
        co_await res.send("ok");
    });
    corosio::io_context context{1};
    auto task = [&]() -> http::Task {
        co_await http::h1::session(std::move(stream), router, http::H1Limits{}, "peer", {}, false, std::nullopt,
                                   &context);
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(300ms);
        context.stop();
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK_FALSE(entered);
    CHECK(out->find("417") != std::string::npos);
}

TEST_CASE("followup p2: request_decompression clears the wire read callback before replay", "[p2][followup]") {
    using namespace http::coro_test;
    const std::string text(1024, 'a');
    const std::string wire = http::compress_all("gzip", text, http::CompressionConfig{});
    auto req = make_request("/x", http::Method::Post, {{"content-encoding", "gzip"}}, body_from(wire));
    std::size_t callback_bytes = 0;
    req->body().set_read_callback([&callback_bytes](http::Error ec, std::size_t n) {
        if (!ec) {
            callback_bytes += n;
        }
    });
    std::string seen;
    auto sink = run_middleware(http::middleware::request_decompression(), req,
                               [&seen](http::Request &request, http::Response &res) -> http::Task {
                                   auto [ec, data] = co_await request.body().read_all();
                                   if (!ec) {
                                       seen = std::move(data);
                                   }
                                   co_await res.send("ok");
                               });
    CHECK(sink->last_status == 200);
    CHECK(seen == text);
    CHECK(callback_bytes == wire.size());
}

TEST_CASE("followup p2: request_decompression respects the route body_limit cap", "[p2][followup]") {
    using namespace http::coro_test;
    const std::string text(4096, 'x');
    const std::string wire = http::compress_all("gzip", text, http::CompressionConfig{});
    http::Router router;
    bool ran = false;
    router.route(
        {http::Method::Post}, "/x",
        std::vector<http::Middleware>{http::middleware::body_limit(64), http::middleware::request_decompression()},
        [&ran](http::Request &, http::Response &res) -> http::Task {
            ran = true;
            co_await res.send("ok");
        });
    auto req = make_request("/x", http::Method::Post, {{"content-encoding", "gzip"}}, body_from(wire));
    auto sink = dispatch(router, req);
    CHECK_FALSE(ran);
    CHECK(sink->last_status == http::status::payload_too_large);
}

TEST_CASE("followup p2: compression adds Vary when Accept-Encoding is absent", "[p2][followup]") {
    using namespace http::coro_test;
    http::Router router;
    router.use(http::middleware::compression(compression_policy()));
    router.get("/t", [](http::Request &, http::Response &res) -> http::Task {
        res.status(http::status::ok).content_type("text/plain");
        co_await res.send(std::string(2048, 'a'));
    });
    auto sink = dispatch(router, make_request("/t"));
    CHECK(http::value_has_token(sink->header(http::field::vary), "accept-encoding"));
}

TEST_CASE("followup p2: HEAD send_head_only matches GET's compressed representation", "[p2][followup]") {
    using namespace http::coro_test;
    http::Router router;
    router.use(http::middleware::compression(compression_policy()));
    router.route({http::Method::Get, http::Method::Head}, "/t",
                 [](http::Request &req, http::Response &res) -> http::Task {
                     res.status(http::status::ok).content_type("text/plain");
                     if (req.method() == http::Method::Head) {
                         co_await res.send_head_only(5000);
                     } else {
                         co_await res.send(std::string(5000, 'a'));
                     }
                 });
    auto get_sink = dispatch(router, make_request("/t", http::Method::Get, {{"accept-encoding", "gzip"}}));
    auto head_sink = dispatch(router, make_request("/t", http::Method::Head, {{"accept-encoding", "gzip"}}), true);
    CHECK(get_sink->header(http::field::content_encoding) == "gzip");
    CHECK(head_sink->header(http::field::content_encoding) == "gzip");
    CHECK(head_sink->header(http::field::content_length) != "5000");
}

TEST_CASE("followup p2: max_buffer_bytes=0 bounds HEAD representation buffering", "[p2][followup]") {
    auto cfg = compression_policy();
    cfg.max_buffer_bytes = 0;
    http::coro_test::CaptureSink inner;
    http::CompressingSink sink(inner, cfg, "gzip");
    const auto limit = sink.head_representation_body_limit();
    REQUIRE(limit.has_value());
    CHECK(*limit <= 1024u * 1024u);
}

TEST_CASE("followup p2: proxy stale retry is skipped for non-idempotent requests", "[p2][followup]") {
    StaleTransport transport;
    http::proxy::RetryPolicy policy;
    policy.max_attempts_on_stale_connection = 1;
    http::StreamOptions options;
    options.method = http::Method::Post;
    http::Error ec{};
    int opens = 0;
    http::coro_test::run_task([&]() -> http::Task {
        auto [result_ec, stream] =
            co_await http::detail::proxy_open_stream(transport, "http://upstream/", options, policy, false);
        (void)stream;
        ec = result_ec;
        opens = transport.opens;
    }());
    CHECK(ec == std::errc::connection_reset);
    CHECK(opens == 1);

    StaleTransport idempotent_transport;
    http::coro_test::run_task([&]() -> http::Task {
        auto [result_ec, stream] =
            co_await http::detail::proxy_open_stream(idempotent_transport, "http://upstream/", options, policy, true);
        (void)stream;
        (void)result_ec;
    }());
    CHECK(idempotent_transport.opens == 2);
}

TEST_CASE("followup p2: remote JWKS force refresh waits for the in-flight refresh", "[p2][followup]") {
    using namespace http::coro_test;
    const std::string jwks_a = R"({"keys":[{"kty":"oct","kid":"A","alg":"HS256","k":"c2VjcmV0"}]})";
    const std::string jwks_ab =
        R"({"keys":[{"kty":"oct","kid":"A","alg":"HS256","k":"c2VjcmV0"},{"kty":"oct","kid":"B","alg":"HS256","k":"c2VjcmV0"}]})";
    auto calls = std::make_shared<int>(0);
    auto slow_started = std::make_shared<bool>(false);
    auto release_slow = std::make_shared<bool>(false);
    corosio::io_context context{1};
    http::jwt_detail::RemoteJwks remote(
        "https://idp.example/jwks", 64 * 1024, std::chrono::seconds{300}, std::chrono::seconds{0},
        [calls, slow_started, release_slow, jwks_a, jwks_ab](corosio::io_context &, std::string_view,
                                                             std::size_t) -> capy::task<http::Result<std::string>> {
            if ((*calls)++ == 0) {
                co_return http::Result<std::string>{http::Error{}, jwks_a};
            }
            *slow_started = true;
            while (!*release_slow) {
                co_await corosio::delay(1ms);
            }
            co_return http::Result<std::string>{http::Error{}, jwks_ab};
        });
    const std::int64_t now = 1'700'000'000;
    http::Error ec1{}, ec2{};
    std::shared_ptr<const http::Jwks> snap1, snap2;
    bool done1 = false, done2 = false;
    corosio::io_context ctx{1};
    auto run = [&]() -> http::Task {
        auto [warm_ec, warm] = co_await remote.ensure(ctx, now, false);
        if (warm_ec || !warm) {
            ctx.stop();
            co_return;
        }
        auto t1 = [&]() -> http::Task {
            auto [ec, snap] = co_await remote.ensure(ctx, now + 1, true);
            ec1 = ec;
            snap1 = snap;
            done1 = true;
        };
        auto t2 = [&]() -> http::Task {
            auto [ec, snap] = co_await remote.ensure(ctx, now + 1, true);
            ec2 = ec;
            snap2 = snap;
            done2 = true;
        };
        capy::run_async(ctx.get_executor())(t1());
        for (int i = 0; i < 500 && !*slow_started; ++i) {
            co_await corosio::delay(1ms);
        }
        capy::run_async(ctx.get_executor())(t2());
        co_await corosio::delay(20ms);
        *release_slow = true;
        for (int i = 0; i < 500 && !(done1 && done2); ++i) {
            co_await corosio::delay(1ms);
        }
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(run());
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(watchdog());
    ctx.run();
    CHECK_FALSE(ec1);
    CHECK_FALSE(ec2);
    REQUIRE(snap1 != nullptr);
    REQUIRE(snap2 != nullptr);
    CHECK(snap2->find("B", "HS256") != nullptr);
}

TEST_CASE("followup p2: async_read_body classifies unknown JSON fields as 400", "[p2][followup]") {
    using namespace http::coro_test;
    auto req = make_request("/x", http::Method::Post, {{"content-type", "application/json"}},
                            body_from(R"({"a":1,"extra":2})"));
    http::openapi::BodyReadError err{};
    auto result = http::review_test::run_result(http::openapi::async_read_body<openapi_types::OpenApiReq>(*req, err));
    CHECK_FALSE(result.has_value());
    CHECK(err.status == 400);
}

TEST_CASE("followup p2: csrf exempt paths honor strip_prefix rewrites", "[p2][followup][csrf]") {
    using namespace http::coro_test;
    http::Router router;
    router.use(http::middleware::strip_prefix("/api"));
    router.use(http::middleware::csrf(http::CsrfConfig{.secure = false, .exempt_paths = {"/webhooks/"}}));
    bool hit = false;
    router.post("/webhooks/{id}", [&hit](http::Request &, http::Response &res) -> http::Task {
        hit = true;
        res.status(http::status::no_content);
        co_await res.send("");
    });
    auto sink = dispatch(router, make_request("/api/webhooks/42", http::Method::Post,
                                              {{"host", "app.example"}, {"origin", "https://evil.example"}}));
    CHECK(sink->last_status == http::status::no_content);
    CHECK(hit);
}

TEST_CASE("followup p2: one-shot h2 aborts upload on early non-2xx response", "[p2][followup]") {
    using namespace http::review_test;
    const std::string body(200000, 'x');
    std::string input = h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Settings), 0, 0, {});
    auto append_credit = [&](std::uint32_t id, std::uint32_t inc) {
        std::string payload;
        http::h2::append_u32(payload, inc);
        input += h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::WindowUpdate), 0, id, payload);
    };
    append_credit(0, 16384);
    append_credit(1, 16384);
    std::string headers;
    http::h2::hpack_append_literal(headers, ":status", "413");
    input +=
        h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Headers), http::h2::H2_FLAG_END_HEADERS, 1, headers);
    for (int i = 0; i < 24; ++i) {
        append_credit(0, 16384);
        append_credit(1, 16384);
    }
    input += h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Data), http::h2::H2_FLAG_END_STREAM, 1, {});

    ScriptedStream stream;
    stream.in = std::move(input);
    const auto url = http::detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());
    http::ClientConfig config;
    config.keep_alive = false;
    config.request_timeout = 3000ms;
    auto result = http::review_test::run_result(
        http::detail::h2_exchange(stream, http::Method::Post, *url, http::Headers{}, std::string(body), config));
    auto [ec, response] = std::move(result);
    std::size_t data_sent = 0;
    std::size_t offset = http::h2::kH2ClientPreface.size();
    while (offset + 9 <= stream.out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(stream.out->data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + 9 + length > stream.out->size()) {
            break;
        }
        if (p[3] == static_cast<std::uint8_t>(http::h2::H2FrameType::Data)) {
            data_sent += length;
        }
        offset += 9 + length;
    }
    CHECK_FALSE(ec);
    CHECK(response.status == 413);
    CHECK(data_sent < body.size());
}

TEST_CASE("followup p2: one-shot h2 does not answer a peer RST_STREAM with another RST_STREAM", "[p2][followup][h2]") {
    using namespace http::review_test;
    const std::string body(200000, 'x');
    std::string input = h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Settings), 0, 0, {});
    std::string headers;
    http::h2::hpack_append_literal(headers, ":status", "413");
    input +=
        h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Headers), http::h2::H2_FLAG_END_HEADERS, 1, headers);
    std::string rst;
    http::h2::append_u32(rst, http::h2::H2_NO_ERROR);
    input += h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::RstStream), 0, 1, rst);

    ScriptedStream stream;
    stream.in = std::move(input);
    const auto url = http::detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());
    http::ClientConfig config;
    config.keep_alive = false;
    config.request_timeout = 3000ms;
    auto result = http::review_test::run_result(
        http::detail::h2_exchange(stream, http::Method::Post, *url, http::Headers{}, std::string(body), config));
    (void)result;

    int client_rsts = 0;
    std::size_t offset = http::h2::kH2ClientPreface.size();
    while (offset + 9 <= stream.out->size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(stream.out->data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + 9 + length > stream.out->size()) {
            break;
        }
        const std::uint32_t sid = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                  (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
        if (p[3] == static_cast<std::uint8_t>(http::h2::H2FrameType::RstStream) && sid == 1) {
            ++client_rsts;
        }
        offset += 9 + length;
    }
    CHECK(client_rsts == 0);
}

TEST_CASE("followup p2: h2 streamed read_head keeps headers when body framing fails", "[p2][followup]") {
    using namespace http::review_test;
    std::string frames = h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Settings), 0, 0, {});
    std::string block;
    http::h2::hpack_append_literal(block, ":status", "200");
    http::h2::hpack_append_literal(block, "content-length", "10");
    frames +=
        h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Headers), http::h2::H2_FLAG_END_HEADERS, 1, block);
    frames +=
        h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Data), http::h2::H2_FLAG_END_STREAM, 1, "hello");
    const auto url = http::detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    corosio::io_context context{1};
    http::Error head_ec = make_error_code(std::errc::operation_not_permitted);
    http::Error body_ec{};
    int status = 0;
    auto task = [&]() -> http::Task {
        ScriptedStream scripted;
        scripted.in = std::move(frames);
        auto transport = std::make_shared<http::detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(scripted)), *url, http::StreamOptions{}, http::ClientConfig{},
            /*end_stream=*/false);
        if (const auto start_ec = co_await transport->start(context)) {
            head_ec = start_ec;
            co_return;
        }
        // Let the pump consume every preloaded frame before read_head.
        co_await corosio::delay(20ms);
        head_ec = co_await transport->read_head();
        if (!head_ec) {
            status = transport->head().status;
        }
        auto [ec, chunk] = co_await transport->read_body();
        (void)chunk;
        body_ec = ec;
    };
    auto run = task();
    capy::run_async(context.get_executor())(std::move(run));
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(500ms);
        context.stop();
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK_FALSE(head_ec);
    CHECK(status == 200);
    CHECK(body_ec == std::errc::connection_reset);
}

TEST_CASE("followup p2: one-shot h2 rejects frames on a non-stream-1 idle stream", "[p2][followup]") {
    using namespace http::review_test;
    std::string block3;
    http::h2::hpack_append_literal(block3, ":status", "200");
    std::string input = h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Settings), 0, 0, {});
    input +=
        h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Headers), http::h2::H2_FLAG_END_HEADERS, 3, block3);
    input += h2_frame(static_cast<std::uint8_t>(http::h2::H2FrameType::Headers),
                      http::h2::H2_FLAG_END_HEADERS | http::h2::H2_FLAG_END_STREAM, 1, std::string_view("\x88", 1));
    ScriptedStream stream;
    stream.in = std::move(input);
    const auto url = http::detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    auto result = http::review_test::run_result(
        http::detail::h2_exchange(stream, http::Method::Get, *url, http::Headers{}, "", http::ClientConfig{}));
    auto [ec, response] = std::move(result);
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

#if defined(SIMPLE_HTTP_ENABLE_HTTP3) && defined(__linux__)
namespace {

http::ServerConfig followup_h3_server_config() {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.worker_threads = 1;
    config.shutdown_grace = 100ms;
    config.quic.enable = true;
    config.quic.port = 0;
    config.quic.tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    config.quic.tls.private_key_file = "test/tls_certificates/server_key.pem";
    return config;
}

http::ClientConfig followup_h3_client_config() {
    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http3;
    config.verify_peer = false;
    config.request_timeout = 1200ms;
    config.response_header_timeout = 800ms;
    return config;
}

} // namespace

TEST_CASE("followup p2: quic connection_id_length=0 still routes the server", "[p2][followup][h3]") {
    http::ServerConfig config = followup_h3_server_config();
    config.quic.endpoint.connection.connection_id_length = 0;
    http::Server server{config};
    server.router().get("/hello", [](http::Request &, http::Response &res) -> http::Task {
        res.status(200).content_type("text/plain");
        co_await res.send("hello");
    });
    REQUIRE(server.start() == http::Error{});
    const std::uint16_t port = server.quic_port();
    REQUIRE(port != 0);

    corosio::io_context ioc{1};
    http::Client client{ioc, followup_h3_client_config()};
    http::Error result = make_error_code(std::errc::operation_not_permitted);
    int status = 0;
    std::string body;
    auto task = [&]() -> http::Task {
        auto [ec, response] = co_await client.get("https://127.0.0.1:" + std::to_string(port) + "/hello").send();
        result = ec;
        status = response.status;
        body = response.body;
        client.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        client.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    server.stop();
    CHECK_FALSE(result);
    CHECK(status == 200);
    CHECK(body == "hello");
}

TEST_CASE("followup p2: h3 engine rejects CONNECT without emitting malformed headers", "[p2][followup][h3]") {
    http::ServerConfig config = followup_h3_server_config();
    http::Server server{config};
    REQUIRE(server.start() == http::Error{});
    const std::uint16_t port = server.quic_port();
    REQUIRE(port != 0);

    corosio::io_context ioc{1};
    http::h3::H3Request request;
    request.method = http::Method::Connect;
    request.path_query = "/";
    request.authority = "127.0.0.1:" + std::to_string(port);
    http::h3::H3ClientConfig client_config;
    client_config.verify_peer = false;
    client_config.timeout = 1200ms;
    client_config.connect_timeout = 800ms;
    client_config.tls_handshake_timeout = 800ms;
    http::Error result{};
    auto task = [&]() -> http::Task {
        auto [ec, response] =
            co_await http::h3::exchange(ioc, "127.0.0.1", port, std::move(request), std::move(client_config));
        (void)response;
        result = ec;
        ioc.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    server.stop();
    CHECK(result == make_error_code(std::errc::operation_not_supported));
}

TEST_CASE("followup p2: h3 engine forbids 0-RTT for non-GET/HEAD methods", "[p2][followup][h3]") {
    http::ServerConfig config = followup_h3_server_config();
    config.quic.endpoint.connection.enable_zero_rtt = true;
    http::Server server{config};
    std::atomic<bool> post_early{false};
    server.router().get("/warm", [](http::Request &, http::Response &res) -> http::Task {
        (void)co_await corosio::delay(50ms);
        res.status(200).content_type("text/plain");
        co_await res.send("warm");
    });
    server.router().post("/post", [&post_early](http::Request &req, http::Response &res) -> http::Task {
        post_early.store(req.used_zero_rtt());
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });
    REQUIRE(server.start() == http::Error{});
    const std::uint16_t port = server.quic_port();
    REQUIRE(port != 0);

    auto cache = std::make_shared<http::h3::SessionCache>();
    const std::string session_key = "https://127.0.0.1:" + std::to_string(port);
    auto make_config = [&](bool allow_zero_rtt) {
        http::h3::H3ClientConfig cfg;
        cfg.verify_peer = false;
        cfg.timeout = 1500ms;
        cfg.connect_timeout = 1000ms;
        cfg.tls_handshake_timeout = 1000ms;
        cfg.session_cache = cache;
        cfg.session_key = session_key;
        cfg.allow_zero_rtt = allow_zero_rtt;
        return cfg;
    };
    corosio::io_context ioc{1};
    bool warm_ok = false;
    bool had_ticket = false;
    bool post_ok = false;
    int post_status = 0;
    auto task = [&]() -> http::Task {
        http::h3::H3Request warm;
        warm.method = http::Method::Get;
        warm.path_query = "/warm";
        warm.authority = "127.0.0.1:" + std::to_string(port);
        for (int i = 0; i < 3 && cache->size() == 0; ++i) {
            auto [ec, response] = co_await http::h3::exchange(ioc, "127.0.0.1", port, warm, make_config(false));
            warm_ok = !ec && response.status == 200;
        }
        had_ticket = cache->size() > 0;
        http::h3::H3Request post;
        post.method = http::Method::Post;
        post.path_query = "/post";
        post.authority = "127.0.0.1:" + std::to_string(port);
        post.body = "x";
        auto [ec, response] = co_await http::h3::exchange(ioc, "127.0.0.1", port, std::move(post), make_config(true));
        post_status = response.status;
        post_ok = !ec && response.status == 200 && response.body == "ok";
        ioc.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(4s);
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    server.stop();
    REQUIRE(warm_ok);
    REQUIRE(had_ticket); // the POST actually had a ticket to go early
    CHECK(post_ok);
    CHECK(post_status == 200);
    CHECK_FALSE(post_early.load());
}

#endif

#if !defined(_WIN32)
TEST_CASE("followup p2: unix listener honors draining during graceful shutdown", "[p2][followup][unix]") {
    const auto sock_path =
        (std::filesystem::temp_directory_path() /
         ("simple_http_p2_unix_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
            .string();
    http::ServerConfig config;
    config.worker_threads = 1;
    http::UnixListenerConfig listener;
    listener.name = "unix";
    listener.path = sock_path;
    listener.unlink_existing = true;
    http::Server server{config};
    server.listen(listener);
    std::atomic<bool> b_entered{false};
    std::atomic<bool> hold_entered{false};
    std::atomic<bool> release_hold{false};
    server.router().get("/a", [](http::Request &, http::Response &res) -> http::Task {
        res.status(200).content_type("text/plain");
        co_await res.send("a");
    });
    server.router().get("/hold", [&](http::Request &, http::Response &res) -> http::Task {
        hold_entered.store(true);
        while (!release_hold.load()) {
            (void)co_await corosio::delay(1ms);
        }
        res.status(200).content_type("text/plain");
        co_await res.send("hold");
    });
    server.router().get("/b", [&b_entered](http::Request &, http::Response &res) -> http::Task {
        b_entered.store(true);
        res.status(200).content_type("text/plain");
        co_await res.send("b");
    });
    REQUIRE(server.start() == http::Error{});

    corosio::io_context ioc{1};
    http::ClientConfig client_config;
    client_config.dial_context =
        [&ioc, sock_path](std::string_view, std::string_view) -> capy::task<http::Result<http::ClientByteStream>> {
        auto [ep_ec, endpoint] = corosio::make_local_endpoint(sock_path);
        if (ep_ec) {
            co_return http::Result<http::ClientByteStream>{ep_ec, nullptr};
        }
        corosio::local_stream_socket socket(ioc);
        auto [connect_ec] = co_await socket.connect(endpoint);
        if (connect_ec) {
            co_return http::Result<http::ClientByteStream>{connect_ec, http::ClientByteStream{}};
        }
        co_return http::Result<http::ClientByteStream>{http::Error{}, http::ClientByteStream{std::move(socket)}};
    };
    client_config.request_timeout = 600ms;
    client_config.connect_timeout = 200ms;
    http::Client client_keep{ioc, client_config};
    http::Client client_hold{ioc, client_config};
    http::Error shutdown_ec{};
    std::thread stopper;
    bool first_ok = false;
    auto task = [&]() -> http::Task {
        auto [first_ec, first] = co_await client_keep.get("http://localhost/a").send();
        first_ok = !first_ec && first.status == 200 && first.body == "a";
        auto hold_task = [&]() -> http::Task {
            auto [ec, response] = co_await client_hold.get("http://localhost/hold").send();
            (void)ec;
            (void)response;
        };
        capy::run_async(ioc.get_executor())(hold_task());
        for (int i = 0; i < 500 && !hold_entered.load(); ++i) {
            (void)co_await corosio::delay(1ms);
        }
        if (!hold_entered.load()) {
            first_ok = false;
        }
        stopper = std::thread([&] { shutdown_ec = server.shutdown(500ms); });
        (void)co_await corosio::delay(50ms);
        auto [second_ec, second] = co_await client_keep.get("http://localhost/b").send();
        (void)second_ec;
        (void)second;
        release_hold.store(true);
        if (stopper.joinable()) {
            stopper.join();
        }
        client_keep.shutdown();
        client_hold.shutdown();
        ioc.stop();
    };
    auto watchdog = [&]() -> http::Task {
        (void)co_await corosio::delay(2s);
        release_hold.store(true);
        if (stopper.joinable()) {
            stopper.join();
        }
        client_keep.shutdown();
        client_hold.shutdown();
        ioc.stop();
    };
    capy::run_async(ioc.get_executor())(task());
    capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    release_hold.store(true);
    if (stopper.joinable()) {
        stopper.join();
    }
    server.stop();
    std::error_code ignored;
    std::filesystem::remove(sock_path, ignored);
    CHECK(first_ok);
    CHECK_FALSE(b_entered.load());
}
#endif

TEST_CASE("followup p2: quic datagram 0-RTT detection parses short and coalesced inputs", "[p2][followup][quic]") {
    std::array<std::uint8_t, 10> short_pkt{};
    short_pkt[0] = 0x40;
    CHECK_FALSE(
        http::quic::datagram_has_0rtt_packet(http::span<const std::uint8_t>(short_pkt.data(), short_pkt.size())));

    std::array<std::uint8_t, 12> rtt_pkt{};
    rtt_pkt[0] = 0xD0;
    rtt_pkt[4] = 0x01;
    rtt_pkt[7] = 0x02;
    rtt_pkt[10] = 0x40;
    CHECK(http::quic::datagram_has_0rtt_packet(http::span<const std::uint8_t>(rtt_pkt.data(), rtt_pkt.size())));

    // A coalesced datagram can hold more than eight packets. Detection must
    // keep scanning past the fixed stack-buffer limit; checking only the first
    // packet would miss a 0-RTT packet that follows a Handshake packet.
    std::array<std::uint8_t, 10> hs_pkt{};
    hs_pkt[0] = 0xE0;
    hs_pkt[4] = 0x01;
    hs_pkt[7] = 0x02;
    std::vector<std::uint8_t> many;
    for (int i = 0; i < 8; ++i) {
        many.insert(many.end(), hs_pkt.begin(), hs_pkt.end());
    }
    many.insert(many.end(), rtt_pkt.begin(), rtt_pkt.begin() + 10);
    CHECK(http::quic::datagram_has_0rtt_packet(http::span<const std::uint8_t>(many.data(), many.size())));
}
