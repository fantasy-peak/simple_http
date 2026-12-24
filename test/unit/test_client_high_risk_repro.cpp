// Deterministic reproductions for the client high-risk review findings.
//
// Each TEST_CASE asserts the *currently observed* (buggy) behaviour, so that a
// fix flips the assertion and proves the defect is gone. They are excluded from
// the normal `[client]` tag on purpose: run with `test_unit "[repro]"`.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/client/client.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/engine/h2/hpack_encoder.h>

namespace http = simple_http;
namespace capy = http::capy;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

namespace {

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

// Reads until CRLFCRLF. Bytes past the terminator stay in `out` (body prefix).
capy::task<bool> read_head(corosio::tcp_socket &socket, std::string &out) {
    std::array<char, 8192> buffer{};
    while (out.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return false;
        }
        out.append(buffer.data(), n);
    }
    co_return true;
}

constexpr std::string_view kEarlyResponse =
    "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
constexpr std::string_view kKeepAliveOk = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
constexpr std::string_view kCloseOk = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";

// Case 1 peer: answer the request head immediately, then deliberately stop
// reading so the client's writer stays blocked on the upload body.
capy::task<> serve_early_response(corosio::tcp_socket peer) {
    std::string head;
    if (!co_await read_head(peer, head)) {
        co_return;
    }
    (void)co_await write_all(peer, kEarlyResponse);
    co_await corosio::delay(5s);
}

capy::task<> accept_and_serve_early(corosio::io_context &ctx, corosio::tcp_acceptor &acceptor,
                                    std::atomic<int> &accepts) {
    for (int i = 0; i < 2; ++i) {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            co_return;
        }
        ++accepts;
        capy::run_async(ctx.get_executor())(serve_early_response(std::move(peer)));
    }
}

// Case 2 peer 1: serve a warm-up GET, then read only the next request's head
// and close without draining its body. That makes the client's read loop fail
// before the writer returns, leaving `job->written == 0`.
capy::task<> serve_warmup_then_drop(corosio::tcp_socket peer, std::atomic<int> &post_heads) {
    std::string head;
    if (!co_await read_head(peer, head)) {
        co_return;
    }
    if (!co_await write_all(peer, kKeepAliveOk)) {
        co_return;
    }
    std::string next;
    if (!co_await read_head(peer, next)) {
        co_return;
    }
    if (next.starts_with("POST ")) {
        ++post_heads;
    }
    // Half-close the send direction only: the client's reader observes EOF
    // while its writer is still blocked on the body we refuse to drain.
    (void)peer.shutdown(corosio::shutdown_type::shutdown_send);
    co_await corosio::delay(2s);
}

capy::task<> serve_replay(corosio::tcp_socket peer, std::atomic<int> &post_heads) {
    std::string head;
    if (!co_await read_head(peer, head)) {
        co_return;
    }
    if (head.starts_with("POST ")) {
        ++post_heads;
    }
    (void)co_await write_all(peer, kCloseOk);
}

capy::task<> accept_and_serve_two(corosio::io_context &ctx, corosio::tcp_acceptor &acceptor,
                                  std::atomic<int> &post_heads) {
    {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            co_return;
        }
        capy::run_async(ctx.get_executor())(serve_warmup_then_drop(std::move(peer), post_heads));
    }
    {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            co_return;
        }
        capy::run_async(ctx.get_executor())(serve_replay(std::move(peer), post_heads));
    }
}

} // namespace

