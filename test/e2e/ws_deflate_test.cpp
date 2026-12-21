// permessage-deflate (RFC 7692): negotiation, codec, and an h1 server e2e.

#include <simple_http.h>

#include "../support/ws_test_support.h"

#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

int g_failures = 0;

void check(bool condition, const char *what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

template <class Stream> http::capy::task<bool> write_all(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, written] = co_await stream.write_some(http::capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || written == 0) {
            co_return false;
        }
        bytes.remove_prefix(written);
    }
    co_return true;
}

template <class Stream> http::capy::task<bool> read_byte(Stream &stream, char &out) {
    auto [ec, n] = co_await stream.read_some(http::capy::mutable_buffer(&out, 1));
    co_return !ec && n == 1;
}

// Strips the RFC 7692 sync-flush marker from a complete compressed message.
std::optional<std::string> deflate_message(http::WebSocketDeflater &deflater, std::string_view plain, bool reset) {
    std::string out;
    bool compressed = false;
    if (!deflater.compress(plain, out, reset, compressed)) {
        return std::nullopt;
    }
    return out;
}

std::optional<std::string> inflate_message(http::WebSocketInflater &inflater, std::string_view compressed, bool reset) {
    std::string out;
    if (inflater.feed(compressed, out, 1 << 20) != http::WebSocketInflateStatus::Ok) {
        return std::nullopt;
    }
    if (inflater.finish(out, 1 << 20, reset) != http::WebSocketInflateStatus::Ok) {
        return std::nullopt;
    }
    return out;
}

void test_negotiation() {
    {
        auto cfg = http::websocket_parse_deflate_offer("permessage-deflate");
        check(cfg.has_value() && cfg->enabled, "bare offer accepted");
        check(cfg && cfg->server_window_bits == 15 && cfg->client_window_bits == 15, "bare offer defaults");
        check(cfg && http::websocket_deflate_response_value(*cfg) == "permessage-deflate", "bare response value");
    }
    {
        auto cfg = http::websocket_parse_deflate_offer("permessage-deflate; client_max_window_bits");
        check(cfg && cfg->enabled && cfg->client_window_bits == 15, "bare client_max_window_bits");
        check(cfg && !cfg->echo_client_window_bits, "bare client_max_window_bits not echoed");
    }
    {
        auto cfg = http::websocket_parse_deflate_offer(
            "permessage-deflate; client_no_context_takeover; server_no_context_takeover");
        check(cfg && cfg->client_no_context_takeover && cfg->server_no_context_takeover, "no context takeover flags");
        check(cfg && http::websocket_deflate_response_value(*cfg) ==
                         "permessage-deflate; server_no_context_takeover; client_no_context_takeover",
              "no context takeover response");
    }
    {
        auto cfg = http::websocket_parse_deflate_offer(
            "permessage-deflate; server_max_window_bits=10; client_max_window_bits=12");
        check(cfg && cfg->server_window_bits == 10 && cfg->client_window_bits == 12, "window bits accepted");
        check(cfg && cfg->client_offered_server_window_bits && cfg->echo_client_window_bits, "window bits echo flags");
        const std::string value = cfg ? http::websocket_deflate_response_value(*cfg) : std::string{};
        check(value == "permessage-deflate; server_max_window_bits=10; client_max_window_bits=12",
              "window bits response");
    }
    // Declined offers: the upgrade continues uncompressed.
    check(!http::websocket_parse_deflate_offer("").has_value(), "empty offer declined");
    check(!http::websocket_parse_deflate_offer("x-webkit-deflate-frame").has_value(), "unknown extension declined");
    check(!http::websocket_parse_deflate_offer("permessage-deflate; server_max_window_bits=8").has_value(),
          "window bits 8 declined");
    check(!http::websocket_parse_deflate_offer("permessage-deflate; server_max_window_bits=16").has_value(),
          "window bits 16 declined");
    check(!http::websocket_parse_deflate_offer("permessage-deflate; server_no_context_takeover=1").has_value(),
          "value on valueless parameter declined");
    check(!http::websocket_parse_deflate_offer("permessage-deflate; unknown_param").has_value(),
          "unknown parameter declined");
    check(
        !http::websocket_parse_deflate_offer("permessage-deflate; client_max_window_bits=10; client_max_window_bits=11")
             .has_value(),
        "duplicate parameter declined");
    // Alternative offers: the first malformed one is skipped.
    {
        auto cfg = http::websocket_parse_deflate_offer(
            "permessage-deflate; server_max_window_bits=8, permessage-deflate; client_max_window_bits=11");
        check(cfg && cfg->client_window_bits == 11, "later valid alternative accepted");
    }
    check(http::websocket_deflate_response_value(http::WebSocketDeflateConfig{}).empty(),
          "disabled response value empty");
}

