// Framework-core gaps closed against the Go/Rust ecosystems:
// proto/query.h + Request::query_params (Go r.URL.Query / axum Query<T>),
// proto/multipart.h (axum Multipart / Go ParseMultipartForm),
// Response::redirect / sse_* (http.Redirect / axum sse), and the
// real_ip / clean_path / strip_prefix middleware (chi RealIP / CleanPath /
// StripPrefix, tower-http equivalents).

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "test_support.h"
#include <simple_http/core/asio_compat.h>
#include <simple_http/handler/builtin_middleware.h>
#include <simple_http/handler/router_static.h>

using namespace simple_http;
using namespace simple_http::test;

namespace {

RequestPtr make_request(asio::io_context &ctx, std::string target, Method method = Method::Get,
                        const char *peer = "0.0.0.0") {
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor(),
                                         asio::ip::tcp::endpoint{asio::ip::make_address(peer), 4444});
    req->set_target(std::move(target));
    req->set_method(method);
    req->body().finish();
    return req;
}

std::shared_ptr<FakeResponseSink> dispatch(asio::io_context &ctx, Router &router, RequestPtr req) {
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);
    REQUIRE(run_on(ctx, await_dispatch(router, req, res)));
    return writer;
}

} // namespace

// --- query parsing -----------------------------------------------------------

TEST_CASE("proto/query: decodes pairs, plus-as-space and percent escapes", "[forms]") {
    auto q = QueryParams::parse("a=1&b=hello+world&c=%E4%B8%AD&flag");
    CHECK(q.get("a") == "1");
    CHECK(q.get("b") == "hello world");
    CHECK(q.get("c") == "\xE4\xB8\xAD"); // UTF-8 bytes pass through
    CHECK(q.get("flag") == "");
    CHECK_FALSE(q.get("missing").has_value());
    CHECK(q.contains("flag"));
    CHECK(q.items().size() == 4);
}

TEST_CASE("proto/query: repeated names keep every value in order", "[forms]") {
    auto q = QueryParams::parse("tag=a&tag=b&x=1&tag=c");
    CHECK(q.get("tag") == "a"); // first wins for get()
    CHECK(q.get_all("tag").size() == 3);
    CHECK(q.get_all("tag")[1] == "b");
    // Undecodable escapes survive verbatim rather than failing the parse.
    auto bad = QueryParams::parse("v=%zz&ok=1");
    CHECK(bad.get("v") == "%zz");
    CHECK(bad.get("ok") == "1");
    // An empty string is an empty parse; a lone '&' too.
    CHECK(QueryParams::parse("").empty());
    CHECK(QueryParams::parse("&").empty());
}

TEST_CASE("proto/query: a request's own query is parsed on the Request", "[forms]") {
    asio::io_context ctx;
    auto req = make_request(ctx, "/search?q=cat&page=2");
    CHECK(req->query_params().get("q") == "cat");
    CHECK(req->query_params().get("page") == "2");
    CHECK_FALSE(req->query_params().empty());
    auto bare = make_request(ctx, "/plain");
    CHECK(bare->query_params().empty());
}

// --- multipart --------------------------------------------------------------

TEST_CASE("proto/multipart: boundary extraction", "[forms]") {
    CHECK(multipart_boundary("multipart/form-data; boundary=----abc") == "----abc");
    CHECK(multipart_boundary("multipart/form-data; boundary=\"----abc\"") == "----abc");
    CHECK(multipart_boundary("multipart/form-data; charset=utf-8; boundary=X") == "X");
    CHECK_FALSE(multipart_boundary("multipart/form-data").has_value());
    CHECK_FALSE(multipart_boundary("text/plain; boundary=").has_value());
}

TEST_CASE("proto/multipart: fields and files split by the boundary", "[forms]") {
    const std::string body = "--B\r\n"
                             "Content-Disposition: form-data; name=\"title\"\r\n"
                             "\r\n"
                             "hello\r\n"
                             "--B\r\n"
                             "Content-Disposition: form-data; name=\"up\"; filename=\"a.txt\"\r\n"
                             "Content-Type: text/plain\r\n"
                             "\r\n"
                             "file bytes\r\n"
                             "--B--\r\n";
    auto parts = parse_multipart(body, "B");
    REQUIRE(parts.has_value());
    REQUIRE(parts->size() == 2);
    CHECK((*parts)[0].name == "title");
    CHECK((*parts)[0].data == "hello");
    CHECK((*parts)[0].filename.empty());
    CHECK((*parts)[1].name == "up");
    CHECK((*parts)[1].filename == "a.txt");
    CHECK((*parts)[1].content_type == "text/plain");
    CHECK((*parts)[1].data == "file bytes");
}

