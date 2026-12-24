// H2-01/H2-02/H2-03 regressions: outbound budget, idle drain, GOAWAY drain.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/engine/h2/hpack_decoder.h>
#include <simple_http/engine/h2/session.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

constexpr std::uint8_t kSettingsFrame = static_cast<std::uint8_t>(h2::H2FrameType::Settings);
constexpr std::uint8_t kHeadersFrame = static_cast<std::uint8_t>(h2::H2FrameType::Headers);
constexpr std::uint8_t kWindowUpdateFrame = static_cast<std::uint8_t>(h2::H2FrameType::WindowUpdate);
constexpr std::uint8_t kGoawayFrame = static_cast<std::uint8_t>(h2::H2FrameType::Goaway);
constexpr std::uint8_t kEndStreamAndHeaders =
    static_cast<std::uint8_t>(h2::H2_FLAG_END_STREAM | h2::H2_FLAG_END_HEADERS);

std::string h2_settings_initial_window(std::uint32_t value) {
    std::string payload;
    payload.push_back(0);
    payload.push_back(static_cast<char>(h2::H2_SETTINGS_INITIAL_WINDOW_SIZE));
    h2::append_u32(payload, value);
    return h2_frame(kSettingsFrame, 0, 0, payload);
}

std::string h2_window_update(std::uint32_t increment) {
    std::string payload;
    h2::append_u32(payload, increment);
    return h2_frame(kWindowUpdateFrame, 0, 0, payload);
}

std::string h2_goaway(std::uint32_t last_stream_id) {
    std::string payload;
    h2::append_u32(payload, last_stream_id);
    h2::append_u32(payload, h2::H2_NO_ERROR);
    return h2_frame(kGoawayFrame, 0, 0, payload);
}

std::string h2_request_block(std::string_view method, std::string_view path) {
    std::string block;
    h2::hpack_append_literal(block, ":method", method);
    h2::hpack_append_literal(block, ":scheme", "http");
    h2::hpack_append_literal(block, ":path", path);
    h2::hpack_append_literal(block, ":authority", "example.com");
    return block;
}

// First HEADERS payload for one stream.
std::string h2_headers_payload(std::string_view out, std::uint32_t stream_id) {
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const auto type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (type == static_cast<unsigned char>(h2::H2FrameType::Headers) && id == stream_id) {
            return std::string(out.substr(offset + h2::kH2FrameHeaderSize, length));
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return {};
}

// Concatenated DATA payload for one stream.
std::string h2_data_payload(std::string_view out, std::uint32_t stream_id) {
    std::string body;
    std::size_t offset = 0;
    while (offset + h2::kH2FrameHeaderSize <= out.size()) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) |
                                   static_cast<std::size_t>(p[2]);
        const auto type = p[3];
        const std::uint32_t id = (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                 (static_cast<std::uint32_t>(p[7]) << 8) | static_cast<std::uint32_t>(p[8]);
        if (offset + h2::kH2FrameHeaderSize + length > out.size()) {
            break;
        }
        if (type == static_cast<unsigned char>(h2::H2FrameType::Data) && id == stream_id) {
            body.append(out.substr(offset + h2::kH2FrameHeaderSize, length));
        }
        offset += h2::kH2FrameHeaderSize + length;
    }
    return body;
}

bool response_has_status(std::string_view out, std::string_view status) {
    h2::HpackDecoder decoder;
    std::vector<h2::HpackHeader> fields;
    if (out.empty() || !decoder.decode(h2_headers_payload(out, 1), fields)) {
        return false;
    }
    for (const auto &field : fields) {
        if (field.name == ":status" && field.value == status) {
            return true;
        }
    }
    return false;
}

// Drives the session until it returns, with a hard stop for a regression that
// leaves it parked.
template <class Session>
bool run_until_done(corosio::io_context &context, Session &session, std::chrono::milliseconds limit) {
    bool done = false;
    auto body = [&]() -> capy::task<> {
        co_await session();
        done = true;
    };
    auto watchdog = [&]() -> capy::task<> {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        if (!done) {
            context.stop();
        }
    };
    capy::run_async(context.get_executor())(body());
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    return done;
}

} // namespace

TEST_CASE("h2: idle timeout does not kill a quiet active stream", "[h2][idle]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});
    stream.in += h2_frame(kHeadersFrame, kEndStreamAndHeaders, 1, h2_request_block("GET", "/slow"));

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{300});
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{100};
    limits.write_timeout = std::chrono::seconds{2};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_until_done(context, session, std::chrono::seconds{3}));
    CHECK(response_has_status(*out, "200"));
    CHECK(h2_data_payload(*out, 1) == "ok");
}

TEST_CASE("h2: GOAWAY drains streams at or below last-stream-id", "[h2][goaway]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(kSettingsFrame, 0, 0, {});
    stream.in += h2_frame(kHeadersFrame, kEndStreamAndHeaders, 1, h2_request_block("GET", "/slow"));
    stream.in += h2_goaway(1);

    Router router;
    router.get("/slow", [](Request &, Response &res) -> capy::task<void> {
        co_await corosio::delay(std::chrono::milliseconds{150});
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0}; // teardown is writer-driven after GOAWAY
    limits.write_timeout = std::chrono::seconds{2};

    corosio::io_context context{1};
    const auto out = stream.out;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };

    REQUIRE(run_until_done(context, session, std::chrono::seconds{4}));
    CHECK(response_has_status(*out, "200"));
    CHECK(h2_data_payload(*out, 1) == "ok");
}

TEST_CASE("h2: outbound high-water mark parks a producer", "[h2][flow]") {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_settings_initial_window(4u * 1024u * 1024u);
    stream.in += h2_window_update(4u * 1024u * 1024u);
    stream.in += h2_frame(kHeadersFrame, kEndStreamAndHeaders, 1, h2_request_block("GET", "/big"));

    Router router;
    bool handler_done = false;
    router.get("/big", [&handler_done](Request &, Response &res) -> capy::task<void> {
        res.status(200).content_type("application/octet-stream");
        co_await res.send(std::string(std::size_t{3} * 1024 * 1024, 'x'));
        handler_done = true;
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{100};
    limits.write_timeout = std::chrono::seconds{2};

    corosio::io_context context{1};
    const auto out = stream.out;
    const auto gate = stream.write_gate;
    auto session = [&]() -> capy::task<> { co_await h2::session(std::move(stream), router, limits, "peer", context); };
    bool parked = false;
    bool finished = false;
    std::stop_source stop;
    auto driver = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{200});
        parked = !handler_done && out->empty();
        gate->store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!handler_done && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        finished = handler_done;
        stop.request_stop();
        co_await corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };

    capy::run_async(context.get_executor(), stop.get_token())(session());
    capy::run_async(context.get_executor())(driver());
    context.run();

    CHECK(parked);
    CHECK(finished);
    CHECK(out->size() > std::size_t{3} * 1024 * 1024);
}
