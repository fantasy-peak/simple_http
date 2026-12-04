// engine/h2: the Rapid Reset (CVE-2023-44487) defense.
//
// A stream that opens and is immediately RST_STREAMed frees its stream-table
// slot without freeing the handler it started, so a reset flood could spawn
// handlers without bound even though h2_max_concurrent_streams caps *open*
// streams. The engine therefore caps concurrently *executing* handlers at
// h2_max_concurrent_streams and queues the excess. These tests drive the engine
// over a scripted transport and assert on the concurrency actually observed by a
// dispatcher, not on any counter the engine exposes.

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "test_support.h"
#include <simple_http/core/asio_compat.h>
#include <simple_http/engine/h2/h2_engine.h>

using namespace simple_http;
using namespace simple_http::codec;
using namespace simple_http::test;

namespace {

std::string u32be(std::uint32_t v) {
    return {static_cast<char>((v >> 24) & 0xFF), static_cast<char>((v >> 16) & 0xFF),
            static_cast<char>((v >> 8) & 0xFF), static_cast<char>(v & 0xFF)};
}

void append_frame(std::string &out, H2FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                  std::string_view payload) {
    serialize_frame_header(out, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type), flags,
                           stream_id);
    out.append(payload);
}

// A minimal syntactically valid request head for stream `id`.
std::string headers_frame(std::uint32_t id, bool end_stream) {
    std::string block;
    hpack_append_indexed(block, 2); // :method: GET
    hpack_append_indexed(block, 7); // :scheme: https
    hpack_append_literal(block, ":path", "/");
    hpack_append_literal(block, ":authority", "example.com");
    std::uint8_t flags = H2_FLAG_END_HEADERS;
    if (end_stream)
        flags |= H2_FLAG_END_STREAM;
    std::string out;
    append_frame(out, H2FrameType::Headers, flags, id, block);
    return out;
}

// RFC 8441 extended CONNECT: CONNECT plus :protocol/:scheme/:path.
std::string extended_connect_headers_frame(std::uint32_t id) {
    std::string block;
    hpack_append_literal(block, ":method", "CONNECT");
    hpack_append_literal(block, ":protocol", "websocket");
    hpack_append_literal(block, ":scheme", "http");
    hpack_append_literal(block, ":path", "/ws/echo");
    hpack_append_literal(block, ":authority", "example.com");
    std::string out;
    append_frame(out, H2FrameType::Headers, H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM, id, block);
    return out;
}

// A POST head with a distinguishing header, so the dispatcher can tell two
// concurrent streams apart.
std::string post_headers_frame(std::uint32_t id, bool end_stream, std::string_view tag) {
    std::string block;
    hpack_append_indexed(block, 3); // :method: POST
    hpack_append_indexed(block, 7); // :scheme: https
    hpack_append_literal(block, ":path", "/");
    hpack_append_literal(block, ":authority", "example.com");
    hpack_append_literal(block, "x-tag", tag);
    std::uint8_t flags = H2_FLAG_END_HEADERS;
    if (end_stream)
        flags |= H2_FLAG_END_STREAM;
    std::string out;
    append_frame(out, H2FrameType::Headers, flags, id, block);
    return out;
}

std::string rst_frame(std::uint32_t id) {
    std::string out;
    append_frame(out, H2FrameType::RstStream, 0, id, u32be(H2_CANCEL));
    return out;
}

std::string data_frame(std::uint32_t id, std::string_view payload) {
    std::string out;
    append_frame(out, H2FrameType::Data, 0, id, payload);
    return out;
}

std::string data_frame_flagged(std::uint32_t id, std::string_view payload, std::uint8_t flags) {
    std::string out;
    append_frame(out, H2FrameType::Data, flags, id, payload);
    return out;
}

// Whether the server's recorded output contains a GOAWAY carrying `error_code`.
bool has_goaway(std::string_view written, std::uint32_t error_code) {
    for (std::size_t i = 0; i + kH2FrameHeaderSize <= written.size();) {
        H2FrameHeader hdr;
        if (!parse_frame_header(written.substr(i), hdr))
            return false;
        const std::size_t end = i + kH2FrameHeaderSize + hdr.length;
        if (end > written.size())
            return false;
        if (hdr.type == static_cast<std::uint8_t>(H2FrameType::Goaway) && hdr.length == 8 &&
            read_u32(written, i + kH2FrameHeaderSize + 4) == error_code)
            return true;
        i = end;
    }
    return false;
}

