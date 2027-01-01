// multipart/form-data: boundary extraction, strict framing, caps, the
// in-memory encoder and the incremental parser. Ported from test_forms.cpp and
// test_multipart_stream.cpp; the request-level helpers became a body read plus
// multipart_boundary/parse_multipart (the coroutine tree exposes no
// read_multipart_body wrapper).

#include <catch2/catch_test_macros.hpp>

#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_method.h>
#include <simple_http/http/body.h>
#include <simple_http/http/multipart.h>
#include <simple_http/http/multipart_stream.h>
#include <simple_http/http/params.h>

#include "coro_test_support.h"

using namespace simple_http;
using namespace simple_http::coro_test;

namespace {

struct Collected {
    struct Part {
        std::string name;
        std::string filename;
        std::string data;
    };
    std::vector<Part> parts;

    MultipartStreamCallbacks callbacks() {
        MultipartStreamCallbacks cb;
        cb.on_part_begin = [this](const MultipartPart &part) {
            parts.push_back({part.name, part.filename, {}});
            return true;
        };
        cb.on_part_data = [this](std::string_view data) {
            parts.back().data.append(data);
            return true;
        };
        cb.on_part_end = [] {};
        return cb;
    }
};

const std::string kBody = "--X\r\n"
                          "Content-Disposition: form-data; name=\"title\"\r\n"
                          "\r\n"
                          "hello\r\n"
                          "--X\r\n"
                          "Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\n"
                          "Content-Type: text/plain\r\n"
                          "\r\n"
                          "file-body\r\n"
                          "--X--\r\n";

} // namespace

TEST_CASE("proto/multipart: boundary extraction", "[multipart]") {
    CHECK(multipart_boundary("multipart/form-data; boundary=----abc") == "----abc");
    CHECK(multipart_boundary("multipart/form-data; boundary=\"----abc\"") == "----abc");
    CHECK(multipart_boundary("multipart/form-data; charset=utf-8; boundary=X") == "X");
    CHECK_FALSE(multipart_boundary("multipart/form-data").has_value());
    CHECK_FALSE(multipart_boundary("text/plain; boundary=").has_value());
    // A control byte in the boundary would splice the delimiter.
    CHECK_FALSE(multipart_boundary("multipart/form-data; boundary=a\r\nb").has_value());
}

TEST_CASE("proto/multipart: a preamble before the first boundary is ignored", "[multipart]") {
    auto parts = parse_multipart("preamble text\r\n" + kBody, "X");
    REQUIRE(parts.has_value());
    CHECK(parts->size() == 2);
    CHECK((*parts)[0].data == "hello");
}

TEST_CASE("proto/multipart: fields and files split by the boundary", "[multipart]") {
    auto parts = parse_multipart(kBody, "X");
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 2);
    CHECK((*parts)[0].name == "title");
    CHECK((*parts)[0].data == "hello");
    CHECK((*parts)[0].filename.empty());
    CHECK((*parts)[1].name == "upload");
    CHECK((*parts)[1].filename == "a.txt");
    CHECK((*parts)[1].content_type == "text/plain");
    CHECK((*parts)[1].data == "file-body");
}

TEST_CASE("proto/multipart: a leading CRLF is tolerated and framing errors are nullopt", "[multipart]") {
    const std::string body = "\r\n--B\r\n"
                             "Content-Disposition: form-data; name=\"x\"\r\n"
                             "\r\n"
                             "1\r\n"
                             "--B--\r\n";
    auto parts = parse_multipart(body, "B");
    REQUIRE(parts.has_value());
    CHECK((*parts)[0].data == "1");

    CHECK_FALSE(parse_multipart("no delimiter here", "B").has_value());
    // A body that never closes (no --B-- and no next --B break) is rejected.
    CHECK_FALSE(parse_multipart("--B\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\ndata", "B").has_value());
    // The per-part cap is enforced (0 = no part may carry a body).
    CHECK_FALSE(parse_multipart(body, "B", /*max_part_bytes=*/0, /*max_parts=*/100).has_value());
}

