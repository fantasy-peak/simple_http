// Minimal reproductions for defects found while reviewing the C++17
// completion-token port. Each test asserts the *correct* behaviour, so it fails
// before the corresponding fix and passes afterwards.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>

#include "test_support.h"
#include <simple_http/client.h>
#include <simple_http/core/asio_compat.h>
#include <simple_http/server.h>

using namespace simple_http;
using namespace simple_http::test;

namespace {

// A ClientStream that is already finished: read() reports a normal EOF without
// producing bytes. Used to drive the buffered-Response path.
class FinishedClientStream final : public detail::ClientStream {
  public:
    explicit FinishedClientStream(asio::any_io_executor ex) : m_executor(std::move(ex)) {}

    void write(std::string, WriteCompletion done) override { std::move(done)(error_code{}); }
    void finish(std::string, WriteCompletion done) override { std::move(done)(error_code{}); }
    void read(detail::ReadCompletion done) override { std::move(done)(error_code{}, ReadResult::end()); }
    void cancel(WriteCompletion done) override { std::move(done)(error_code{}); }
    void await_head(WriteCompletion done) override { std::move(done)(error_code{}); }
    bool finished() const override { return true; }
    Version version() const override { return Version::Http11; }
    std::uint32_t id() const override { return 0; }
    std::shared_ptr<detail::ClientSession> session() const override { return nullptr; }
    asio::any_io_executor head_executor() const override { return m_executor; }

  private:
    asio::any_io_executor m_executor;
};

// Records which request-side terminator the Stream facade chose.
class TerminatorRecordingStream final : public detail::ClientStream {
  public:
    explicit TerminatorRecordingStream(asio::any_io_executor ex) : m_executor(std::move(ex)) {}

    void write(std::string, WriteCompletion done) override {
        ++writes;
        std::move(done)(error_code{});
    }
    void finish(std::string, WriteCompletion done) override {
        ++finishes;
        std::move(done)(error_code{});
    }
    void finish_trailers(Headers, WriteCompletion done) override {
        ++trailer_finishes;
        std::move(done)(error_code{});
    }
    void read(detail::ReadCompletion done) override { std::move(done)(error_code{}, ReadResult::end()); }
    void cancel(WriteCompletion done) override { std::move(done)(error_code{}); }
    void await_head(WriteCompletion done) override { std::move(done)(error_code{}); }
    bool finished() const override { return false; }
    Version version() const override { return Version::Http11; }
    std::uint32_t id() const override { return 0; }
    std::shared_ptr<detail::ClientSession> session() const override { return nullptr; }
    asio::any_io_executor head_executor() const override { return m_executor; }

    int writes{0};
    int finishes{0};
    int trailer_finishes{0};

  private:
    asio::any_io_executor m_executor;
};

} // namespace

// A compress decorator is installed whenever the client's Accept-Encoding is
// negotiable (no middleware::compress required) and it keeps a strong
// shared_ptr<Request>. The session middleware stores a Session on the request,
// and that Session captures the ResponseWriter so it can set cookies. The two
// edges close a cycle that outlives the handler.
TEST_CASE("review: compress decorator must not close a Request/Response cycle", "[review][regression]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    req->mutable_headers().add("accept-encoding", "gzip");

    auto inner = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto sink = maybe_compress_writer(inner, ctx.get_executor(), req, false);
    REQUIRE(sink != inner); // gzip was negotiated, so the decorator is installed

    auto res = std::make_shared<ResponseWriter>(sink);
    // This is the edge handler/session.h adds: the per-request Session (stored
    // in the request) holds the ResponseWriter to write the cookie header.
    req->set_state(res);

    std::weak_ptr<Request> weak_req = req;
    std::weak_ptr<ResponseWriter> weak_res = res;
    req.reset();
    res.reset();
    sink.reset();
    inner.reset();

    CHECK(weak_req.expired());
    CHECK(weak_res.expired());
}

// invoke_handler must always complete the handler, including when a callback
// handler throws synchronously. Otherwise the engine never runs after_handler /
// handler_finished: h1 stops reading, h2/h3 leak their concurrency slot.
TEST_CASE("review: invoke_handler completes a handler that throws synchronously", "[review][regression]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    auto inner = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(inner);

    bool done_called = false;
    HandlerCompletion done = asio::any_completion_handler<void()>([&done_called]() { done_called = true; });
    auto handler =
        make_handler([](RequestPtr, ResponsePtr, HandlerCompletion) { throw std::runtime_error("handler boom"); });

    invoke_handler(handler, req, res, SslHandle{}, std::move(done));
    ctx.run_for(std::chrono::milliseconds(200));

    CHECK(done_called);
}

// A buffered Response already owns the whole body; async_read_all must return
// it rather than walking the (finished) stream, which reports session_closed or
// an empty EOF.
TEST_CASE("review: buffered Response::async_read_all returns the buffered body", "[review][regression]") {
    asio::io_context ctx;
    detail::ResponseHead head;
    head.status = 200;
    head.version = Version::Http11;
    Response response{head, "hello"};

    std::optional<std::pair<error_code, std::string>> got;
    response.async_read_all(0, [&got](error_code ec, std::string body) { got = std::make_pair(ec, std::move(body)); });
    ctx.run_for(std::chrono::milliseconds(200));

    REQUIRE(got.has_value());
    CHECK_FALSE(got->first);
    CHECK(got->second == "hello");
}

// A stream may outlive its exchange (Response keeps it). Once the connection
// has been reused, that stale handle must not write into the new request or
// read/teardown the new response.
TEST_CASE("review: a finished h1 stream cannot act on the next exchange", "[review][regression]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request_a = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request_a->set_method(Method::Get);
    request_a->set_target("/a");
    std::shared_ptr<detail::ClientStream> stream_a;
    session->open_stream(request_a, [&stream_a](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream_a = std::move(s);
    });
    pump();
    REQUIRE(stream_a);

    transport->push("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n");
    bool head_a = false;
    stream_a->async_read_head([&head_a](error_code ec, detail::ResponseHead) { head_a = !ec; });
    pump();
    REQUIRE(head_a);

    bool body_a = false;
    stream_a->async_read([&body_a](error_code ec, ReadResult result) { body_a = !ec && result.eof; });
    pump();
    REQUIRE(body_a);

    // Reuse the idle h1 session with a streaming POST (chunked framing).
    auto request_b = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request_b->set_method(Method::Post);
    request_b->set_target("/b");
    request_b->set_stream_body(true);
    request_b->set_content_length(-1);
    std::shared_ptr<detail::ClientStream> stream_b;
    session->open_stream(request_b, [&stream_b](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream_b = std::move(s);
    });
    pump();
    REQUIRE(stream_b);

    const std::string written_before = transport->written();
    std::optional<error_code> stale_ec;
    stream_a->async_write("evil", [&stale_ec](error_code ec) { stale_ec = ec; });
    pump();

    REQUIRE(stale_ec.has_value());
    CHECK(*stale_ec);                              // stale handle rejected
    CHECK(transport->written() == written_before); // nothing reached the wire
}

