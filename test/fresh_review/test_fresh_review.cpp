// Fresh independent review probes (2026-12-24). Standalone target, not part of test_unit.
// Every CHECK below states the expected behaviour; on the reviewed revision the
// failing assertions are the confirmed defects listed in the review report.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include <simple_http/client/detail/h2_protocol.h>
#include <simple_http/client/detail/helpers.h>
#include <simple_http/core/cancel_token.h>
#include <simple_http/detail/stream_cancel.h>
#include <simple_http/engine/h1/parser.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/http/request.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/detail/compressing_sink.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/middleware/path.h>
#include <simple_http/middleware/session.h>
#include <simple_http/proxy/websocket_tunnel.h>
#include <simple_http/sse/stream.h>

#include "../unit/coro_test_support.h"

namespace {
int g_failures = 0;
void check(bool ok, const char *file, int line, const char *expr) {
    if (!ok) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s\n", file, line, expr);
    }
}
} // namespace

#define CHECK(expr) check((expr), __FILE__, __LINE__, #expr)

static simple_http::h1::H1Parser::State parse_request(std::string_view wire, simple_http::h1::ParsedHead &out) {
    simple_http::h1::H1Parser p;
    p.feed(wire);
    const auto st = p.parse_head();
    if (st == simple_http::h1::H1Parser::State::Done) {
        out = p.head();
    }
    return st;
}

template <class T> static T run_result(simple_http::capy::task<T> task) {
    simple_http::corosio::io_context context{1};
    std::optional<T> out;
    auto wrapper = [&]() -> simple_http::capy::task<> {
        out.emplace(co_await std::move(task));
        co_return;
    };
    auto body = wrapper();
    simple_http::capy::run_async(context.get_executor())(std::move(body));
    context.run();
    return std::move(*out);
}

static simple_http::Error run_error(simple_http::capy::task<simple_http::Error> task) {
    return run_result(std::move(task));
}

static void run_void(simple_http::capy::task<> task) {
    simple_http::corosio::io_context context{1};
    simple_http::capy::run_async(context.get_executor())(std::move(task));
    context.run();
}

namespace {

class MockSink final : public simple_http::ResponseSink {
  public:
    int status{0};
    simple_http::Headers headers;
    std::string body;
    bool started{false};
    bool finished{false};
    bool closed{false};
    bool aborted{false};
    bool info_sent{false};

