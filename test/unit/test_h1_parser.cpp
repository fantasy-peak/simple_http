// engine/h1: the byte-level head parsers shared by the server's HTTP/1.x engine
// and the client's HTTP/1.1 session.

#include <catch2/catch_test_macros.hpp>
#include <string>

#include "test_support.h"
#include <simple_http/server.h>

using namespace simple_http;
using namespace simple_http::test;

// --- request head ------------------------------------------------------------

TEST_CASE("h1/parser: a plain request head", "[h1]") {
    H1Parser parser;
    parser.feed("GET /a/b?c=d HTTP/1.1\r\nHost: example.com\r\nX-Trace: "
                "abc\r\n\r\nbody-bytes");

    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    const auto &head = parser.head();
    CHECK(head.method == Method::Get);
    CHECK(head.method_token == "GET");
    CHECK(head.target == "/a/b?c=d");
    CHECK(head.version == Version::Http11);
    REQUIRE(head.headers.size() == 2);
    CHECK(head.headers.get("host") == "example.com");
    CHECK(head.headers.get("x-trace") == "abc");
    CHECK(parser.remainder() == "body-bytes");
    CHECK(parser.consumed() ==
          std::string_view{"GET /a/b?c=d HTTP/1.1\r\nHost: example.com\r\nX-Trace: abc\r\n\r\n"}.size());
}