TEST_CASE("repro: h1 early response reuses a half-written connection", "[repro][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<int> accepts{0};
    std::atomic<int> first_status{0};

    http::ClientConfig config;
    config.request_timeout = 1000ms;
    config.keep_alive = true;
    http::Client client{ctx, config};

    auto client_run = [&]() -> capy::task<> {
        std::string body(8 * 1024 * 1024, 'x');
        auto [ec1, r1] = co_await client.post(base + "/upload").body(std::move(body)).send();
        (void)ec1;
        first_status = r1.status;
        auto [ec2, r2] = co_await client.get(base + "/second").send();
        (void)ec2;
        (void)r2;
        client.shutdown();
        ctx.stop();
    };

    auto server = accept_and_serve_early(ctx, acceptor, accepts);
    auto run = client_run();
    capy::run_async(ctx.get_executor())(std::move(server));
    capy::run_async(ctx.get_executor())(std::move(run));
    ctx.run();

    INFO("first status=" << first_status.load() << " accepts=" << accepts.load());
    CHECK(first_status.load() == 413);
    // A half-written connection must not be reused: the second request dials.
    CHECK(accepts.load() == 2);
}

TEST_CASE("repro: non-idempotent POST is replayed when the read loop wins", "[repro][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<int> post_heads{0};

    http::ClientConfig config;
    config.request_timeout = 2000ms;
    config.keep_alive = true;
    http::Client client{ctx, config};

    auto client_run = [&]() -> capy::task<> {
        auto [warm_ec, warm] = co_await client.get(base + "/warmup").send();
        (void)warm_ec;
        (void)warm;
        std::string body(4 * 1024 * 1024, 'y');
        auto [ec, response] = co_await client.post(base + "/echo").body(std::move(body)).send();
        (void)ec;
        (void)response;
        client.shutdown();
        ctx.stop();
    };

    auto server = accept_and_serve_two(ctx, acceptor, post_heads);
    auto run = client_run();
    capy::run_async(ctx.get_executor())(std::move(server));
    capy::run_async(ctx.get_executor())(std::move(run));
    ctx.run();

    INFO("POST heads observed by the peer=" << post_heads.load());
    // Bytes were already on the wire, so the POST must not be replayed.
    CHECK(post_heads.load() == 1);
}

namespace {

capy::task<capy::results<std::vector<corosio::endpoint>>> delayed_dial_failure(std::string, std::uint16_t) {
    co_await corosio::delay(50ms);
    co_return capy::results<std::vector<corosio::endpoint>>{std::make_error_code(std::errc::host_unreachable), {}};
}

} // namespace

TEST_CASE("repro: h2 pool entry use-after-free when shutdown races a connecting request", "[repro][client][h2][uaf]") {
    corosio::io_context ctx{1};
    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http2;
    config.resolve = delayed_dial_failure;
    config.keep_alive = true;
    http::Client client{ctx, config};

    http::Error ec_a{};
    http::Error ec_b{};

    auto request = [&](http::Error &slot) -> capy::task<> {
        auto [ec, response] = co_await client.get("http://example.test:1234/").send();
        (void)response;
        slot = ec;
    };
    auto a = request(ec_a);
    auto b = request(ec_b);
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(10ms);
        // A is connecting, B waits; shutdown frees the entry both reference.
        client.shutdown();
        co_await corosio::delay(500ms);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(std::move(a));
    capy::run_async(ctx.get_executor())(std::move(b));
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    // Reaching here without ASan aborting means the UAF was not observed.
    WARN("UAF not observed");
    SUCCEED();
}

namespace {

struct H2Reader {
    corosio::tcp_socket &socket;
    std::string buffer;

    capy::task<bool> exact(std::size_t size, std::string &out) {
        std::array<char, 4096> chunk{};
        while (buffer.size() < size) {
            auto [ec, n] = co_await socket.read_some(capy::mutable_buffer(chunk.data(), chunk.size()));
            if (ec || n == 0) {
                co_return false;
            }
            buffer.append(chunk.data(), n);
        }
        out.assign(buffer, 0, size);
        buffer.erase(0, size);
        co_return true;
    }
};

capy::task<bool> send_h2_frame(corosio::tcp_socket &socket, http::h2::H2FrameType type, std::uint8_t flags,
                               std::uint32_t id, std::string_view payload) {
    std::string frame;
    http::h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                                     flags, id);
    frame.append(payload);
    co_return co_await write_all(socket, frame);
}

