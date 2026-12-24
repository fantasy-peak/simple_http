// Go-parity regression tests for the 2026-12-14 review findings.
//
// Every expectation here was verified against Go 1.26 net/http (and
// gorilla/websocket v1.5.3) by running probes or reading its source:
//   - ResponseHeaderTimeout starts after the request body is written and
//     never covers the ExpectContinueTimeout wait (h1 and h2).
//   - h2 IdleTimeout 0 inherits http.Server.IdleTimeout/ReadTimeout.
//   - net/http always arms a fixed 2s first-SETTINGS guard.
//   - Hijack clears HTTP deadlines; gorilla applies a fresh 101 write
//     deadline only when HandshakeTimeout > 0.
// These cases must stay green so future changes cannot silently diverge.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/client.h>
#include <simple_http/client/stream.h>
#include <simple_http/core/limits.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/router.h>
#include <simple_http/websocket/upgrade.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace std::chrono_literals;

namespace {

using review_test::ScriptedStream;

template <class Session>
bool run_until_done(corosio::io_context &context, Session &session, std::chrono::milliseconds limit) {
    bool done = false;
    std::stop_source stop;
    auto body = [&]() -> capy::task<> {
        co_await session();
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(10ms);
        }
        if (!done) {
            stop.request_stop();
            co_await corosio::delay(std::chrono::milliseconds{20});
            context.stop();
        }
    };
    capy::run_async(context.get_executor(), stop.get_token())(body());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return done;
}

// M-7: a ByteStream that models the documented concept (read/write only) but
// has no cancel(), like capy::any_stream.
class NoCancelStream {
  public:
    explicit NoCancelStream(ScriptedStream stream) : m_inner(std::move(stream)) {}