void test_codec() {
    {
        http::WebSocketDeflater deflater(15);
        http::WebSocketInflater inflater(15);
        check(deflater.ok() && inflater.ok(), "codec initialises");

        const std::string first(2000, 'a');
        auto compressed = deflate_message(deflater, first, false);
        check(compressed.has_value() && compressed->size() < first.size(), "text compresses");
        auto plain = compressed ? inflate_message(inflater, *compressed, false) : std::nullopt;
        check(plain && *plain == first, "round trip");

        // Context takeover: the second message decodes on the same stream.
        const std::string second(500, 'a');
        auto compressed2 = deflate_message(deflater, second, false);
        auto plain2 = compressed2 ? inflate_message(inflater, *compressed2, false) : std::nullopt;
        check(plain2 && *plain2 == second, "context takeover second message");
        check(!compressed2->empty(), "context takeover second payload non-empty");
    }
    {
        // Empty messages are never compressed.
        http::WebSocketDeflater deflater(15);
        std::string out;
        bool compressed = true;
        check(deflater.compress("", out, false, compressed), "empty compress succeeds");
        check(!compressed && out.empty(), "empty message not compressed");

        // The stream is still usable afterwards.
        auto next = deflate_message(deflater, "after empty", false);
        check(next.has_value() && !next->empty(), "compress after empty");
    }
    {
        // No context takeover: both sides reset every message.
        http::WebSocketDeflater deflater(15);
        http::WebSocketInflater inflater(15);
        for (int i = 0; i < 3; ++i) {
            const std::string text = "no takeover " + std::to_string(i);
            auto compressed = deflate_message(deflater, text, true);
            auto plain = compressed ? inflate_message(inflater, *compressed, true) : std::nullopt;
            check(plain && *plain == text, "no context takeover round trip");
        }
    }
    {
        // Fragmented delivery: feed the compressed bytes in pieces.
        http::WebSocketDeflater deflater(15);
        http::WebSocketInflater inflater(15);
        const std::string text = "fragmented compressed payload with \xe4\xb8\xad\xe6\x96\x87";
        auto compressed = deflate_message(deflater, text, false);
        std::string out;
        bool ok = compressed.has_value();
        if (ok) {
            const std::size_t half = compressed->size() / 2;
            ok = inflater.feed(std::string_view{*compressed}.substr(0, half), out, 1 << 20) ==
                 http::WebSocketInflateStatus::Ok;
            ok = ok && inflater.feed(std::string_view{*compressed}.substr(half), out, 1 << 20) ==
                           http::WebSocketInflateStatus::Ok;
            ok = ok && inflater.finish(out, 1 << 20, false) == http::WebSocketInflateStatus::Ok;
        }
        check(ok && out == text, "fragmented compressed round trip");
    }
    {
        // Bounded output: a zip bomb stops at the budget, not at OOM.
        http::WebSocketDeflater deflater(15);
        http::WebSocketInflater inflater(15);
        const std::string bomb(100000, '\0');
        auto compressed = deflate_message(deflater, bomb, false);
        std::string out;
        const auto status = compressed ? inflater.feed(*compressed, out, 1024) : http::WebSocketInflateStatus::Error;
        check(status == http::WebSocketInflateStatus::Overflow, "inflate output bounded");
    }
    {
        http::WebSocketInflater inflater(15);
        std::string out;
        const std::string garbage("\xff\xff\xff\xff", 4);
        check(inflater.feed(garbage, out, 1 << 20) == http::WebSocketInflateStatus::Error,
              "malformed deflate rejected");
    }
}