TEST_CASE("proto/multipart: a leading CRLF is tolerated and framing errors are nullopt", "[forms]") {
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

TEST_CASE("proto/multipart: a part whose content ends with CRLF keeps it", "[forms]") {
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

TEST_CASE("proto/multipart: a quoted filename may contain a semicolon", "[forms]") {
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

TEST_CASE("proto/multipart: MultipartForm encodes what parse_multipart decodes", "[forms]") {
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

TEST_CASE("proto/multipart: MultipartForm quoting and shape", "[forms]") {
    // `"` and `\` are backslash-escaped on the wire (Go escapeQuotes), so a
    // value stays inside one quoted-string pair.
    MultipartForm quotes{"Q"};
    quotes.field("a\"b", "v\\w");
    // name/filename are escaped inside their quoted pair; part data travels
    // verbatim (only framing-adjacent names are quoted, like Go's Writer).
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

TEST_CASE("proto/request: cookie() picks a name from the Cookie header", "[forms]") {
    asio::io_context ctx;
    auto req = make_request(ctx, "/");
    CHECK_FALSE(req->cookie("sid").has_value());
    req->mutable_headers().add_lower("cookie", "theme=dark; sid=abc123; prefs=\"a,b\"");
    CHECK(req->cookie("sid") == "abc123");
    CHECK(req->cookie("theme") == "dark");
    // Quoted values are returned without quotes.
    CHECK(req->cookie("prefs") == "a,b");
    CHECK_FALSE(req->cookie("missing").has_value());
}

TEST_CASE("proto/response: set_cookie formats a Set-Cookie header", "[forms]") {
    asio::io_context ctx;
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);
    REQUIRE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
    // (set_cookie is a builder; exercise it directly below.)
    auto writer2 = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res2 = std::make_shared<ResponseWriter>(writer2);
    res2->set_cookie("sid", "abc", std::chrono::seconds{3600}, "/", "", true, true, "Lax");
    // cookie-octet values need no quoting and are emitted verbatim.
    res2->set_cookie("plain", "a=b:c");
    REQUIRE(run_on(ctx, res2->status(status::ok).async_send("", asio::use_awaitable)));
    CHECK(writer2->header(field::set_cookie) == "sid=abc; Path=/; Max-Age=3600; Secure; HttpOnly; SameSite=Lax");
    // The second Set-Cookie is a separate field; Headers::get returns the first.
    CHECK(writer2->last_headers.count(field::set_cookie) == 2);
    bool found_plain = false;
    for (const auto &[name, value] : writer2->last_headers) {
        if (name == "set-cookie" && value == "plain=a=b:c")
            found_plain = true;
    }
    CHECK(found_plain);
}

TEST_CASE("proto/response: set_cookie rejects bytes outside the cookie grammar", "[forms]") {
    // RFC 6265 §4.1.1: quoting is not an escape. A DQUOTE, backslash, comma,
    // semicolon, space or control byte would end the value and let an
    // attacker-chosen attribute into the header, so the field is refused
    // (which fails the response closed, like a CR/LF in header()).
    const std::string bad_values[] = {"a;b", "a b", "a,b", "a\"b", "a\\b", "a\r\nb", std::string{"a\0b", 3}};
    for (const auto &bad : bad_values) {
        asio::io_context ctx;
        auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(writer);
        res->set_cookie("sid", bad);
        CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
        CHECK_FALSE(writer->has_header(field::set_cookie));
    }

    const std::string bad_names[] = {"", "a b", "a=b", "a\r\nb"};
    for (const auto &bad : bad_names) {
        asio::io_context ctx;
        auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(writer);
        res->set_cookie(bad, "v");
        CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
    }

    // Attributes are restricted too: a ';' in Path/Domain would inject one.
    for (const auto &bad : {std::string{"a;b"}, std::string{"a,b"}}) {
        asio::io_context ctx;
        auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(writer);
        res->set_cookie("sid", "v", {}, bad, "", false, false, {});
        CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
        res = std::make_shared<ResponseWriter>(writer = std::make_shared<FakeResponseSink>(ctx.get_executor()));
        res->set_cookie("sid", "v", {}, "/", bad, false, false, {});
        CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
    }
}

TEST_CASE("middleware: redirect_slashes 301s the slash form to the canonical path", "[forms]") {
    Router router;
    router.use(middleware::redirect_slashes());
    router.route({Method::Get}, "/pets", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        co_await res->status(status::ok).async_send("pets", asio::use_awaitable);
    });

    asio::io_context ctx;
    {
        auto req = make_request(ctx, "/pets/?q=1");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::moved_permanently);
        CHECK(writer->header(field::location) == "/pets?q=1"); // query preserved
    }
    {
        // The canonical form reaches the route; the root "/" is untouched.
        auto writer = dispatch(ctx, router, make_request(ctx, "/pets"));
        CHECK(writer->last_status == status::ok);
        auto writer_root = dispatch(ctx, router, make_request(ctx, "/"));
        CHECK(writer_root->last_status == status::not_found); // no route at "/" — not redirected
    }
}

TEST_CASE("proto/multipart: read_multipart_body on a request", "[forms]") {
    asio::io_context ctx;
    // Built by hand, not make_request: a real request body is fed before
    // finish(), whereas make_request's unconditional finish() would put the
    // Eof frame ahead of the data we feed here.
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor(), asio::ip::tcp::endpoint{});
    req->set_target("/up");
    req->set_method(Method::Post);
    req->mutable_headers().add_lower("content-type", "multipart/form-data; boundary=xyz");
    (void)req->body().feed("--xyz\r\nContent-Disposition: form-data; name=\"n\"\r\n\r\nv\r\n--xyz--\r\n");
    req->body().finish();

    auto form = run_on(ctx, as_expected(read_multipart_body(*req, asio::as_tuple(asio::use_awaitable))));
    REQUIRE(form.has_value());
    REQUIRE(form->has_value());
    CHECK((**form)[0].name == "n");
    CHECK((**form)[0].data == "v");
}

TEST_CASE("proto/multipart: read_urlencoded_body on a request", "[forms]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor(), asio::ip::tcp::endpoint{});
    req->set_target("/form");
    req->set_method(Method::Post);
    (void)req->body().feed("a=1&b=two+words");
    req->body().finish();

    auto form = run_on(ctx, as_expected(read_urlencoded_body(*req, asio::as_tuple(asio::use_awaitable))));
    REQUIRE(form.has_value());
    REQUIRE(form->has_value());
    CHECK((*form)->get("a") == "1");
    CHECK((*form)->get("b") == "two words");
}

// --- redirect & SSE ----------------------------------------------------------

TEST_CASE("proto/response: redirect sets Status and Location", "[forms]") {
    asio::io_context ctx;
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);
    REQUIRE(run_on(ctx, res->redirect("/login").async_send("", asio::use_awaitable)));
    CHECK(writer->last_status == status::found);
    CHECK(writer->header(field::location) == "/login");

    auto writer2 = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res2 = std::make_shared<ResponseWriter>(writer2);
    REQUIRE(run_on(ctx, res2->redirect("/moved", status::permanent_redirect).async_send("", asio::use_awaitable)));
    CHECK(writer2->last_status == status::permanent_redirect);
    CHECK(writer2->header(field::location) == "/moved");
}

