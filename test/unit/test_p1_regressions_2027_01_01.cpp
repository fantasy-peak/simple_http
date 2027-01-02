// Regression tests for the P1 findings fixed on 2027-01-01.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http.h>

#include "coro_test_support.h"
#include "review_test_support.h"

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

// Reflected by glaze: the types need external linkage.
namespace p1_types {

struct NestedView {
    struct Inner {
        std::string_view s;
    };
    Inner inner{};
};
struct VecView {
    std::vector<std::string_view> v;
};
struct MapView {
    std::map<std::string, std::string_view> m;
};
struct NestedOwned {
    struct Inner {
        std::string s;
    };
    Inner inner{};
};
struct RecursiveNode {
    std::string name;
    std::vector<RecursiveNode> children;
};

} // namespace p1_types

namespace {

static_assert(http::detail::has_non_owning_view_fields<p1_types::NestedView>());
static_assert(http::detail::has_non_owning_view_fields<p1_types::VecView>());
static_assert(http::detail::has_non_owning_view_fields<p1_types::MapView>());
static_assert(!http::detail::has_non_owning_view_fields<p1_types::NestedOwned>());
static_assert(!http::detail::has_non_owning_view_fields<p1_types::RecursiveNode>());

static_assert(!std::is_copy_constructible_v<http::detail::GzipEncoder>);
static_assert(!std::is_copy_assignable_v<http::detail::GzipEncoder>);
static_assert(!std::is_move_constructible_v<http::detail::GzipEncoder>);
static_assert(!std::is_copy_constructible_v<http::detail::BrotliEncoderImpl>);
static_assert(!std::is_copy_constructible_v<http::detail::GzipDecoder>);
static_assert(!std::is_copy_constructible_v<http::detail::BrotliDecoderImpl>);
static_assert(!std::is_move_constructible_v<http::detail::BrotliDecoderImpl>);

capy::task<bool> write_all(corosio::tcp_socket &socket, std::string_view data) {
    while (!data.empty()) {
        auto [ec, n] = co_await socket.write_some(capy::const_buffer(data.data(), data.size()));
        if (ec || n == 0) {
            co_return false;
        }
        data.remove_prefix(n);
    }
    co_return true;
}

// Reads until CRLFCRLF (any body bytes that share the read are discarded).
capy::task<bool> read_head(corosio::tcp_socket &socket) {
    std::array<char, 8192> buffer{};
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return false;
        }
        head.append(buffer.data(), n);
    }
    co_return true;
}

capy::task<> serve_split_head(corosio::tcp_socket peer, std::string first, std::string second) {
    if (!co_await read_head(peer)) {
        co_return;
    }
    if (!co_await write_all(peer, first)) {
        co_return;
    }
    co_await corosio::delay(50ms);
    if (!co_await write_all(peer, second)) {
        co_return;
    }
    co_await corosio::delay(3s);
}

std::uint64_t connection_window_update_credit(std::string_view out) {
    std::uint64_t total = 0;
    std::size_t offset = 0;
    while (offset + 9 <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + 9 + length > out.size()) {
            break;
        }
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | p[8];
        if (p[3] == 8 && id == 0 && length >= 4) {
            const auto *q = p + 9;
            total += (static_cast<std::uint32_t>(q[0]) << 24) | (static_cast<std::uint32_t>(q[1]) << 16) |
                     (static_cast<std::uint32_t>(q[2]) << 8) | q[3];
        }
        offset += 9 + length;
    }
    return total;
}

} // namespace

TEST_CASE("p1: nested string_view fields are rejected by the params guard", "[p1][params][glaze]") {
    auto parsed = http::form_params<p1_types::NestedOwned>("inner[s]=hello");
    REQUIRE(parsed.has_value());
    CHECK(parsed->inner.s == "hello");
}

TEST_CASE("p1: csrf exempt path is not matched after a second path decode", "[p1][csrf][middleware]") {
    using namespace http::coro_test;
    http::Router router;
    router.use(http::middleware::csrf(http::CsrfConfig{.secure = false, .exempt_paths = {"/upload"}}));
    bool hit = false;
    router.post("/{tenant}/upload", [&hit](http::Request &, http::Response &res) -> http::Task {
        hit = true;
        res.status(http::status::ok);
        co_await res.send("ok");
    });
    auto sink = dispatch(router, make_request("/%252e/upload", http::Method::Post,
                                              {{"host", "app.example"}, {"origin", "https://evil.example"}}));
    CHECK(sink->last_status == http::status::forbidden);
    CHECK_FALSE(hit);

    http::Router exempt_router;
    exempt_router.use(http::middleware::csrf(http::CsrfConfig{.secure = false, .exempt_paths = {"/upload"}}));
    bool exempt_hit = false;
    exempt_router.post("/upload", [&exempt_hit](http::Request &, http::Response &res) -> http::Task {
        exempt_hit = true;
        res.status(http::status::no_content);
        co_await res.send("");
    });
    auto exempt_sink =
        dispatch(exempt_router, make_request("/upload", http::Method::Post,
                                             {{"host", "app.example"}, {"origin", "https://evil.example"}}));
    CHECK(exempt_sink->last_status == http::status::no_content);
    CHECK(exempt_hit);
}