// Whether the server's recorded output contains an RST_STREAM for `stream_id`
// carrying `error_code`.
bool has_rst_stream(std::string_view written, std::uint32_t stream_id, std::uint32_t error_code) {
    for (std::size_t i = 0; i + kH2FrameHeaderSize <= written.size();) {
        H2FrameHeader hdr;
        if (!parse_frame_header(written.substr(i), hdr))
            return false;
        const std::size_t end = i + kH2FrameHeaderSize + hdr.length;
        if (end > written.size())
            return false;
        if (hdr.type == static_cast<std::uint8_t>(H2FrameType::RstStream) && hdr.stream_id == stream_id &&
            hdr.length == 4 && read_u32(written, i + kH2FrameHeaderSize) == error_code)
            return true;
        i = end;
    }
    return false;
}

// Whether the server's recorded output contains a non-zero WINDOW_UPDATE for
// `stream_id` (0 = the connection window).
bool has_window_update(std::string_view written, std::uint32_t stream_id) {
    for (std::size_t i = 0; i + kH2FrameHeaderSize <= written.size();) {
        H2FrameHeader hdr;
        if (!parse_frame_header(written.substr(i), hdr))
            return false;
        const std::size_t end = i + kH2FrameHeaderSize + hdr.length;
        if (end > written.size())
            return false;
        if (hdr.type == static_cast<std::uint8_t>(H2FrameType::WindowUpdate) && hdr.stream_id == stream_id &&
            hdr.length == 4 && read_u32(written, i + kH2FrameHeaderSize) != 0)
            return true;
        i = end;
    }
    return false;
}

// How many frames of `type` the recorded output contains.
std::size_t count_frames(std::string_view written, H2FrameType type) {
    std::size_t count = 0;
    for (std::size_t i = 0; i + kH2FrameHeaderSize <= written.size();) {
        H2FrameHeader hdr;
        if (!parse_frame_header(written.substr(i), hdr))
            break;
        const std::size_t end = i + kH2FrameHeaderSize + hdr.length;
        if (end > written.size())
            break;
        if (hdr.type == static_cast<std::uint8_t>(type))
            ++count;
        i = end;
    }
    return count;
}

// A handler that stays alive long enough for the read loop to process the rest
// of a pre-pushed frame burst. A handler that returns immediately now releases
// its stream (and its concurrency slot) — see handler_finished(stream_id).
asio::awaitable<void> park_briefly() {
    asio::steady_timer timer{co_await asio::this_coro::executor};
    timer.expires_after(std::chrono::milliseconds(20));
    co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
}

TEST_CASE("h2/engine: a reset flood cannot outrun the executing-handler cap", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_max_concurrent_streams = 4;
    // One queued stream is tolerated; the second is a connection error.
    limits.h2_max_queued_streams = 1;

    // The Rapid Reset shape: open four streams (their handlers start), then reset
    // all four so their table slots free while the handlers still run, then open
    // more into the gap. The reset streams must queue, not dispatch, once the cap
    // is reached — and the queue outgrowing its bound must be a connection error.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, ""); // client SETTINGS (must come first)
    for (std::uint32_t id : {1u, 3u, 5u, 7u})
        in += headers_frame(id, /*end_stream=*/true);
    for (std::uint32_t id : {1u, 3u, 5u, 7u})
        in += rst_frame(id);
    for (std::uint32_t id : {9u, 11u, 13u})
        in += headers_frame(id, /*end_stream=*/true);
    transport->push(std::move(in));

    std::atomic<int> running{0};
    std::atomic<int> peak{0};
    auto dispatcher = [&](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                          SslHandle) -> asio::awaitable<void> {
        const int now = running.fetch_add(1) + 1;
        int observed = peak.load();
        while (now > observed && !peak.compare_exchange_weak(observed, now)) {
        }
        // Hold the slot a moment, so overlapping handlers are observable.
        asio::steady_timer timer{co_await asio::this_coro::executor};
        timer.expires_after(std::chrono::milliseconds(20));
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        running.fetch_sub(1);
        co_return;
    };

    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(peak.load() >= 1); // handlers really ran
    CHECK(peak.load() <= static_cast<int>(limits.h2_max_concurrent_streams));
    CHECK(has_goaway(transport->written(), codec::H2_ENHANCE_YOUR_CALM));
}

