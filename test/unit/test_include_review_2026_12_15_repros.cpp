// Reproduction tests for the high-priority findings of the 2026-12-15 fresh
// review of include/. Each case encodes the expected behavior and must fail
// before the corresponding fix.

#ifndef _WIN32
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/auth/jwks_fetch.h>
#include <simple_http/client/client.h>
#include <simple_http/client/stream.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/router.h>
#include <simple_http/server/server.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace std::chrono_literals;
using namespace simple_http::review_test;

namespace {

struct TempRoot {
    std::filesystem::path path;

    TempRoot() {
        static unsigned counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("simple_http_include_review_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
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

bool h2_has_rst_stream(std::string_view out, std::uint32_t stream_id, std::uint32_t error_code) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (p[3] == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && length >= 4) {
            const auto *payload = p + h2::kH2FrameHeaderSize;
            const std::uint32_t id = (static_cast<std::uint32_t>(p[5] & 0x7f) << 24) |
                                     (static_cast<std::uint32_t>(p[6]) << 16) |
                                     (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
            const std::uint32_t code =
                (static_cast<std::uint32_t>(payload[0]) << 24) | (static_cast<std::uint32_t>(payload[1]) << 16) |
                (static_cast<std::uint32_t>(payload[2]) << 8) | static_cast<std::uint32_t>(payload[3]);
            if (id == stream_id && code == error_code) {
                return true;
            }
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return false;
}

bool run_with_watchdog(corosio::io_context &context, std::chrono::milliseconds limit,
                       std::function<capy::task<>()> body) {
    bool finished = false;
    std::stop_source stop;
    auto runner = [&]() -> capy::task<> {
        co_await body();
        finished = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(limit);
        if (!finished) {
            stop.request_stop();
            co_await corosio::delay(std::chrono::milliseconds{20});
            context.stop();
        }
    };
    capy::run_async(context.get_executor(), stop.get_token())(runner());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return finished;
}

} // namespace

TEST_CASE("review 2026-12-15: static_files inherits group prefix and middleware", "[review][router][static]") {
    TempRoot root;
    root.write("secret.txt", "SECRET");

    Router router;
    std::size_t middleware_runs = 0;
    Middleware auth = [&](Request &, Response &, Next next) -> capy::task<void> {
        ++middleware_runs;
        co_await next();
    };
    router.group("/admin", {auth}, [&](Router &admin) { admin.static_files("/", root.path); });

    // The mount is scoped under /admin: the ungrouped path must not serve it.
    const auto ungrouped = dispatch(router, make_request("/secret.txt", Method::Get));
    CHECK(ungrouped->body != "SECRET");
    CHECK(ungrouped->status != status::ok);

    // The grouped path serves the file and runs the inherited middleware.
    const auto grouped = dispatch(router, make_request("/admin/secret.txt", Method::Get));
    CHECK(grouped->body == "SECRET");
    CHECK(middleware_runs == 1);
}

TEST_CASE("review 2026-12-15: encoded path cannot bypass a protected route via static", "[review][router][static]") {
    TempRoot root;
    root.write("secret.txt", "FILE-SECRET");

    Router router;
    bool auth_ran = false;
    Middleware auth = [&](Request &, Response &, Next next) -> capy::task<void> {
        auth_ran = true;
        co_await next();
    };
    router.route(Method::Get, "/secret.txt", {auth}, [](Request &, Response &res) -> capy::task<void> {
        res.status(status::ok);
        co_await res.send("ROUTE-SECRET");
    });
    router.static_files("/", root.path);

    // Go's ServeMux unescapes segments for matching: /%73ecret.txt reaches the
    // protected /secret.txt route instead of the static file.
    const auto encoded = dispatch(router, make_request("/%73ecret.txt", Method::Get));
    CHECK(auth_ran);
    CHECK(encoded->body == "ROUTE-SECRET");
    CHECK(encoded->body != "FILE-SECRET");
}

TEST_CASE("review 2026-12-15: open_stream keeps a caller max_body_bytes with auto decompression",
          "[review][client][stream]") {
    const std::string compressed = compress_all("gzip", std::string(256, 'a'), CompressionConfig{});
    REQUIRE_FALSE(compressed.empty());

    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::uint16_t port = acceptor.local_endpoint().port();

    auto serve = [&]() -> capy::task<> {
        auto [accept_ec, peer] = co_await acceptor.accept();
        if (accept_ec) {
            co_return;
        }
        std::array<char, 4096> buffer{};
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
            if (ec || n == 0) {
                co_return;
            }
            request.append(buffer.data(), n);
        }
        std::string response = "HTTP/1.1 200 OK\r\ncontent-type: text/plain\r\ncontent-encoding: gzip\r\n"
                               "content-length: " +
                               std::to_string(compressed.size()) + "\r\nconnection: close\r\n\r\n" + compressed;
        (void)co_await capy::write(peer, capy::const_buffer(response.data(), response.size()));
        co_return;
    };

    ClientConfig config;
    config.max_body_bytes = 64 * 1024 * 1024;
    Client client{context, config};

    Error open_ec{};
    Error read_ec{};
    std::string body;
    auto probe = [&]() -> capy::task<> {
        StreamOptions options;
        options.max_body_bytes = 8;
        auto [ec, stream] = co_await client.open_stream("http://127.0.0.1:" + std::to_string(port) + "/data", options);
        open_ec = ec;
        if (!ec && stream) {
            auto [rec, data] = co_await stream->read_all();
            read_ec = rec;
            body = std::move(data);
        }
        context.stop();
        co_return;
    };

    auto serve_task = serve();
    auto probe_task = probe();
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(probe_task));
    context.run();

    CHECK(open_ec == Error{});
    CHECK(read_ec == std::errc::message_size);
    CHECK(body.empty());
}

TEST_CASE("review 2026-12-15: jwks fetch refuses an https to http redirect", "[review][jwks]") {
    ServerConfig target_cfg;
    target_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    Server target_server{target_cfg};
    const std::string attacker_jwks = R"({"keys":[{"kty":"oct","kid":"evil","alg":"HS256","k":"ZXZpbA"}]})";
    target_server.router().get("/jwks", [attacker_jwks](Request &, Response &res) -> capy::task<void> {
        res.status(status::ok).content_type("application/json");
        co_await res.send(attacker_jwks);
    });
    REQUIRE(target_server.start() == Error{});

    ServerConfig redirect_cfg;
    redirect_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    redirect_cfg.tls = std::move(tls);
    Server redirect_server{redirect_cfg};
    const std::string location = "http://127.0.0.1:" + std::to_string(target_server.port()) + "/jwks";
    redirect_server.router().get("/jwks", [location](Request &, Response &res) -> capy::task<void> {
        res.status(status::found).header("location", location);
        co_await res.send("");
    });
    REQUIRE(redirect_server.start() == Error{});

    corosio::io_context ioc{1};
    ClientConfig client_cfg;
    client_cfg.verify_peer = false;
    Client client{ioc, std::move(client_cfg)};

    Error fetch_ec{};
    std::string body;
    auto probe = [&]() -> capy::task<> {
        auto [ec, fetched] = co_await async_fetch_jwks_json(
            client, "https://127.0.0.1:" + std::to_string(redirect_server.port()) + "/jwks", 64 * 1024);
        fetch_ec = ec;
        body = std::move(fetched);
        ioc.stop();
        co_return;
    };
    capy::run_async(ioc.get_executor())(probe());
    ioc.run();
    (void)client.shutdown();
    redirect_server.stop();
    target_server.stop();

    CHECK(fetch_ec != Error{});
    CHECK(body != attacker_jwks);
    CHECK(body.empty());
}

TEST_CASE("review 2026-12-15: h2 request authority with userinfo is a stream error", "[review][h2]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "https");
    h2::hpack_append_literal(block, ":path", "/");
    h2::hpack_append_literal(block, ":authority", "trusted.com@evil.com");

    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);
    const auto out = stream.out;

    std::atomic<bool> handler_ran{false};
    Router router;
    router.get("/", [&handler_ran](Request &, Response &res) -> capy::task<void> {
        handler_ran.store(true);
        res.status(status::ok);
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.first_settings_timeout = 5000ms;

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    // A malformed request is a stream error: the connection stays open, so the
    // watchdog stops the parked session after the reset has been written.
    (void)run_with_watchdog(context, 200ms, session);

    CHECK_FALSE(handler_ran.load());
    CHECK(h2_has_rst_stream(*out, 1, h2::H2_PROTOCOL_ERROR));
}