TEST_CASE("proto/response: SSE frames are well-formed events", "[forms]") {
    asio::io_context ctx;
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);

    REQUIRE(run_on(ctx, res->async_sse_begin(asio::use_awaitable)));
    CHECK(writer->begun);
    CHECK(writer->last_headers.get("content-type") == "text/event-stream; charset=utf-8");
    CHECK(writer->last_headers.get("cache-control") == "no-cache");

    REQUIRE(run_on(ctx, res->async_sse_event("hello", asio::use_awaitable)));
    REQUIRE(run_on(ctx, res->async_sse_event("l1\nl2", "update", "42", "", asio::use_awaitable)));
    REQUIRE(run_on(ctx, res->async_sse_comment("keepalive", asio::use_awaitable)));

    CHECK(writer->chunks.size() == 3);
    CHECK(writer->chunks[0] == "data: hello\n\n");
    CHECK(writer->chunks[1] == "event: update\nid: 42\ndata: l1\ndata: l2\n\n");
    CHECK(writer->chunks[2] == ": keepalive\n\n");
}

// --- real_ip / clean_path / strip_prefix middleware --------------------------

TEST_CASE("middleware: real_ip resolves from X-Forwarded-For", "[forms]") {
    Router router;
    std::string seen;
    router.use(middleware::real_ip({"10.0.0.1"}));
    router.route(any_methods, "/ip", [&](RequestPtr req, ResponsePtr res) -> asio::awaitable<void> {
        const auto *ip = req->get_state<middleware::ClientIp>();
        seen = ip ? ip->value : "";
        co_await res->status(status::ok).async_send("ok", asio::use_awaitable);
    });

    asio::io_context ctx;
    {
        auto req = make_request(ctx, "/ip", Method::Get, "10.0.0.1");
        req->mutable_headers().add_lower("x-forwarded-for", "203.0.113.7, 10.0.0.1");
        auto writer = dispatch(ctx, router, req);
        CHECK(seen == "203.0.113.7"); // original client, not the proxy
    }
    // No forwarded header: no ClientIp state, and the route still runs.
    seen = "cleared";
    dispatch(ctx, router, make_request(ctx, "/ip", Method::Get, "10.0.0.1"));
    CHECK(seen.empty()); // handler saw no ClientIp and stored ""
}