TEST_CASE("h2/engine: a request body above max_body_bytes is refused", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.max_body_bytes = 16;

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/false);                    // handler dispatched at END_HEADERS
    append_frame(in, H2FrameType::Data, 0, 1, std::string(32, 'x')); // 32 > 16
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_rst_stream(transport->written(), 1, codec::H2_ENHANCE_YOUR_CALM));
}

TEST_CASE("h2/engine: DATA already in flight for a refused stream is not a connection error", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_max_concurrent_streams = 1;

    // Stream 1 fills the table; stream 3 is refused. Its HEADERS carried
    // END_HEADERS, so a DATA frame the client had already pipelined behind it
    // must be treated as a frame on a closed stream, not as an idle stream
    // (which would GOAWAY the whole connection).
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/false);
    in += headers_frame(3, /*end_stream=*/false);
    in += data_frame(3, "x");
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_rst_stream(transport->written(), 3, codec::H2_REFUSED_STREAM));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: a stream the peer reset answers later HEADERS with STREAM_CLOSED", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    // RFC 9113 §5.1: once both sides are done with a stream, a later frame may be
    // a connection error of type STREAM_CLOSED. Stream 1 opens, the peer resets
    // it, and then a HEADERS arrives for the same id.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/false);
    in += rst_frame(1);
    in += headers_frame(1, /*end_stream=*/true);
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_STREAM_CLOSED));
}

TEST_CASE("h2/engine: a skipped stream id is a PROTOCOL_ERROR connection error", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    // RFC 9113 §5.1.1: opening stream 5 implicitly closes the idle stream 3, but
    // 3 was never opened, so a HEADERS on it is an unexpected stream identifier.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(5, /*end_stream=*/true);
    in += headers_frame(3, /*end_stream=*/true);
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: HEADERS after our own RST_STREAM is discarded, not answered", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_max_concurrent_streams = 1;

    // RFC 9113 §5.1: after an endpoint sends RST_STREAM it MUST minimally process
    // and discard frames that were already in flight, not answer them with
    // another error (and never with RST_STREAM on a closed stream).
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/false); // fills the table
    in += headers_frame(3, /*end_stream=*/true);  // refused: RST_STREAM(REFUSED_STREAM)
    in += headers_frame(3, /*end_stream=*/true);  // sent before the peer saw that reset
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{limits});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_rst_stream(transport->written(), 3, codec::H2_REFUSED_STREAM));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_STREAM_CLOSED));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: a refused split head still drains its CONTINUATION frames", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_max_concurrent_streams = 1;
    limits.max_header_bytes = 1024;

    // The refused HEADERS has no END_HEADERS, so the peer's CONTINUATION is
    // still in flight. The engine must consume it (without buffering or
    // decoding) and only then treat later frames on stream 3 as closed.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/false);
    append_frame(in, H2FrameType::Headers, 0, 3, "a"); // no END_HEADERS
    append_frame(in, H2FrameType::Continuation, H2_FLAG_END_HEADERS, 3, "b");
    in += data_frame(3, "x");
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_rst_stream(transport->written(), 3, codec::H2_REFUSED_STREAM));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: well-behaved concurrency below the cap still runs", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_max_concurrent_streams = 4;
    limits.h2_max_queued_streams = 0; // follow the concurrency limit

    // Three HEADERS-only streams (no resets): all three dispatch immediately.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    for (std::uint32_t id : {1u, 3u, 5u})
        in += headers_frame(id, /*end_stream=*/true);
    transport->push(std::move(in));

    std::atomic<int> peak{0};
    std::atomic<int> finished{0};
    auto dispatcher = [&](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                          SslHandle) -> asio::awaitable<void> {
        peak.store(3); // reached only if all three run, which the cap allows
        finished.fetch_add(1);
        co_return;
    };

    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(finished.load() == 3);
    // No queue was involved, so nothing was punished.
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_ENHANCE_YOUR_CALM));
}

} // namespace

TEST_CASE("h2/engine: an early response does not abort the rest of the request body", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    // The peer has not ended its side: a request body is still expected.
    in += headers_frame(1, /*end_stream=*/false);
    transport->push(std::move(in));

    // An auth/limit-style handler: answer without ever reading the body.
    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter> res,
                         SslHandle) -> asio::awaitable<void> {
        co_await res->status(status::ok).async_send("denied", asio::use_awaitable);
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    // The response is complete while the peer's side is still open. The engine
    // must keep the exchange alive (the client may still be sending) and drop
    // the tail as it arrives; a RST here would tell a client holding the
    // response that the exchange failed.
    CHECK_FALSE(has_rst_stream(transport->written(), 1, codec::H2_NO_ERROR));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_FLOW_CONTROL_ERROR));
}