TEST_CASE("h1/parser: absolute-form target is reduced to origin-form", "[h1]") {
    H1Parser parser;
    parser.feed("GET http://example.com/a/b?c=d HTTP/1.1\r\nHost: other\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "/a/b?c=d");
    CHECK(parser.head().authority == "example.com");
    CHECK(parser.head().absolute_form);
}

TEST_CASE("h1/parser: absolute-form without a path becomes /", "[h1]") {
    H1Parser parser;
    parser.feed("GET https://example.com?q=1 HTTP/1.1\r\nHost: x\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "/?q=1");
    CHECK(parser.head().authority == "example.com");
}

TEST_CASE("h1/parser: CONNECT keeps authority-form", "[h1]") {
    H1Parser parser;
    parser.feed("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().method == Method::Connect);
    CHECK(parser.head().target == "example.com:443");
}

TEST_CASE("h1/parser: OPTIONS * is accepted", "[h1]") {
    H1Parser parser;
    parser.feed("OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "*");
}

TEST_CASE("h1/parser: a target that is not origin-form is rejected", "[h1]") {
    for (const std::string_view target : {"example.com", "foo/bar", "https://user@host/x"}) {
        H1Parser parser;
        parser.feed("GET " + std::string{target} + " HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Error);
    }
}

TEST_CASE("h1/parser: incomplete input keeps asking for more", "[h1]") {
    H1Parser parser;
    parser.feed("GET / HTTP/1.1\r\nHost: x");
    CHECK(parser.parse_head() == H1Parser::State::NeedMore);
    CHECK(parser.buffered() == 23); // "GET / HTTP/1.1\r\nHost: x"

    parser.feed("\r\n\r\n");
    CHECK(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().headers.get("host") == "x");
    CHECK(parser.remainder().empty());
}

TEST_CASE("h1/parser: bare LF line endings are tolerated", "[h1]") {
    H1Parser parser;
    parser.feed("POST /x HTTP/1.1\ncontent-length: 3\n\nabc");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().method == Method::Post);
    CHECK(parser.head().headers.get("content-length") == "3");
    CHECK(parser.remainder() == "abc");
}

TEST_CASE("h1/parser: a head that mixes CRLF and LF is rejected", "[h1]") {
    // A front end that splits the head on one line-ending form must not
    // disagree with this parser about where the head ends — that is the
    // request-smuggling differential. Mixed styles are refused outright; pure
    // CRLF and pure LF are still accepted (the test above).
    for (const std::string_view request : {
             "GET / HTTP/1.1\r\nHost: a\r\n\nX: y\r\n\r\n",
             "GET / HTTP/1.1\nHost: a\r\nX: y\r\n\n",
             "GET / HTTP/1.1\r\nHost: a\nX: y\r\n\r\n",
             "GET / HTTP/1.1\nHost: a\r\n\r\n",
         }) {
        H1Parser parser;
        parser.feed(request);
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40007);
    }
}

TEST_CASE("h1/parser: a lone CR inside the head is rejected", "[h1]") {
    H1Parser parser;
    parser.feed("GET / HTTP/1.1\r\nX: a\rb\r\n\r\n");
    CHECK(parser.parse_head() == H1Parser::State::Error);
}

TEST_CASE("h1/parser: feeding one byte at a time finds the head end", "[h1]") {
    const std::string request = "GET /byte HTTP/1.1\r\nHost: h\r\n\r\nrest";
    H1Parser parser;
    for (std::size_t i = 0; i + 1 < request.size(); ++i) {
        parser.feed(std::string_view{request}.substr(i, 1));
        // The head ends at the last of the four CRLF bytes; until then: NeedMore.
        const std::size_t end = request.find("\r\n\r\n");
        if (i < end + 3) {
            REQUIRE(parser.parse_head() == H1Parser::State::NeedMore);
        }
    }
    parser.feed(std::string_view{request}.substr(request.size() - 1));
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "/byte");
    CHECK(parser.remainder() == "rest");
}

TEST_CASE("h1/parser: versions and extension methods", "[h1]") {
    {
        H1Parser parser;
        parser.feed("GET / HTTP/1.0\r\n\r\n");
        REQUIRE(parser.parse_head() == H1Parser::State::Done);
        CHECK(parser.head().version == Version::Http1);
    }
    {
        H1Parser parser;
        parser.feed("PROPFIND /dav HTTP/1.1\r\n\r\n"); // an extension method
        REQUIRE(parser.parse_head() == H1Parser::State::Done);
        CHECK(parser.head().method == Method::Unknown);
        CHECK(parser.head().method_token == "PROPFIND");
    }
    {
        H1Parser parser;
        parser.feed("GET / HTTP/2.0\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40005);
    }
}

TEST_CASE("h1/parser: malformed heads are rejected with a reason code", "[h1]") {
    {
        H1Parser parser;
        parser.feed("GET/ HTTP/1.1\r\n\r\n"); // no space after the method
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40001);
    }
    {
        H1Parser parser;
        parser.feed("GET  HTTP/1.1\r\n\r\n"); // empty target
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40002);
    }
    {
        H1Parser parser;
        parser.feed("GET / HTTP/1.1\r\nHost example.com\r\n\r\n"); // missing ':'
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40003);
    }
    {
        H1Parser parser;
        parser.feed("GET / HTTP/1.1\r\n" + std::string(201, 'a') + ": v\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40004); // field names are bounded
    }
    {
        H1Parser parser;
        // obs-fold (a continuation line) has no ':' of its own: rejected, not
        // spliced.
        parser.feed("GET / HTTP/1.1\r\nHost: x\r\n  folded\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40003);
    }
}

TEST_CASE("h1/parser: control bytes in the request target are rejected", "[h1]") {
    // The request line is split on LF, so a bare CR inside the target survives
    // the line-ending strip. Forwarding that target into a synthesized HTTP/1.1
    // request line (the ws reverse proxy does exactly that) would inject a field
    // into the backend request. A control byte there is not a request target.
    {
        H1Parser parser;
        parser.feed("GET /ws?x=\rHost:evil HTTP/1.1\r\nHost: front\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40006);
    }
    {
        H1Parser parser;
        parser.feed(std::string{"GET /ws?x=\0y HTTP/1.1\r\nHost: front\r\n\r\n", 38});
        CHECK(parser.parse_head() == H1Parser::State::Error);
        CHECK(parser.error() == 40006);
    }
    {
        H1Parser parser;
        parser.feed("GET /plain?q=1 HTTP/1.1\r\nHost: front\r\n\r\n");
        CHECK(parser.parse_head() == H1Parser::State::Done);
    }
}

TEST_CASE("h1/parser: header value whitespace is trimmed", "[h1]") {
    H1Parser parser;
    parser.feed("GET / HTTP/1.1\r\nA:   spaced   \r\nB:\t\ttabbed\t\r\nC:\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().headers.get("a") == "spaced");
    CHECK(parser.head().headers.get("b") == "tabbed");
    CHECK(parser.head().headers.get("c") == "");
}

TEST_CASE("h1/parser: reset_after_head serves the next pipelined request", "[h1]") {
    H1Parser parser;
    parser.feed("GET /one HTTP/1.1\r\n\r\nGET /two HTTP/1.1\r\nHost: h\r\n\r\n");
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "/one");

    parser.reset_after_head();
    REQUIRE(parser.parse_head() == H1Parser::State::Done);
    CHECK(parser.head().target == "/two");
    CHECK(parser.head().headers.get("host") == "h");
    CHECK(parser.remainder().empty());
}

TEST_CASE("h1/parser: parse_head(string_view) reads caller-owned bytes", "[h1]") {
    // The server keeps every unread byte in its own buffer and parses straight
    // out of it; the parser must not need a copy, and its rescan cursor must
    // survive that buffer growing between calls.
    std::string bytes = "GET /one HTTP/1.1\r\nHo";
    H1Parser parser;
    CHECK(parser.parse_head(std::string_view{bytes}) == H1Parser::State::NeedMore);

    bytes += "st: h\r\n\r\nGARBAGE";
    REQUIRE(parser.parse_head(std::string_view{bytes}) == H1Parser::State::Done);
    CHECK(parser.head().target == "/one");
    CHECK(parser.head().headers.get("host") == "h");
    const std::size_t consumed = parser.consumed();
    CHECK(consumed == bytes.size() - std::string_view{"GARBAGE"}.size());
    // The caller owns the bytes, so the parser has no remainder of its own.
    CHECK(parser.remainder().empty());

    // Consume, reset, and parse the next head out of the caller's buffer.
    bytes.erase(0, consumed);
    parser.reset_for_next_head();
    CHECK(parser.head().target.empty());
    bytes = "GET /two HTTP/1.1\r\nHost: h\r\n\r\n";
    REQUIRE(parser.parse_head(std::string_view{bytes}) == H1Parser::State::Done);
    CHECK(parser.head().target == "/two");
    CHECK(parser.consumed() == bytes.size());
}

// --- response head -----------------------------------------------------------

TEST_CASE("h1/response parser: a plain response head", "[h1]") {
    H1ResponseParser parser;
    parser.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nServer: x\r\n\r\nhello");

    REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
    CHECK(parser.head().status == status::ok);
    CHECK(parser.head().version == Version::Http11);
    CHECK(parser.head().headers.get("content-length") == "5");
    CHECK(parser.head().headers.get("server") == "x");
    CHECK(parser.remainder() == "hello");
}

TEST_CASE("h1/response parser: reason phrase is optional, versions and codes", "[h1]") {
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 200\r\n\r\n");
        REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
        CHECK(parser.head().status == status::ok);
    }
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.0 301 Moved Permanently\r\n\r\n");
        REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
        CHECK(parser.head().version == Version::Http1);
        CHECK(parser.head().status == status::moved_permanently);
    }
    // The last code is deliberately unknown: any syntactically valid status must
    // survive parsing even when it has no named constant.
    for (int code : {status::continue_, status::switching_protocols, status::early_hints, status::no_content,
                     status::not_modified, 599}) {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 " + std::to_string(code) + " whatever\r\n\r\n");
        REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
        CHECK(parser.head().status == code);
    }
}

TEST_CASE("h1/response parser: malformed heads", "[h1]") {
    {
        H1ResponseParser parser;
        parser.feed("HTTP/2 200 OK\r\n\r\n"); // not an HTTP/1.x version
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 20 OK\r\n\r\n"); // two-digit status
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 2x0 OK\r\n\r\n");
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 999 OK\r\n\r\n"); // out of range
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
    {
        H1ResponseParser parser;
        parser.feed("HTTP/1.1 200 OK\r\nBroken header\r\n\r\n");
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
    {
        H1ResponseParser parser;
        parser.feed("garbage\r\n\r\n");
        CHECK(parser.parse_head() == H1ResponseParser::State::Error);
    }
}

TEST_CASE("h1/response parser: incremental input and bare LF", "[h1]") {
    H1ResponseParser parser;
    const std::string response = "HTTP/1.1 204 No Content\nx-empty: 1\n\n";
    for (std::size_t i = 0; i < response.size(); ++i) {
        parser.feed(std::string_view{response}.substr(i, 1));
        const auto state = parser.parse_head();
        if (i + 1 < response.size()) {
            REQUIRE(state == H1ResponseParser::State::NeedMore);
        } else {
            REQUIRE(state == H1ResponseParser::State::Done);
        }
    }
    CHECK(parser.head().status == status::no_content);
    CHECK(parser.head().headers.get("x-empty") == "1");
}

TEST_CASE("h1/response parser: reset_after_head skips an informational response", "[h1]") {
    H1ResponseParser parser;
    parser.feed("HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\nHTTP/1.1 200 "
                "OK\r\nContent-Length: 2\r\n\r\nok");

    REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
    CHECK(parser.head().status == status::early_hints);
    CHECK(parser.head().headers.get("link") == "</a>");

    parser.reset_after_head(); // what the client does before the final head
    REQUIRE(parser.parse_head() == H1ResponseParser::State::Done);
    CHECK(parser.head().status == status::ok);
    CHECK(parser.head().headers.get("content-length") == "2");
    CHECK(parser.remainder() == "ok");
}

TEST_CASE("ws proxy: the replayed upgrade request keeps its shape", "[h1]") {
    // engine/h1/ws_proxy.h rebuilds the backend request from the parsed head.
    ParsedHead head;
    head.method = Method::Get;
    head.method_token = "GET";
    head.target = "/chat?reconnectionToken=abc";
    head.version = Version::Http11;
    head.headers.add("upgrade", "websocket");
    head.headers.add("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");

    const std::string rebuilt = rebuild_request_head(head);
    CHECK(rebuilt.starts_with("GET /chat?reconnectionToken=abc HTTP/1.1\r\n"));
    CHECK(rebuilt.find("upgrade: websocket\r\n") != std::string::npos);
    CHECK(rebuilt.find("sec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n") != std::string::npos);
    CHECK(rebuilt.ends_with("\r\n\r\n"));

    const std::string rewritten = rebuild_request_head(head, "/chat");
    CHECK(rewritten.starts_with("GET /chat HTTP/1.1\r\n")); // the override replaces the target

    ParsedHead http10 = head;
    http10.version = Version::Http1;
    CHECK(rebuild_request_head(http10).starts_with("GET /chat?reconnectionToken=abc HTTP/1.0\r\n"));
}

TEST_CASE("ws proxy: the shared handshake applies the Go-style header policy", "[h1]") {
    Headers in;
    in.add("host", "front.example");
    in.add("upgrade", "websocket");
    in.add("connection", "keep-alive, Upgrade");
    in.add("x-forwarded-for", "1.1.1.1");
    in.add("x-forwarded-proto", "https");
    in.add("x-forwarded-host", "evil.example");
    in.add("proxy-authorization", "secret");
    in.add("cookie", "a=b");

    WsProxyTarget target;
    target.host = "backend.internal";
    target.port = 9000;
    const std::string built = detail::build_ws_upgrade_head(in, "front.example", "/chat?x=1", target, "203.0.113.9",
                                                            /*client_is_tls=*/false, "key");
    CHECK(built.starts_with("GET /chat?x=1 HTTP/1.1\r\n"));
    CHECK(built.find("host: front.example\r\n") != std::string::npos);
    CHECK(built.find("upgrade: websocket\r\n") != std::string::npos);
    CHECK(built.find("connection: Upgrade\r\n") != std::string::npos);
    CHECK(built.find("sec-websocket-key: key\r\n") != std::string::npos);
    CHECK(built.find("x-forwarded-for: 203.0.113.9\r\n") != std::string::npos);
    CHECK(built.find("1.1.1.1") == std::string::npos);
    CHECK(built.find("x-forwarded-proto: http\r\n") != std::string::npos);
    CHECK(built.find("x-forwarded-host: front.example\r\n") != std::string::npos);
    CHECK(built.find("evil.example") == std::string::npos);
    CHECK(built.find("proxy-authorization") == std::string::npos);
    CHECK(built.find("cookie: a=b\r\n") != std::string::npos);

    WsProxyTarget override;
    override.host = "backend.internal";
    override.port = 9000;
    override.host_header = "api.example";
    const std::string overridden = detail::build_ws_upgrade_head(in, "front.example", "/", override, {}, false, "key");
    CHECK(overridden.find("host: api.example\r\n") != std::string::npos);

    WsProxyTarget legacy;
    legacy.host = "backend.internal";
    legacy.port = 9000;
    legacy.preserve_inbound_forwarding = true;
    const std::string chained =
        detail::build_ws_upgrade_head(in, "front.example", "/", legacy, "203.0.113.9", false, "key");
    CHECK(chained.find("x-forwarded-for: 1.1.1.1, 203.0.113.9\r\n") != std::string::npos);

    ParsedResponseHead ok;
    ok.status = status::switching_protocols;
    ok.headers.add("connection", "Upgrade");
    ok.headers.add("upgrade", "websocket");
    ok.headers.add("sec-websocket-accept", ws_accept_key("key"));
    CHECK(detail::ws_validate_101(ok, ws_accept_key("key")));
    ParsedResponseHead wrong = ok;
    wrong.headers.erase("upgrade");
    wrong.headers.add("upgrade", "h2c");
    CHECK_FALSE(detail::ws_validate_101(wrong, ws_accept_key("key")));
}

TEST_CASE("h1/parser: forbidden field-value bytes, SWAR fast path matches the naive "
          "check",
          "[h1]") {
    namespace hd = h1_detail;
    auto naive = [](std::string_view v) {
        for (char ch : v) {
            auto c = static_cast<unsigned char>(ch);
            if (c == '\t')
                continue;
            if (c < 0x20 || c == 0x7F)
                return true;
        }
        return false;
    };

    // Every single byte value, alone.
    for (int b = 0; b < 256; ++b) {
        const std::string s(1, static_cast<char>(b));
        CHECK(hd::has_forbidden_field_value_byte(s) == naive(s));
    }

    // All two-byte combinations over a representative subset of the byte range,
    // so masked lanes straddle the 8-byte window at every offset.
    for (unsigned a = 0; a < 256; a += 7) {
        for (unsigned b = 0; b < 256; b += 11) {
            const std::string s{static_cast<char>(a), static_cast<char>(b)};
            CHECK(hd::has_forbidden_field_value_byte(s) == naive(s));
        }
    }

    // Boundary lengths around the 8-byte scan window, with a forbidden byte at
    // the tail (crossing mask edges).
    for (std::size_t len : {0u, 1u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 32u, 33u}) {
        const int tails[] = {0x01, 0x1F, 0x20, 0x7F, 0x09, static_cast<int>('A')};
        for (int tail : tails) {
            std::string s(static_cast<std::size_t>(len), 'A');
            if (len > 0) {
                s[0] = static_cast<char>(tail);     // head
                s.back() = static_cast<char>(tail); // tail
            }
            CHECK(hd::has_forbidden_field_value_byte(s) == naive(s));
        }
    }

    // Tab-only and tab-heavy values stay legal.
    CHECK_FALSE(hd::has_forbidden_field_value_byte("\t\t\t"));
    CHECK_FALSE(hd::has_forbidden_field_value_byte("a\tb\tc"));

    // Deterministic pseudo-random fuzz over the full byte range.
    std::uint32_t x = 0x12345678u;
    for (int iter = 0; iter < 50000; ++iter) {
        x = x * 1103515245u + 12345u;
        std::size_t len = (x >> 16) % 40;
        std::string s(len, '\0');
        for (std::size_t j = 0; j < len; ++j) {
            x = x * 1103515245u + 12345u;
            s[j] = static_cast<char>(x >> 24);
        }
        CHECK(hd::has_forbidden_field_value_byte(s) == naive(s));
    }
}