TEST_CASE("proto/multipart: part and count caps are enforced", "[multipart]") {
    std::error_code ec;
    CHECK_FALSE(parse_multipart(kBody, "X", /*max_part_bytes=*/4, /*max_parts=*/100, &ec).has_value());
    CHECK(ec == make_error_code(std::errc::message_size));

    ec.clear();
    CHECK_FALSE(parse_multipart(kBody, "X", /*max_part_bytes=*/1024, /*max_parts=*/1, &ec).has_value());
    CHECK(ec == make_error_code(std::errc::message_size));

    ec.clear();
    REQUIRE(parse_multipart(kBody, "X", /*max_part_bytes=*/1024, /*max_parts=*/2, &ec).has_value());
    CHECK_FALSE(ec);

    ec = make_error_code(std::errc::io_error);
    CHECK_FALSE(parse_multipart("malformed", "X", /*max_part_bytes=*/1024, /*max_parts=*/100, &ec).has_value());
    CHECK(ec == make_error_code(std::errc::invalid_argument));
}

TEST_CASE("proto/multipart: a parameter containing NUL is rejected", "[multipart][security]") {
    // NUL makes receivers that use c_str() see a shorter name (the classic
    // "evil.php\0.jpg" filter bypass).
    const std::string with_nul{"a\0b", 3};
    const std::string body = "--B\r\n"
                             "Content-Disposition: form-data; name=\"" +
                             with_nul + "\"; filename=\"" + with_nul +
                             "\"\r\n"
                             "Content-Type: text/pl" +
                             with_nul +
                             "ain\r\n"
                             "\r\n"
                             "x\r\n"
                             "--B--\r\n";
    CHECK_FALSE(parse_multipart(body, "B").has_value());
    CHECK_FALSE(parse_multipart(kBody, with_nul).has_value());
}

TEST_CASE("proto/multipart: a part whose content ends with CRLF keeps it", "[multipart]") {
    // The break delimiter is "\r\n--B": the CRLF it matches is the framing one,
    // so the content's own trailing CRLF must survive.
    const std::string body = "--B\r\n"
                             "Content-Disposition: form-data; name=\"t\"\r\n"
                             "\r\n"
                             "line1\r\n"
                             "\r\n"
                             "--B--\r\n";
    auto parts = parse_multipart(body, "B");
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 1);
    CHECK((*parts)[0].data == "line1\r\n");
}

TEST_CASE("proto/multipart: a quoted filename may contain a semicolon", "[multipart]") {
    const std::string body = "--B\r\n"
                             "Content-Disposition: form-data; name=\"up\"; filename=\"a; name=evil\"\r\n"
                             "\r\n"
                             "x\r\n"
                             "--B--\r\n";
    auto parts = parse_multipart(body, "B");
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 1);
    CHECK((*parts)[0].name == "up");
    CHECK((*parts)[0].filename == "a; name=evil");
}

TEST_CASE("proto/multipart: MultipartForm encodes what parse_multipart decodes", "[multipart]") {
    // The encoder and parser round-trip each other byte for byte on clean names.
    const std::string expected = "--B\r\n"
                                 "Content-Disposition: form-data; name=\"title\"\r\n"
                                 "\r\n"
                                 "hello\r\n"
                                 "--B\r\n"
                                 "Content-Disposition: form-data; name=\"up\"; filename=\"a.txt\"\r\n"
                                 "Content-Type: text/plain\r\n"
                                 "\r\n"
                                 "file bytes\r\n"
                                 "--B--\r\n";
    MultipartForm form{"B"};
    form.field("title", "hello").file("up", "a.txt", "text/plain", "file bytes");
    CHECK(form.content_type() == "multipart/form-data; boundary=B");
    CHECK(form.body() == expected);
    CHECK(form.content_length() == expected.size());
    CHECK(form.boundary() == "B");
    CHECK(form.part_count() == 2);

    auto parts = parse_multipart(form.body(), form.boundary());
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 2);
    CHECK((*parts)[0].name == "title");
    CHECK((*parts)[0].data == "hello");
    CHECK((*parts)[1].name == "up");
    CHECK((*parts)[1].filename == "a.txt");
    CHECK((*parts)[1].content_type == "text/plain");
    CHECK((*parts)[1].data == "file bytes");
}

