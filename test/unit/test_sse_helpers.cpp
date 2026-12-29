// Server-side SSE rendering: event/comment framing and the CR/LF/NUL
// sanitisation of event and id fields. Ported from the SSE half of
// test/unit/test_forms.cpp plus the sse_writer.h details.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <system_error>

#include <simple_http/core/async_types.h>
#include <simple_http/http/response.h>
#include <simple_http/sse/writer.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

TEST_CASE("sse helpers: events render data, event and id fields", "[sse]") {
    CHECK(detail::render_sse_event("hello", "", "") == "data: hello\n\n");
    CHECK(detail::render_sse_event("l1\nl2", "update", "42") == "event: update\nid: 42\ndata: l1\ndata: l2\n\n");
    // CRLF and bare CR are line breaks too, not data bytes.
    CHECK(detail::render_sse_event("a\r\nb\rc", "", "") == "data: a\ndata: b\ndata: c\n\n");
    // An empty event still carries one (empty) data line.
    CHECK(detail::render_sse_event("", "", "") == "data: \n\n");
}

TEST_CASE("sse helpers: event and id fields cannot inject a second field", "[sse][security]") {
    // A CR/LF/NUL in a single-line field would end it and let the value write
    // its own "event:"/"id:" line; each becomes a space instead.
    CHECK(detail::render_sse_event("body", "up\ndate", "") == "event: up date\ndata: body\n\n");
    CHECK(detail::render_sse_event("body", "", "a\r\nb") == "id: a  b\ndata: body\n\n");
    const std::string with_nul{"a\0b", 3};
    CHECK(detail::render_sse_event("body", "", with_nul) == "id: a b\ndata: body\n\n");
}

TEST_CASE("sse helpers: comments are one line per input line", "[sse]") {
    CHECK(detail::render_sse_comment("keepalive") == ": keepalive\n\n");
    CHECK(detail::render_sse_comment("l1\nl2") == ": l1\n: l2\n\n");
    CHECK(detail::render_sse_comment("") == ": \n\n");
}

TEST_CASE("sse helpers: async_sse_* write the stream", "[sse]") {
    CaptureSink sink;
    Response res(sink, false);
    Error ec;
    auto run_task_body_48 = [&]() -> Task {
        if (ec = co_await async_sse_begin(res)) {
            co_return;
        }
        if (ec = co_await async_sse_event(res, "hello")) {
            co_return;
        }
        if (ec = co_await async_sse_event(res, "l1\nl2", "update", "42")) {
            co_return;
        }
        if (ec = co_await async_sse_comment(res, "keepalive")) {
            co_return;
        }
        ec = co_await async_sse_finish(res);
        co_return;
    };
    run_task(run_task_body_48());

    CHECK_FALSE(ec);
    CHECK(sink.begun);
    CHECK(sink.finished);
    CHECK(sink.last_status == status::ok);
    CHECK(sink.header(field::content_type) == "text/event-stream; charset=utf-8");
    CHECK(sink.header(field::cache_control) == "no-cache");
    REQUIRE(sink.chunks.size() == 3);
    CHECK(sink.chunks[0] == "data: hello\n\n");
    CHECK(sink.chunks[1] == "event: update\nid: 42\ndata: l1\ndata: l2\n\n");
    CHECK(sink.chunks[2] == ": keepalive\n\n");
}

TEST_CASE("sse helpers: an invalid status never sends a head", "[sse]") {
    CaptureSink sink;
    Response res(sink, false);
    res.status(99);
    Error ec;
    auto run_task_body_82 = [&]() -> Task {
        ec = co_await async_sse_begin(res);
        co_return;
    };
    run_task(run_task_body_82());
    CHECK(ec == make_error_code(std::errc::invalid_argument));
    CHECK_FALSE(sink.begun);
    CHECK(sink.chunks.empty());
}
