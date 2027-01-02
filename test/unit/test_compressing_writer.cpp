// CompressingSink behaviour not covered end to end in
// test_middleware_extras_next.cpp: incompressible fallback, Vary/ETag
// maintenance, ineligible statuses, bodyless pass-through and a codec that
// buffers rather than emitting empty chunks. Ported from
// test_compressing_writer.cpp, whose CompressingResponseSink was replaced by
// this sink.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_field.h>
#include <simple_http/core/http_status.h>
#include <simple_http/encoding/content_encoding.h>
#include <simple_http/http/response.h>
#include <simple_http/middleware/detail/compressing_sink.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

CompressionConfig policy(std::uint64_t min_bytes = 0) {
    CompressionConfig config;
    config.enabled = true;
    config.min_bytes = min_bytes;
    return config;
}

Headers text_headers() {
    Headers headers;
    headers.add("content-type", "text/plain");
    return headers;
}

std::string big_text() {
    std::string body;
    for (int i = 0; i < 200; ++i) {
        body += "line of compressible text;";
    }
    return body;
}

// Deterministic pseudo-random bytes: incompressible, so gzip makes them larger.
std::string incompressible(std::size_t size) {
    std::string out;
    out.reserve(size);
    std::uint32_t x = 12345;
    for (std::size_t i = 0; i < size; ++i) {
        x = x * 1103515245u + 12345u;
        out.push_back(static_cast<char>((x >> 16) & 0xFF));
    }
    return out;
}

} // namespace

TEST_CASE("compressing_sink: a one-shot body carries the compressed length", "[compression]") {
    CaptureSink inner;
    const CompressionConfig config = policy();
    CompressingSink sink(inner, config, "gzip");

    const std::string body = big_text();
    Error ec;
    auto run_task_body_73 = [&]() -> Task {
        if (ec = co_await sink.send_head(status::ok, text_headers(), body.size(), false, Headers{})) {
            co_return;
        }
        if (ec = co_await sink.write_body(body)) {
            co_return;
        }
        ec = co_await sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_task_body_73());

    CHECK_FALSE(ec);
    CHECK(inner.begun);
    CHECK(inner.finished);
    CHECK(inner.header(field::content_encoding) == "gzip");
    CHECK(inner.header(field::content_length) == std::to_string(inner.last_body.size()));
    CHECK(inner.last_body.size() < body.size());
    CHECK(decompress_all("gzip", inner.last_body) == body);
}

TEST_CASE("compressing_sink: an incompressible body passes through untouched", "[compression]") {
    CaptureSink inner;
    const CompressionConfig config = policy();
    CompressingSink sink(inner, config, "gzip");

    const std::string body = incompressible(8192);
    Error ec;
    auto run_task_body_100 = [&]() -> Task {
        if (ec = co_await sink.send_head(status::ok, text_headers(), body.size(), false, Headers{})) {
            co_return;
        }
        if (ec = co_await sink.write_body(body)) {
            co_return;
        }
        ec = co_await sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_task_body_100());

    CHECK_FALSE(ec);
    // The win is checked before any header is touched, so this is a clean
    // pass-through rather than a body that grew.
    CHECK_FALSE(inner.has_header(field::content_encoding));
    CHECK(value_has_token(inner.header(field::vary), "accept-encoding")); // representation still varies on AE
    CHECK(inner.last_body == body);
}

TEST_CASE("compressing_sink: ineligible responses are not compressed", "[compression]") {
    SECTION("a byte range must stay addressable") {
        CaptureSink inner;
        CompressingSink sink(inner, policy(), "gzip");
        const std::string body = big_text();
        Error ec;
        auto run_task_body_125 = [&]() -> Task {
            if (ec = co_await sink.send_head(status::partial_content, text_headers(), body.size(), false, Headers{})) {
                co_return;
            }
            if (ec = co_await sink.write_body(body)) {
                co_return;
            }
            ec = co_await sink.finish_body({}, Headers{});
            co_return;
        };
        run_task(run_task_body_125());
        CHECK_FALSE(ec);
        CHECK_FALSE(inner.has_header(field::content_encoding));
        CHECK(inner.last_body == body);
    }
    SECTION("a Content-Range header") {
        CaptureSink inner;
        CompressingSink sink(inner, policy(), "gzip");
        Headers headers = text_headers();
        headers.add(std::string{field::content_range}, "bytes 0-99/1000");
        const std::string body = big_text();
        Error ec;
        auto run_task_body_146 = [&]() -> Task {
            if (ec = co_await sink.send_head(status::ok, std::move(headers), body.size(), false, Headers{})) {
                co_return;
            }
            if (ec = co_await sink.write_body(body)) {
                co_return;
            }
            ec = co_await sink.finish_body({}, Headers{});
            co_return;
        };
        run_task(run_task_body_146());
        CHECK_FALSE(ec);
        CHECK_FALSE(inner.has_header(field::content_encoding));
        CHECK(inner.last_body == body);
    }
    SECTION("no content type") {
        CaptureSink inner;
        CompressingSink sink(inner, policy(), "gzip");
        const std::string body = big_text();
        Error ec;
        auto run_task_body_165 = [&]() -> Task {
            if (ec = co_await sink.send_head(status::ok, Headers{}, body.size(), false, Headers{})) {
                co_return;
            }
            if (ec = co_await sink.write_body(body)) {
                co_return;
            }
            ec = co_await sink.finish_body({}, Headers{});
            co_return;
        };
        run_task(run_task_body_165());
        CHECK_FALSE(ec);
        CHECK_FALSE(inner.has_header(field::content_encoding));
        CHECK(inner.last_body == body);
    }
}