TEST_CASE("proto/multipart: MultipartForm quoting and shape", "[multipart]") {
    // `"` and `\` are backslash-escaped on the wire, so a value stays inside one
    // quoted-string pair.
    MultipartForm quotes{"Q"};
    quotes.field("a\"b", "v\\w");
    CHECK(quotes.body() == "--Q\r\n"
                           "Content-Disposition: form-data; name=\"a\\\"b\"\r\n"
                           "\r\n"
                           "v\\w\r\n"
                           "--Q--\r\n");

    // A file added without a content type gets one from its extension.
    MultipartForm auto_ct{"C"};
    auto_ct.file("up", "photo.PNG", "\x89PNG");
    CHECK(auto_ct.body().find("Content-Type: image/png") != std::string::npos);
    MultipartForm no_ext{"D"};
    no_ext.file("up", "blob", "xyz");
    CHECK(no_ext.body().find("Content-Type: application/octet-stream") != std::string::npos);

    // release_body() moves the serialization out without disturbing the
    // boundary, and body() rebuilds from the still-held parts afterwards.
    MultipartForm move_out{"M"};
    move_out.field("k", "v");
    std::string taken = move_out.release_body();
    CHECK(taken == "--M\r\n"
                   "Content-Disposition: form-data; name=\"k\"\r\n"
                   "\r\n"
                   "v\r\n"
                   "--M--\r\n");
    CHECK(move_out.boundary() == "M");
    CHECK(move_out.content_type() == "multipart/form-data; boundary=M");
    CHECK(move_out.body() == taken);

    // An empty form is still framed by the closing delimiter.
    MultipartForm empty{"E"};
    CHECK(empty.body() == "--E--\r\n");
    auto parts = parse_multipart(empty.body(), "E");
    REQUIRE(parts.has_value());
    CHECK(parts->empty());

    // Generated boundaries differ, stay short and carry no spaces.
    MultipartForm a;
    MultipartForm b;
    CHECK_FALSE(a.boundary().empty());
    CHECK(a.boundary() != b.boundary());
    CHECK(a.boundary().size() <= 40);
}

TEST_CASE("proto/multipart: CR/LF/NUL in a part parameter is a programming error", "[multipart][security]") {
    // quote() only escapes '"' and '\\'; a CR/LF would splice a new part header
    // into the body, and a NUL truncates it in anything that treats the body as
    // a C string.
    MultipartForm form{"B"};
    CHECK_THROWS_AS(form.field("a\r\nb", "v"), std::invalid_argument);
    CHECK_THROWS_AS(form.field(std::string{"a\0b", 3}, "v"), std::invalid_argument);
    CHECK_THROWS_AS(form.file("n", "f\r\nx", "d"), std::invalid_argument);
    CHECK_THROWS_AS(form.file("n", "f", "text/plain\r\nX-Injected: 1", "d"), std::invalid_argument);
    CHECK_THROWS_AS(MultipartForm{"a\r\nb"}, std::invalid_argument);
    CHECK_THROWS_AS((MultipartForm{std::string{"a\0b", 3}}), std::invalid_argument);
}

TEST_CASE("multipart_stream: parts are delivered incrementally", "[multipart]") {
    Collected out;
    auto cb = out.callbacks();
    MultipartStreamParser parser("X");
    REQUIRE(parser.feed(kBody, cb));
    REQUIRE(parser.finish(cb));

    REQUIRE(out.parts.size() == 2);
    CHECK(out.parts[0].name == "title");
    CHECK(out.parts[0].filename.empty());
    CHECK(out.parts[0].data == "hello");
    CHECK(out.parts[1].name == "upload");
    CHECK(out.parts[1].filename == "a.txt");
    CHECK(out.parts[1].data == "file-body");
}

TEST_CASE("multipart_stream: byte-at-a-time boundaries are handled", "[multipart]") {
    Collected out;
    auto cb = out.callbacks();
    MultipartStreamParser parser("X");
    for (const char c : kBody) {
        REQUIRE(parser.feed(std::string_view{&c, 1}, cb));
    }
    REQUIRE(parser.finish(cb));

    REQUIRE(out.parts.size() == 2);
    CHECK(out.parts[0].data == "hello");
    CHECK(out.parts[1].data == "file-body");
}