TEST_CASE("p1: h2 detached body is closed on handler return and credited once", "[p1][h2][flow]") {
    using namespace http::review_test;
    ScriptedStream stream;
    stream.hold_reads->store(true);

    std::string block;
    http::h2::hpack_append_literal(block, ":method", "POST");
    http::h2::hpack_append_literal(block, ":scheme", "http");
    http::h2::hpack_append_literal(block, ":path", "/f");
    http::h2::hpack_append_literal(block, ":authority", "example.com");
    http::h2::hpack_append_literal(block, "content-length", "20480");

    std::string input = std::string(http::h2::kH2ClientPreface);
    input += h2_frame(4, 0, 0, {});
    input += h2_frame(1, 0x4, 1, block);
    input += h2_frame(0, 0, 1, std::string(10240, 'a'));
    input += h2_frame(0, 0x1, 1, std::string(10240, 'b'));
    stream.in = std::move(input);

    std::shared_ptr<http::Body> escaped;
    http::Router router;
    router.post("/f", [&escaped](http::Request &req, http::Response &res) -> http::Task {
        escaped = std::make_shared<http::Body>(std::move(req.body()));
        res.status(http::status::ok);
        co_await res.send("ok");
    });

    http::H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    corosio::io_context context{1};
    const auto out = stream.out;
    std::error_code body_ec;
    std::uint64_t credit = 0;
    std::stop_source stop;
    auto driver = [&]() -> http::Task {
        for (int i = 0; i < 1000 && !escaped; ++i) {
            co_await corosio::delay(1ms);
        }
        if (!escaped) {
            context.stop();
            co_return;
        }
        // Let dispatch_stream run its post-handler cleanup first.
        co_await corosio::delay(20ms);
        auto [ec, result] = co_await escaped->read();
        (void)result;
        body_ec = ec;
        co_await corosio::delay(20ms);
        credit = connection_window_update_credit(*out);
        stop.request_stop();
        co_await corosio::delay(10ms);
        context.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        stop.request_stop();
        context.stop();
    };
    auto session_task = http::h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor(), stop.get_token())(std::move(session_task));
    capy::run_async(context.get_executor())(driver());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    // The connection window is raised above the RFC default once at startup;
    // the only credit after that must be the single 20480-byte restore.
    const std::uint64_t baseline =
        static_cast<std::uint64_t>(std::max<std::int64_t>(limits.initial_connection_window, 65535) - 65535);
    CHECK(body_ec == std::errc::operation_canceled);
    CHECK(credit == baseline + 20480);
}

TEST_CASE("p1: h1 client reads an early split 413 head while uploading", "[p1][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::string url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) + "/upload";

    http::ClientConfig cfg;
    cfg.request_timeout = 400ms;
    http::Client client{ctx, cfg};
    http::Error result{};
    int status = 0;
    std::chrono::milliseconds elapsed{0};

    auto server = [&]() -> http::Task {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_split_head(std::move(peer), "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\n",
                                      "\r\n");
        }
    };
    auto run = [&]() -> http::Task {
        const auto start = std::chrono::steady_clock::now();
        auto [ec, resp] = co_await client.post(url).body(std::string(8u << 20, 'x')).send();
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        result = ec;
        status = resp.status;
        client.shutdown();
        ctx.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(server());
    capy::run_async(ctx.get_executor())(run());
    capy::run_async(ctx.get_executor())(watchdog());
    ctx.run();

    CHECK_FALSE(result);
    CHECK(status == 413);
    CHECK(elapsed < 300ms);
}

TEST_CASE("p1: h1 client handles a 103 head followed by a 413 while uploading", "[p1][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::string url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) + "/upload";

    http::ClientConfig cfg;
    cfg.request_timeout = 400ms;
    http::Client client{ctx, cfg};
    http::Error result{};
    int status = 0;
    std::chrono::milliseconds elapsed{0};

    auto server = [&]() -> http::Task {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_split_head(std::move(peer),
                                      "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n",
                                      "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\n\r\n");
        }
    };
    auto run = [&]() -> http::Task {
        const auto start = std::chrono::steady_clock::now();
        auto [ec, resp] = co_await client.post(url).body(std::string(8u << 20, 'x')).send();
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        result = ec;
        status = resp.status;
        client.shutdown();
        ctx.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(server());
    capy::run_async(ctx.get_executor())(run());
    capy::run_async(ctx.get_executor())(watchdog());
    ctx.run();

    CHECK_FALSE(result);
    CHECK(status == 413);
    CHECK(elapsed < 300ms);
}