// --- e2e -------------------------------------------------------------------

struct Outcome {
    bool started = false;
    bool handshake_ok = false;
    bool text_ok = false;
    bool binary_ok = false;
    bool empty_ok = false;
    bool malformed_close_ok = false;
};

std::string encode_client_frame(http::WebSocketOpcode opcode, std::string_view payload, bool rsv1) {
    const unsigned char mask[4] = {0x12, 0x34, 0x56, 0x78};
    std::array<char, 10> header{};
    const std::size_t header_size = http::websocket_encode_header(header.data(), opcode, payload.size(), rsv1);
    std::string frame(header.data(), header_size);
    frame[1] = static_cast<char>(static_cast<unsigned char>(frame[1]) | 0x80U);
    frame.append(reinterpret_cast<const char *>(mask), sizeof(mask));
    std::string masked(payload);
    http::websocket_unmask(masked.data(), masked.size(), mask);
    frame.append(masked);
    return frame;
}

template <class Stream>
http::capy::task<std::optional<http::WebSocketFrame>> next_server_frame(Stream &stream,
                                                                        http::WebSocketFrameParser &parser) {
    for (;;) {
        http::WebSocketFrame frame;
        const auto status = parser.next(frame);
        if (status == http::WebSocketFrameParser::Status::Frame) {
            co_return frame;
        }
        if (status == http::WebSocketFrameParser::Status::Error) {
            co_return std::nullopt;
        }
        std::array<char, 4096> buffer{};
        auto [ec, n] = co_await stream.read_some(http::capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return std::nullopt;
        }
        parser.append(buffer.data(), n);
    }
}

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, Outcome &out) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        ioc.stop();
        co_return;
    }
    out.started = true;

    std::string handshake = "GET /echo HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                            "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n\r\n";
    if (!co_await write_all(socket, handshake)) {
        ioc.stop();
        co_return;
    }

    std::string response;
    for (;;) {
        char byte = 0;
        if (!co_await read_byte(socket, byte)) {
            ioc.stop();
            co_return;
        }
        response.push_back(byte);
        if (response.size() >= 4 && response.compare(response.size() - 4, 4, "\r\n\r\n") == 0) {
            break;
        }
        if (response.size() > 8192) {
            ioc.stop();
            co_return;
        }
    }
    out.handshake_ok = response.find("HTTP/1.1 101") == 0 &&
                       response.find("sec-websocket-extensions: permessage-deflate") != std::string::npos;
    if (!out.handshake_ok) {
        ioc.stop();
        co_return;
    }

    http::WebSocketFrameParser parser(16 * 1024 * 1024, /*expect_masked=*/false, /*allow_rsv1=*/true);
    // Client -> server and server -> client streams both keep context takeover
    // (the offer did not request either no_context_takeover).
    http::WebSocketDeflater deflater(15);
    http::WebSocketInflater inflater(15);

    // 1. Compressed text message with RSV1.
    {
        const std::string text = "hello compressed websocket";
        auto compressed = deflate_message(deflater, text, false);
        if (!compressed ||
            !co_await write_all(socket, encode_client_frame(http::WebSocketOpcode::Text, *compressed, true))) {
            ioc.stop();
            co_return;
        }
        auto frame = co_await next_server_frame(socket, parser);
        std::optional<std::string> plain;
        if (frame && frame->opcode == http::WebSocketOpcode::Text && frame->rsv1) {
            plain = inflate_message(inflater, frame->payload, false);
        }
        out.text_ok = plain && *plain == text;
        if (!out.text_ok) {
            ioc.stop();
            co_return;
        }
    }

    // 2. Compressed binary message; context takeover must continue.
    {
        const std::string binary("binary\x00\x01\xff", 9);
        auto compressed = deflate_message(deflater, binary, false);
        if (!compressed ||
            !co_await write_all(socket, encode_client_frame(http::WebSocketOpcode::Binary, *compressed, true))) {
            ioc.stop();
            co_return;
        }
        auto frame = co_await next_server_frame(socket, parser);
        std::optional<std::string> plain;
        if (frame && frame->opcode == http::WebSocketOpcode::Binary && frame->rsv1) {
            plain = inflate_message(inflater, frame->payload, false);
        }
        out.binary_ok = plain && *plain == binary;
        if (!out.binary_ok) {
            ioc.stop();
            co_return;
        }
    }

    // 3. Empty message: sent uncompressed, echoed uncompressed (no RSV1).
    if (!co_await write_all(socket, encode_client_frame(http::WebSocketOpcode::Text, {}, false))) {
        ioc.stop();
        co_return;
    }
    {
        auto frame = co_await next_server_frame(socket, parser);
        out.empty_ok = frame && frame->opcode == http::WebSocketOpcode::Text && !frame->rsv1 && frame->payload.empty();
        if (!out.empty_ok) {
            ioc.stop();
            co_return;
        }
    }

    // 4. Malformed compressed payload closes with 1002.
    {
        const std::string garbage("\xff\xff\xff\xff", 4);
        if (!co_await write_all(socket, encode_client_frame(http::WebSocketOpcode::Text, garbage, true))) {
            ioc.stop();
            co_return;
        }
        auto frame = co_await next_server_frame(socket, parser);
        if (frame && frame->opcode == http::WebSocketOpcode::Close && frame->payload.size() >= 2) {
            const auto code = static_cast<std::uint16_t>((static_cast<unsigned char>(frame->payload[0]) << 8) |
                                                         static_cast<unsigned char>(frame->payload[1]));
            out.malformed_close_ok = code == http::websocket_close::protocol_error;
        }
    }

    socket.close();
    ioc.stop();
}