TEST_CASE("multipart_stream: a body split at every boundary byte", "[multipart]") {
    Collected out;
    auto cb = out.callbacks();
    MultipartStreamParser parser("X");
    // Split around the first boundary and the CRLF that precedes it.
    const std::size_t cut = kBody.find("\r\n--X\r\n");
    REQUIRE(cut != std::string::npos);
    for (std::size_t i = 0; i < kBody.size(); ++i) {
        const std::size_t n = (i == cut - 1 || i == cut + 2) ? 2 : 1;
        REQUIRE(parser.feed(std::string_view{kBody}.substr(i, n), cb));
        i += n - 1;
    }
    REQUIRE(parser.finish(cb));
    REQUIRE(out.parts.size() == 2);
    CHECK(out.parts[0].data == "hello");
    CHECK(out.parts[1].data == "file-body");
}

TEST_CASE("multipart_stream: a truncated body fails finish", "[multipart]") {
    Collected out;
    auto cb = out.callbacks();
    MultipartStreamParser parser("X");
    const std::string truncated = kBody.substr(0, kBody.size() - 6);
    (void)parser.feed(truncated, cb);
    CHECK_FALSE(parser.finish(cb));
}

TEST_CASE("multipart_stream: max_part_bytes aborts an oversized part", "[multipart]") {
    Collected out;
    auto cb = out.callbacks();
    MultipartStreamParser parser("X", /*max_part_bytes=*/4);
    CHECK_FALSE(parser.feed(kBody, cb));
}

TEST_CASE("multipart_stream: read_multipart_stream pulls a Body to EOF", "[multipart]") {
    // Split framing across chunks so the boundary tail is held between reads.
    Body body = body_chunks({kBody.substr(0, 17), kBody.substr(17, 50), kBody.substr(67)});
    Collected out;
    auto cb = out.callbacks();
    Error ec;
    auto run_task_body_326 = [&]() -> Task {
        ec = co_await read_multipart_stream(body, "X", std::move(cb));
        co_return;
    };
    run_task(run_task_body_326());
    CHECK_FALSE(ec);
    REQUIRE(out.parts.size() == 2);
    CHECK(out.parts[0].data == "hello");
    CHECK(out.parts[1].data == "file-body");

    // A truncated stream is invalid_argument, not a silent partial success.
    Body truncated = body_from(kBody.substr(0, kBody.size() - 6));
    Collected partial;
    auto partial_cb = partial.callbacks();
    Error truncated_ec;
    auto run_task_body_340 = [&]() -> Task {
        truncated_ec = co_await read_multipart_stream(truncated, "X", std::move(partial_cb));
        co_return;
    };
    run_task(run_task_body_340());
    CHECK(truncated_ec == make_error_code(std::errc::invalid_argument));
}

TEST_CASE("proto/multipart: a request body is split into parts", "[multipart]") {
    // Adapted from read_multipart_body: the coroutine tree reads the Body and
    // parses with the same helpers, so the request/Body wiring is still covered.
    auto req = make_request("/up", Method::Post, {{"content-type", "multipart/form-data; boundary=xyz"}},
                            body_from("--xyz\r\nContent-Disposition: form-data; name=\"n\"\r\n\r\nv\r\n--xyz--\r\n"));

    std::string raw;
    auto run_task_body_354 = [&]() -> Task {
        auto [ec, data] = co_await req->body().read_all();
        if (!ec) {
            raw = std::move(data);
        }
        co_return;
    };
    run_task(run_task_body_354());
    const auto boundary = multipart_boundary(req->header("content-type").value_or(""));
    REQUIRE(boundary.has_value());
    auto parts = parse_multipart(raw, *boundary);
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 1);
    CHECK((*parts)[0].name == "n");
    CHECK((*parts)[0].data == "v");
}

TEST_CASE("proto/multipart: a urlencoded request body parses as form fields", "[multipart]") {
    auto req = make_request("/form", Method::Post, {}, body_from("a=1&b=two+words"));
    std::string raw;
    auto run_task_body_373 = [&]() -> Task {
        auto [ec, data] = co_await req->body().read_all();
        if (!ec) {
            raw = std::move(data);
        }
        co_return;
    };
    run_task(run_task_body_373());
    const auto form = QueryParams::parse(raw);
    CHECK(form.get("a") == "1");
    CHECK(form.get("b") == "two words");
}