// Chunked trailers are per-exchange state. A keep-alive connection must not
// publish the previous exchange's trailer section on the next one.
TEST_CASE("review: h1 response trailers do not leak into the next exchange", "[review][regression]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto read_to_end = [&pump](const std::shared_ptr<detail::ClientStream> &stream) {
        auto done = std::make_shared<bool>(false);
        auto state = std::make_shared<std::function<void()>>();
        std::weak_ptr<std::function<void()>> weak = state;
        *state = [stream, done, weak] {
            stream->async_read([done, weak](error_code ec, ReadResult result) {
                if (ec || result.eof) {
                    *done = true;
                    return;
                }
                if (auto keep = weak.lock())
                    (*keep)();
            });
        };
        (*state)();
        for (int i = 0; i < 20 && !*done; ++i)
            pump();
        return *done;
    };

    auto open_get = [&](const char *path) {
        auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
        request->set_method(Method::Get);
        request->set_target(path);
        std::shared_ptr<detail::ClientStream> stream;
        session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
            if (!ec)
                stream = std::move(s);
        });
        pump();
        return stream;
    };

    auto stream_a = open_get("/a");
    REQUIRE(stream_a);
    transport->push("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                    "2\r\nhi\r\n0\r\nx-first: 1\r\n\r\n");
    bool head_a = false;
    stream_a->async_read_head([&head_a](error_code ec, detail::ResponseHead) { head_a = !ec; });
    pump();
    REQUIRE(head_a);
    REQUIRE(read_to_end(stream_a));
    CHECK(stream_a->response_trailers().contains("x-first"));

    auto stream_b = open_get("/b");
    REQUIRE(stream_b);
    transport->push("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                    "2\r\nyo\r\n0\r\n\r\n");
    bool head_b = false;
    stream_b->async_read_head([&head_b](error_code ec, detail::ResponseHead) { head_b = !ec; });
    pump();
    REQUIRE(head_b);
    REQUIRE(read_to_end(stream_b));
    CHECK_FALSE(stream_b->response_trailers().contains("x-first"));
}

// A recording inner stream: the decompression decorator must forward the
// caller's associated cancellation slot to it, or Stream's head/body deadlines
// can never abort the inner read.
namespace {
class RecordingClientStream final : public detail::ClientStream {
  public:
    explicit RecordingClientStream(asio::any_io_executor ex) : m_executor(std::move(ex)) {}

    void write(std::string, WriteCompletion done) override { std::move(done)(error_code{}); }
    void finish(std::string, WriteCompletion done) override { std::move(done)(error_code{}); }
    void read(detail::ReadCompletion done) override {
        read_slot = asio::get_associated_cancellation_slot(done);
        std::move(done)(error_code{}, ReadResult::end());
    }
    void cancel(WriteCompletion done) override { std::move(done)(error_code{}); }
    void await_head(WriteCompletion done) override {
        head_slot = asio::get_associated_cancellation_slot(done);
        detail::ResponseHead head;
        head.status = 200;
        head.version = Version::Http11;
        set_head(std::move(head));
        std::move(done)(error_code{});
    }
    bool finished() const override { return true; }
    Version version() const override { return Version::Http11; }
    std::uint32_t id() const override { return 0; }
    std::shared_ptr<detail::ClientSession> session() const override { return nullptr; }
    asio::any_io_executor head_executor() const override { return m_executor; }

    asio::cancellation_slot head_slot;
    asio::cancellation_slot read_slot;

  private:
    asio::any_io_executor m_executor;
};
} // namespace

TEST_CASE("review: decompression forwards the caller's cancellation slot", "[review][regression]") {
    asio::io_context ctx;
    auto inner = std::make_shared<RecordingClientStream>(ctx.get_executor());
    detail::ResponseDecoding policy; // decoding disabled: only forwarding is tested
    auto stream = std::make_shared<detail::DecompressingClientStream>(inner, policy);

    asio::cancellation_signal signal;
    bool completed = false;
    stream->async_read(
        asio::bind_cancellation_slot(signal.slot(), [&completed](error_code, ReadResult) { completed = true; }));
    ctx.restart();
    ctx.run_for(std::chrono::milliseconds(200));

    REQUIRE(completed);
    CHECK(inner->head_slot.is_connected());
    CHECK(inner->read_slot.is_connected());
}

namespace {
void append_h2_frame(std::string &out, codec::H2FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                     std::string_view payload) {
    codec::serialize_frame_header(out, static_cast<std::uint32_t>(payload.size()), static_cast<std::uint8_t>(type),
                                  flags, stream_id);
    out.append(payload);
}

// Scans a recorded client->server byte stream (preface included) for a GOAWAY
// carrying `code`.
bool written_has_goaway(const std::string &written, std::uint32_t code) {
    std::string_view w{written};
    if (w.substr(0, codec::kH2ClientPreface.size()) == codec::kH2ClientPreface)
        w.remove_prefix(codec::kH2ClientPreface.size());
    for (std::size_t i = 0; i + codec::kH2FrameHeaderSize <= w.size();) {
        codec::H2FrameHeader hdr;
        if (!codec::parse_frame_header(w.substr(i), hdr))
            return false;
        const std::size_t end = i + codec::kH2FrameHeaderSize + hdr.length;
        if (end > w.size())
            return false;
        if (hdr.type == static_cast<std::uint8_t>(codec::H2FrameType::Goaway) && hdr.length >= 8 &&
            codec::read_u32(w, i + codec::kH2FrameHeaderSize + 4) == code) {
            return true;
        }
        i = end;
    }
    return false;
}
} // namespace

// A peer may send the complete response and then close the connection before
// the application reads it. The bytes already parsed into the stream's queue
// must still be delivered, not replaced by a bare EOF.
TEST_CASE("review: h2 delivers a buffered body after the connection closes", "[review][regression]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    std::string response;
    {
        std::string block;
        codec::hpack_append_indexed(block, 8); // :status 200
        append_h2_frame(response, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, 1, block);
        append_h2_frame(response, codec::H2FrameType::Data, codec::H2_FLAG_END_STREAM, 1, "hello");
    }
    transport->push(std::move(response));
    pump(); // parse HEADERS + DATA into the stream queue
    transport->release();
    pump(); // the next read reports EOF; the session tears down

    std::string body;
    bool finished = false;
    auto state = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weak = state;
    *state = [stream, &body, &finished, weak] {
        stream->async_read([&body, &finished, weak](error_code ec, ReadResult result) {
            if (ec || result.eof) {
                finished = true;
                return;
            }
            body += result.data;
            if (auto keep = weak.lock())
                (*keep)();
        });
    };
    (*state)();
    for (int i = 0; i < 20 && !finished; ++i)
        pump();

    CHECK(body == "hello");
}

// Go's automatic 100-continue fallback: if the peer does not answer the probe,
// the body is sent anyway. The probe timeout is a cancellation of that one
// read, not a fatal exchange error.
TEST_CASE("review: auto Expect-continue timeout still sends the body", "[review][regression]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Post);
    request->set_target("/upload");
    request->mutable_headers().add("expect", "100-continue");
    request->set_stream_body(true);
    request->set_content_length(7);

    std::shared_ptr<detail::ClientStream> inner;
    session->open_stream(request, [&inner](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            inner = std::move(s);
    });
    pump();
    REQUIRE(inner);

    Stream stream{inner, std::chrono::milliseconds{0}, std::chrono::milliseconds{0}, true,
                  std::chrono::milliseconds{50}};
    std::optional<error_code> write_ec;
    stream.async_write("payload", [&write_ec](error_code ec) { write_ec = ec; });
    for (int i = 0; i < 20 && !write_ec; ++i)
        pump();

    REQUIRE(write_ec.has_value());
    CHECK_FALSE(*write_ec);
    CHECK(transport->written().find("payload") != std::string::npos);
}

// A reader parked on a stream must observe the stream's terminal state
// (stream_reset here), not a generic session_closed after the entry is erased.
TEST_CASE("review: a parked h2 reader keeps the stream's terminal error", "[review][regression]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    // Response head only (no END_STREAM), so the body reader parks.
    std::string response;
    {
        std::string block;
        codec::hpack_append_indexed(block, 8); // :status 200
        append_h2_frame(response, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, 1, block);
    }
    transport->push(std::move(response));
    pump();

    std::optional<error_code> read_ec;
    stream->async_read([&read_ec](error_code ec, ReadResult) { read_ec = ec; });
    pump();
    REQUIRE_FALSE(read_ec.has_value()); // parked on the empty body queue

    // The peer resets the stream.
    std::string rst;
    codec::append_u32(rst, 8); // CANCEL
    std::string frame;
    append_h2_frame(frame, codec::H2FrameType::RstStream, 0, 1, rst);
    transport->push(std::move(frame));
    pump();

    REQUIRE(read_ec.has_value());
    CHECK(*read_ec == make_error_code(client_errc::stream_reset));
}

// RFC 6265 §5.1.3: domain matching is case-insensitive.
TEST_CASE("review: cookie domain matching is case-insensitive", "[review][regression]") {
    CookieJar jar;
    Headers headers;
    headers.add_lower("set-cookie", "sid=1; Domain=example.com; Path=/");
    jar.store("http://App.Example.COM/", headers);
    CHECK(jar.cookie_header("http://App.Example.COM/") == "sid=1");
}

// RFC 6265 §5.4: expired cookies are filtered when sending, not only when
// storing (the jar can outlive Max-Age between stores).
TEST_CASE("review: an expired cookie is not sent", "[review][regression]") {
    CookieJar jar;
    Headers headers;
    headers.add_lower("set-cookie", "sid=1; Max-Age=1; Path=/");
    jar.store("http://example.com/", headers);
    REQUIRE(jar.cookie_header("http://example.com/") == "sid=1");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(jar.cookie_header("http://example.com/").empty());
}

// RFC 3986 §3.2.2: IPv6 literals must be bracketed. A bare one is a bad URL,
// not a host named "fe80:" with port 1.
TEST_CASE("review: a bare IPv6 authority is rejected", "[review][regression]") {
    CHECK_FALSE(detail::parse_url("http://fe80::1/").has_value());
    CHECK_FALSE(detail::parse_url("http://::1/").has_value());
    CHECK(detail::parse_url("http://[fe80::1]/").has_value());
}

TEST_CASE("middleware: callback form is accepted by make_middleware", "[middleware][review]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);
    std::vector<std::string> order;

    auto mw = make_middleware([&order](RequestPtr req, ResponsePtr res, SslHandle, Next next, HandlerCompletion done) {
        order.push_back("before");
        next(std::move(req), std::move(res), SslHandle{}, HandlerCompletion([&order, done = std::move(done)]() mutable {
                 order.push_back("after");
                 std::move(done)();
             }));
    });
    Next terminal = [&order](RequestPtr, ResponsePtr, SslHandle, HandlerCompletion done) {
        order.push_back("next");
        std::move(done)();
    };
    bool finished = false;
    mw(req, res, SslHandle{}, terminal, HandlerCompletion([&finished] { finished = true; }));
    ctx.run_for(std::chrono::milliseconds(200));

    CHECK(order == std::vector<std::string>{"before", "next", "after"});
    CHECK(finished);
}

#if defined(SIMPLE_HTTP_HAS_CO_AWAIT)
TEST_CASE("router: coroutine websocket handler is accepted directly", "[router][middleware][review]") {
    Router router;
    router.ws_route("/ws", [](RequestPtr, std::shared_ptr<WebSocket>) -> asio::awaitable<void> { co_return; });
    CHECK(router.find_ws_exact("/ws") != nullptr);

    router.ws_route_regex("^/chat/[0-9]+$",
                          [](RequestPtr, std::shared_ptr<WebSocket>) -> asio::awaitable<void> { co_return; });
    CHECK(router.find_ws_regex("/chat/42") != nullptr);
}

TEST_CASE("middleware: coroutine form is accepted by make_middleware", "[middleware][review]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);
    std::vector<std::string> order;

    auto mw =
        make_middleware([&order](RequestPtr req, ResponsePtr res, SslHandle, CoroNext next) -> asio::awaitable<void> {
            order.push_back("before");
            co_await next(std::move(req), std::move(res), SslHandle{});
            order.push_back("after");
        });
    Next terminal = [&order](RequestPtr, ResponsePtr, SslHandle, HandlerCompletion done) {
        order.push_back("next");
        std::move(done)();
    };
    bool finished = false;
    mw(req, res, SslHandle{}, terminal, HandlerCompletion([&finished] { finished = true; }));
    ctx.restart();
    ctx.run_for(std::chrono::milliseconds(500));

    CHECK(order == std::vector<std::string>{"before", "next", "after"});
    CHECK(finished);
}
#endif

// An asynchronous ResolveFn may complete on its own thread. The completion must
// still run on the caller's executor, or Client's cached-session state and the
// dial/socket setup race with the connection executor.
TEST_CASE("review: async ResolveFn completion is marshalled to the caller executor", "[review][regression]") {
    asio::io_context ctx;
    auto ex = ctx.get_executor();
    const auto caller_thread = std::this_thread::get_id();

    std::thread worker;
    std::optional<asio::any_io_executor> hook_executor;
    ResolveFn hook = [&worker, &hook_executor](std::string, std::uint16_t, asio::any_io_executor hook_ex,
                                               ResolveCompletion done) {
        // The hook is handed the caller's concrete executor, so it can run an
        // awaitable DNS client there instead of recovering one from `done`.
        hook_executor = hook_ex;
        worker = std::thread([done = std::move(done)]() mutable {
            std::vector<asio::ip::tcp::endpoint> endpoints{
                asio::ip::tcp::endpoint{asio::ip::make_address("192.0.2.1"), 80}};
            std::move(done)(error_code{}, std::move(endpoints));
        });
    };

    std::optional<std::thread::id> completed_on;
    async_resolve_endpoints(hook, "example.com", 80, ex,
                            [&completed_on](error_code, std::vector<asio::ip::tcp::endpoint>) {
                                completed_on = std::this_thread::get_id();
                            });

    ctx.run_for(std::chrono::seconds(2));
    if (worker.joinable())
        worker.join();
    ctx.restart();
    ctx.run_for(std::chrono::milliseconds(200));

    REQUIRE(completed_on.has_value());
    CHECK(*completed_on == caller_thread);
    REQUIRE(hook_executor.has_value());
    // The exact executor type is an implementation detail (async_compose may
    // wrap it); what the hook contract promises is the caller's execution
    // context.
    auto &hook_ctx = asio::query(*hook_executor, asio::execution::context);
    CHECK(&hook_ctx == static_cast<asio::execution_context *>(&ctx));
}

// open_websocket() used a bare asio::ip::tcp::resolver and an unbounded
// async_connect: a custom ResolveFn, connect_timeout and the socket options
// were silently ignored. A hook that completes synchronously proves the path
// now goes through the shared dialing helper (the old code would never call
// it and would instead try the system resolver for ws.example.com).
TEST_CASE("review: open_websocket uses the configured ResolveFn", "[review][regression][client]") {
    asio::io_context ctx;
    ClientConfig cfg;
    // Force the direct path: an ambient HTTP(S)_PROXY would resolve the proxy
    // host instead (and this environment has one).
    cfg.proxy_from_env = false;
    bool resolved = false;
    cfg.resolve = [&resolved](std::string host, std::uint16_t, asio::any_io_executor ex, ResolveCompletion done) {
        resolved = true;
        CHECK(host == "ws.example.com");
        asio::post(ex, [done = std::move(done)]() mutable {
            std::move(done)(make_error_code(asio::error::host_not_found), std::vector<asio::ip::tcp::endpoint>{});
        });
    };

    Client client{ctx.get_executor(), cfg};
    std::optional<error_code> out;
    client.async_open_websocket("ws://ws.example.com/chat", WebSocketSpec{},
                                [&out](error_code ec, std::shared_ptr<WebSocket>) { out = ec; });
    ctx.run_for(std::chrono::milliseconds(500));

    CHECK(resolved);
    REQUIRE(out.has_value());
    CHECK(*out == make_error_code(asio::error::host_not_found));
}

// The proxy leg is a separate dial: it must resolve the proxy host through the
// same hook and honor the same connect budget.
TEST_CASE("review: open_websocket via a proxy uses the configured ResolveFn", "[review][regression][client]") {
    asio::io_context ctx;
    ClientConfig cfg;
    cfg.proxy_from_env = false;
    ProxyConfig proxy;
    proxy.kind = ProxyKind::Http;
    proxy.host = "proxy.example.com";
    proxy.port = 3128;
    cfg.proxy = proxy;

    bool resolved = false;
    cfg.resolve = [&resolved](std::string host, std::uint16_t port, asio::any_io_executor ex, ResolveCompletion done) {
        resolved = true;
        CHECK(host == "proxy.example.com");
        CHECK(port == 3128);
        asio::post(ex, [done = std::move(done)]() mutable {
            std::move(done)(make_error_code(asio::error::host_not_found), std::vector<asio::ip::tcp::endpoint>{});
        });
    };

    Client client{ctx.get_executor(), cfg};
    std::optional<error_code> out;
    client.async_open_websocket("ws://ws.example.com/chat", WebSocketSpec{},
                                [&out](error_code ec, std::shared_ptr<WebSocket>) { out = ec; });
    ctx.run_for(std::chrono::milliseconds(500));

    CHECK(resolved);
    REQUIRE(out.has_value());
    CHECK(*out == make_error_code(asio::error::host_not_found));
}

// A chunk size that overflows uint64 used to wrap (and reach std::string with
// an out-of-range position). It must be a protocol error, not a crash.
TEST_CASE("review: h1 client rejects a chunk size that overflows uint64", "[review][regression][client]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    transport->push("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                    "10000000000000000\r\nX");
    std::optional<error_code> head_ec;
    stream->async_read_head([&head_ec](error_code ec, detail::ResponseHead) { head_ec = ec; });
    pump();
    REQUIRE(head_ec.has_value());
    CHECK_FALSE(*head_ec);

    std::optional<error_code> read_ec;
    stream->async_read([&read_ec](error_code ec, ReadResult) { read_ec = ec; });
    pump();
    REQUIRE(read_ec.has_value());
    CHECK(*read_ec == make_error_code(client_errc::protocol_error));
}

