// WebSocket frame codec / UTF-8 / masking (assertions preserved).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <simple_http/proto/websocket_frame.h>

using namespace simple_http;

namespace {

std::string client_frame(WebSocketOpcode opcode, std::string_view payload) {
    static constexpr unsigned char kMask[4] = {0x11, 0x22, 0x33, 0x44};
    const std::size_t n = payload.size();
    std::string frame;
    frame.push_back(static_cast<char>(0x80 | static_cast<unsigned char>(opcode)));
    if (n < 126) {
        frame.push_back(static_cast<char>(0x80 | n));
    } else if (n < 65536) {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((n >> 8) & 0xFF));
        frame.push_back(static_cast<char>(n & 0xFF));
    } else {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<char>((n >> (8 * i)) & 0xFF));
        }
    }
    frame.append(reinterpret_cast<const char *>(kMask), 4);
    for (std::size_t i = 0; i < n; ++i) {
        frame.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ kMask[i % 4]));
    }
    return frame;
}

std::string ws_client_frame(WebSocketOpcode opcode, std::string_view payload, bool fin = true,
                            const unsigned char (&mask)[4] = {0x37, 0xfa, 0x21, 0x3d}, bool rsv1 = false) {
    std::string out;
    const std::uint8_t flags = (fin ? 0x80 : 0x00) | (rsv1 ? 0x40 : 0x00) | static_cast<unsigned char>(opcode);
    out.push_back(static_cast<char>(flags));
    if (payload.size() <= 125) {
        out.push_back(static_cast<char>(0x80 | static_cast<unsigned char>(payload.size())));
    } else if (payload.size() <= 0xFFFF) {
        out.push_back(static_cast<char>(0x80 | 126));
        out.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
        out.push_back(static_cast<char>(payload.size() & 0xFF));
    } else {
        out.push_back(static_cast<char>(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<char>((payload.size() >> shift) & 0xFF));
        }
    }
    out.append(reinterpret_cast<const char *>(mask), 4);
    std::string masked{payload};
    websocket_unmask(masked.data(), masked.size(), mask);
    out.append(masked);
    return out;
}

std::string hex_of(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : bytes) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

} // namespace

