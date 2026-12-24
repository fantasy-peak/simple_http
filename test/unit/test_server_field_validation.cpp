// Field-validation regressions for HTTP/2 request pseudo-headers.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <utility>

#include <boost/corosio/io_context.hpp>

#include <boost/capy/ex/run_async.hpp>
#include <simple_http/engine/h2/session.h>
#include <simple_http/http/router.h>

#include "review_test_support.h"

using namespace simple_http;
using namespace simple_http::review_test;

namespace {

std::string request_block(std::string_view scheme, bool with_authority, bool with_host) {
    std::string block;
    h2::hpack_append_literal(block, ":method", "GET");
    h2::hpack_append_literal(block, ":scheme", std::string(scheme));
    h2::hpack_append_literal(block, ":path", "/echo");
    if (with_authority) {
        h2::hpack_append_literal(block, ":authority", "example.com");
    }
    if (with_host) {
        h2::hpack_append_literal(block, "host", "example.com");
    }
    return block;
}

bool h2_accepted(std::string block) {
    ScriptedStream stream;
    stream.in = std::string(h2::kH2ClientPreface);
    stream.in += h2_frame(4, 0, 0, {});
    stream.in += h2_frame(1, 0x5, 1, block);

    std::atomic<bool> hit{false};
    Router router;
    router.get("/echo", [&hit](Request &, Response &res) -> capy::task<void> {
        hit.store(true);
        co_await res.send("ok");
    });

    H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};
    corosio::io_context context{1};
    auto task = h2::session(std::move(stream), router, limits, "peer", context);
    capy::run_async(context.get_executor())(std::move(task));
    context.run();
    return hit.load();
}

} // namespace

// RFC 3986 §3.1: scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
TEST_CASE("h2: an invalid :scheme is a stream error", "[review][h2][field]") {
    CHECK_FALSE(h2_accepted(request_block("ht tp", true, true)));
    CHECK_FALSE(h2_accepted(request_block("ht\x01tp", true, true)));
    CHECK_FALSE(h2_accepted(request_block("1http", true, true)));
    CHECK_FALSE(h2_accepted(request_block("", true, true)));
}

TEST_CASE("h2: non-http schemes are accepted when syntactically valid", "[review][h2][field]") {
    // RFC 9113 §8.3.1: :scheme is not restricted to http/https.
    CHECK(h2_accepted(request_block("ftp", true, true)));
    CHECK(h2_accepted(request_block("HTTP", true, true)));
    CHECK(h2_accepted(request_block("http+unix", true, true)));
}

TEST_CASE("h2: duplicate Host is rejected per RFC 9113 while missing :authority is accepted", "[review][h2][field]") {
    // RFC 9110 §7.2 / RFC 9113 §8.3.1 require a single valid Host value; the
    // missing :authority case remains accepted as RFC 9113 §8.3.1 does not make
    // it unconditionally mandatory.
    std::string duplicate = request_block("http", true, true);
    h2::hpack_append_literal(duplicate, "host", "other.example");
    CHECK_FALSE(h2_accepted(std::move(duplicate)));
    CHECK(h2_accepted(request_block("http", false, false)));
}