TEST_CASE("h2/engine: a GOAWAY shorter than 8 bytes is FRAME_SIZE_ERROR", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    append_frame(in, H2FrameType::Goaway, 0, 0, ""); // length 0
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_return; };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_FRAME_SIZE_ERROR));
}

TEST_CASE("h2/engine: a self-dependent PRIORITY on an idle stream is a connection error", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    // PRIORITY on stream 3, which was never opened, depending on itself.
    append_frame(in, H2FrameType::Priority, 0, 3, u32be(3) + std::string(1, '\x0f'));
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_return; };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    // RST_STREAM on an idle stream is itself illegal (§5.4.2), so this is a
    // connection error rather than a stream error.
    CHECK(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
    CHECK_FALSE(has_rst_stream(transport->written(), 3, codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: a zero WINDOW_UPDATE on an idle stream is a connection error", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    append_frame(in, H2FrameType::WindowUpdate, 0, 3, u32be(0));
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_return; };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
    CHECK_FALSE(has_rst_stream(transport->written(), 3, codec::H2_PROTOCOL_ERROR));
}

TEST_CASE("h2/engine: SETTINGS that push a stream window past 2^31-1 is FLOW_CONTROL_ERROR", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/true); // handler parks below, keeping stream 1
    // Raise stream 1's send window to the maximum with WINDOW_UPDATE...
    append_frame(in, H2FrameType::WindowUpdate, 0, 1, u32be(0x7FFFFFFFu - 65535u));
    // ...then a SETTINGS increase of 1 pushes it over.
    std::string settings;
    settings.push_back(0);
    settings.push_back(4); // SETTINGS_INITIAL_WINDOW_SIZE
    settings += u32be(65536);
    append_frame(in, H2FrameType::Settings, 0, 0, settings);
    transport->push(std::move(in));

    auto dispatcher = [](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                         SslHandle) -> asio::awaitable<void> { co_await park_briefly(); };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_FLOW_CONTROL_ERROR));
}

TEST_CASE("h2/engine: extended CONNECT is refused when the setting is off", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    EngineLimits limits;
    limits.h2_enable_connect_protocol = false;

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, ""); // client SETTINGS
    in += extended_connect_headers_frame(1);
    transport->push(std::move(in));

    std::atomic<int> dispatched{0};
    auto dispatcher = [&](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                          SslHandle) -> asio::awaitable<void> {
        dispatched.fetch_add(1);
        co_return;
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    // RFC 8441 §3: the server advertised ENABLE_CONNECT_PROTOCOL=0, so using
    // the extended CONNECT is a connection error, and no handler runs.
    CHECK(has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR));
    CHECK(dispatched.load() == 0);
}