    capy::task<std::tuple<std::error_code, std::size_t>> read_some(capy::mutable_buffer buffer) {
        return m_inner.read_some(buffer);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> read_some(std::span<capy::mutable_buffer const> buffers) {
        return m_inner.read_some(buffers);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(capy::const_buffer buffer) {
        return m_inner.write_some(buffer);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(std::span<capy::const_buffer const> buffers) {
        return m_inner.write_some(buffers);
    }
    template <capy::ConstBufferSequence Buffers>
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(Buffers buffers) {
        return m_inner.write_some(buffers);
    }
    auto shutdown() { return m_inner.shutdown(); }

  private:
    ScriptedStream m_inner;
};

// M-8: echoes a matching PING ACK as soon as the PING bytes are written, while
// the write is still suspended. This is the exact window the client timer loop
// mishandles by recording the payload only after the write completes.
class PingAckStream {
  public:
    PingAckStream(std::shared_ptr<ScriptedStream> inner, std::shared_ptr<std::atomic<int>> acks)
        : m_inner(std::move(inner)), m_acks(std::move(acks)) {}

    capy::task<std::tuple<std::error_code, std::size_t>> read_some(capy::mutable_buffer buffer) {
        return m_inner->read_some(buffer);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> read_some(std::span<capy::mutable_buffer const> buffers) {
        return m_inner->read_some(buffers);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(capy::const_buffer buffer) {
        co_return co_await write_impl(buffer);
    }
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(std::span<capy::const_buffer const> buffers) {
        co_return co_await write_impl(flatten(buffers));
    }
    template <capy::ConstBufferSequence Buffers>
    capy::task<std::tuple<std::error_code, std::size_t>> write_some(Buffers buffers) {
        co_return co_await write_impl(flatten(buffers));
    }
    auto shutdown() { return m_inner->shutdown(); }

    std::shared_ptr<ScriptedStream> inner() const { return m_inner; }
    std::shared_ptr<std::atomic<int>> acks() const { return m_acks; }

  private:
    template <capy::ConstBufferSequence Buffers> static capy::const_buffer flatten(Buffers &buffers) {
        // The h2 client writes each frame as one buffer; the archetype
        // overloads exist only to satisfy the stream concept.
        for (const auto buffer : buffers) {
            return buffer;
        }
        return capy::const_buffer{};
    }

    capy::task<std::tuple<std::error_code, std::size_t>> write_impl(capy::const_buffer buffer) {
        const auto bytes = std::string_view(static_cast<const char *>(buffer.data()), buffer.size());
        const bool is_ping = bytes.size() == 17 && static_cast<std::uint8_t>(bytes[3]) == 0x06 &&
                             (static_cast<std::uint8_t>(bytes[4]) & 0x01) == 0;
        auto result = co_await m_inner->write_some(buffer);
        if (is_ping) {
            std::string ack;
            ack.push_back(0);
            ack.push_back(0);
            ack.push_back(8);
            ack.push_back(0x06);
            ack.push_back(0x01);
            ack.push_back(0);
            ack.push_back(0);
            ack.push_back(0);
            ack.push_back(0);
            ack.append(bytes.substr(9, 8));
            m_inner->feed->append(ack);
            ++*m_acks;
            // Give the read loop a chance to dispatch the ACK before the timer
            // coroutine resumes from send_control().
            co_await corosio::delay(20ms);
        }
        co_return result;
    }

    std::shared_ptr<ScriptedStream> m_inner;
    std::shared_ptr<std::atomic<int>> m_acks;
};

bool data_frame_on_stream(std::string_view wire, std::uint32_t id, std::string_view payload) {
    std::size_t off = wire.starts_with(h2::kH2ClientPreface) ? h2::kH2ClientPreface.size() : 0;
    while (off + 9 <= wire.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(wire.data() + off);
        const std::size_t len = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        const std::uint32_t sid = (static_cast<std::uint32_t>(p[5] & 0x7f) << 24) |
                                  (static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 8) |
                                  p[8];
        if (off + 9 + len > wire.size()) {
            break;
        }
        if (p[3] == 0x00 && sid == id && wire.substr(off + 9, len) == payload) {
            return true;
        }
        off += 9 + len;
    }
    return false;
}

int rst_code_on_stream(std::string_view wire, std::uint32_t id) {
    std::size_t off = wire.starts_with(h2::kH2ClientPreface) ? h2::kH2ClientPreface.size() : 0;
    while (off + 9 <= wire.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(wire.data() + off);
        const std::size_t len = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        const std::uint32_t sid = (static_cast<std::uint32_t>(p[5] & 0x7f) << 24) |
                                  (static_cast<std::uint32_t>(p[6]) << 16) | (static_cast<std::uint32_t>(p[7]) << 8) |
                                  p[8];
        if (off + 9 + len > wire.size()) {
            break;
        }
        if (p[3] == 0x03 && sid == id && len == 4) {
            return static_cast<int>((static_cast<std::uint32_t>(p[9]) << 24) |
                                    (static_cast<std::uint32_t>(p[10]) << 16) |
                                    (static_cast<std::uint32_t>(p[11]) << 8) | p[12]);
        }
        off += 9 + len;
    }
    return -1;
}

} // namespace

TEST_CASE("GO PARITY: h2 idle_timeout 0 inherits the h1 listener idle/read timeout", "[parity][limits][h2]") {
    const H1Limits h1{}; // production defaults
    H2Limits h2 = H2Limits::go_defaults();
    CHECK(h2.idle_timeout.count() == 0);
    // http2ConfigureServer fallback, verbatim (server.h does the same).
    if (h2.idle_timeout.count() == 0) {
        h2.idle_timeout = h1.idle_timeout.count() != 0 ? h1.idle_timeout : h1.read_timeout;
    }
    CHECK(h2.effective_idle_timeout() == h1.idle_timeout);
    // net/http has no "0 disables" for h2 idle; a negative value is the
    // library's explicit off switch.
    h2.idle_timeout = std::chrono::milliseconds{-1};
    CHECK(h2.effective_idle_timeout().count() == 0);
}

TEST_CASE("REPRO M-2: response_header_timeout aborts the expect-continue wait and drops the body",
          "[repro][client][expect]") {
    ScriptedStream stream;
    stream.hold_reads->store(true); // peer never sends 100 Continue
    const auto url = detail::parse_url("http://example.com/upload");
    REQUIRE(url.has_value());

    StreamOptions options;
    options.method = Method::Post;
    options.auto_expect_continue = true;
    options.expect_continue_timeout = 200ms;

    const auto out = stream.out;
    std::error_code write_ec{};
    bool body_sent = false;
    bool done = false;
    auto probe = [&]() -> capy::task<> {
        auto [ec, client] = co_await detail::stream_handshake(std::move(stream), *url, options, {}, {}, 40ms);
        if (ec) {
            write_ec = ec;
            done = true;
            co_return;
        }
        write_ec = co_await client->write("payload");
        body_sent = out->find("7\r\npayload\r\n") != std::string::npos;
        done = true;
    };

    corosio::io_context context{1};
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(1000ms);
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(probe());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(write_ec == Error{});
    CHECK(body_sent);
}

TEST_CASE("REPRO M-4: h2c upgrade must still enforce first_settings_timeout", "[repro][h2][h2c]") {
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
                "HTTP2-Settings: AAMAAABkAAQAAP__\r\n\r\n";
    // Complete the preface but never send the client SETTINGS.
    stream.in += std::string(h2::kH2ClientPreface);
    stream.hold_reads->store(true);

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.rst_avoidance_delay = 0ms;

    Router router;
    router.get("/", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    corosio::io_context context{1};
    h1::H2cUpgradeConfig h2c;
    h2c.context = &context;
    h2c.h2_limits.first_settings_timeout = 50ms;
    h2c.h2_limits.idle_timeout = 0ms; // explicitly disabled
    h2c.h2_limits.read_timeout = 0ms;
    h2c.h2_limits.write_timeout = 0ms;
    h2c.h2_limits.write_byte_timeout = 0ms;

    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, h2c, &context);
    };
    CHECK(run_until_done(context, session, 300ms));
}

TEST_CASE("REPRO M-7: h1 timeouts must not silently disable on a ByteStream without cancel()",
          "[repro][h1][deadline]") {
    ScriptedStream inner;
    inner.in = "POST /read HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n"; // body never arrives
    inner.hold_reads->store(true);

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 50ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.rst_avoidance_delay = 0ms;

    Router router;
    router.post("/read", [](Request &req, Response &res) -> capy::task<void> {
        auto [ec, body] = co_await req.body().read();
        (void)body;
        res.status(ec ? 500 : 200).content_type("text/plain");
        co_await res.send("x");
    });

    corosio::io_context context{1};
    NoCancelStream stream(std::move(inner));
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    CHECK(run_until_done(context, session, 300ms));
}

TEST_CASE("REPRO M-9: h2 streaming response head must honor response_header_timeout", "[repro][client][h2]") {
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    ScriptedStream stream;
    stream.hold_reads->store(true); // peer never answers the HEADERS

    ClientConfig config;
    config.response_header_timeout = 50ms;
    config.request_timeout = 0ms;

    corosio::io_context context{1};
    StreamOptions options;
    std::error_code head_ec{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto transport = std::make_shared<detail::H2StreamTransport>(
            std::make_unique<capy::any_stream>(std::move(stream)), *url, options, config, /*end_stream=*/true);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            done = true;
            co_return;
        }
        head_ec = co_await transport->read_head();
        done = true;
        transport->close();
    };
    auto watchdog = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + 250ms;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(10ms);
        }
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(task());
    capy::run_async(context.get_executor())(watchdog());
    context.run();

    CHECK(done);
    CHECK(head_ec == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("REPRO M-8: a PING ACK received while the PING write is in flight must count", "[repro][client][h2][ping]") {
    auto inner = std::make_shared<ScriptedStream>();
    inner->in = std::string(9, '\0');
    inner->in[2] = 0; // SETTINGS frame, length 0
    inner->in[3] = 0x04;
    inner->hold_reads->store(true); // keep the connection open after SETTINGS
    // Keep the h2 session alive with no streams; only the health check can
    // close it.
    ClientConfig config;
    config.read_idle_timeout = 50ms;
    config.ping_timeout = 100ms;
    config.idle_connection_timeout = 0ms;

    auto acks = std::make_shared<std::atomic<int>>(0);
    corosio::io_context context{1};
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(PingAckStream{inner, acks}), config, "example.com", "http");
    session->start();

    bool done = false;
    bool usable = false;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(400ms);
        usable = session->usable();
        session->close();
        done = true;
        co_await corosio::delay(20ms);
    };
    capy::run_async(context.get_executor())(driver());
    context.run();

    const auto ping_on_wire = [](std::string_view bytes) {
        std::size_t offset = bytes.starts_with(h2::kH2ClientPreface) ? h2::kH2ClientPreface.size() : 0;
        while (offset + 9 <= bytes.size()) {
            const auto *p = reinterpret_cast<const unsigned char *>(bytes.data() + offset);
            const std::size_t length =
                (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
            if (offset + 9 + length > bytes.size()) {
                break;
            }
            if (p[3] == 0x06 && (p[4] & 0x01) == 0) {
                return true;
            }
            offset += 9 + length;
        }
        return false;
    };

    CHECK(done);
    CHECK(ping_on_wire(*inner->out)); // the health check actually sent a PING
    CHECK(*acks >= 1);                // and the harness acknowledged it in flight
    CHECK(*inner->bytes_read >= 26);  // the client read 9 (SETTINGS) + 17 (ACK) bytes
    CHECK(usable);
}

TEST_CASE("REPRO L: the 101 write must re-arm write_byte_timeout per byte, not as one total budget",
          "[repro][h1][ws]") {
    ScriptedStream stream;
    stream.in = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    // Slow but always progressing: one byte per millisecond.
    stream.max_write = 1;
    stream.write_delay = 1ms;

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 30ms;
    limits.rst_avoidance_delay = 0ms;

    const auto out = stream.out;
    std::error_code accept_ec{};
    Router router;
    router.get("/ws", [&](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        accept_ec = ec;
        (void)ws;
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    REQUIRE(run_until_done(context, session, 1000ms));
    CHECK(accept_ec == Error{});
    CHECK(out->starts_with("HTTP/1.1 101"));
    CHECK(out->find("\r\n\r\n") != std::string::npos);
}

TEST_CASE("GO PARITY: h2 first-SETTINGS timeout applies before any stream", "[parity][h2]") {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface); // preface, then silence
    stream.hold_reads->store(true);

    H2Limits limits;
    limits.first_settings_timeout = 50ms;
    limits.idle_timeout = 0ms;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;

    Router router;
    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    CHECK(run_until_done(context, session, 300ms));
}

TEST_CASE("GO PARITY: WS 101 ignores the HTTP WriteTimeout after hijack", "[parity][h1][ws]") {
    ScriptedStream stream;
    stream.in = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

    H1Limits limits;
    limits.idle_timeout = 0ms;
    limits.read_header_timeout = 1000ms;
    limits.read_timeout = 0ms;
    // The HTTP write budget expires before the handler upgrades.
    limits.write_timeout = 10ms;
    limits.write_byte_timeout = 0ms;
    limits.websocket_handshake_timeout = 0ms; // gorilla default: no deadline
    limits.rst_avoidance_delay = 0ms;

    const auto out = stream.out;
    std::error_code accept_ec{};
    Router router;
    router.get("/ws", [&](Request &req, Response &res) -> capy::task<void> {
        co_await corosio::delay(30ms);
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        accept_ec = ec;
        (void)ws;
    });

    corosio::io_context context{1};
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, limits, "peer", {}, false, std::nullopt, &context);
    };
    REQUIRE(run_until_done(context, session, 1000ms));
    CHECK(accept_ec == Error{});
    CHECK(out->starts_with("HTTP/1.1 101"));
}

TEST_CASE("GO PARITY: h2 idle clock starts when the last stream closes", "[parity][h2][idle]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += review_test::h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", "/slow");
    h2::hpack_append_literal(block, ":authority", "example.com");
    stream.in +=
        review_test::h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                              static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS), 1, block);

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(200ms);
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.idle_timeout = 100ms;

    corosio::io_context context{1};
    const auto started = std::chrono::steady_clock::now();
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    REQUIRE(run_until_done(context, session, 1000ms));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    // Handler 200ms, then idle starts at the last stream close and fires at
    // 100ms. A 250ms polling read loop would add up to another 250ms.
    CHECK(elapsed >= 270ms);
    CHECK(elapsed < 500ms);
}