// Accepts the connection, then sends a graceful GOAWAY (last-stream-id = 2^31-1)
// as soon as the request headers arrive. Such a GOAWAY permits every open
// stream to finish, so the client must not abandon the upload.
capy::task<> serve_h2_goaway(corosio::tcp_socket peer, std::atomic<int> &goaways,
                             std::atomic<std::size_t> &data_bytes) {
    H2Reader reader{peer, {}};
    std::string preface;
    if (!co_await reader.exact(http::h2::kH2ClientPreface.size(), preface)) {
        co_return;
    }
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(http::h2::H2_SETTINGS_INITIAL_WINDOW_SIZE));
    http::h2::append_u32(settings, 4u * 1024u * 1024u);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, 0, 0, settings)) {
        co_return;
    }
    // SETTINGS only widens stream windows; the connection-level window still
    // starts at 65535 and must be grown explicitly so the upload keeps going.
    {
        std::string increment;
        http::h2::append_u32(increment, 4u * 1024u * 1024u);
        if (!co_await send_h2_frame(peer, http::h2::H2FrameType::WindowUpdate, 0, 0, increment)) {
            co_return;
        }
    }
    for (;;) {
        std::string head;
        if (!co_await reader.exact(9, head)) {
            co_return;
        }
        http::h2::H2FrameHeader frame;
        if (!http::h2::parse_frame_header(head, frame)) {
            co_return;
        }
        std::string payload;
        if (!co_await reader.exact(frame.length, payload)) {
            co_return;
        }
        switch (static_cast<http::h2::H2FrameType>(frame.type)) {
        case http::h2::H2FrameType::Settings:
            if ((frame.flags & http::h2::H2_FLAG_ACK) == 0) {
                (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, http::h2::H2_FLAG_ACK, 0, {});
            }
            break;
        case http::h2::H2FrameType::Headers: {
            std::string goaway;
            http::h2::append_u32(goaway, 0x7fffffffu);
            http::h2::append_u32(goaway, 0);
            (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Goaway, 0, 0, goaway);
            ++goaways;
            break;
        }
        case http::h2::H2FrameType::Data:
            data_bytes += payload.size();
            if (!payload.empty()) {
                std::string increment;
                http::h2::append_u32(increment, static_cast<std::uint32_t>(payload.size()));
                (void)co_await send_h2_frame(peer, http::h2::H2FrameType::WindowUpdate, 0, 0, increment);
                (void)co_await send_h2_frame(peer, http::h2::H2FrameType::WindowUpdate, 0, frame.stream_id, increment);
            }
            if ((frame.flags & http::h2::H2_FLAG_END_STREAM) != 0) {
                std::string block;
                http::h2::hpack_append_literal(block, ":status", "200");
                (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Headers,
                                             http::h2::H2_FLAG_END_HEADERS | http::h2::H2_FLAG_END_STREAM,
                                             frame.stream_id, block);
            }
            break;
        default:
            break;
        }
    }
}

} // namespace

TEST_CASE("repro: goaway aborts an upload the peer would still accept", "[repro][client][h2]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/upload";

    std::atomic<int> goaways{0};
    std::atomic<std::size_t> data_bytes{0};
    http::Error result{};

    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http2;
    config.request_timeout = 3000ms;
    http::Client client{ctx, config};

    auto client_run = [&]() -> capy::task<> {
        std::string body(2 * 1024 * 1024, 'z');
        auto [ec, response] = co_await client.post(url).body(std::move(body)).send();
        (void)response;
        result = ec;
        client.shutdown();
        ctx.stop();
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h2_goaway(std::move(peer), goaways, data_bytes);
        }
    };
    auto s = server();
    auto c = client_run();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(c));
    ctx.run();

    INFO("goaways=" << goaways.load() << " data=" << data_bytes.load() << " ec=" << result.message());
    CHECK(goaways.load() == 1);
    // The stream is within GOAWAY's last-stream-id, so the upload completes.
    CHECK_FALSE(result);
    CHECK(data_bytes.load() == 2u * 1024u * 1024u);
}