// Duplicate Content-Length is the response-smuggling shape: different readers
// disagree about where the body ends and the next response starts.
TEST_CASE("review: h1 client rejects duplicate response Content-Length", "[review][regression][client]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    transport->push("HTTP/1.1 200 OK\r\ncontent-length: 5\r\ncontent-length: 10\r\n\r\nHELLOWORLD");
    std::optional<error_code> ec_out;
    stream->async_read_head([&ec_out](error_code ec, detail::ResponseHead) { ec_out = ec; });
    pump();
    REQUIRE(ec_out.has_value());
    CHECK(*ec_out == make_error_code(client_errc::protocol_error));
}

// A bare LF inside a field line is a byte in the value here but a line ending
// to another reader: the response-smuggling differential.
TEST_CASE("review: h1 client rejects a bare LF inside the response head", "[review][regression][client]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    transport->push("HTTP/1.1 200 OK\r\nx-test: a\nb\r\ncontent-length: 0\r\n\r\n");
    std::optional<error_code> ec_out;
    stream->async_read_head([&ec_out](error_code ec, detail::ResponseHead) { ec_out = ec; });
    pump();
    REQUIRE(ec_out.has_value());
    CHECK(*ec_out == make_error_code(client_errc::protocol_error));
}

// HTTP/1.0 is a valid response version and bodyless must be published.
TEST_CASE("review: h1 client accepts HTTP/1.0 and publishes bodyless", "[review][regression][client]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    transport->push("HTTP/1.0 204 No Content\r\n\r\n");
    std::optional<detail::ResponseHead> head;
    std::optional<error_code> ec_out;
    stream->async_read_head([&](error_code ec, detail::ResponseHead h) {
        ec_out = ec;
        head = std::move(h);
    });
    pump();
    REQUIRE(ec_out.has_value());
    CHECK_FALSE(*ec_out);
    REQUIRE(head.has_value());
    CHECK(head->version == Version::Http1);
    CHECK(head->bodyless);
}