TEST_CASE("HTTP/2: a failed WebSocket upgrade resets only its stream", "[parity][h2][ws]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    // Block the 200 so the upgrade cannot drain, then release it after the
    // handshake deadline; a normal request must still complete.
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += review_test::h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    std::string connect_block;
    h2::hpack_append_literal(connect_block, ":method", "CONNECT");
    h2::hpack_append_literal(connect_block, ":scheme", "http");
    h2::hpack_append_literal(connect_block, ":path", "/ws");
    h2::hpack_append_literal(connect_block, ":authority", "example.com");
    h2::hpack_append_literal(connect_block, ":protocol", "websocket");
    h2::hpack_append_literal(connect_block, "sec-websocket-version", "13");
    h2::hpack_append_literal(connect_block, "sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
    stream.in += review_test::h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                                       static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS), 1, connect_block);

    const auto out = stream.out;
    const auto feed = stream.feed;
    const auto gate = stream.write_gate;

    Router router;
    router.route(Method::Connect, "/ws", [](Request &req, Response &res) -> capy::task<void> {
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        (void)ec;
        (void)ws;
    });
    router.get("/ok", [](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.read_timeout = 0ms;
    limits.write_timeout = 0ms;
    limits.write_byte_timeout = 0ms;
    limits.idle_timeout = 0ms; // keep the connection alive after the reset
    limits.websocket_handshake_timeout = 50ms;

    corosio::io_context context{1};
    bool got_ok = false;
    bool done = false;
    std::stop_source stop;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(150ms); // let the upgrade deadline fire
        gate->store(true);              // flush the queued 200 + RST
        std::string block;
        h2::hpack_append_literal(block, ":method", "GET");
        h2::hpack_append_literal(block, ":scheme", "http");
        h2::hpack_append_literal(block, ":path", "/ok");
        h2::hpack_append_literal(block, ":authority", "example.com");
        feed->append(review_test::h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                                           static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS),
                                           3, block));
        co_await corosio::delay(300ms);
        got_ok = data_frame_on_stream(*out, 3, "ok");
        done = true;
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    capy::run_async(context.get_executor())(driver());
    capy::run_async(context.get_executor(), stop.get_token())(session());
    context.run();

    const int rst = rst_code_on_stream(*out, 1);
    CHECK(done);
    // The upgrade stream is reset (CANCEL or the per-stream write timeout's
    // INTERNAL_ERROR), and the connection still serves stream 3.
    CHECK((rst == static_cast<int>(h2::H2_CANCEL) || rst == static_cast<int>(h2::H2_INTERNAL_ERROR)));
    CHECK(got_ok);
}