TEST_CASE("compressing_sink: Vary is merged and a strong ETag is weakened", "[compression]") {
    CaptureSink inner;
    CompressingSink sink(inner, policy(), "gzip");

    Headers headers = text_headers();
    headers.add("vary", "Origin");
    headers.add("etag", "\"v1\"");
    const std::string body = big_text();
    Error ec;
    auto run_task_body_190 = [&]() -> Task {
        if (ec = co_await sink.send_head(status::ok, std::move(headers), body.size(), false, Headers{})) {
            co_return;
        }
        if (ec = co_await sink.write_body(body)) {
            co_return;
        }
        ec = co_await sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_task_body_190());

    CHECK_FALSE(ec);
    CHECK(inner.header(field::content_encoding) == "gzip");
    // Merged, not overwritten: the upstream's Vary still has to hold.
    CHECK(inner.header(field::vary) == "Origin, Accept-Encoding");
    // The body changed, so the strong validator no longer applies as-is.
    CHECK(inner.header(field::etag) == "W/\"v1\"");
}

TEST_CASE("compressing_sink: a buffering codec emits no empty chunk", "[compression]") {
    CaptureSink inner;
    CompressingSink sink(inner, policy(), "gzip");

    Error ec;
    auto run_task_body_214 = [&]() -> Task {
        if (ec = co_await sink.send_head(status::ok, text_headers(), std::nullopt, false, Headers{})) {
            co_return;
        }
        co_return;
    };
    run_task(run_task_body_214());
    REQUIRE_FALSE(ec);

    // One byte at a time: the codec produces nothing for most calls, and an
    // empty chunk would make HTTP/1.x emit its chunked terminator early.
    const std::string body = big_text();
    for (const char c : body) {
        auto run_task_body_226 = [&]() -> Task {
            ec = co_await sink.write_body(std::string(1, c));
            co_return;
        };
        run_task(run_task_body_226());
        REQUIRE_FALSE(ec);
    }
    auto run_task_body_232 = [&]() -> Task {
        ec = co_await sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_task_body_232());
    REQUIRE_FALSE(ec);

    CHECK(inner.finished);
    CHECK(inner.header(field::content_encoding) == "gzip");
    for (const auto &chunk : inner.chunks) {
        CHECK_FALSE(chunk.empty());
    }
    CHECK(decompress_all("gzip", inner.last_body) == body);
}

TEST_CASE("compressing_sink: bodyless responses pass straight through", "[compression]") {
    CaptureSink inner;
    CompressingSink sink(inner, policy(), "gzip");

    Error ec;
    auto run_task_body_251 = [&]() -> Task {
        if (ec = co_await sink.send_head(status::no_content, text_headers(), std::nullopt, true, Headers{})) {
            co_return;
        }
        ec = co_await sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_task_body_251());

    CHECK_FALSE(ec);
    CHECK(inner.sent_bodyless);
    CHECK_FALSE(inner.has_header(field::content_encoding));
}

TEST_CASE("compressing_sink: HEAD matches GET when compress_streamed is disabled", "[compression][head]") {
    CompressionConfig config = policy();
    config.compress_streamed = false;
    const std::string body = big_text();

    CaptureSink get_inner;
    CompressingSink get_sink(get_inner, config, "gzip");
    Error get_ec;
    auto run_get = [&]() -> Task {
        if (get_ec = co_await get_sink.send_head(status::ok, text_headers(), body.size(), false, Headers{})) {
            co_return;
        }
        if (get_ec = co_await get_sink.write_body(body)) {
            co_return;
        }
        get_ec = co_await get_sink.finish_body({}, Headers{});
        co_return;
    };
    run_task(run_get());
    REQUIRE_FALSE(get_ec);
    REQUIRE(get_inner.header(field::content_encoding) == "gzip");

    CaptureSink head_inner;
    CompressingSink head_sink(head_inner, config, "gzip");
    Error head_ec;
    auto run_head = [&]() -> Task {
        head_ec = co_await head_sink.send_head(status::ok, text_headers(), body.size(), true, Headers{});
        co_return;
    };
    run_task(run_head());
    REQUIRE_FALSE(head_ec);
    CHECK(head_inner.header(field::content_encoding) == get_inner.header(field::content_encoding));
    CHECK(head_inner.header(field::content_encoding) == "gzip");
}