TEST_CASE("multipart_stream: pull MultipartStream enforces limits and reports errors", "[multipart]") {
    const std::string body_text = "--B\r\nContent-Disposition: form-data; name=\"n\"\r\n\r\nabcdef\r\n--B--\r\n";

    auto run_ok = [&]() -> Task {
        Body body = body_chunks({body_text.substr(0, 10), body_text.substr(10)});
        MultipartStream stream(body, "B");
        auto [fec, field] = co_await stream.next_field();
        CHECK_FALSE(fec);
        REQUIRE(field.has_value());
        CHECK(field->name() == "n");
        CHECK_FALSE(field->is_file());
        std::string data;
        for (;;) {
            auto [cec, chunk] = co_await field->chunk();
            CHECK_FALSE(cec);
            if (!chunk) {
                break;
            }
            data += *chunk;
        }
        CHECK(data == "abcdef");
        auto [e2, f2] = co_await stream.next_field();
        CHECK_FALSE(e2);
        CHECK_FALSE(f2.has_value());
        CHECK(stream.done());
        CHECK(stream.part_count() == 1);
    };
    run_task(run_ok());

    auto run_limit = [&]() -> Task {
        Body body = body_from(body_text);
        MultipartStream stream(body, "B", 3, 10);
        auto [fec, field] = co_await stream.next_field();
        CHECK_FALSE(fec);
        REQUIRE(field.has_value());
        auto [cec, chunk] = co_await field->chunk();
        CHECK(cec == make_error_code(std::errc::message_size));
        CHECK_FALSE(chunk.has_value());
    };
    run_task(run_limit());

    auto run_truncated = [&]() -> Task {
        Body body = body_from("--B\r\nContent-Disposition: form-data; name=\"n\"\r\n\r\nabc");
        MultipartStream stream(body, "B");
        auto [fec, field] = co_await stream.next_field();
        CHECK_FALSE(fec);
        REQUIRE(field.has_value());
        auto [cec, chunk] = co_await field->chunk();
        CHECK(cec == make_error_code(std::errc::invalid_argument));
        CHECK_FALSE(chunk.has_value());
    };
    run_task(run_truncated());

    auto run_invalid_boundary = [&]() -> Task {
        Body body = body_from("--B--\r\n");
        MultipartStream stream(body, "");
        auto [fec, field] = co_await stream.next_field();
        CHECK(fec == make_error_code(std::errc::invalid_argument));
        CHECK_FALSE(field.has_value());
    };
    run_task(run_invalid_boundary());
}

TEST_CASE("multipart_stream: MultipartField bytes/text and invalidation", "[multipart]") {
    const std::string raw = "--B\r\nContent-Disposition: form-data; name=\"s\"\r\n\r\nhello\r\n--B\r\n"
                            "Content-Disposition: form-data; name=\"bad\"\r\n\r\n\xff\r\n--B--\r\n";
    auto run_helpers = [&]() -> Task {
        Body body = body_from(raw);
        MultipartStream stream(body, "B");
        auto [e1, f1] = co_await stream.next_field();
        CHECK_FALSE(e1);
        REQUIRE(f1.has_value());
        CHECK(f1->name() == "s");
        auto [te, text] = co_await f1->text();
        CHECK_FALSE(te);
        CHECK(text == "hello");
        auto [be, more] = co_await f1->bytes();
        CHECK_FALSE(be);
        CHECK(more.empty());

        auto [e2, f2] = co_await stream.next_field();
        CHECK_FALSE(e2);
        REQUIRE(f2.has_value());
        // next_field() invalidates the previous field handle.
        auto [se, stale] = co_await f1->chunk();
        CHECK(se == make_error_code(std::errc::invalid_argument));
        CHECK_FALSE(stale.has_value());
        // Invalid UTF-8 is rejected by text(), not bytes()/chunk().
        auto [ie, bad] = co_await f2->text();
        CHECK(ie == make_error_code(std::errc::illegal_byte_sequence));
        CHECK(bad.empty());
    };
    run_task(run_helpers());
}
