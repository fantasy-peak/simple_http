// core/: the protocol-agnostic primitives every other layer builds on.

#include <catch2/catch_test_macros.hpp>
#include <string>

#include <simple_http/encoding/encoding.h>
#include <simple_http/proto.h>

using namespace simple_http;

TEST_CASE("core/types: control-byte detection", "[core]") {
    using simple_http::contains_ctl;
    CHECK_FALSE(contains_ctl(""));
    CHECK_FALSE(contains_ctl("plain text"));
    CHECK_FALSE(contains_ctl("a\tb")); // tab is legal in a field value
    CHECK(contains_ctl("a\rb"));
    CHECK(contains_ctl("a\nb"));
    CHECK(contains_ctl(std::string_view{"a\0b", 3})); // NUL is not a terminator here
}

TEST_CASE("core/types: names and versions", "[core]") {
    CHECK(to_string(Version::Http1) == "HTTP/1.0");
    CHECK(to_string(Version::Http11) == "HTTP/1.1");
    CHECK(to_string(Version::Http2) == "HTTP/2");
    CHECK(to_string(Version::Http3) == "HTTP/3");
}

TEST_CASE("core/http_method: canonical tokens only", "[core]") {
    CHECK(method_from_string("GET") == Method::Get);
    CHECK(method_from_string("POST") == Method::Post);
    CHECK(method_from_string("DELETE") == Method::Delete);
    CHECK(method_from_string("PATCH") == Method::Patch);
    // Methods are case-sensitive (RFC 9110 §9.1), so a lowercased one is not
    // known.
    CHECK(method_from_string("get") == Method::Unknown);
    CHECK(method_from_string("") == Method::Unknown);
    CHECK(method_from_string("PROPFIND") == Method::Unknown);

    CHECK(to_string(Method::Get) == "GET");
    CHECK(to_string(Method::Head) == "HEAD");
    CHECK(to_string(Method::Connect) == "CONNECT");
    CHECK(to_string(Method::Unknown).empty());
}

TEST_CASE("core/http_status: reason phrases", "[core]") {
    CHECK(reason_phrase(200) == "OK");
    CHECK(reason_phrase(204) == "No Content");
    CHECK(reason_phrase(304) == "Not Modified");
    CHECK(reason_phrase(404) == "Not Found");
    CHECK(reason_phrase(431) == "Request Header Fields Too Large");
    CHECK(reason_phrase(500) == "Internal Server Error");
    CHECK(reason_phrase(504) == "Gateway Timeout");
    CHECK(reason_phrase(599) == "Unknown");
    CHECK(reason_phrase(0) == "Unknown");
}

TEST_CASE("core/base64: url alphabet is unpadded and round-trips", "[core]") {
    CHECK(base64_url_encode("") == "");
    CHECK(base64_url_encode("f") == "Zg");
    CHECK(base64_url_encode("fo") == "Zm8");
    CHECK(base64_url_encode("foo") == "Zm9v");
    // Bytes that produce the URL-safe characters.
    const std::string high_bit{"\xfb\xff\xbf", 3};
    const std::string encoded = base64_url_encode(high_bit);
    CHECK(encoded.find('+') == std::string::npos);
    CHECK(encoded.find('/') == std::string::npos);
    CHECK(base64_url_decode(encoded) == high_bit);

    // Every byte value survives the round trip (catches sign-extension bugs).
    std::string all;
    for (int i = 0; i < 256; ++i)
        all.push_back(static_cast<char>(i));
    CHECK(base64_url_decode(base64_url_encode(all)) == all);
}

TEST_CASE("core/base64: url decoding stops at the first foreign byte", "[core]") {
    // The HTTP2-Settings header is base64url; a stray '=' or space ends it.
    CHECK(base64_url_decode("Zm9v") == "foo");
    CHECK(base64_url_decode("Zm9v==") == "foo");
    CHECK(base64_url_decode("Zm9v extra") == "foo");
    CHECK(base64_url_decode("") == "");
}

TEST_CASE("core/base64: standard alphabet is padded", "[core]") {
    CHECK(base64_encode("") == "");
    CHECK(base64_encode("f") == "Zg==");
    CHECK(base64_encode("fo") == "Zm8=");
    CHECK(base64_encode("foo") == "Zm9v");
    CHECK(base64_encode("foob") == "Zm9vYg==");
    CHECK(base64_encode("fooba") == "Zm9vYmE=");
    CHECK(base64_encode("foobar") == "Zm9vYmFy");
}