namespace {

// Advertises large windows, reads only the request HEADERS, then stops reading
// so the client's DATA writer blocks in write_some with no timeout.
capy::task<> serve_h2_stop_reading(corosio::tcp_socket peer) {
    H2Reader reader{peer, {}};
    std::string preface;
    if (!co_await reader.exact(http::h2::kH2ClientPreface.size(), preface)) {
        co_return;
    }
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(http::h2::H2_SETTINGS_INITIAL_WINDOW_SIZE));
    http::h2::append_u32(settings, 64u * 1024u * 1024u);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, 0, 0, settings)) {
        co_return;
    }
    std::string increment;
    http::h2::append_u32(increment, 64u * 1024u * 1024u);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::WindowUpdate, 0, 0, increment)) {
        co_return;
    }
    for (;;) {
        std::string head;
        if (!co_await reader.exact(9, head)) {
            co_return;
        }
        http::h2::H2FrameHeader frame;
        if (!http::h2::parse_frame_header(head, frame)) {
            co_return;
        }
        std::string payload;
        if (!co_await reader.exact(frame.length, payload)) {
            co_return;
        }
        if (static_cast<http::h2::H2FrameType>(frame.type) == http::h2::H2FrameType::Settings &&
            (frame.flags & http::h2::H2_FLAG_ACK) == 0) {
            (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, http::h2::H2_FLAG_ACK, 0, {});
        }
        if (static_cast<http::h2::H2FrameType>(frame.type) == http::h2::H2FrameType::Headers) {
            break;
        }
    }
    co_await corosio::delay(5s);
}

capy::task<> serve_h1_hold(corosio::tcp_socket peer) {
    std::string head;
    if (!co_await read_head(peer, head)) {
        co_return;
    }
    // Close before the test stops the loop so the in-flight request unwinds.
    co_await corosio::delay(700ms);
}

} // namespace

TEST_CASE("repro: h2 upload write is not bounded by idle_timeout", "[repro][client][h2]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/upload";

    std::atomic<bool> done{false};
    http::Error result{};

    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http2;
    http::Client client{ctx, config};

    auto client_run = [&]() -> capy::task<> {
        std::string body(16u * 1024u * 1024u, 'q');
        auto [ec, response] = co_await client.post(url).body(std::move(body)).timeout(0ms, 100ms).send();
        (void)response;
        result = ec;
        done = true;
        client.shutdown();
        ctx.stop();
    };
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(2s);
        if (!done.load()) {
            ctx.stop();
        }
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h2_stop_reading(std::move(peer));
        }
    };
    auto s = server();
    auto c = client_run();
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(c));
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    INFO("done=" << done.load() << " ec=" << result.message());
    // BUG before the fix: the upload blocks far past head_timeout and never returns.
    CHECK(done.load());
    CHECK(result);
}

TEST_CASE("repro: shutdown does not wake a pool waiter", "[repro][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<bool> second_done{false};
    http::Error second_ec{};

    http::ClientConfig config;
    config.max_connections_per_host = 1;
    config.keep_alive = true;
    http::Client client{ctx, config};

    auto first = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(base + "/hold").send();
        (void)ec;
        (void)response;
    };
    auto second = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(base + "/wait").send();
        (void)response;
        second_ec = ec;
        second_done = true;
    };
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(300ms);
        client.shutdown();
        co_await corosio::delay(500ms);
        ctx.stop();
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h1_hold(std::move(peer));
        }
    };
    auto s = server();
    auto f = first();
    auto w = second();
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(f));
    capy::run_async(ctx.get_executor())(std::move(w));
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    INFO("second_done=" << second_done.load() << " ec=" << second_ec.message());
    // BUG before the fix: shutdown clears the pool but never wakes the waiter.
    CHECK(second_done.load());
    CHECK(second_ec);
}