TEST_CASE("ws/handshake: the RFC 6455 accept key", "[ws]") {
    // RFC 6455 §1.3 example.
    CHECK(websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    // Another key: the digest changes with the nonce.
    CHECK(websocket_accept_key("x3JJHMbDL1EzLkh9GBhXDw==") == "HSmrc0sMlYUkAGmm5OPpG2HaGWk=");
    CHECK(websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") != websocket_accept_key("different"));
}

TEST_CASE("ws/mask: unmasking in place, byte for byte", "[ws]") {
    // The 8-byte fast path and the byte-wise tail must agree with plain XOR.
    for (std::size_t len : {0u, 1u, 2u, 3u, 4u, 7u, 8u, 9u, 15u, 16u, 17u, 1024u}) {
        std::string data;
        for (std::size_t i = 0; i < len; ++i)
            data.push_back(static_cast<char>(i * 7 + 3));

        const unsigned char key[4] = {0x37, 0xFA, 0x21, 0x3D};
        std::string masked = data;
        websocket_unmask(masked.data(), masked.size(), key);

        std::string expected = data;
        for (std::size_t i = 0; i < expected.size(); ++i) {
            expected[i] = static_cast<char>(static_cast<unsigned char>(expected[i]) ^ key[i % 4]);
        }
        CHECK(masked == expected);

        websocket_unmask(masked.data(), masked.size(), key); // and back
        CHECK(masked == data);
    }

    // An all-zero key is a no-op; an all-0xFF key flips every byte.
    const unsigned char zero[4] = {0, 0, 0, 0};
    std::string plain = "hello world";
    std::string copy = plain;
    websocket_unmask(copy.data(), copy.size(), zero);
    CHECK(copy == plain);

    const unsigned char ones[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    websocket_unmask(copy.data(), copy.size(),
                     ones); // XOR with all ones flips every bit
    for (std::size_t i = 0; i < copy.size(); ++i) {
        CHECK(static_cast<unsigned char>(copy[i]) == (static_cast<unsigned char>(plain[i]) ^ 0xFF));
    }

    // High-bit bytes must not sign-extend (they would flip the wrong bits).
    const unsigned char key[4] = {0x80, 0x01, 0xFE, 0x7F};
    std::string high = "\x80\xFF\x00\x7F";
    const std::string high_original = high;
    websocket_unmask(high.data(), high.size(), key);
    websocket_unmask(high.data(), high.size(), key);
    CHECK(high == high_original);
}

// --- frame encoding ----------------------------------------------------------

TEST_CASE("ws/encode: length framing boundaries", "[ws]") {
    auto header_for = [](std::uint64_t len) {
        char buf[10] = {};
        const std::size_t n = websocket_encode_header(buf, WebSocketOpcode::Binary, len);
        return std::string{buf, n};
    };

    CHECK(hex_of(header_for(0)) == "8200"); // FIN|binary, 7-bit length 0
    CHECK(hex_of(header_for(125)) == "827d");
    CHECK(hex_of(header_for(126)) == "827e007e"); // 16-bit form
    CHECK(hex_of(header_for(0xFFFF)) == "827effff");
    CHECK(hex_of(header_for(0x10000)) == "827f0000000000010000"); // 64-bit form

    // Control opcodes share the framing.
    char buf[10] = {};
    CHECK(websocket_encode_header(buf, WebSocketOpcode::Ping, 0) == 2);
    CHECK(hex_of(std::string{buf, 2}) == "8900");
    CHECK(hex_of(std::string{buf, websocket_encode_header(buf, WebSocketOpcode::Close, 2)}) == "8802");
}

TEST_CASE("ws/encode: frames round-trip through the parser", "[ws]") {
    const std::string payload = "payload with \x01\x02 binary bytes";
    for (auto opcode : {WebSocketOpcode::Text, WebSocketOpcode::Binary}) {
        const std::string frame = client_frame(opcode, payload);
        WebSocketFrameParser parser;
        parser.append(frame);
        WebSocketFrame out;
        REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
        CHECK(out.opcode == opcode);
        CHECK(out.fin);
        CHECK(out.payload == payload);
    }

    const std::string close = client_frame(WebSocketOpcode::Close, websocket_close_payload(1001));
    WebSocketFrameParser parser;
    parser.append(close);
    WebSocketFrame out;
    REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
    CHECK(out.opcode == WebSocketOpcode::Close);
    CHECK(out.payload == websocket_close_payload(1001)); // the two helpers agree
    CHECK(hex_of(websocket_close_payload(1000)) == "03e8");
    CHECK(hex_of(websocket_close_payload(1001)) == "03e9");
}

// --- frame parsing -----------------------------------------------------------

TEST_CASE("ws/parser: incremental input and several frames per buffer", "[ws]") {
    const std::string a = client_frame(WebSocketOpcode::Text, "first");
    const std::string b = client_frame(WebSocketOpcode::Binary, "second");
    const std::string two = a + b;

    {
        WebSocketFrameParser parser;
        parser.append(two);
        WebSocketFrame out;
        REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
        CHECK(out.payload == "first");
        REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
        CHECK(out.opcode == WebSocketOpcode::Binary);
        CHECK(out.payload == "second");
    }
    {
        // One byte at a time, with the frame split across calls.
        WebSocketFrameParser parser;
        WebSocketFrame out;
        for (std::size_t i = 0; i + 1 < two.size(); ++i) {
            parser.append(std::string_view{two}.substr(i, 1));
            const auto status = parser.next(out);
            if (status == WebSocketFrameParser::Status::Frame) {
                CHECK(out.payload == "first");
            } else {
                REQUIRE(status == WebSocketFrameParser::Status::NeedMore);
            }
        }
        parser.append(std::string_view{two}.substr(two.size() - 1));
        // The first frame already came out; the remainder completes the second.
        while (parser.next(out) == WebSocketFrameParser::Status::NeedMore) {
        }
        CHECK(out.payload == "second");
    }
}

TEST_CASE("ws/parser: client frames arrive masked", "[ws]") {
    const std::string framed = ws_client_frame(WebSocketOpcode::Text, "masked hello");
    WebSocketFrameParser parser;
    parser.append(framed);
    WebSocketFrame out;
    REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
    CHECK(out.opcode == WebSocketOpcode::Text);
    CHECK(out.payload == "masked hello"); // the parser unmasks for us
}

TEST_CASE("ws/parser: a partial payload is delivered once across reads", "[ws]") {
    // A continuation frame carrying a 3-octet UTF-8 codepoint whose last octet
    // arrives in a second read. next() re-parses the same in-flight frame on
    // every call; it must keep the partial-delivery offset rather than reset it,
    // or take_partial_payload() re-delivers (and the caller re-validates) the
    // whole prefix each time — which rejected valid fragmented text messages.
    const std::string frame = client_frame(WebSocketOpcode::Continuation, "\xe2\x82\xac");
    REQUIRE(frame.size() == 9); // 2 header + 4 mask key + 3 payload

    WebSocketFrameParser parser;
    WebSocketFrame out;
    parser.append(std::string_view{frame}.substr(0, 7)); // header + key + 1 payload octet
    REQUIRE(parser.next(out) == WebSocketFrameParser::Status::NeedMore);
    auto partial = parser.take_partial_payload();
    CHECK(partial.first);
    REQUIRE(partial.bytes.size() == 1);
    CHECK(static_cast<unsigned char>(partial.bytes[0]) == 0xE2);

    parser.append(std::string_view{frame}.substr(7)); // the remaining two octets
    REQUIRE(parser.next(out) == WebSocketFrameParser::Status::Frame);
    CHECK(out.opcode == WebSocketOpcode::Continuation);
    CHECK(out.payload == std::string{"\xe2\x82\xac"});
    CHECK(out.already_delivered == 1); // the caller skips the octet it already saw
}

TEST_CASE("ws/parser: protocol violations are errors, not data", "[ws]") {
    {
        // A non-final control frame (RFC 6455 §5.5).
        WebSocketFrameParser parser;
        parser.append(ws_client_frame(WebSocketOpcode::Ping, "x", /*fin=*/false));
        WebSocketFrame out;
        CHECK(parser.next(out) == WebSocketFrameParser::Status::Error);
    }
    {
        // A control frame payload above 125 octets.
        WebSocketFrameParser parser;
        parser.append(ws_client_frame(WebSocketOpcode::Ping, std::string(126, 'p')));
        WebSocketFrame out;
        CHECK(parser.next(out) == WebSocketFrameParser::Status::Error);
    }
    {
        // An unknown opcode.
        WebSocketFrameParser parser;
        parser.append(ws_client_frame(static_cast<WebSocketOpcode>(0x3), "x"));
        WebSocketFrame out;
        CHECK(parser.next(out) == WebSocketFrameParser::Status::Error);
    }
    {
        // A payload larger than the configured bound: refused as soon as the
        // length is known, without waiting for the body to arrive.
        WebSocketFrameParser parser{/*max_payload=*/16};
        std::string header;
        char buf[10] = {};
        header.append(buf, websocket_encode_header(buf, WebSocketOpcode::Binary, 1024));
        parser.append(header); // length only, no payload
        WebSocketFrame out;
        CHECK(parser.next(out) == WebSocketFrameParser::Status::TooLarge);
    }
}

// --- the message layer over a mock transport ---------------------------------

TEST_CASE("ws: incremental UTF-8 validation", "[ws][utf8]") {
    using octets = std::string;

    auto valid = [](std::string_view s) {
        Utf8Validator v;
        return v.feed(s) && v.complete();
    };

    // ASCII-only runs, including a long one that exercises the 8-octet fast path.
    CHECK(valid(""));
    CHECK(valid("hello"));
    CHECK(valid(octets(1024, 'x')));
    CHECK(valid(octets(100, 'a') + " " + octets(100, '\t')));

    // Valid multi-byte sequences.
    CHECK(valid(octets("\xC3\xA9")));                 // é
    CHECK(valid(octets("\xE2\x82\xAC")));             // €
    CHECK(valid(octets("\xF0\x90\x8D\x88")));         // U+10348
    CHECK(valid("a" + octets("\xE2\x82\xAC") + "b")); // UTF-8 around ASCII

    // A sequence split across feed() calls carries its state between them.
    Utf8Validator frag;
    CHECK(frag.feed(octets("\xE2\x82")));
    CHECK_FALSE(frag.complete());
    CHECK(frag.feed(octets("\xAC-tail")));
    CHECK(frag.complete());

    // Feed boundaries never split the ASCII fast path across a sequence start:
    // the lead byte after an ASCII run is where the state machine takes over.
    Utf8Validator split_ascii;
    CHECK(split_ascii.feed(octets("abc\xC3")));
    CHECK(split_ascii.feed(octets("")));
    CHECK_FALSE(split_ascii.complete());
    CHECK(split_ascii.feed(octets("\xA9")));
    CHECK(split_ascii.complete());

    // Rejected: stray continuation / overlong lead bytes at a boundary.
    CHECK_FALSE(valid(octets("\x80")));
    CHECK_FALSE(valid(octets("\xBF")));
    CHECK_FALSE(valid(octets("\xC0\xAF"))); // overlong 2-byte
    CHECK_FALSE(valid("x\xC1\x81"));        // overlong mid-string

    // Rejected: overlong 3-byte, surrogates, and beyond U+10FFFF.
    CHECK_FALSE(valid(octets("\xE0\x80\x80")));     // overlong €-shaped
    CHECK_FALSE(valid(octets("\xED\xA0\x80")));     // U+D800 surrogate
    CHECK_FALSE(valid(octets("\xED\xBF\xBF")));     // U+DFFF surrogate
    CHECK_FALSE(valid(octets("\xF0\x80\x80\x80"))); // overlong 4-byte
    CHECK_FALSE(valid(octets("\xF4\x90\x80\x80"))); // U+110000
    CHECK_FALSE(valid(octets("\xF5\x80\x80\x80"))); // invalid lead

    // Rejected: continuation bytes out of the allowed window.
    CHECK_FALSE(valid("\xC3" + octets("\x40")));         // continuation < 0x80
    CHECK_FALSE(valid("\xF0" + octets("\x8F\x80\x80"))); // first continuation < 0x90
    CHECK_FALSE(valid("\xE2" + octets("\xBF\x40")));     // last continuation < 0x80

    // Truncated sequences: feed() stays pending until complete() is asked.
    Utf8Validator truncated;
    CHECK(truncated.feed(octets("\xE2\x82")));
    CHECK_FALSE(truncated.complete());
}

// --- ping & close-with-code on the handle ------------------------------------

TEST_CASE("ws: client mask keys come from the CSPRNG", "[ws]") {
    unsigned char a[4]{};
    unsigned char b[4]{};
    REQUIRE(websocket_fill_mask_key(a));
    REQUIRE(websocket_fill_mask_key(b));
    // std::rand() with a seeded/global sequence can repeat; RAND_bytes must not.
    CHECK(std::memcmp(a, b, sizeof a) != 0);
}

TEST_CASE("ws/codec: a 64-bit payload length with the high bit set is rejected", "[ws][ws-codec]") {
    WebSocketFrameParser parser(std::numeric_limits<std::uint64_t>::max(), /*expect_masked=*/true,
                                /*allow_rsv1=*/false);
    std::string bytes;
    bytes.push_back(static_cast<char>(0x82));       // FIN + binary
    bytes.push_back(static_cast<char>(0x80 | 127)); // masked, 64-bit length
    for (int i = 0; i < 8; ++i) {
        bytes.push_back(static_cast<char>(0xFF));
    }
    bytes.append("\x01\x02\x03\x04", 4); // mask key
    parser.append(bytes);

    WebSocketFrame frame;
    WebSocketFrameParser::Status status = WebSocketFrameParser::Status::NeedMore;
    bool threw = false;
    try {
        status = parser.next(frame);
    } catch (const std::exception &) {
        threw = true;
    }
    CHECK_FALSE(threw);
    CHECK(status == WebSocketFrameParser::Status::Error);
}