// RFC 3986 §5.2 reference resolution for redirect Location values.
TEST_CASE("review: redirect Location resolution follows RFC 3986", "[review][regression][client]") {
    auto base = detail::parse_url("http://h/a/b?x=1");
    REQUIRE(base.has_value());

    CHECK(detail::resolve_redirect(*base, "c") == "http://h:80/a/c");
    CHECK(detail::resolve_redirect(*base, "../c") == "http://h:80/c");
    CHECK(detail::resolve_redirect(*base, "./c") == "http://h:80/a/c");
    CHECK(detail::resolve_redirect(*base, "?y=2") == "http://h:80/a/b?y=2");
    CHECK(detail::resolve_redirect(*base, "/x/./y/../z") == "http://h:80/x/z");
    CHECK(detail::resolve_redirect(*base, "//other/x") == "http://other/x");
    CHECK(detail::resolve_redirect(*base, "https://other/x") == "https://other/x");
    CHECK(detail::resolve_redirect(*base, "#frag") == "http://h:80/a/b?x=1");
}

// An extracted synchronous handler runs after an asynchronous body read, so its
// exception must still be turned into the standard 500 rather than escaping the
// Asio completion handler.
TEST_CASE("review: extract handler exceptions become 500", "[review][regression][framework]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);

    auto fn = std::make_shared<std::function<void(int, RequestPtr, ResponsePtr)>>(
        [](int, RequestPtr, ResponsePtr) { throw std::runtime_error("handler boom"); });
    bool done = false;
    detail::invoke_extracted(fn, std::tuple<int>{1}, req, res, SslHandle{},
                             HandlerCompletion([&done]() { done = true; }));
    ctx.run_for(std::chrono::milliseconds(200));

    CHECK(done);
    CHECK(sink->last_status == status::internal_server_error);
    CHECK(sink->last_body.empty());
}