namespace {

// Answers with a 100-byte DATA frame while the client's max_body is 10, then
// records whether the client still sends a stream-level WINDOW_UPDATE after it
// has RST_STREAM'd that stream.
capy::task<> serve_h2_oversized_data(corosio::tcp_socket peer, std::atomic<int> &stream_wu,
                                     std::atomic<int> &rst_count) {
    H2Reader reader{peer, {}};
    std::string preface;
    if (!co_await reader.exact(http::h2::kH2ClientPreface.size(), preface)) {
        co_return;
    }
    // Large windows let the concurrent upload fill the socket and block in
    // write_some while holding m_write, so the RST must wait for it.
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(http::h2::H2_SETTINGS_INITIAL_WINDOW_SIZE));
    http::h2::append_u32(settings, 64u * 1024u * 1024u);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, 0, 0, settings)) {
        co_return;
    }
    {
        std::string increment;
        http::h2::append_u32(increment, 64u * 1024u * 1024u);
        if (!co_await send_h2_frame(peer, http::h2::H2FrameType::WindowUpdate, 0, 0, increment)) {
            co_return;
        }
    }
    for (;;) {
        std::string head;
        if (!co_await reader.exact(9, head)) {
            co_return;
        }
        http::h2::H2FrameHeader frame;
        if (!http::h2::parse_frame_header(head, frame)) {
            co_return;
        }
        std::string payload;
        if (!co_await reader.exact(frame.length, payload)) {
            co_return;
        }
        switch (static_cast<http::h2::H2FrameType>(frame.type)) {
        case http::h2::H2FrameType::Settings:
            if ((frame.flags & http::h2::H2_FLAG_ACK) == 0) {
                (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, http::h2::H2_FLAG_ACK, 0, {});
            }
            break;
        case http::h2::H2FrameType::Headers: {
            // The bodyless GET carries END_STREAM; the POST upload does not.
            if ((frame.flags & http::h2::H2_FLAG_END_STREAM) == 0) {
                break;
            }
            std::string block;
            http::h2::hpack_append_literal(block, ":status", "200");
            (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Headers, http::h2::H2_FLAG_END_HEADERS,
                                         frame.stream_id, block);
            (void)co_await send_h2_frame(peer, http::h2::H2FrameType::Data, 0, frame.stream_id, std::string(100, 'd'));
            // Stop reading so the concurrent upload's writer holds m_write and
            // this stream's RST must wait for it.
            co_await corosio::delay(300ms);
            break;
        }
        case http::h2::H2FrameType::RstStream:
            ++rst_count;
            break;
        case http::h2::H2FrameType::WindowUpdate:
            if (frame.stream_id != 0) {
                ++stream_wu;
            }
            break;
        default:
            break;
        }
    }
}

} // namespace

TEST_CASE("repro: on_data reuses an iterator across send_rst_stream", "[repro][client][h2]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<int> stream_wu{0};
    std::atomic<int> rst_count{0};
    http::Error result{};

    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http2;
    config.request_timeout = 3000ms;
    http::Client client{ctx, config};

    auto upload = [&]() -> capy::task<> {
        std::string body(8u * 1024u * 1024u, 'u');
        auto [ec, response] = co_await client.post(base + "/upload").body(std::move(body)).timeout(0ms, 3000ms).send();
        (void)ec;
        (void)response;
    };
    auto fetch = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(base + "/data").max_body_bytes(10).send();
        (void)response;
        result = ec;
        co_await corosio::delay(500ms);
        client.shutdown();
        // Let the in-flight upload unwind before the loop is stopped.
        co_await corosio::delay(500ms);
        ctx.stop();
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h2_oversized_data(std::move(peer), stream_wu, rst_count);
        }
    };
    auto s = server();
    auto u = upload();
    auto f = fetch();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(u));
    capy::run_async(ctx.get_executor())(std::move(f));
    ctx.run();

    INFO("stream_wu=" << stream_wu.load() << " rst=" << rst_count.load() << " ec=" << result.message());
    CHECK(result == std::make_error_code(std::errc::message_size));
    CHECK(rst_count.load() == 1);
    // BUG: the stream was erased while on_data was suspended in send_rst_stream,
    // yet the stale iterator comparison still sends a stream-level WINDOW_UPDATE.
    CHECK(stream_wu.load() == 0);
}