TEST_CASE("h2/engine: a paused request body does not stall another stream", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    // Stream 1 sends far more body than the bounded channel holds and its
    // handler never reads it. Stream 3 must still be dispatched and answered.
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += post_headers_frame(1, /*end_stream=*/false, "slow");
    for (int i = 0; i < 1300; ++i) {
        in += data_frame(1, "abcd");
    }
    in += post_headers_frame(3, /*end_stream=*/true, "fast");
    transport->push(std::move(in));

    std::atomic<bool> fast_ran{false};
    auto dispatcher = [&](std::shared_ptr<Request> req, std::shared_ptr<ResponseWriter> res,
                          SslHandle) -> asio::awaitable<void> {
        if (req->header("x-tag").value_or(std::string_view{}) == "slow") {
            co_await park_briefly(); // deliberately never reads the body
            co_return;
        }
        fast_ran.store(true);
        co_await res->status(status::ok).async_send("fast", asio::use_awaitable);
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(fast_ran.load());
    CHECK(transport->written().find("fast") != std::string::npos);
}

TEST_CASE("h2/engine: END_STREAM during a body pause is not lost", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    constexpr std::size_t kChunks = 1300;
    constexpr std::size_t kLast = 4;
    // Keep the peer open: the engine must not treat "no more bytes queued" as a
    // closed connection while the handler is still draining a paused body.
    transport->hold_open();
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += post_headers_frame(1, /*end_stream=*/false, "slow");
    for (std::size_t i = 0; i < kChunks; ++i) {
        in += data_frame(1, "abcd");
    }
    // Arrives while the body channel is full: the engine must remember the
    // terminator and deliver it only after the handler drains the queue.
    in += data_frame_flagged(1, "tail", H2_FLAG_END_STREAM);
    transport->push(std::move(in));

    std::atomic<std::size_t> received{0};
    std::atomic<bool> read_ok{false};
    auto dispatcher = [&](std::shared_ptr<Request> req, std::shared_ptr<ResponseWriter> res,
                          SslHandle) -> asio::awaitable<void> {
        co_await park_briefly(); // let the channel fill and the END_STREAM park
        auto body = co_await body_read_all(req->body());
        if (body) {
            received.store(body->size());
            read_ok.store(true);
            co_await res->status(status::ok).async_send(std::to_string(body->size()), asio::use_awaitable);
        }
        transport->release(); // let the read loop observe EOF and finish
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(read_ok.load());
    CHECK(received.load() == kChunks * 4 + kLast);
}

// --- request field validation ---------------------------------------------

namespace {

// Runs one client SETTINGS + one HEADERS frame and reports what the engine did.
struct ValidationOutcome {
    bool completed{false};
    bool dispatched{false};
    bool rst_protocol_error{false};
    bool goaway_protocol_error{false};
};

ValidationOutcome run_headers(const std::string &block, EngineLimits limits = {}) {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    append_frame(in, H2FrameType::Headers, H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM, 1, block);
    transport->push(std::move(in));

    ValidationOutcome out;
    auto dispatcher = [&out](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter>,
                             SslHandle) -> asio::awaitable<void> {
        out.dispatched = true;
        co_return;
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    out.completed = run_on(ctx, run_engine(*engine, dispatcher));
    out.rst_protocol_error = has_rst_stream(transport->written(), 1, codec::H2_PROTOCOL_ERROR);
    out.goaway_protocol_error = has_goaway(transport->written(), codec::H2_PROTOCOL_ERROR);
    return out;
}

std::string request_block(std::string method = "GET", std::string path = "/") {
    std::string block;
    hpack_append_literal(block, ":method", method);
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", path);
    hpack_append_literal(block, ":authority", "example.com");
    return block;
}

} // namespace

namespace {

// A transport whose writes always fail and whose outstanding read survives
// teardown, so a test can complete it with late peer bytes. Mirrors the real
// ordering: serve_loops() starts the read before the first write, and a write
// error drives finish_connection() while that read is still pending.
class FailingWriteTransport {
  public:
    explicit FailingWriteTransport(asio::any_io_executor ex) : m_ex(std::move(ex)) {}

    asio::any_io_executor get_executor() { return m_ex; }
    asio::ip::tcp::endpoint peer() const { return {}; }
    SslHandle tls_handle() const { return std::nullopt; }
    void close() { m_closed = true; }

    template <typename Token> auto async_read_some(ByteSpan buffer, Token &&token) {
        auto initiation = [this, buffer](auto handler) mutable {
            m_buf = buffer.data();
            m_cap = buffer.size();
            m_read = asio::any_completion_handler<void(error_code, std::size_t)>(std::move(handler));
        };
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_ex}, token);
    }

    template <typename Token> auto async_write(ConstByteSpan, Token &&token) {
        auto initiation = [this](auto handler) {
            asio::post(m_ex, [handler = std::move(handler)]() mutable {
                std::move(handler)(make_error_code(asio::error::connection_reset), 0);
            });
        };
        return asio::async_initiate<Token, void(error_code, std::size_t)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_ex}, token);
    }

    template <typename Token> auto async_shutdown(Token &&token) {
        auto initiation = [this](auto handler) {
            asio::post(m_ex, [handler = std::move(handler)]() mutable { std::move(handler)(error_code{}); });
        };
        return asio::async_initiate<Token, void(error_code)>(
            ExecInit<decltype(initiation)>{std::move(initiation), m_ex}, token);
    }

    bool pending_read() const { return static_cast<bool>(m_read); }
    bool closed() const { return m_closed; }

    // Completes the outstanding read with `bytes` (truncated to the engine's
    // buffer). Called on the connection's (single) thread.
    void complete_read(std::string_view bytes) {
        auto handler = std::move(m_read);
        m_read = nullptr;
        const std::size_t n = std::min(m_cap, bytes.size());
        std::memcpy(m_buf, bytes.data(), n);
        std::move(handler)(error_code{}, n);
    }

  private:
    asio::any_io_executor m_ex;
    bool m_closed = false;
    std::byte *m_buf = nullptr;
    std::size_t m_cap = 0;
    asio::any_completion_handler<void(error_code, std::size_t)> m_read;
};