TEST_CASE("middleware: real_ip skips trusted proxies right-to-left", "[forms]") {
    Router router;
    std::string seen;
    router.use(middleware::real_ip({"10.0.0.1"}));
    router.route(any_methods, "/ip", [&](RequestPtr req, ResponsePtr res) -> asio::awaitable<void> {
        const auto *ip = req->get_state<middleware::ClientIp>();
        seen = ip ? ip->value : "";
        co_await res->status(status::ok).async_send("ok", asio::use_awaitable);
    });

    asio::io_context ctx;
    auto req = make_request(ctx, "/ip", Method::Get, "10.0.0.1");
    req->mutable_headers().add_lower("x-real-ip", "203.0.113.9"); // X-Real-IP wins
    auto writer = dispatch(ctx, router, req);
    CHECK(seen == "203.0.113.9");

    seen = "";
    auto req2 = make_request(ctx, "/ip", Method::Get, "10.0.0.1");
    req2->mutable_headers().add_lower("x-forwarded-for", "203.0.113.7, 10.0.0.1");
    dispatch(ctx, router, req2);
    CHECK(seen == "203.0.113.7"); // 10.0.0.1 is trusted, so the hop before it wins
}

TEST_CASE("middleware: clean_path normalizes and rejects traversal", "[forms]") {
    Router router;
    std::vector<std::string> seen;
    router.use(middleware::clean_path());
    router.route({Method::Get}, "/a/b", [&](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        seen.push_back("ab");
        co_await res->status(status::ok).async_send("ok", asio::use_awaitable);
    });

    asio::io_context ctx;
    {
        // Double slashes and dot segments collapse; the clean target reaches the route.
        auto req = make_request(ctx, "/a//./b");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::ok);
        CHECK(seen.back() == "ab");
        CHECK(req->path() == "/a/b"); // the request itself was rewritten
    }
    {
        // ".." segments are refused with a 400 before they can reach anything.
        auto req = make_request(ctx, "/a/../etc/passwd");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::bad_request);
    }
    {
        // A canonical path passes through untouched.
        auto req = make_request(ctx, "/a/b?q=1");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::ok);
        CHECK(req->query() == "q=1"); // the query survives
    }
}

TEST_CASE("middleware: strip_prefix re-mounts a sub-application at its root", "[forms]") {
    Router router;
    std::vector<std::string> seen;
    router.use(middleware::strip_prefix("/api"));
    router.route({Method::Get}, "/users", [&](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        seen.push_back("users");
        co_await res->status(status::ok).async_send("users", asio::use_awaitable);
    });

    asio::io_context ctx;
    {
        auto req = make_request(ctx, "/api/users?page=2");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::ok);
        CHECK(writer->last_body == "users");
        CHECK(seen.back() == "users");
        CHECK(req->path() == "/users");
        CHECK(req->query() == "page=2");
    }
    {
        // The bare prefix maps to "/".
        auto req = make_request(ctx, "/api");
        auto writer = dispatch(ctx, router, req);
        CHECK(writer->last_status == status::not_found); // no route at "/"
    }
    {
        // Outside the prefix, the request passes through untouched: no route at
        // "/health" ... answer 404, but the route table saw "/health".
        auto req = make_request(ctx, "/health");
        dispatch(ctx, router, req);
        CHECK(req->path() == "/health");
    }
}
TEST_CASE("proto/response: set_cookie can delete with a negative Max-Age", "[forms]") {
    asio::io_context ctx;
    // 0 is the default ("unspecified"), matching Go, so it emits no Max-Age.
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);
    res->set_cookie("sid", "", std::chrono::seconds{0}, "/");
    REQUIRE(run_on(ctx, res->status(status::ok).async_send("", asio::use_awaitable)));
    CHECK(writer->header(field::set_cookie) == "sid=; Path=/");

    // Go's http.SetCookie: a negative MaxAge is "delete now" and emits 0.
    auto writer2 = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res2 = std::make_shared<ResponseWriter>(writer2);
    res2->set_cookie("old", "", std::chrono::seconds{-5}, "/");
    REQUIRE(run_on(ctx, res2->status(status::ok).async_send("", asio::use_awaitable)));
    CHECK(writer2->header(field::set_cookie) == "old=; Path=/; Max-Age=0");
}

TEST_CASE("proto/multipart: CR/LF/NUL in a part parameter is rejected", "[forms]") {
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