namespace {

struct EscapeState {
    std::atomic<bool> read_parked{false};
    std::optional<std::stop_callback<std::function<void()>>> cancel;
};

// write_some always fails (a broken preface); read_some parks until the session
// stop token is triggered, then resumes with operation_canceled.
struct FailingPrefaceStream {
    std::shared_ptr<EscapeState> state;

    struct ReadOp {
        std::shared_ptr<EscapeState> state;
        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h, const capy::await_context *env) {
            if (env == nullptr) {
                h.resume();
                return;
            }
            state->read_parked = true;
            if (env->stop_token.stop_possible()) {
                auto exec = env->executor;
                // coro_chain is move-only; keep it in a shared holder so the
                // copyable stop callback can post it later.
                auto chain = std::make_shared<std::optional<capy::coro_chain>>(env->park(h));
                state->cancel.emplace(env->stop_token, [exec, chain]() mutable {
                    if (chain->has_value()) {
                        exec.post(std::move(**chain));
                    }
                });
            }
        }
        std::tuple<std::error_code, std::size_t> await_resume() {
            state->cancel.reset();
            state->read_parked = false;
            return {make_error_code(std::errc::operation_canceled), 0};
        }
    };
    struct WriteOp {
        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h, const capy::await_context *env) {
            if (env == nullptr) {
                h.resume();
                return;
            }
            // Fail only after the read loop has parked on read_some.
            env->executor.post(env->park(h));
        }
        std::tuple<std::error_code, std::size_t> await_resume() const {
            return {make_error_code(std::errc::broken_pipe), 0};
        }
    };
    template <capy::MutableBufferSequence Buffers> ReadOp read_some(Buffers) { return {state}; }
    template <capy::ConstBufferSequence Buffers> WriteOp write_some(Buffers) { return {}; }
};

} // namespace

TEST_CASE("repro: write_preface failure leaves the read loop parked", "[repro][client][h2]") {
    corosio::io_context ctx{1};
    auto state = std::make_shared<EscapeState>();
    http::ClientConfig config;
    auto session = std::make_shared<http::detail::H2ClientSession>(
        ctx, std::make_unique<capy::any_stream>(FailingPrefaceStream{state}), config, "example.test", "http");
    session->start();
    bool parked = false;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(100ms);
        parked = state->read_parked.load();
        ctx.stop();
    };
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    INFO("read_parked=" << parked);
    // A failed preface must stop the read loop instead of leaving it parked.
    CHECK_FALSE(parked);
}

namespace {

// Lets request 1 open stream 1, then advertises zero concurrent streams and
// resets stream 1. A later request parks on m_slot_event with no stream left.
capy::task<> serve_h2_slot_gap(corosio::tcp_socket peer) {
    H2Reader reader{peer, {}};
    std::string preface;
    if (!co_await reader.exact(http::h2::kH2ClientPreface.size(), preface)) {
        co_return;
    }
    co_await corosio::delay(100ms);
    std::string settings;
    settings.push_back(0);
    settings.push_back(static_cast<char>(http::h2::H2_SETTINGS_MAX_CONCURRENT_STREAMS));
    http::h2::append_u32(settings, 0);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::Settings, 0, 0, settings)) {
        co_return;
    }
    std::string rst;
    http::h2::append_u32(rst, 0);
    if (!co_await send_h2_frame(peer, http::h2::H2FrameType::RstStream, 0, 1, rst)) {
        co_return;
    }
    co_await corosio::delay(500ms);
}

} // namespace