http::Task echo_handler(http::Request &, http::WebSocket &ws) {
    for (;;) {
        auto [ec, message] = co_await ws.read();
        if (ec || !message.has_value()) {
            break;
        }
        const auto write_ec = message->text ? co_await ws.write_text(std::move(message->data))
                                            : co_await ws.write_binary(std::move(message->data));
        if (write_ec) {
            break;
        }
    }
}

void test_server_e2e() {
    http::ServerConfig config;
    config.h1_limits.websocket_compression = true;

    http::Server server(config);
    http::ws_test::ws(server.router(), "/echo", echo_handler);
    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        ++g_failures;
        return;
    }

    corosio::io_context ioc(1);
    Outcome outcome;
    http::capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), outcome));
    ioc.run();
    server.stop();

    check(outcome.started, "e2e client connected");
    check(outcome.handshake_ok, "e2e handshake negotiated permessage-deflate");
    check(outcome.text_ok, "e2e compressed text round trip");
    check(outcome.binary_ok, "e2e compressed binary round trip");
    check(outcome.empty_ok, "e2e empty message not compressed");
    check(outcome.malformed_close_ok, "e2e malformed deflate closed 1002");
}

} // namespace

int main() {
    test_negotiation();
    test_codec();
    test_server_e2e();

    if (g_failures != 0) {
        std::fprintf(stderr, "ws_deflate test FAILED (%d)\n", g_failures);
        return 1;
    }
    std::printf("ws_deflate test PASSED\n");
    return 0;
}