// Decodes to a field list above the 64 KiB cap, inserts one dynamic-table
// entry, then ends with a malformed representation (indexed field, index 0).
std::string bomb_then_malformed_block() {
    std::string block;
    block.push_back('\x40'); // literal with incremental indexing: mutates the table
    hpack_append_string(block, "x-dyn");
    hpack_append_string(block, "v");
    // 12 ("content-type") + 1 + 32 = 45 bytes per field; 1500 * 45 = 67.5 KiB.
    for (int i = 0; i < 1500; ++i)
        hpack_append_literal_indexed_name(block, 31, "a");
    block.push_back('\x80'); // 6.1 indexed header field, index 0 -> malformed
    return block;
}

} // namespace

TEST_CASE("h2/engine: a malformed discarded HPACK block is a COMPRESSION_ERROR", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    EngineLimits limits;
    limits.h2_max_concurrent_streams = 1;

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/true); // fills the only stream slot

    // Stream 3 is refused, so its field block goes through the discard path.
    // Crossing the decoded-list cap alone is a stream error, but a malformed
    // representation is a connection-level COMPRESSION_ERROR and must GOAWAY
    // even when the same block also crossed the cap (the prefix decode already
    // mutated the dynamic table).
    append_frame(in, H2FrameType::Headers, H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM, 3, bomb_then_malformed_block());
    transport->push(std::move(in));

    std::vector<HandlerCompletion> parked;
    std::vector<std::shared_ptr<Request>> keep;
    auto dispatcher = [&](RequestPtr req, ResponsePtr, SslHandle, HandlerCompletion done) {
        keep.push_back(std::move(req));
        parked.push_back(std::move(done)); // never complete: stream 1 stays open
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(has_goaway(transport->written(), codec::H2_COMPRESSION_ERROR));
    CHECK_FALSE(has_rst_stream(transport->written(), 3, codec::H2_REFUSED_STREAM));
}

TEST_CASE("h2/engine: a read completing after teardown does not dispatch a handler", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<FailingWriteTransport>(ctx.get_executor());
    EngineLimits limits;
    limits.idle_timeout = std::chrono::seconds(0);

    int dispatched = 0;
    std::vector<HandlerCompletion> parked;
    std::vector<std::shared_ptr<Request>> keep;
    auto dispatcher = [&](RequestPtr req, ResponsePtr, SslHandle, HandlerCompletion done) {
        ++dispatched;
        keep.push_back(std::move(req));
        parked.push_back(std::move(done));
    };
    auto engine = std::make_shared<Http2Engine<FailingWriteTransport>>(transport, limits);

    // The first write fails, which tears the connection down while the read
    // started by serve_loops() is still outstanding.
    REQUIRE(run_until(ctx, run_engine(*engine, dispatcher)));
    REQUIRE(transport->closed());
    REQUIRE(transport->pending_read());
    CHECK(dispatched == 0);

    // Late peer bytes: the read was never cancelled, so it may still complete
    // successfully. They must not create a stream on the dead connection.
    std::string in{codec::kH2ClientPreface};
    in += headers_frame(1, /*end_stream=*/true);
    transport->complete_read(in);
    drain(ctx, std::chrono::milliseconds(20));

    CHECK(dispatched == 0);
}

TEST_CASE("h2/engine: a connection error emits exactly one GOAWAY", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    append_frame(in, H2FrameType::Data, 0, 0, "x"); // DATA on stream 0: PROTOCOL_ERROR
    transport->push(std::move(in));

    auto dispatcher = [](RequestPtr, ResponsePtr, SslHandle) {};
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    // go_away() queues the frame; the teardown write must carry it as-is rather
    // than appending a second one (RFC 9113 §6.8 also forbids a later GOAWAY
    // from increasing its last stream id).
    CHECK(count_frames(transport->written(), H2FrameType::Goaway) == 1);
}

TEST_CASE("h2/engine: a regular field name must be an HTTP token", "[h2]") {
    auto block = request_block();
    hpack_append_literal(block, "bad name", "v");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: a field value may not carry a non-CRLF control byte", "[h2]") {
    auto block = request_block();
    hpack_append_literal(block, "x-bad", std::string{"a\x01b", 3});
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: :method must be a token", "[h2]") {
    auto block = request_block("GE T");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: :path must be origin-form or *", "[h2]") {
    for (const std::string path : {"a/b", "/a#frag", "/a b", "http://x/y"}) {
        INFO("path: " << path);
        auto block = request_block("GET", path);
        const auto out = run_headers(block);
        REQUIRE(out.completed);
        CHECK_FALSE(out.dispatched);
        CHECK(out.rst_protocol_error);
    }
    // "*" is legal for OPTIONS.
    const auto star = run_headers(request_block("OPTIONS", "*"));
    REQUIRE(star.completed);
    CHECK(star.dispatched);
}