// A handler may set an illegal field (often from request input) and then throw.
// The shared ResponseWriter used to refuse to send anything, so the client got
// no response at all; the fallback now clears the rejected fields first.
TEST_CASE("review: a rejected field does not block the exception 500", "[review][regression][framework]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);

    auto fn = std::make_shared<std::function<void(int, RequestPtr, ResponsePtr)>>([](int, RequestPtr, ResponsePtr r) {
        r->header("bad name", "x"); // poisons the writer
        throw std::runtime_error("handler boom");
    });
    bool done = false;
    detail::invoke_extracted(fn, std::tuple<int>{1}, req, res, SslHandle{},
                             HandlerCompletion([&done]() { done = true; }));
    ctx.run_for(std::chrono::milliseconds(200));

    CHECK(done);
    CHECK(sink->last_status == status::internal_server_error);
}

// Per-request state carries meaning, not just decoration: the buffered send()
// path marks a request it may decode with AutoDecompressMark. A replay that
// dropped the mark would return a gzip body the client itself advertised.
TEST_CASE("review: clone_for_replay copies per-request state", "[review][regression]") {
    asio::io_context ctx;
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    req->set_state(detail::AutoDecompressMark{});
    req->set_state(42);

    auto copy = req->clone_for_replay(ctx.get_executor());
    CHECK(copy->get_state<detail::AutoDecompressMark>() != nullptr);
    REQUIRE(copy->get_state<int>() != nullptr);
    CHECK(*copy->get_state<int>() == 42);
}

// A second response head on one connection is the response-smuggling shape: h1
// has no engine-side guard, so the facade must refuse it.
TEST_CASE("review: a second response head is refused", "[review][regression]") {
    asio::io_context ctx;
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);

    REQUIRE(run_on(ctx, res->status(status::ok).async_send("one", asio::use_awaitable)));
    CHECK_FALSE(run_on(ctx, res->status(status::ok).async_begin(asio::use_awaitable)));
    CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send_bodyless(asio::use_awaitable)));
    CHECK_FALSE(run_on(ctx, res->status(status::ok).async_send("two", asio::use_awaitable)));
}

