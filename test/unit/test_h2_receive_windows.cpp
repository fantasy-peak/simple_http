// Server HTTP/2 receive-window defaults: 1 MiB per stream and per connection,
// matching Go's net/http server. Out-of-range configuration falls back to the
// RFC default instead of overflowing SETTINGS or the 31-bit window field.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <boost/corosio/io_context.hpp>

#include <simple_http/core/limits.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/router.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

struct Frame {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t id = 0;
    std::string payload;
};

std::vector<Frame> parse_frames(std::string_view out) {
    std::vector<Frame> frames;
    for (std::size_t offset = 0; offset + 9 <= out.size();) {
        const auto *p = reinterpret_cast<const unsigned char *>(out.data() + offset);
        const std::size_t length =
            (static_cast<std::size_t>(p[0]) << 16) | (static_cast<std::size_t>(p[1]) << 8) | p[2];
        if (offset + 9 + length > out.size()) {
            break;
        }
        frames.push_back(Frame{p[3], p[4],
                               (static_cast<std::uint32_t>(p[5]) << 24) | (static_cast<std::uint32_t>(p[6]) << 16) |
                                   (static_cast<std::uint32_t>(p[7]) << 8) | p[8],
                               std::string(out.substr(offset + 9, length))});
        offset += 9 + length;
    }
    return frames;
}

// Runs one server session that sends SETTINGS and then parks on reads, and
// returns everything the server wrote.
std::string server_output(const H2Limits &limits) {
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});

    Router router;
    corosio::io_context context{1};
    const auto out = stream.out;
    run_session_watched(context, std::chrono::milliseconds{100},
                        h2::session(std::move(stream), router, limits, "peer", context));
    return *out;
}

std::uint32_t advertised_initial_window(std::string_view out) {
    for (const auto &frame : parse_frames(out)) {
        if (frame.type != static_cast<std::uint8_t>(h2::H2FrameType::Settings) ||
            (frame.flags & h2::H2_FLAG_ACK) != 0) {
            continue;
        }
        for (std::size_t i = 0; i + 6 <= frame.payload.size(); i += 6) {
            const auto id = static_cast<std::uint16_t>((static_cast<unsigned char>(frame.payload[i]) << 8) |
                                                       static_cast<unsigned char>(frame.payload[i + 1]));
            if (id == h2::H2_SETTINGS_INITIAL_WINDOW_SIZE) {
                return h2::read_u32(frame.payload, i + 2);
            }
        }
    }
    return 0;
}

std::uint64_t connection_window_raise(std::string_view out) {
    std::uint64_t total = 0;
    for (const auto &frame : parse_frames(out)) {
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::WindowUpdate) && frame.id == 0 &&
            frame.payload.size() == 4) {
            total += h2::read_u32(frame.payload, 0);
        }
    }
    return total;
}

} // namespace

TEST_CASE("h2: server receive windows default to 1 MiB", "[h2][window]") {
    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    const std::string out = server_output(limits);

    CHECK(advertised_initial_window(out) == 1024U * 1024U);
    // Go raises the connection window above the RFC default right after SETTINGS.
    CHECK(connection_window_raise(out) == 1024U * 1024U - 65535U);
}

TEST_CASE("h2: out-of-range receive windows fall back to the RFC default", "[h2][window]") {
    SECTION("stream window <= 0") {
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.initial_window = 0;
        CHECK(advertised_initial_window(server_output(limits)) == 65535U);
    }
    SECTION("stream window > 2^31-1") {
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.initial_window = std::int64_t{1} << 31;
        CHECK(advertised_initial_window(server_output(limits)) == 65535U);
    }
    SECTION("connection window below the RFC default cannot be shrunk") {
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.initial_connection_window = 1024;
        CHECK(connection_window_raise(server_output(limits)) == 0U);
    }
    SECTION("connection window > 2^31-1 falls back") {
        H2Limits limits;
        limits.idle_timeout = std::chrono::milliseconds{0};
        limits.initial_connection_window = std::int64_t{1} << 31;
        CHECK(connection_window_raise(server_output(limits)) == 0U);
    }
}