TEST_CASE("core/base64: standard decoding round-trips and stops at padding/foreign bytes", "[core]") {
    CHECK(base64_decode("") == "");
    CHECK(base64_decode("Zg==") == "f");
    CHECK(base64_decode("Zm8=") == "fo");
    CHECK(base64_decode("Zm9v") == "foo");
    CHECK(base64_decode(base64_encode("foobar")) == "foobar");
    // '=' ends the payload; anything after it must not decode into output.
    CHECK(base64_decode("Zm9vYg==junk") == "foob");
    // Unicode bytes round-trip through the standard alphabet too.
    CHECK(base64_decode(base64_encode("\xF0\x9F\x92\xA9")) == "\xF0\x9F\x92\xA9");
}

TEST_CASE("core/mime and version constants", "[core]") {
    CHECK(mime::text_plain == "text/plain");
    CHECK(mime::app_json == "application/json");
    CHECK(mime::app_octet_stream == "application/octet-stream");
    CHECK(server_product.starts_with("simple-http-server/"));
    CHECK(client_product.starts_with("simple-http-client/"));
    CHECK(version_major == SIMPLE_HTTP_VERSION_MAJOR);
}

TEST_CASE("core/limits: defaults are protocol-legal", "[core]") {
    H3Limits h3;
    CHECK(h3.max_header_bytes >= 8192);
    CHECK(h3.max_body_bytes >= 1024 * 1024);
    CHECK(h3.max_concurrent_streams > 0);
    CHECK(h3.effective_max_queued_streams() == h3.max_concurrent_streams);

    // RFC 9113 §6.5.2 / §6.9.2 bounds on the values serialized into SETTINGS.
    H2Limits h2;
    CHECK(h2.max_frame_size >= 16384);
    CHECK(h2.max_frame_size <= 0xFFFFFFu);
    CHECK(h2.initial_window > 0);
    CHECK(h2.initial_window <= 0x7FFFFFFF);
    CHECK(h2.max_concurrent_streams > 0);
    CHECK(h2.effective_outbound_high_water() == h2_outbound_high_water);
    CHECK(h2.effective_outbound_low_water() == h2_outbound_low_water);
    CHECK(h2.effective_outbound_high_water() > h2.effective_outbound_low_water());
    CHECK(h2.effective_max_retained_write_buffer() == h2_max_retained_write_buffer);

    // 0 restores the library high-water default; low water never exceeds half
    // of the effective high-water mark.
    h2.outbound_high_water = 0;
    CHECK(h2.effective_outbound_high_water() == h2_outbound_high_water);
    h2.outbound_high_water = 128;
    h2.outbound_low_water = 1024;
    CHECK(h2.effective_outbound_low_water() == 64);
    h2.max_retained_write_buffer = 0;
    CHECK(h2.effective_max_retained_write_buffer() == 0);
}

TEST_CASE("core/compression: server-sent events are never compressed", "[core]") {
    // A compressed SSE stream delivers nothing until the codec has buffered
    // enough to emit a block, and the streaming path has no flush to force it —
    // an EventSource fed that way looks stalled, not slow.
    CHECK_FALSE(default_compressible_type("text/event-stream"));
    CHECK_FALSE(default_compressible_type("TEXT/EVENT-STREAM")); // media types are case-insensitive
    // The rest of the text/* rule is untouched.
    CHECK(default_compressible_type("text/plain"));
    CHECK(default_compressible_type("text/html"));
    CHECK(default_compressible_type("text/css"));
}

TEST_CASE("core/method: idempotence decides whether a request may be replayed", "[core]") {
    // RFC 9110 §9.2.2. The client's retry path consults this: replaying a request
    // whose outcome is unknown is only safe when a duplicate has the same effect
    // as the original. POST and PATCH are the ones that matter — a retry of
    // either can double a side effect, and the replay path used to ignore the
    // method entirely.
    CHECK(is_idempotent(Method::Get));
    CHECK(is_idempotent(Method::Head));
    CHECK(is_idempotent(Method::Put));
    CHECK(is_idempotent(Method::Delete));
    CHECK(is_idempotent(Method::Options));
    CHECK(is_idempotent(Method::Trace));
    CHECK_FALSE(is_idempotent(Method::Post));
    CHECK_FALSE(is_idempotent(Method::Patch));
    CHECK_FALSE(is_idempotent(Method::Connect));
    CHECK_FALSE(is_idempotent(Method::Unknown));
}