TEST_CASE("review: field error messages escape every C0 control byte", "[review][regression]") {
    std::vector<FieldError> errors;
    // Split the hex escapes from following hex-digit letters ('c' in "code"):
    // "\x1fcode" would otherwise be one 0x1FC escape.
    errors.push_back(FieldError{"f\x01"
                                "ield",
                                "bad\x1f"
                                "code",
                                "m\x08"
                                "sg"});
    const std::string json = field_errors_json(errors);
    CHECK(json.find("\\u0001") != std::string::npos);
    CHECK(json.find("\\u001f") != std::string::npos);
    CHECK(json.find("\\u0008") != std::string::npos);
    CHECK(json.find('\x01') == std::string::npos);
}

// A status line is three digits in 100..599 (RFC 9110 §15). 0/9999 used to be
// serialized verbatim; h2 clients reset the stream on the resulting frame.
TEST_CASE("review: an out-of-range response status is refused", "[review][regression]") {
    for (const int code : {0, 99, 600, 9999}) {
        asio::io_context ctx;
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(code);
        CHECK_FALSE(run_on(ctx, res->async_send("x", asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
    // 1xx is interim and cannot be a one-shot final response: the client would
    // keep waiting for the real one. send_continue() is the interim API.
    {
        asio::io_context ctx;
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(status::continue_);
        CHECK_FALSE(run_on(ctx, res->async_send("", asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
    // The valid boundaries still work.
    for (const int code : {200, 599}) {
        asio::io_context ctx;
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(code);
        CHECK(run_on(ctx, res->async_send("", asio::use_awaitable)));
        CHECK(sink->last_status == code);
    }
}

// L-25: the HTTP/2 *connection* receive window always starts at 65535
// (RFC 9113 §6.9.2); SETTINGS_INITIAL_WINDOW_SIZE only changes per-stream
// windows. A client that records its connection window as a configured
// smaller value rejects compliant traffic as FLOW_CONTROL_ERROR.
TEST_CASE("review: h2 connection window is 65535 even with a smaller stream window", "[review][regression][client]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    EngineLimits limits;
    limits.h2_initial_window = 16384; // below the fixed 65535 connection window

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, limits, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto open = [&](const char *path) {
        auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
        request->set_method(Method::Get);
        request->set_target(path);
        std::shared_ptr<detail::ClientStream> stream;
        session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
            if (!ec)
                stream = std::move(s);
        });
        pump();
        REQUIRE(stream);
        return stream;
    };
    auto first = open("/one");
    auto second = open("/two");

    std::string response;
    for (const std::uint32_t id : {1u, 3u}) {
        std::string block;
        codec::hpack_append_indexed(block, 8); // :status 200
        append_h2_frame(response, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, id, block);
    }
    // Each stream stays inside its own 16384-octet window; together they use
    // 32768 of the connection's 65535, so a compliant peer may send both
    // without waiting for any WINDOW_UPDATE.
    const std::string chunk(16384, 'x');
    append_h2_frame(response, codec::H2FrameType::Data, 0, 1, chunk);
    append_h2_frame(response, codec::H2FrameType::Data, 0, 3, chunk);
    transport->push(std::move(response));
    pump();

    CHECK_FALSE(written_has_goaway(transport->written(), codec::H2_FLOW_CONTROL_ERROR));
}

// A response field block for a cancelled/closed stream still has to reach the
// HPACK decoder, but a malformed one is a connection-level COMPRESSION_ERROR
// even when it also crosses the decoded-list cap (RFC 9113 §4.3.1/§6.5.2).
TEST_CASE("review: h2 client treats a malformed discarded HPACK block as a compression error",
          "[review][regression][client]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();
    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    // The peer resets stream 1; the client retires it. A later HEADERS on that
    // id is decoded only for its dynamic-table side effects.
    std::string reset_payload;
    codec::append_u32(reset_payload, codec::H2_CANCEL);
    std::string reset;
    append_h2_frame(reset, codec::H2FrameType::RstStream, 0, 1, reset_payload);
    transport->push(std::move(reset));
    pump();

    std::string block;
    block.push_back('\x40'); // literal with incremental indexing: mutates the table
    codec::hpack_append_string(block, "x-dyn");
    codec::hpack_append_string(block, "v");
    for (int i = 0; i < 1500; ++i)
        codec::hpack_append_literal_indexed_name(block, 31, "a"); // 45 bytes each
    block.push_back('\x80');                                      // indexed field, index 0 -> malformed
    std::string response;
    append_h2_frame(response, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, 1, block);
    transport->push(std::move(response));
    pump();

    CHECK(written_has_goaway(transport->written(), codec::H2_COMPRESSION_ERROR));
}

TEST_CASE("request: state pointers survive later set_state calls", "[request][review]") {
    asio::io_context ctx;
    Request req(Version::Http11, ctx.get_executor());

    req.set_state<int>(42);
    int *value = req.get_state<int>();
    REQUIRE(value != nullptr);

    // A middleware chain keeps setting more state after an inner layer took a
    // pointer. Growing the container must not move the existing element.
    for (int i = 0; i < 64; ++i)
        req.set_state(std::string(64, 'x'));

    CHECK(*value == 42);
}

TEST_CASE("request: path parameters survive a target rewrite", "[request][review]") {
    asio::io_context ctx;
    Request req(Version::Http11, ctx.get_executor());

    req.set_target("/users/12345678901234567890/profile");
    const auto path = req.path();
    const auto pos = path.find("/12345678901234567890");
    REQUIRE(pos != std::string_view::npos);
    req.set_param("id", path.substr(pos + 1, 20));

    // A route-level clean_path()/strip_prefix() rewrites the target after the
    // Router captured the parameter.
    req.set_target("/users/12345678901234567890/profile/");

    const auto id = req.param("id");
    REQUIRE(id.has_value());
    CHECK(*id == "12345678901234567890");
}

static_assert(!std::is_move_constructible_v<TlsContext>, "TlsContext registers &m_alpn_state with OpenSSL");
static_assert(!std::is_move_assignable_v<TlsContext>, "TlsContext registers &m_alpn_state with OpenSSL");
static_assert(!std::is_copy_constructible_v<TlsContext>, "TlsContext registers &m_alpn_state with OpenSSL");
static_assert(std::is_same_v<decltype(std::declval<IoCtxPool &>().at(0)), asio::io_context &>,
              "at() returns the fixed pool's stable context reference");

TEST_CASE("response: bodyless framing is limited to 204/304/HEAD", "[response][review]") {
    asio::io_context ctx;
    {
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(status::ok);
        CHECK_FALSE(run_on(ctx, res->async_send_bodyless(asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
    {
        // A HEAD response may be bodyless with any status; the engine tells the
        // sink via head_request().
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        sink->head = true;
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(status::ok);
        CHECK(run_on(ctx, res->async_send_bodyless(asio::use_awaitable)));
        CHECK(sink->sent_bodyless);
    }
    {
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(status::no_content);
        CHECK(run_on(ctx, res->async_send_bodyless(asio::use_awaitable)));
        CHECK(sink->sent_bodyless);
    }
}

TEST_CASE("response: streaming begin rejects 204/304 and interim statuses", "[response][review]") {
    asio::io_context ctx;
    for (const int code : {status::no_content, status::not_modified, status::continue_}) {
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->status(code);
        CHECK_FALSE(run_on(ctx, res->async_begin(asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
}

TEST_CASE("response: redirect and header reject invalid values", "[response][review]") {
    asio::io_context ctx;
    {
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->redirect("/x", 0);
        CHECK_FALSE(run_on(ctx, res->async_send("", asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
    {
        auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
        auto res = std::make_shared<ResponseWriter>(sink);
        res->header("bad name", "v");
        CHECK_FALSE(run_on(ctx, res->async_send("ok", asio::use_awaitable)));
        CHECK(sink->calls == 0);
    }
}

TEST_CASE("response: SSE fields cannot inject a line", "[response][security]") {
    asio::io_context ctx;
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(sink);
    res->status(status::ok);
    CHECK(run_on(ctx, res->async_sse_event("a\rEvent: evil", "ok\nEvent: injected", "", "", asio::use_awaitable)));
    CHECK(run_on(ctx, res->async_sse_comment("ok\nEvent: from-comment", asio::use_awaitable)));
    std::string frame;
    for (const auto &chunk : sink->chunks)
        frame += chunk;
    CHECK(frame.find('\r') == std::string::npos);
    CHECK(frame.find("\nEvent: injected") == std::string::npos);
    CHECK(frame.find("\nEvent: from-comment") == std::string::npos);
    CHECK(frame.find("data: a\n") != std::string::npos);
    CHECK(frame.find("data: Event: evil\n") != std::string::npos);
    CHECK(frame.find(": Event: from-comment\n") != std::string::npos);
}

TEST_CASE("real_ip: an empty prefix is not a /0", "[security][review]") {
    CHECK_FALSE(middleware::real_ip_detail::ip_covered("10.0.0.0/", "10.1.2.3"));
    CHECK_FALSE(middleware::real_ip_detail::ip_covered("10.0.0.0/999", "10.1.2.3"));
    CHECK(middleware::real_ip_detail::ip_covered("10.0.0.0/0", "10.1.2.3"));
}

TEST_CASE("transport: async_error_only keeps the buffer owner alive", "[transport][review]") {
    asio::io_context ctx;
    auto buffer = std::make_shared<std::string>("0123456789");
    asio::any_completion_handler<void(error_code, std::size_t)> pending;

    detail::async_error_only(ctx.get_executor(), asio::detached,
                             [buffer, &pending](asio::any_completion_handler<void(error_code, std::size_t)> handler) {
                                 // Mirror an async_write that has not completed yet: it holds only
                                 // the buffer descriptors, so the owner must be kept by the pending
                                 // operation.
                                 pending = std::move(handler);
                             });

    CHECK(buffer.use_count() >= 2); // caller + pending operation
}

// `finish_trailers({})` means "end the body, there are no trailer fields". It
// used to degrade to async_write("", last=false), leaving h1 without its
// terminator and h2/h3 without END_STREAM.
TEST_CASE("review: finish_trailers with no fields still ends the request body", "[review][regression][client]") {
    asio::io_context ctx;
    auto inner = std::make_shared<TerminatorRecordingStream>(ctx.get_executor());
    Stream stream{inner};

    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        co_await stream.async_finish_trailers(Headers{}, asio::use_awaitable);
    }()));

    CHECK(inner->finishes == 1);
    CHECK(inner->writes == 0);
    CHECK(inner->trailer_finishes == 0);
}

// RFC 9112 §9.3: an HTTP/1.0 response is close-delimited unless it explicitly
// asks for keep-alive. Caching it as a reusable connection sent the next
// request into a socket the peer was closing.
TEST_CASE("review: an HTTP/1.0 response without keep-alive is not reused", "[review][regression][client]") {
    using Session = detail::Http1ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(500));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    auto session = std::make_shared<Session>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    transport->push("HTTP/1.0 200 OK\r\ncontent-length: 0\r\n\r\n");
    bool head_ok = false;
    stream->async_read_head([&head_ok](error_code ec, detail::ResponseHead) { head_ok = !ec; });
    pump();
    REQUIRE(head_ok);

    bool body_done = false;
    stream->async_read([&body_done](error_code ec, ReadResult r) { body_done = !ec && r.eof; });
    pump();
    REQUIRE(body_done);

    CHECK_FALSE(session->reusable());
}

// h2 client: an interim 100 must complete a parked head read. It used to be
// published to the caller's handle and then ignored, so the automatic
// Expect flow waited for the 1s timeout and explicit Expect deadlocked when
// the server waited for the body.
TEST_CASE("review: an h2 interim 100 wakes a parked head read", "[review][regression][client]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Post);
    request->set_target("/x");
    request->mutable_headers().add("expect", "100-continue");
    request->set_stream_body(true);
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    // Park the head read first, so the interim has to wake it (a head already
    // cached before read_head() would be returned without the session's help).
    std::optional<detail::ResponseHead> head;
    std::optional<error_code> read_ec;
    stream->async_read_head([&](error_code ec, detail::ResponseHead h) {
        read_ec = ec;
        head = std::move(h);
    });
    pump();
    REQUIRE_FALSE(read_ec.has_value()); // still waiting for a head

    std::string interim;
    {
        std::string block;
        codec::hpack_append_literal(block, ":status", "100");
        append_h2_frame(interim, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, 1, block);
    }
    transport->push(std::move(interim));
    pump();

    REQUIRE(read_ec.has_value());
    CHECK_FALSE(*read_ec);
    REQUIRE(head.has_value());
    CHECK(head->status == status::continue_);
}

// The h2 client no longer parks readers on a per-stream channel: it stores the
// completion handler and clears the caller's cancellation slot when it wakes.
// That rewrite must keep Asio's per-operation cancellation contract, which a
// fake ClientStream cannot exercise. Park a real session read, cancel it, and
// require operation_aborted instead of a hang.
TEST_CASE("review: cancelling a parked h2 body read reports operation_aborted",
          "[review][regression][client][cancel]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    // Head only, no END_STREAM: the body read has nowhere to go and parks.
    std::string response;
    {
        std::string block;
        codec::hpack_append_indexed(block, 8); // :status 200
        append_h2_frame(response, codec::H2FrameType::Headers, codec::H2_FLAG_END_HEADERS, 1, block);
    }
    transport->push(std::move(response));
    pump();

    std::optional<error_code> read_ec;
    asio::cancellation_signal signal;
    stream->async_read(
        asio::bind_cancellation_slot(signal.slot(), [&read_ec](error_code ec, ReadResult) { read_ec = ec; }));
    pump();
    REQUIRE_FALSE(read_ec.has_value()); // parked, not completed

    signal.emit(asio::cancellation_type::terminal);
    pump();
    REQUIRE(read_ec.has_value());
    CHECK(*read_ec == asio::error::operation_aborted);
}

// Same contract for a head read parked before any response arrived.
TEST_CASE("review: cancelling a parked h2 head read reports operation_aborted",
          "[review][regression][client][cancel]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    std::optional<error_code> head_ec;
    asio::cancellation_signal signal;
    stream->async_read_head(
        asio::bind_cancellation_slot(signal.slot(), [&head_ec](error_code ec, detail::ResponseHead) { head_ec = ec; }));
    pump();
    REQUIRE_FALSE(head_ec.has_value());

    signal.emit(asio::cancellation_type::terminal);
    pump();
    REQUIRE(head_ec.has_value());
    CHECK(*head_ec == asio::error::operation_aborted);
}

// The buffered clients submit set_buffered_body() bytes directly, so the body
// must reach the wire without anyone feeding the Body channel.
TEST_CASE("review: a buffered up-front body is written without the Body channel", "[review][regression][client]") {
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();
    auto session =
        std::make_shared<detail::Http1ClientSession<MockTransport>>(transport, "example.com", EngineLimits{});

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Post);
    request->set_target("/x");
    request->set_buffered_body("hello");
    REQUIRE(request->buffered_body().has_value());
    CHECK(*request->buffered_body() == "hello");

    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);
    CHECK(transport->written().find("content-length: 5") != std::string::npos);
    CHECK(transport->written().find("hello") != std::string::npos);
}

// A replay is written from its saved bytes, never read through the Body
// channel (the clients check buffered_body() first). clone_for_replay used to
// feed both, holding a second copy of every replayed request body.
TEST_CASE("review: clone_for_replay keeps exactly one copy of a buffered body", "[review][regression]") {
    asio::io_context ctx;
    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Post);
    request->set_target("/x");
    request->set_buffered_body("hello");

    // Declared before `copy` so it outlives it: the pending read is destroyed
    // with the body at scope exit and must not complete into a dead flag.
    bool completed = false;
    auto copy = request->clone_for_replay(ctx.get_executor());
    REQUIRE(copy->buffered_body().has_value());
    CHECK(*copy->buffered_body() == "hello");

    // The channel copy is the tell: reading must not produce the bytes, because
    // nothing fed it and no client will ever read it.
    copy->body().async_read_all([&completed](error_code, std::string) { completed = true; });
    ctx.restart();
    ctx.run_for(std::chrono::milliseconds(50));
    CHECK_FALSE(completed);
}

// A peer may send up to the max_udp_payload_size we advertise, so the receive
// buffer must follow it. A fixed kMaxDatagram truncated larger configurations.
TEST_CASE("review: QUIC receive buffer follows the advertised udp payload size", "[review][regression][h3]") {
#ifdef SIMPLE_HTTP_ENABLE_HTTP3
    CHECK(quic::max_datagram_size(1200) == quic::kMaxDatagram); // default: no shrink
    CHECK(quic::max_datagram_size(1472) == quic::kMaxDatagram);
    CHECK(quic::max_datagram_size(quic::kMaxDatagram) == quic::kMaxDatagram);
    CHECK(quic::max_datagram_size(4000) == 4000);
    CHECK(quic::max_datagram_size(65527) == 65527);
    CHECK(quic::max_datagram_size(70000) == 65535); // capped at the UDP maximum
#else
    SUCCEED("HTTP/3 disabled");
#endif
}

// A read() that is still waiting for the response head is part of the same
// operation: the caller's slot must reach that wait too. It used to be dropped
// when the head continuation was wrapped in a plain lambda, so a per-read
// deadline could not abort and the read hung until the connection died.
TEST_CASE("review: cancelling a read that is waiting for the h2 head reports operation_aborted",
          "[review][regression][client][cancel]") {
    using Session = detail::Http2ClientSession<MockTransport>;
    asio::io_context ctx;
    auto pump = [&ctx] {
        ctx.restart();
        ctx.run_for(std::chrono::milliseconds(200));
    };
    auto transport = std::make_shared<MockTransport>(ctx.get_executor());
    transport->hold_open();

    std::string settings;
    append_h2_frame(settings, codec::H2FrameType::Settings, 0, 0, {});
    transport->push(std::move(settings));

    detail::ClientTarget target;
    target.host = "example.com";
    target.port = 80;
    auto session = std::make_shared<Session>(transport, target, EngineLimits{}, std::chrono::milliseconds{0});
    bool started = false;
    session->start([&started](error_code ec) { started = !ec; });
    pump();
    REQUIRE(started);

    auto request = std::make_shared<Request>(Version::Http11, ctx.get_executor());
    request->set_method(Method::Get);
    request->set_target("/x");
    std::shared_ptr<detail::ClientStream> stream;
    session->open_stream(request, [&stream](error_code ec, std::shared_ptr<detail::ClientStream> s) {
        if (!ec)
            stream = std::move(s);
    });
    pump();
    REQUIRE(stream);

    // No response yet: the read parks on the head phase.
    std::optional<error_code> read_ec;
    asio::cancellation_signal signal;
    stream->async_read(
        asio::bind_cancellation_slot(signal.slot(), [&read_ec](error_code ec, ReadResult) { read_ec = ec; }));
    pump();
    REQUIRE_FALSE(read_ec.has_value());

    signal.emit(asio::cancellation_type::terminal);
    pump();
    REQUIRE(read_ec.has_value());
    CHECK(*read_ec == asio::error::operation_aborted);
}