TEST_CASE("h2/engine: Host must agree with :authority and appear at most once", "[h2]") {
    {
        auto block = request_block();
        hpack_append_literal(block, "host", "other.example");
        const auto out = run_headers(block);
        REQUIRE(out.completed);
        CHECK_FALSE(out.dispatched);
        CHECK(out.rst_protocol_error);
    }
    {
        auto block = request_block();
        hpack_append_literal(block, "host", "example.com");
        hpack_append_literal(block, "host", "example.com");
        const auto out = run_headers(block);
        REQUIRE(out.completed);
        CHECK_FALSE(out.dispatched);
        CHECK(out.rst_protocol_error);
    }
    {
        // The compliant pairing is accepted and :authority wins.
        auto block = request_block();
        hpack_append_literal(block, "host", "example.com");
        const auto out = run_headers(block);
        REQUIRE(out.completed);
        CHECK(out.dispatched);
    }
}

// S2: an early response must return the flow-control credit for a body the
// handler never read. The peer spends its whole receive window on the body; if
// the engine keeps that credit until END_STREAM, the peer can never send
// END_STREAM (its window is zero) and every stream on the connection stalls
// until the idle timeout.
TEST_CASE("h2/engine: an early response returns the unread body's flow-control credit", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    // Keep the peer open until the handler has answered; otherwise the read loop
    // observes EOF and tears the connection down before the handler runs.
    transport->hold_open();

    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += post_headers_frame(1, /*end_stream=*/false, "early");
    // Exactly the protocol's initial window: 3 full DATA frames + one short one.
    std::size_t left = 65535;
    while (left > 0) {
        const std::size_t n = std::min<std::size_t>(left, 16384);
        in += data_frame(1, std::string(n, 'x'));
        left -= n;
    }
    transport->push(std::move(in));

    auto dispatcher = [&](std::shared_ptr<Request>, std::shared_ptr<ResponseWriter> res,
                          SslHandle) -> asio::awaitable<void> {
        // Let the read loop deliver the whole body into the Body channel before
        // answering: the bytes are then "delivered but unconsumed" when
        // handler_finished runs, which is the deadlock shape.
        co_await park_briefly();
        co_await res->status(status::unauthorized).async_send("denied", asio::use_awaitable);
        transport->release(); // let the engine observe EOF and finish
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    // Both windows were exhausted; the engine must hand the credit back. The
    // stream credit is needed for the peer to finish this request, the
    // connection credit for every other stream on the connection.
    CHECK(has_window_update(transport->written(), 0));
    CHECK(has_window_update(transport->written(), 1));
    CHECK_FALSE(has_goaway(transport->written(), codec::H2_FLOW_CONTROL_ERROR));
}

TEST_CASE("h2/engine: a request without :authority or Host is malformed", "[h2]") {
    std::string block;
    hpack_append_literal(block, ":method", "GET");
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", "/");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: a Host field satisfies the authority requirement", "[h2]") {
    std::string block;
    hpack_append_literal(block, ":method", "GET");
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", "/");
    hpack_append_literal(block, "host", "example.com");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK(out.dispatched);
}

TEST_CASE("h2/engine: a plain CONNECT must be authority-form", "[h2]") {
    // RFC 9113 §8.3.1: :scheme and :path are omitted for CONNECT.
    std::string block;
    hpack_append_literal(block, ":method", "CONNECT");
    hpack_append_literal(block, ":authority", "example.com:443");
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", "/");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: a plain CONNECT without :authority is malformed", "[h2]") {
    std::string block;
    hpack_append_literal(block, ":method", "CONNECT");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK_FALSE(out.dispatched);
    CHECK(out.rst_protocol_error);
}

TEST_CASE("h2/engine: an unimplemented :protocol is dispatched like the Go server", "[h2]") {
    // With SETTINGS_ENABLE_CONNECT_PROTOCOL advertised, Go's x/net/http2 hands
    // an extended CONNECT for any :protocol to the application (the handler sees
    // ":protocol"); it does not answer 501 at the framing layer. This engine
    // dispatches it as an ordinary CONNECT for the same reason.
    std::string block;
    hpack_append_literal(block, ":method", "CONNECT");
    hpack_append_literal(block, ":protocol", "foo");
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", "/x");
    hpack_append_literal(block, ":authority", "example.com");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK(out.dispatched);
    CHECK_FALSE(out.rst_protocol_error);
}

TEST_CASE("h2/engine: an extended CONNECT may take its authority from Host", "[h2]") {
    // Go's newWriterAndRequest() falls back to the Host field when :authority is
    // absent; an extended CONNECT is held to the same rule.
    std::string block;
    hpack_append_literal(block, ":method", "CONNECT");
    hpack_append_literal(block, ":protocol", "foo");
    hpack_append_literal(block, ":scheme", "https");
    hpack_append_literal(block, ":path", "/x");
    hpack_append_literal(block, "host", "example.com");
    const auto out = run_headers(block);
    REQUIRE(out.completed);
    CHECK(out.dispatched);
}

TEST_CASE("h2/engine: a body write without a response head is rejected", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    std::string in{codec::kH2ClientPreface};
    append_frame(in, H2FrameType::Settings, 0, 0, "");
    in += headers_frame(1, /*end_stream=*/true);
    transport->push(std::move(in));

    error_code finish_ec;
    auto dispatcher = [&finish_ec](RequestPtr, ResponsePtr res, SslHandle) -> asio::awaitable<void> {
        auto [ec] = co_await res->async_finish("x", asio::as_tuple(asio::use_awaitable));
        finish_ec = ec;
    };
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, EngineLimits{});
    REQUIRE(run_on(ctx, run_engine(*engine, dispatcher)));

    CHECK(finish_ec == asio::error::invalid_argument);
    // A stream may not begin with DATA: nothing may precede the response head.
    CHECK(count_frames(transport->written(), H2FrameType::Data) == 0);
}