TEST_CASE("repro: session close leaves a stream-slot waiter parked", "[repro][client][h2]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<bool> first_done{false};
    std::atomic<bool> second_done{false};
    std::atomic<bool> observed{false};
    http::Error second_ec{};

    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http2;
    http::Client client{ctx, config};

    auto first = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.post(base + "/1").body("a").send();
        (void)ec;
        (void)response;
        first_done = true;
    };
    auto second = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.post(base + "/2").body("b").send();
        (void)response;
        second_ec = ec;
        second_done = true;
    };
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(200ms);
        auto park = second();
        capy::run_async(ctx.get_executor())(std::move(park));
        co_await corosio::delay(600ms);
        observed = second_done.load();
        client.shutdown();
        ctx.stop();
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h2_slot_gap(std::move(peer));
        }
    };
    auto s = server();
    auto f = first();
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(f));
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    INFO("first=" << first_done.load() << " second_done=" << observed.load() << " ec=" << second_ec.message());
    CHECK(first_done.load());
    // BUG before fix: the waiter parked with no stream is never woken by close.
    CHECK(observed.load());
    CHECK(second_ec);
}

namespace {

// Serves every request on a keep-alive connection, with a small delay so the
// driver can park a waiter while the churn loop is still running.
capy::task<> serve_h1_loop(corosio::tcp_socket peer) {
    std::string buffer;
    std::array<char, 4096> chunk{};
    for (;;) {
        while (buffer.find("\r\n\r\n") == std::string::npos) {
            auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(chunk.data(), chunk.size()));
            if (ec || n == 0) {
                co_return;
            }
            buffer.append(chunk.data(), n);
        }
        buffer.erase(0, buffer.find("\r\n\r\n") + 4);
        co_await corosio::delay(5ms);
        if (!co_await write_all(peer, kKeepAliveOk)) {
            co_return;
        }
    }
}

} // namespace

TEST_CASE("repro: a new request jumps a parked pool waiter", "[repro][client][h1]") {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    std::atomic<int> churn_done{0};
    std::atomic<bool> waiter_done{false};
    std::atomic<bool> waiter_done_at_churn_end{true};

    http::ClientConfig config;
    config.max_connections_per_host = 1;
    config.keep_alive = true;
    http::Client client{ctx, config};

    auto churn = [&]() -> capy::task<> {
        for (int i = 0; i < 5; ++i) {
            auto [ec, response] = co_await client.get(base + "/c").send();
            (void)ec;
            (void)response;
            ++churn_done;
        }
        waiter_done_at_churn_end = waiter_done.load();
    };
    auto waiter = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get(base + "/w").send();
        (void)ec;
        (void)response;
        waiter_done = true;
    };
    auto driver = [&]() -> capy::task<> {
        auto c = churn();
        capy::run_async(ctx.get_executor())(std::move(c));
        co_await corosio::delay(10ms); // churn holds the single slot
        auto w = waiter();
        capy::run_async(ctx.get_executor())(std::move(w));
        co_await corosio::delay(1000ms);
        ctx.stop();
    };
    auto server = [&]() -> capy::task<> {
        auto [ec, peer] = co_await acceptor.accept();
        if (!ec) {
            co_await serve_h1_loop(std::move(peer));
        }
    };
    auto s = server();
    auto d = driver();
    capy::run_async(ctx.get_executor())(std::move(s));
    capy::run_async(ctx.get_executor())(std::move(d));
    ctx.run();

    INFO("churn=" << churn_done.load() << " waiter_done=" << waiter_done.load()
                  << " at_churn_end=" << waiter_done_at_churn_end.load());
    CHECK(churn_done.load() == 5);
    // BUG before fix: the waiter is starved until the churn loop finishes.
    CHECK(waiter_done_at_churn_end.load());
}