    simple_http::capy::task<simple_http::Error> send_head(int code, simple_http::Headers fields,
                                                          std::optional<std::size_t>, bool) override {
        status = code;
        headers = std::move(fields);
        started = true;
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> write_body(std::string_view data) override {
        body.append(data);
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> finish_body(std::string_view last) override {
        body.append(last);
        finished = true;
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> abort() override {
        aborted = true;
        co_return simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> send_informational(int, simple_http::Headers) override {
        info_sent = true;
        co_return simple_http::Error{};
    }
    bool head_request() const noexcept override { return false; }
    bool keep_alive() const noexcept override { return !closed; }
    void close_after() noexcept override { closed = true; }
};

class StringStream {
  public:
    std::string in;
    std::size_t in_pos{0};
    std::string out;
    simple_http::capy::task<std::tuple<std::error_code, std::size_t>> read_some(simple_http::capy::mutable_buffer buf) {
        if (in_pos >= in.size()) {
            co_return std::tuple<std::error_code, std::size_t>{simple_http::Error{}, 0};
        }
        const std::size_t n = std::min(buf.size(), in.size() - in_pos);
        std::memcpy(buf.data(), in.data() + in_pos, n);
        in_pos += n;
        co_return std::tuple<std::error_code, std::size_t>{simple_http::Error{}, n};
    }
    simple_http::capy::task<std::tuple<std::error_code, std::size_t>>
    read_some(std::span<simple_http::capy::mutable_buffer const> bufs) {
        std::size_t total = 0;
        for (const auto &b : bufs) {
            if (in_pos >= in.size()) {
                break;
            }
            const std::size_t n = std::min(b.size(), in.size() - in_pos);
            std::memcpy(b.data(), in.data() + in_pos, n);
            in_pos += n;
            total += n;
        }
        co_return std::tuple<std::error_code, std::size_t>{simple_http::Error{}, total};
    }
    simple_http::capy::task<std::tuple<std::error_code, std::size_t>>
    write_some(std::span<simple_http::capy::const_buffer const> bufs) {
        return write_some<decltype(bufs)>(bufs);
    }
    simple_http::capy::task<std::tuple<std::error_code, std::size_t>> write_some(simple_http::capy::const_buffer buf) {
        out.append(static_cast<const char *>(buf.data()), buf.size());
        co_return std::tuple<std::error_code, std::size_t>{simple_http::Error{}, buf.size()};
    }
    template <class Buffers>
        requires requires(const Buffers &b) { b.begin(); }
    simple_http::capy::task<std::tuple<std::error_code, std::size_t>> write_some(const Buffers &bufs) {
        std::size_t total = 0;
        for (const auto &b : bufs) {
            out.append(static_cast<const char *>(b.data()), b.size());
            total += b.size();
        }
        co_return std::tuple<std::error_code, std::size_t>{simple_http::Error{}, total};
    }
};

class FailingStore final : public simple_http::SessionStore {
  public:
    int save_calls{0};
    int destroy_calls{0};
    bool fail_save{true};

    simple_http::capy::task<LoadResult> load(std::string_view) override {
        co_return LoadResult{simple_http::Error{}, std::nullopt};
    }
    simple_http::capy::task<simple_http::Error> save(std::string_view, simple_http::SessionData) override {
        ++save_calls;
        co_return fail_save ? std::make_error_code(std::errc::io_error) : simple_http::Error{};
    }
    simple_http::capy::task<simple_http::Error> destroy(std::string_view) override {
        ++destroy_calls;
        co_return simple_http::Error{};
    }
};

} // namespace

int main() {
    using simple_http::h1::H1Parser;
    using simple_http::h1::H1ResponseParser;
    namespace h1d = simple_http::h1::detail;

    // --- HTTP/1.x -----------------------------------------------------------
    // CONNECT authority-form must reject userinfo and normalize Host.
    {
        simple_http::h1::ParsedHead h;
        const auto st = parse_request("CONNECT u@host:443 HTTP/1.1\r\nHost: other\r\n\r\n", h);
        CHECK(st == H1Parser::State::Error);
    }
    // HTTP/1.2 is a higher minor version and should be handled as HTTP/1.1.
    {
        simple_http::h1::ParsedHead h;
        const auto st = parse_request("GET / HTTP/1.2\r\nHost: a\r\n\r\n", h);
        CHECK(st == H1Parser::State::Done);
        CHECK(h.version == simple_http::Version::Http11);
    }
    // Field-name length is bounded by max_header_bytes, not a hard 200 bytes.
    {
        simple_http::h1::ParsedHead h;
        const std::string name(201, 'a');
        const auto st = parse_request("GET / HTTP/1.1\r\nHost: a\r\n" + name + ": v\r\n\r\n", h);
        CHECK(st == H1Parser::State::Done);
    }
    // accept_any_status widens to any 3-digit code (000..999).
    {
        H1ResponseParser p(true);
        p.feed("HTTP/1.1 099 X\r\nContent-Length: 0\r\n\r\n");
        CHECK(p.parse_head() == H1ResponseParser::State::Done);
        CHECK(p.head().status == 99);
    }
    // Apostrophe is a valid reg-name character in Host.
    CHECK(h1d::valid_host_bytes("foo'bar"));
    // HTTP/1.0 cannot be a WebSocket upgrade candidate (prepare requires 1.1).
    {
        simple_http::h1::ParsedHead h;
        h.method = simple_http::Method::Get;
        h.version = simple_http::Version::Http1;
        h.headers.add("connection", "Upgrade");
        h.headers.add("upgrade", "websocket");
        CHECK(!h1d::is_websocket_upgrade(h));
    }
    // TLS peer close without close_notify maps to ClientDisconnected.
    {
        const simple_http::Error ec = simple_http::capy::make_error_code(simple_http::capy::error::stream_truncated);
        CHECK(simple_http::h1::is_peer_disconnect_error(ec));
    }

    // 1xx responses must not carry Content-Length (RFC 9110 8.6).
    {
        StringStream stream;
        simple_http::h1::H1Sink<StringStream> sink(stream, simple_http::Version::Http11, false, true);
        simple_http::Headers h;
        h.add("content-length", "0");
        (void)run_error(sink.send_informational(103, std::move(h)));
        CHECK(stream.out.find("content-length") == std::string::npos);
    }

    // --- HTTP/2 one-shot response reader -----------------------------------
    {
        using namespace simple_http::h2;
        simple_http::detail::H2ResponseReader r(65536, 65536, simple_http::Method::Get);
        H2FrameHeader h{};
        h.type = static_cast<std::uint8_t>(H2FrameType::Headers);
        h.stream_id = 1;
        h.flags = H2_FLAG_END_STREAM;
        h.length = 1;
        const int rc1 = r.on_headers(h, std::string_view("\x88", 1));
        H2FrameHeader c{};
        c.type = static_cast<std::uint8_t>(H2FrameType::Continuation);
        c.stream_id = 1;
        c.flags = H2_FLAG_END_HEADERS;
        c.length = 0;
        const int rc2 = r.on_headers(c, {});
        CHECK(rc1 == 0);
        CHECK(rc2 == 1);
        CHECK(r.complete());
    }
    {
        using namespace simple_http::h2;
        simple_http::detail::H2ResponseReader r(65536, 65536, simple_http::Method::Get);
        H2FrameHeader h{};
        h.type = static_cast<std::uint8_t>(H2FrameType::Headers);
        h.stream_id = 1;
        h.flags = 0;
        h.length = 1;
        const int rc1 = r.on_headers(h, std::string_view("\x88", 1));
        H2FrameHeader c{};
        c.type = static_cast<std::uint8_t>(H2FrameType::Continuation);
        c.stream_id = 1;
        c.flags = H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM;
        c.length = 0;
        const int rc2 = r.on_headers(c, {});
        CHECK(rc1 == 0);
        CHECK(rc2 == 0);
        CHECK(!r.complete());
    }
    {
        using namespace simple_http::h2;
        simple_http::detail::H2ResponseReader r(65536, 65536, simple_http::Method::Get);
        H2FrameHeader h{};
        h.type = static_cast<std::uint8_t>(H2FrameType::Headers);
        h.stream_id = 1;
        h.flags = H2_FLAG_END_HEADERS;
        h.length = 1;
        CHECK(r.on_headers(h, std::string_view("\x88", 1)) == 0);
        H2FrameHeader t{};
        t.type = static_cast<std::uint8_t>(H2FrameType::Headers);
        t.stream_id = 1;
        t.flags = H2_FLAG_END_STREAM;
        t.length = 0;
        CHECK(r.on_headers(t, {}) == 0);
        H2FrameHeader tc{};
        tc.type = static_cast<std::uint8_t>(H2FrameType::Continuation);
        tc.stream_id = 1;
        tc.flags = H2_FLAG_END_HEADERS;
        tc.length = 0;
        CHECK(r.on_headers(tc, {}) == 1);
    }

    // --- SSE ----------------------------------------------------------------
    {
        simple_http::SseParser p;
        CHECK(p.feed("data: x\r\r").empty());
        const auto events = p.finish();
        CHECK(events.size() == 1);
        if (!events.empty()) {
            CHECK(events[0].data == "x");
        }
    }
    {
        simple_http::SseParser p;
        CHECK(p.feed("retry: 1000\n\n").empty());
        const auto events = p.feed("data: y\n\n");
        CHECK(events.size() == 1);
        if (!events.empty()) {
            CHECK(!events[0].retry_ms.has_value());
        }
    }

    // --- Framework / middleware --------------------------------------------
    {
        auto req = simple_http::coro_test::make_request("/", simple_http::Method::Get, {{"cookie", "sid"}});
        // Go net/http readCookies keeps a no-'=' segment as an empty value.
        CHECK(req->cookie("sid") == std::optional<std::string_view>{""});
    }
    {
        std::string seen;
        auto mw = simple_http::middleware::clean_path();
        auto req = simple_http::coro_test::make_request("/pets/?q=1", simple_http::Method::Get);
        auto sink = simple_http::coro_test::run_middleware(
            mw, req, [&seen](simple_http::Request &r, simple_http::Response &res) -> simple_http::capy::task<> {
                seen.assign(r.path());
                co_await res.send("ok");
            });
        CHECK(seen == "/pets/");
    }
    {
        MockSink inner;
        auto req = simple_http::coro_test::make_request("/", simple_http::Method::Get);
        simple_http::middleware::detail::EtagSink etag(inner, *req, simple_http::middleware::EtagConfig{});
        (void)run_error(etag.abort());
        CHECK(inner.aborted);
    }
    {
        MockSink inner;
        auto req = simple_http::coro_test::make_request("/", simple_http::Method::Get);
        simple_http::middleware::detail::EtagSink etag(inner, *req, simple_http::middleware::EtagConfig{});
        const auto ec = run_error(etag.send_informational(103, simple_http::Headers{}));
        CHECK(!ec);
        CHECK(inner.info_sent);
    }
    {
        MockSink inner;
        simple_http::CompressionConfig cfg;
        cfg.enabled = true;
        cfg.min_bytes = 0;
        cfg.max_buffer_bytes = 0;
        simple_http::CompressingSink comp(inner, cfg, "gzip", false);
        simple_http::Headers h;
        h.add("content-type", "text/plain");
        CHECK(!run_error(comp.send_head(200, std::move(h), std::size_t{5}, false, simple_http::Headers{})));
        CHECK(!run_error(comp.write_body("he")));
        CHECK(!run_error(comp.flush()));
        CHECK(inner.started);
        CHECK(!inner.finished);
    }
    {
        MockSink inner;
        simple_http::CompressionConfig cfg;
        cfg.enabled = true;
        cfg.min_bytes = 1024;
        cfg.max_buffer_bytes = 0;
        simple_http::CompressingSink comp(inner, cfg, "gzip", false);
        simple_http::Headers h;
        h.add("content-type", "text/plain");
        CHECK(!run_error(comp.send_head(200, std::move(h), std::size_t{4}, false, simple_http::Headers{})));
        CHECK(!run_error(comp.write_body("tiny")));
        CHECK(!run_error(comp.finish_body({}, simple_http::Headers{})));
        CHECK(!inner.headers.contains("content-encoding"));
        const auto vary = inner.headers.get("vary");
        CHECK(vary.has_value() && vary->find("Accept-Encoding") != std::string_view::npos);
    }
    {
        simple_http::Router router;
        router.get("/x", [](simple_http::Request &, simple_http::Response &res) -> simple_http::capy::task<> {
            res.status(999);
            co_return;
        });
        auto req = simple_http::coro_test::make_request("/x", simple_http::Method::Get);
        auto sink = simple_http::coro_test::dispatch(router, req);
        CHECK(sink->last_status == 500);
    }
    {
        MockSink inner;
        auto req = simple_http::coro_test::make_request("/", simple_http::Method::Get);
        simple_http::middleware::detail::EtagSink etag(inner, *req, simple_http::middleware::EtagConfig{});
        CHECK(!run_error(etag.send_head(200, simple_http::Headers{}, std::size_t{5}, false)));
        CHECK(!run_error(etag.write_body("he")));
        CHECK(!run_error(etag.flush()));
        CHECK(!inner.finished);
        CHECK(inner.body == "he");
    }
    {
        MockSink inner;
        const std::string tag = "\"2-" + std::to_string(simple_http::middleware::detail::crc32_ieee("hi")) + "\"";
        auto req = simple_http::coro_test::make_request("/", simple_http::Method::Get,
                                                        {{"if-none-match", "\"other\""}, {"if-none-match", tag}});
        simple_http::middleware::detail::EtagSink etag(inner, *req, simple_http::middleware::EtagConfig{});
        CHECK(!run_error(etag.send_head(200, simple_http::Headers{}, std::size_t{2}, false)));
        CHECK(!run_error(etag.write_body("hi")));
        CHECK(!run_error(etag.finish_body("")));
        CHECK(inner.status == 304);
    }
    {
        auto store = std::make_shared<FailingStore>();
        auto session = std::make_shared<simple_http::Session>("new", simple_http::SessionData{},
                                                              std::function<void(std::string_view)>{});
        session->set("k", "v");
        simple_http::detail::SessionCommit commit(store, session, "old", 0);
        run_void(commit.commit());
        CHECK(store->save_calls == 1);
        CHECK(store->destroy_calls == 0);
        CHECK(session->dirty());
        CHECK(!commit.committed());
    }
    {
        auto req = simple_http::coro_test::make_request(
            "/", simple_http::Method::Post, {{"host", "example.com"}, {"referer", "ws://example.com/x"}},
            simple_http::Body(simple_http::Body::Reader{}), "", /*secure=*/true);
        const auto reason = simple_http::detail::csrf_origin_failure(*req, {});
        CHECK(reason.has_value());
    }
    {
        namespace fs = std::filesystem;
        const fs::path dir = fs::temp_directory_path() / ("fresh_review_" + std::to_string(::getpid()));
        fs::create_directories(dir);
        {
            std::ofstream(dir / "a.txt") << "hello";
            std::ofstream(dir / "a.txt.gz") << "fake";
        }
        simple_http::Router router;
        router.static_files("/static", dir);
        auto req = simple_http::coro_test::make_request("/static/a.txt", simple_http::Method::Get);
        auto sink = simple_http::coro_test::dispatch(router, req);
        CHECK(sink->has_header("vary"));
        fs::remove_all(dir);
    }

    // --- Client helpers -----------------------------------------------------
    {
        using namespace simple_http::detail;
        const auto base = parse_url("http://host/a/b");
        CHECK(base.has_value());
        if (base) {
            CHECK(resolve_redirect_location(*base, "http://host/a/../b") == "http://host/b");
            CHECK(resolve_redirect_location(*base, "//host/a/../b") == "http://host/b");
        }
    }
    {
        simple_http::corosio::io_context ioc{1};
        auto token = simple_http::CancelToken::root();
        bool cancelled = false;
        {
            simple_http::detail::StreamCancelBinding binding;
            binding.bind(token, ioc, [&cancelled] { cancelled = true; });
            binding.bind(simple_http::CancelToken{}, ioc, [&cancelled] { cancelled = true; });
            token.cancel();
            ioc.run();
        }
        CHECK(!cancelled);
    }

    // ClientStream write operations after cancel must report operation_canceled.
    {
        auto stream = std::make_unique<simple_http::ClientStream>(
            simple_http::ClientByteStream(StringStream{}), simple_http::Method::Get,
            /*request_chunked=*/false, /*expect_continue=*/false, /*auto_decompress=*/false,
            /*max_body_bytes=*/0, /*max_header_bytes=*/65536, std::chrono::milliseconds{0},
            std::chrono::milliseconds{1000}, std::chrono::milliseconds{0}, nullptr, nullptr,
            /*request_has_body=*/false);
        stream->cancel();
        CHECK(run_error(stream->finish()) == std::errc::operation_canceled);
        CHECK(run_error(stream->finish_trailers(simple_http::Headers{})) == std::errc::operation_canceled);
    }

    // ClientStream stops at max_body_bytes and stays in the error state.
    {
        StringStream ss;
        ss.in = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                "8\r\n12345678\r\n8\r\nabcdefgh\r\n2\r\nzz\r\n0\r\n\r\n";
        auto stream = std::make_unique<simple_http::ClientStream>(
            simple_http::ClientByteStream(std::move(ss)), simple_http::Method::Get,
            /*request_chunked=*/false, /*expect_continue=*/false, /*auto_decompress=*/false,
            /*max_body_bytes=*/10, /*max_header_bytes=*/65536, std::chrono::milliseconds{0},
            std::chrono::milliseconds{1000}, std::chrono::milliseconds{0}, nullptr, nullptr,
            /*request_has_body=*/false);
        const auto first = run_result(stream->read());
        CHECK(!std::get<0>(first));
        CHECK(std::get<1>(first).data == "12345678");
        const auto second = run_result(stream->read());
        CHECK(std::get<0>(second) == std::errc::message_size);
        const auto third = run_result(stream->read());
        CHECK(std::get<0>(third) == std::errc::message_size);
        CHECK(std::get<1>(third).data.empty());
    }

    // --- Reverse proxy ------------------------------------------------------
    {
        simple_http::WebSocketReverseProxyTarget target;
        target.host = "[::1]";
        target.port = 8080;
        CHECK(simple_http::detail::websocket_tunnel_authority(target) == "[::1]:8080");
    }

    std::printf("fresh_review: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