TEST_CASE("h2/engine: the h2c replayed request drops HTTP/1.1-only fields", "[h2]") {
    asio::io_context ctx;
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    EngineLimits limits;
    limits.idle_timeout = std::chrono::seconds(0);

    Headers headers;
    headers.add_lower("host", "example.com");
    headers.add_lower("connection", "Upgrade, HTTP2-Settings");
    headers.add_lower("upgrade", "h2c");
    headers.add_lower("http2-settings", "AAMAAABkAAQAAP__");
    headers.add_lower("x-keep", "v");

    std::shared_ptr<Request> seen;
    CallbackHandler dispatcher = [&seen](RequestPtr req, ResponsePtr, SslHandle, HandlerCompletion done) {
        seen = std::move(req);
        std::move(done)();
    };
    bool finished = false;
    auto engine = std::make_shared<Http2Engine<MockTransport>>(transport, limits);
    engine->run_h2c(std::move(dispatcher), std::string{}, Method::Get, "GET", "/", std::move(headers), std::string{},
                    std::string{codec::kH2ClientPreface}, {}, {}, {}, [&finished] { finished = true; });

    ctx.restart();
    ctx.run_for(std::chrono::milliseconds(200));

    REQUIRE(seen);
    CHECK(seen->header("host").value_or("") == "example.com");
    CHECK_FALSE(seen->headers().contains("connection"));
    CHECK_FALSE(seen->headers().contains("upgrade"));
    CHECK_FALSE(seen->headers().contains("http2-settings"));
    CHECK(seen->header("x-keep").value_or("") == "v");
    CHECK(finished);
}

TEST_CASE("core: :path origin-form and asterisk-form validation", "[core][path]") {
    // Shared by the h2 and h3 servers (and mirrored by the clients): the value
    // is the URI path/query, so no fragment, no SP/DEL/backslash or other
    // control; "*" is the RFC 9113 §8.3.1 asterisk-form.
    CHECK_FALSE(valid_pseudo_path(""));
    CHECK(valid_pseudo_path("/"));
    CHECK(valid_pseudo_path("/a/b?c=d"));
    CHECK(valid_pseudo_path("*"));
    CHECK_FALSE(valid_pseudo_path("a"));
    CHECK_FALSE(valid_pseudo_path("/a b"));
    CHECK_FALSE(valid_pseudo_path("/a\\b"));
    CHECK_FALSE(valid_pseudo_path("/a#frag"));
    CHECK_FALSE(valid_pseudo_path("/a\tb"));
    CHECK_FALSE(valid_pseudo_path(std::string_view{"/a\x7f", 3}));
}