namespace {

struct MemStream {
    std::string in;
    std::shared_ptr<std::string> out = std::make_shared<std::string>();

    struct ReadOp {
        MemStream *self;
        capy::mutable_buffer buf;
        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h, const capy::await_context *env) {
            if (env == nullptr) {
                h.resume();
                return;
            }
            env->executor.post(env->park(h));
        }
        std::tuple<std::error_code, std::size_t> await_resume() {
            if (self->in.empty()) {
                return {std::error_code{}, 0};
            }
            const std::size_t n = std::min(self->in.size(), buf.size());
            std::memcpy(buf.data(), self->in.data(), n);
            self->in.erase(0, n);
            return {std::error_code{}, n};
        }
    };
    struct WriteOp {
        MemStream *self;
        capy::const_buffer buf;
        bool await_ready() const noexcept { return true; }
        void await_suspend(std::coroutine_handle<>, const capy::await_context * = nullptr) const noexcept {}
        std::tuple<std::error_code, std::size_t> await_resume() {
            self->out->append(static_cast<const char *>(buf.data()), buf.size());
            return {std::error_code{}, buf.size()};
        }
    };
    ReadOp read_some(capy::mutable_buffer b) { return {this, b}; }
    WriteOp write_some(capy::const_buffer b) { return {this, b}; }
};

std::string make_frame(http::h2::H2FrameType type, std::uint8_t flags, std::uint32_t id, std::string_view payload) {
    std::string out;
    http::h2::serialize_frame_header(out, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                                     flags, id);
    out.append(payload);
    return out;
}

template <class T> T run_task(capy::task<T> task) {
    corosio::io_context ctx{1};
    std::optional<T> slot;
    auto wrapper = [&]() -> capy::task<> {
        slot.emplace(co_await std::move(task));
        co_return;
    };
    auto w = wrapper();
    capy::run_async(ctx.get_executor())(std::move(w));
    ctx.run();
    return std::move(*slot);
}

} // namespace

TEST_CASE("repro: h2 CONTINUATION ignores the undefined PADDED flag", "[repro][client][h2]") {
    auto url = http::detail::parse_url("http://example.test/");
    REQUIRE(url.has_value());
    MemStream stream;
    stream.in += make_frame(http::h2::H2FrameType::Settings, 0, 0, {});
    stream.in += make_frame(http::h2::H2FrameType::Headers, 0, 1, {});
    stream.in += make_frame(http::h2::H2FrameType::Continuation,
                            http::h2::H2_FLAG_END_HEADERS | http::h2::H2_FLAG_PADDED, 1, std::string_view("\x88", 1));
    stream.in += make_frame(http::h2::H2FrameType::Data, http::h2::H2_FLAG_END_STREAM, 1, {});

    http::ClientConfig config;
    auto [ec, response] =
        run_task(http::detail::h2_exchange(stream, http::Method::Get, *url, http::Headers{}, {}, config));
    INFO("ec=" << ec.message() << " status=" << response.status);
    // Go ignores PADDED on CONTINUATION; the block decodes to :status 200.
    CHECK_FALSE(ec);
    CHECK(response.status == 200);
}

TEST_CASE("repro: h2 client rejects DATA on stream 0", "[repro][client][h2]") {
    auto url = http::detail::parse_url("http://example.test/");
    REQUIRE(url.has_value());
    MemStream stream;
    stream.in += make_frame(http::h2::H2FrameType::Settings, 0, 0, {});
    stream.in += make_frame(http::h2::H2FrameType::Data, http::h2::H2_FLAG_END_STREAM, 0, {});

    http::ClientConfig config;
    auto [ec, response] =
        run_task(http::detail::h2_exchange(stream, http::Method::Get, *url, http::Headers{}, {}, config));
    (void)response;
    INFO("ec=" << ec.message());
    // Go: DATA on stream 0 is a connection-level PROTOCOL_ERROR.
    CHECK(ec == std::make_error_code(std::errc::protocol_error));
}
