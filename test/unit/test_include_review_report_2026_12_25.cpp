// Regression tests for include_review_report.md (2026-12-25).

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/corosio/io_context.hpp>

#include <simple_http/client/detail/h1.h>
#include <simple_http/client/detail/h1_body_reader.h>
#include <simple_http/client/detail/h2_protocol.h>
#include <simple_http/client/detail/h2_session.h>
#include <simple_http/client/detail/helpers.h>
#include <simple_http/client/stream.h>
#include <simple_http/core/format.h>
#include <simple_http/encoding/accept_encoding.h>
#include <simple_http/encoding/compression.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/frame.h>
#include <simple_http/engine/h2/hpack_encoder.h>
#include <simple_http/middleware/compression.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/middleware/session.h>

#include "coro_test_support.h"
#include "review_test_support.h"

using namespace simple_http;

namespace {

// In-memory source for H1 body-reader tests that emits explicit steps
// (including capy::cond::eof from a FIN).
class StepSource {
  public:
    struct Step {
        Error ec;
        std::string bytes;
    };
    explicit StepSource(std::vector<Step> steps) : m_steps(std::move(steps)) {}

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buf) {
        if (m_index >= m_steps.size()) {
            co_return std::tuple<Error, std::size_t>{make_error_code(capy::error::eof), 0};
        }
        const Step &step = m_steps[m_index++];
        if (step.ec) {
            co_return std::tuple<Error, std::size_t>{step.ec, 0};
        }
        const std::size_t n = std::min(buf.size(), step.bytes.size());
        std::memcpy(buf.data(), step.bytes.data(), n);
        if (n < step.bytes.size()) {
            m_steps.insert(m_steps.begin() + static_cast<std::ptrdiff_t>(m_index), Step{Error{}, step.bytes.substr(n)});
        }
        co_return std::tuple<Error, std::size_t>{Error{}, n};
    }
    capy::task<std::tuple<Error, std::size_t>> write_some(capy::const_buffer) {
        co_return std::tuple<Error, std::size_t>{Error{}, 0};
    }

  private:
    std::vector<Step> m_steps;
    std::size_t m_index{0};
};

std::string bytes_of(std::size_t n) { return std::string(n, 'x'); }

capy::task<> delayed_read_body(std::shared_ptr<Body> body, std::atomic<bool> &done, Error &ec, std::string &out) {
    co_await corosio::delay(std::chrono::milliseconds{30});
    auto [read_ec, value] = co_await body->read_all();
    ec = read_ec;
    out = std::move(value);
    done.store(true);
    co_return;
}

} // namespace

TEST_CASE("P1-01: session set_cookie callback is detached after middleware returns", "[review][middleware][session]") {
    Router router;
    router.use([](Request &req, Response &, Next next) -> Task {
        co_await next();
        if (auto *s = session(req)) {
            s->regenerate_id();
        }
    });
    router.use(middleware::session(std::make_shared<MemorySessionStore>()));
    router.get("/", [](Request &, Response &res) -> Task { co_await res.send("ok"); });
    auto req = coro_test::make_request("/", Method::Get);
    auto sink = coro_test::dispatch(router, req, false);
    CHECK(sink->last_status == 200);
}

TEST_CASE("P1-06: HEAD compressed Content-Length matches GET", "[review][middleware][compression]") {
    auto make_req = [](Method m) { return coro_test::make_request("/", m, {{"accept-encoding", "gzip"}}); };
    CompressionConfig cfg;
    cfg.enabled = true;

    auto get_sink = std::make_shared<coro_test::CaptureSink>();
    auto get_req = make_req(Method::Get);
    Response get_res(*get_sink, false);
    auto run_task_body_114 = [&]() -> capy::task<> {
        auto terminal = [&]() -> capy::task<> {
            get_res.status(200).content_type("text/plain");
            co_await get_res.send(std::string(4096, 'a'));
        };
        Next next = [&]() -> capy::task<> { co_await terminal(); };
        co_await middleware::compression(cfg)(*get_req, get_res, std::move(next));
    };
    coro_test::run_task(run_task_body_114());
    REQUIRE(get_sink->begun);

    auto head_sink = std::make_shared<coro_test::CaptureSink>();
    head_sink->head = true;
    auto head_req = make_req(Method::Head);
    Response head_res(*head_sink, true);
    auto run_task_body_128 = [&]() -> capy::task<> {
        auto terminal = [&]() -> capy::task<> {
            head_res.status(200).content_type("text/plain");
            co_await head_res.send(std::string(4096, 'a'));
        };
        Next next = [&]() -> capy::task<> { co_await terminal(); };
        co_await middleware::compression(cfg)(*head_req, head_res, std::move(next));
    };
    coro_test::run_task(run_task_body_128());
    REQUIRE(head_sink->content_length.has_value());
    CHECK(*head_sink->content_length != 0);
    CHECK(*head_sink->content_length == get_sink->last_body.size());
    CHECK(head_sink->header("content-encoding") == "gzip");
}

TEST_CASE("P2-01/P2-02: compression decorator enforces declared length and buffer cap",
          "[review][middleware][compression]") {
    CompressionConfig cfg;
    cfg.enabled = true;
    cfg.max_buffer_bytes = 4096;

    SECTION("declared length short body") {
        auto sink = std::make_shared<coro_test::CaptureSink>();
        auto req = coro_test::make_request("/", Method::Get, {{"accept-encoding", "gzip"}});
        Response res(*sink, false);
        Error begin_ec{};
        Error write_ec{};
        Error result{};
        auto run_task_body_155 = [&]() -> capy::task<> {
            auto terminal = [&]() -> capy::task<> {
                res.status(200).content_type("text/plain");
                begin_ec = co_await res.begin(2048);
                if (!begin_ec) {
                    write_ec = co_await res.write("short");
                }
                if (begin_ec || write_ec) {
                    result = begin_ec ? begin_ec : write_ec;
                } else {
                    result = co_await res.finish();
                }
            };
            Next next = [&]() -> capy::task<> { co_await terminal(); };
            co_await middleware::compression(cfg)(*req, res, std::move(next));
        };
        coro_test::run_task(run_task_body_155());
        CHECK(!begin_ec);
        CHECK(!write_ec);
        CHECK(result == std::errc::message_size);
        CHECK(sink->closed);
    }

    SECTION("overlong write rejected before unbounded buffer growth") {
        auto sink = std::make_shared<coro_test::CaptureSink>();
        auto req = coro_test::make_request("/", Method::Get, {{"accept-encoding", "gzip"}});
        Response res(*sink, false);
        Error begin_ec{};
        Error write_ec{};
        auto run_task_body_183 = [&]() -> capy::task<> {
            auto terminal = [&]() -> capy::task<> {
                res.status(200).content_type("text/plain");
                begin_ec = co_await res.begin(1024);
                if (!begin_ec) {
                    write_ec = co_await res.write(std::string(2048, 'a'));
                }
            };
            Next next = [&]() -> capy::task<> { co_await terminal(); };
            co_await middleware::compression(cfg)(*req, res, std::move(next));
        };
        coro_test::run_task(run_task_body_183());
        CHECK(!begin_ec);
        CHECK(write_ec == std::errc::message_size);
        CHECK(sink->closed);
    }

    SECTION("etag decorator rejects content-length mismatch") {
        auto sink = std::make_shared<coro_test::CaptureSink>();
        auto req = coro_test::make_request("/", Method::Get);
        Response res(*sink, false);
        Error begin_ec{};
        Error write_ec{};
        Error result{};
        auto run_task_body_206 = [&]() -> capy::task<> {
            auto terminal = [&]() -> capy::task<> {
                res.status(200).content_type("text/plain");
                begin_ec = co_await res.begin(2048);
                if (!begin_ec) {
                    write_ec = co_await res.write("short");
                }
                if (begin_ec || write_ec) {
                    result = begin_ec ? begin_ec : write_ec;
                } else {
                    result = co_await res.finish();
                }
            };
            Next next = [&]() -> capy::task<> { co_await terminal(); };
            co_await middleware::etag()(*req, res, std::move(next));
        };
        coro_test::run_task(run_task_body_206());
        CHECK(!begin_ec);
        CHECK(!write_ec);
        CHECK(result == std::errc::message_size);
        CHECK(sink->closed);
    }
}

TEST_CASE("P2-04: format char array stops at first NUL", "[review][core][format]") {
    char buffer[8] = "hi";
    CHECK(simple_http::format("x={}", buffer) == "x=hi");
}

TEST_CASE("P2-05: CSRF rejects scheme-relative cross-host Referer", "[review][middleware][csrf]") {
    auto req = std::make_shared<Request>(Method::Post, "POST", Version::Http11, "/admin", Headers{},
                                         Body(Body::Reader{}), "127.0.0.1", true, true, nullptr, nullptr);
    req->headers().erase(field::host);
    req->headers().add_lower(field::host, "same.example");
    req->headers().erase(field::referer);
    req->headers().add_lower(field::referer, "//evil.example/x");
    CHECK(simple_http::detail::csrf_origin_failure(*req, {}).has_value());
    req->headers().erase(field::referer);
    req->headers().add_lower(field::referer, "/same/path");
    CHECK(!simple_http::detail::csrf_origin_failure(*req, {}).has_value());
    req->headers().erase(field::referer);
    req->headers().add_lower(field::referer, "https://same.example/x");
    CHECK(!simple_http::detail::csrf_origin_failure(*req, {}).has_value());
}

TEST_CASE("P2-24: identity_q honors wildcard quality", "[review][encoding]") {
    CHECK(simple_http::identity_q(parse_accept_encoding("*;q=0.5")) == 0.5);
    CHECK(simple_http::identity_q(parse_accept_encoding("identity;q=0.2, *;q=0.8")) == 0.2);
    CHECK(simple_http::identity_q(parse_accept_encoding("gzip")) == 1.0);
    CHECK(simple_http::identity_q(parse_accept_encoding("*;q=0")) == 0.0);
}

TEST_CASE("P1-08: H1 body reader treats FIN as clean EOF or truncation by framing", "[review][client][h1]") {
    auto run_reader = [](detail::H1BodyReader::Mode mode, std::uint64_t length, std::vector<StepSource::Step> steps,
                         std::size_t max_line = 1024) {
        StepSource src(std::move(steps));
        detail::H1BodyReader reader;
        reader.configure(mode, length);
        struct Outcome {
            Error ec;
            std::string body;
            bool eof{false};
        } outcome;
        auto run_task_body_268 = [&]() -> capy::task<> {
            for (;;) {
                auto [ec, chunk] = co_await reader.read(src, max_line);
                if (ec) {
                    outcome.ec = ec;
                    break;
                }
                outcome.body += chunk.data;
                if (chunk.eof) {
                    outcome.eof = true;
                    break;
                }
            }
        };
        coro_test::run_task(run_task_body_268());
        return outcome;
    };

    const Error eof = make_error_code(capy::error::eof);
    {
        auto out = run_reader(detail::H1BodyReader::Mode::eof, 0, {{Error{}, "hello"}, {eof, {}}});
        CHECK(out.ec == Error{});
        CHECK(out.body == "hello");
        CHECK(out.eof);
    }
    {
        auto out = run_reader(detail::H1BodyReader::Mode::length, 5, {{Error{}, "ab"}, {eof, {}}});
        CHECK(out.ec == std::errc::connection_reset);
        CHECK(!out.eof);
    }
    {
        auto out = run_reader(detail::H1BodyReader::Mode::chunked, 0, {{Error{}, "5\r\nab"}, {eof, {}}});
        CHECK(out.ec == std::errc::connection_reset);
        CHECK(!out.eof);
    }
}

TEST_CASE("P1-10: one-shot chunked reader rejects malformed chunk extensions", "[review][client][h1]") {
    auto run = [](std::string wire) -> Error {
        StepSource src({{Error{}, wire}, {make_error_code(capy::error::eof), {}}});
        Error result{};
        auto run_task_body_308 = [&]() -> capy::task<> {
            auto [ec, body] = co_await detail::read_body(src, {}, 0, /*chunked_body=*/true, 0);
            (void)body;
            result = ec;
        };
        coro_test::run_task(run_task_body_308());
        return result;
    };
    CHECK(run("5;x\rY\r\nhello\r\n0\r\n\r\n") == std::errc::protocol_error);
    CHECK(run("5;bad ext\r\nhello\r\n0\r\n\r\n") == std::errc::protocol_error);
    CHECK(run("5;\x01\r\nhello\r\n0\r\n\r\n") == std::errc::protocol_error);
    CHECK(run("5;ok=1\r\nhello\r\n0\r\n\r\n") == Error{});
}

TEST_CASE("P2-09: chunk line limit allows the maximum line when CRLF is split", "[review][client][h1]") {
    auto run_limit = [](std::size_t max_line) -> Error {
        StepSource src({{Error{}, "1;abc\r\nx\r\n0\r\n\r\n"}});
        detail::H1BodyReader reader;
        reader.configure(detail::H1BodyReader::Mode::chunked, 0);
        Error result{};
        auto run_task_body_327 = [&]() -> capy::task<> {
            for (;;) {
                auto [ec, chunk] = co_await reader.read(src, max_line);
                if (ec) {
                    result = ec;
                    break;
                }
                if (chunk.eof) {
                    break;
                }
            }
        };
        coro_test::run_task(run_task_body_327());
        return result;
    };
    CHECK(run_limit(5) == Error{});
    CHECK(run_limit(4) == std::errc::protocol_error);
}

TEST_CASE("P1-09: early final response refuses further request writes", "[review][client][h1]") {
    using namespace simple_http::review_test;
    ScriptedStream stream;
    stream.in = "HTTP/1.1 413 Payload Too Large\r\ncontent-length: 0\r\nconnection: keep-alive\r\n\r\n";
    ClientStream cs(capy::any_stream(std::move(stream)), Method::Post, /*request_chunked=*/false, false, false, 0,
                    64 * 1024, {}, {}, {}, nullptr, nullptr, /*request_has_body=*/true, std::size_t{5});
    Error first_write_ec{};
    Error write_ec{};
    Error finish_ec{};
    Error read_ec{};
    int status = 0;
    run_void([&]() -> capy::task<> {
        first_write_ec = co_await cs.write("abc");
        if (!first_write_ec) {
            auto [rec, chunk] = co_await cs.read_all();
            read_ec = rec;
            status = cs.status();
            write_ec = co_await cs.write("de");
            finish_ec = co_await cs.finish();
        }
        co_return;
    }());
    CHECK(!first_write_ec);
    CHECK(read_ec == Error{});
    CHECK(status == 413);
    CHECK(write_ec == std::errc::operation_not_permitted);
    CHECK(finish_ec == std::errc::operation_not_permitted);
}

TEST_CASE("P2-06: body read error is sticky", "[review][client][h1]") {
    using namespace simple_http::review_test;
    ScriptedStream stream;
    stream.in = "HTTP/1.1 200 OK\r\ncontent-length: 10\r\n\r\nab";
    ClientStream cs(capy::any_stream(std::move(stream)), Method::Get, false);
    Error first{};
    Error second{};
    run_void([&]() -> capy::task<> {
        for (;;) {
            auto [ec, result] = co_await cs.read();
            if (ec) {
                first = ec;
                break;
            }
            if (result.eof) {
                break;
            }
        }
        auto [ec2, result2] = co_await cs.read();
        (void)result2;
        second = ec2;
        co_return;
    }());
    CHECK(first == std::errc::connection_reset);
    CHECK(second == first);
}

TEST_CASE("P2-18: one-shot H2 rejects non-SETTINGS first frame and ENABLE_PUSH=1", "[review][client][h2]") {
    using namespace simple_http::review_test;
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    auto hpack_status = [] {
        std::string block;
        h2::hpack_append_literal(block, ":status", "200");
        return block;
    };

    {
        ScriptedStream stream;
        stream.in =
            h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                     static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, hpack_status());
        auto [ec, response] =
            run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, ClientConfig{}));
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }
    {
        std::string settings;
        settings.push_back('\0');
        settings.push_back(static_cast<char>(h2::H2_SETTINGS_ENABLE_PUSH));
        h2::append_u32(settings, 1);
        ScriptedStream stream;
        stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, settings);
        auto [ec, response] =
            run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, ClientConfig{}));
        (void)response;
        CHECK(ec == std::errc::protocol_error);
    }
}

TEST_CASE("P2-17: one-shot H2 bounds empty CONTINUATION frames", "[review][client][h2]") {
    using namespace simple_http::review_test;
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());

    std::string block;
    h2::hpack_append_literal(block, ":status", "200");
    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), 0, 1, block);
    for (int i = 0; i < 128; ++i) {
        stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Continuation), 0, 1, {});
    }
    auto [ec, response] =
        run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, ClientConfig{}));
    (void)response;
    CHECK(ec != Error{});
}

TEST_CASE("P2-31: HTTP/1.0 early error response keeps HTTP/1.0 status line", "[review][server][h1]") {
    using namespace simple_http::review_test;
    ScriptedStream stream;
    stream.in = "GET / HTTP/1.0\r\nHost: a\r\nHost: b\r\n\r\n";
    const auto out = stream.out;
    Router router;
    run_void([&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, H1Limits{}, "peer");
        co_return;
    }());
    CHECK(out->starts_with("HTTP/1.0 400"));
}

TEST_CASE("P2-22: one-shot H2 preface write honors write_byte_timeout", "[review][client][h2][timeout]") {
    using namespace simple_http::review_test;
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    ClientConfig config;
    config.write_byte_timeout = std::chrono::milliseconds{50};
    const auto started = std::chrono::steady_clock::now();
    auto [ec, response] = run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, config));
    (void)response;
    CHECK(ec == std::errc::timed_out);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{1});
}

TEST_CASE("P1-04: H2 informational callback exception is isolated to the stream", "[review][client][h2]") {
    using namespace simple_http::review_test;
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;
    std::string info_block;
    h2::hpack_append_literal(info_block, ":status", "103");
    std::string head_block;
    h2::hpack_append_literal(head_block, ":status", "200");
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                      static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS), 1, info_block);
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                      static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, head_block);

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    Error result{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto transport = std::make_shared<detail::H2SessionStreamTransport>(session, Method::Get, "/", StreamOptions{},
                                                                            config, /*end_stream=*/true);
        transport->set_informational_handler([](int, Headers) -> capy::task<Error> {
            throw std::runtime_error("callback boom");
            co_return Error{};
        });
        if (const auto ec = co_await transport->start(context)) {
            result = ec;
            done = true;
            context.stop();
            co_return;
        }
        result = co_await transport->read_head();
        done = true;
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(result != Error{});
}

TEST_CASE("P2-20: H2 streaming write deadline bounds the shared write-lock wait", "[review][client][h2][timeout]") {
    using namespace simple_http::review_test;
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;
    auto block = scripted.block_data_stream_id;
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    Error setup_ec{};
    Error victim_ec{};
    Error blocker_ec{};
    bool blocker_done = false;
    auto task = [&]() -> capy::task<> {
        StreamOptions victim_options;
        victim_options.method = Method::Post;
        victim_options.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{60};
        auto victim = std::make_shared<detail::H2SessionStreamTransport>(session, Method::Post, "/victim",
                                                                         victim_options, config, /*end_stream=*/false);
        StreamOptions blocker_options;
        blocker_options.method = Method::Post;
        auto blocker = std::make_shared<detail::H2SessionStreamTransport>(
            session, Method::Post, "/blocker", blocker_options, config, /*end_stream=*/false);
        if (const auto ec = co_await victim->start(context); ec) {
            setup_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await blocker->start(context); ec) {
            setup_ec = ec;
            context.stop();
            co_return;
        }
        block->store(3); // blocker is stream 3
        auto blocker_task = [&blocker, &blocker_ec, &blocker_done]() -> capy::task<> {
            blocker_ec = co_await blocker->write("hold");
            blocker_done = true;
            co_return;
        };
        capy::run_async(context.get_executor())(blocker_task());
        co_await corosio::delay(std::chrono::milliseconds{20});
        const auto started = std::chrono::steady_clock::now();
        victim_ec = co_await victim->write("payload");
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < std::chrono::milliseconds{400});
        block->store(0);
        for (int i = 0; i < 300 && !blocker_done; ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        victim->close();
        blocker->close();
        session->close();
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::seconds{2});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(setup_ec == Error{});
    CHECK(victim_ec == std::errc::timed_out);
    CHECK(blocker_done);
    CHECK(blocker_ec == Error{});
}

TEST_CASE("P2-15: synchronous resolve exception is turned into an error without hanging", "[review][client]") {
    corosio::io_context context{1};
    ClientConfig config;
    config.resolve = [](std::string, std::uint16_t) -> capy::task<capy::results<std::vector<corosio::endpoint>>> {
        throw std::runtime_error("resolve boom");
        co_return capy::results<std::vector<corosio::endpoint>>{Error{}, {}};
    };
    Client client{context, config};
    Error result{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://example.invalid/").send();
        (void)response;
        result = ec;
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(result == std::errc::io_error);
}

TEST_CASE("P2-12: failed decompression keeps decoded prefix and strips encoding headers",
          "[review][client][encoding]") {
    CompressionConfig cfg;
    auto encoder = make_encoder(kEncodingGzip, cfg);
    REQUIRE(encoder != nullptr);
    std::string wire = encoder->write(std::string(4096, 'a'));
    wire += encoder->finish();
    REQUIRE(encoder->ok());
    REQUIRE(!wire.empty());
    wire[wire.size() - 5] = static_cast<char>(wire[wire.size() - 5] ^ 0x01); // corrupt CRC

    ClientResponse response;
    response.status = 200;
    response.headers.add("content-encoding", "gzip");
    response.headers.add("content-length", std::to_string(wire.size()));
    response.body = wire;
    const Error ec = detail::decode_response_body(response, Method::Get, 0);
    CHECK(ec == std::errc::protocol_error);
    CHECK(response.uncompressed);
    CHECK(!response.headers.contains(field::content_encoding));
    CHECK(!response.headers.contains(field::content_length));
    CHECK(response.body != wire);
}

TEST_CASE("P2-21: one-shot H2 rejects forbidden trailer fields", "[review][client][h2]") {
    using namespace simple_http::review_test;
    const auto url = detail::parse_url("http://example.com/");
    REQUIRE(url.has_value());
    std::string head_block;
    h2::hpack_append_literal(head_block, ":status", "200");
    std::string trailer_block;
    h2::hpack_append_literal(trailer_block, "content-length", "0");
    ScriptedStream stream;
    stream.in = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                          static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS), 1, head_block);
    stream.in += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, "hi");
    stream.in +=
        h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                 static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, trailer_block);
    auto [ec, response] =
        run_result(detail::h2_exchange(stream, Method::Get, *url, Headers{}, std::string{}, ClientConfig{}));
    (void)response;
    CHECK(ec == std::errc::protocol_error);
}

TEST_CASE("P2-19: streaming finish after reset-after-finish sends nothing and errors", "[review][client][h2]") {
    using namespace simple_http::review_test;
    ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;
    std::string head_block;
    h2::hpack_append_literal(head_block, ":status", "200");
    std::string rst;
    h2::append_u32(rst, h2::H2_CANCEL);
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                      static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM), 1, head_block);
    *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::RstStream), 0, 1, rst);

    corosio::io_context context{1};
    ClientConfig config;
    auto session = std::make_shared<detail::H2ClientSession>(
        context, std::make_unique<capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    Error head_ec{};
    Error finish_ec{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        StreamOptions options;
        options.method = Method::Post;
        auto transport = std::make_shared<detail::H2SessionStreamTransport>(session, Method::Post, "/", options, config,
                                                                            /*end_stream=*/false);
        if (const auto ec = co_await transport->start(context)) {
            head_ec = ec;
            done = true;
            context.stop();
            co_return;
        }
        head_ec = co_await transport->read_head();
        if (!head_ec) {
            auto [rec, chunk] = co_await transport->read_body();
            (void)rec;
            (void)chunk;
            finish_ec = co_await transport->finish();
        }
        done = true;
        transport->close();
        session->close();
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(head_ec == Error{});
    CHECK(finish_ec == std::errc::connection_reset);
}

namespace {

// Minimal bidirectional in-memory HTTP/1.1 peer for Client integration tests
// (dial_context returns this stream). It answers each complete request head
// through `state->responder` and parks reads until data is available.
class FakeHttpStream {
  public:
    struct State {
        std::function<std::string(std::string_view host, std::string_view target)> responder;
        std::vector<std::string> requests;
    };

    explicit FakeHttpStream(std::shared_ptr<State> state) : m_state(std::move(state)) {}

    capy::task<std::tuple<Error, std::size_t>> read_some(capy::mutable_buffer buffer) {
        for (;;) {
            if (!m_in.empty()) {
                const std::size_t n = std::min(buffer.size(), m_in.size());
                std::memcpy(buffer.data(), m_in.data(), n);
                m_in.erase(0, n);
                co_return std::tuple<Error, std::size_t>{Error{}, n};
            }
            if ((co_await capy::this_coro::stop_token).stop_requested()) {
                co_return std::tuple<Error, std::size_t>{make_error_code(std::errc::operation_canceled), 0};
            }
            (void)co_await corosio::delay(std::chrono::milliseconds{1});
        }
    }

    capy::task<std::tuple<Error, std::size_t>> write_some(capy::const_buffer buffer) {
        const std::string_view bytes(static_cast<const char *>(buffer.data()), buffer.size());
        m_request.append(bytes);
        const auto head_end = m_request.find("\r\n\r\n");
        if (head_end != std::string::npos) {
            std::string_view head(m_request.data(), head_end + 4);
            const auto line_end = head.find("\r\n");
            std::string_view target;
            if (line_end != std::string_view::npos) {
                const std::string_view line = head.substr(0, line_end);
                const auto sp1 = line.find(' ');
                const auto sp2 = sp1 == std::string_view::npos ? std::string_view::npos : line.find(' ', sp1 + 1);
                if (sp1 != std::string_view::npos && sp2 != std::string_view::npos) {
                    target = line.substr(sp1 + 1, sp2 - sp1 - 1);
                }
            }
            std::string_view host;
            std::size_t pos = 0;
            while (pos < head.size()) {
                const auto eol = head.find("\r\n", pos);
                if (eol == std::string_view::npos) {
                    break;
                }
                const auto line = head.substr(pos, eol - pos);
                pos = eol + 2;
                if (line.size() >= 5 && (line[0] == 'h' || line[0] == 'H')) {
                    const auto colon = line.find(':');
                    if (colon != std::string_view::npos) {
                        const auto name = line.substr(0, colon);
                        if (name.size() == 4 && (name[0] == 'h' || name[0] == 'H') &&
                            (name[1] == 'o' || name[1] == 'O') && (name[2] == 's' || name[2] == 'S') &&
                            (name[3] == 't' || name[3] == 'T')) {
                            host = line.substr(colon + 1);
                            while (!host.empty() && (host.front() == ' ' || host.front() == '\t')) {
                                host.remove_prefix(1);
                            }
                            while (!host.empty() && (host.back() == ' ' || host.back() == '\t')) {
                                host.remove_suffix(1);
                            }
                        }
                    }
                }
            }
            m_state->requests.push_back(m_request);
            m_in += m_state->responder(host, target);
            m_request.clear();
        }
        co_return std::tuple<Error, std::size_t>{Error{}, buffer.size()};
    }
    capy::task<std::tuple<Error, std::size_t>> read_some(std::span<capy::mutable_buffer const> buffers) {
        std::size_t total = 0;
        for (const auto &b : buffers) {
            auto [ec, n] = co_await read_some(capy::mutable_buffer(b));
            total += n;
            if (ec || n == 0) {
                co_return std::tuple<Error, std::size_t>{ec, total};
            }
        }
        co_return std::tuple<Error, std::size_t>{Error{}, total};
    }
    capy::task<std::tuple<Error, std::size_t>> write_some(std::span<capy::const_buffer const> buffers) {
        std::size_t total = 0;
        for (const auto &b : buffers) {
            auto [ec, n] = co_await write_some(capy::const_buffer(b));
            total += n;
            if (ec) {
                co_return std::tuple<Error, std::size_t>{ec, total};
            }
        }
        co_return std::tuple<Error, std::size_t>{Error{}, total};
    }
    template <capy::ConstBufferSequence Buffers>
    capy::task<std::tuple<Error, std::size_t>> write_some(Buffers buffers) {
        std::vector<capy::const_buffer> flat;
        for (const auto &b : buffers) {
            flat.emplace_back(b);
        }
        co_return co_await write_some(std::span<capy::const_buffer const>(flat));
    }

  private:
    std::shared_ptr<State> m_state;
    std::string m_request;
    std::string m_in;
};

ClientConfig fake_client_config(std::shared_ptr<FakeHttpStream::State> state, bool cookies = false) {
    ClientConfig config;
    config.keep_alive = true;
    config.cookies = cookies;
    config.dial_context = [state](std::string_view, std::string_view) -> capy::task<Result<ClientByteStream>> {
        co_return Result<ClientByteStream>{Error{}, ClientByteStream{FakeHttpStream{state}}};
    };
    return config;
}

} // namespace

TEST_CASE("P1-11: empty Location is not followed", "[review][client][redirect]") {
    auto state = std::make_shared<FakeHttpStream::State>();
    state->responder = [](std::string_view, std::string_view) {
        return std::string{"HTTP/1.1 308 Permanent Redirect\r\nLocation:\r\nContent-Length: 0\r\n"
                           "Connection: close\r\n\r\n"};
    };
    corosio::io_context context{1};
    Client client{context, fake_client_config(state)};
    Error result{};
    int status = 0;
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://origin.test/start").send();
        result = ec;
        status = response.status;
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(result == Error{});
    CHECK(status == 308);
    CHECK(state->requests.size() == 1);
}

TEST_CASE("P1-12: cookie scope uses URL host, not Host header override", "[review][client][cookie]") {
    auto state = std::make_shared<FakeHttpStream::State>();
    state->responder = [](std::string_view host, std::string_view target) {
        if (target == "/set") {
            return std::string{"HTTP/1.1 200 OK\r\nSet-Cookie: sid=1; Path=/\r\nContent-Length: 2\r\n"
                               "Connection: close\r\n\r\nok"};
        }
        (void)host;
        return std::string{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"};
    };
    corosio::io_context context{1};
    Client client{context, fake_client_config(state, /*cookies=*/true)};
    Error first_ec{};
    Error second_ec{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [ec1, r1] = co_await client.get("http://origin.test:8080/set").header("host", "evil.test").send();
        (void)r1;
        first_ec = ec1;
        auto [ec2, r2] = co_await client.get("http://evil.test/get").send();
        (void)r2;
        second_ec = ec2;
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(first_ec == Error{});
    CHECK(second_ec == Error{});
    REQUIRE(state->requests.size() == 2);
    CHECK(state->requests[1].find("sid=1") == std::string::npos);
}

TEST_CASE("P2-07: redirect credentials are restored on a later hop back to the initial host",
          "[review][client][redirect]") {
    auto state = std::make_shared<FakeHttpStream::State>();
    state->responder = [](std::string_view host, std::string_view target) {
        if (target == "/start") {
            return std::string{"HTTP/1.1 302 Found\r\nLocation: http://b.test/next\r\nContent-Length: 0\r\n"
                               "Connection: close\r\n\r\n"};
        }
        if (host == "b.test" && target == "/next") {
            return std::string{"HTTP/1.1 302 Found\r\nLocation: http://a.test/final\r\nContent-Length: 0\r\n"
                               "Connection: close\r\n\r\n"};
        }
        return std::string{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"};
    };
    corosio::io_context context{1};
    Client client{context, fake_client_config(state, /*cookies=*/true)};
    Error result{};
    bool done = false;
    auto task = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://a.test/start")
                                  .header("authorization", "Bearer token")
                                  .header("cookie", "manual=1")
                                  .send();
        result = ec;
        (void)response;
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{1000});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(result == Error{});
    REQUIRE(state->requests.size() == 3);
    CHECK(state->requests[1].find("authorization:") == std::string::npos);
    CHECK(state->requests[1].find("manual=1") == std::string::npos);
    CHECK(state->requests[2].find("authorization: Bearer token") != std::string::npos);
    CHECK(state->requests[2].find("manual=1") != std::string::npos);
}

TEST_CASE("P2-13: sequential open_stream on a custom non-cancellable stream does not hang",
          "[review][client][stream]") {
    auto state = std::make_shared<FakeHttpStream::State>();
    state->responder = [](std::string_view, std::string_view) {
        return std::string{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"};
    };
    corosio::io_context context{1};
    Client client{context, fake_client_config(state)};
    Error second_ec{};
    std::string second_body;
    bool done = false;
    auto task = [&]() -> capy::task<> {
        {
            StreamOptions options;
            options.method = Method::Get;
            auto [ec, stream] = co_await client.open_stream("http://origin.test/one", options);
            if (!ec && stream) {
                (void)co_await stream->read_all();
            }
        }
        {
            StreamOptions options;
            options.method = Method::Get;
            auto [ec, stream] = co_await client.open_stream("http://origin.test/two", options);
            second_ec = ec;
            if (!ec && stream) {
                auto [rec, body] = co_await stream->read_all();
                second_ec = rec;
                second_body = std::move(body);
            }
        }
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(second_ec == Error{});
    CHECK(second_body == "ok");
}

TEST_CASE("P2-16: keep_alive=false requests obey max_connections_per_host", "[review][client][pool]") {
    auto state = std::make_shared<FakeHttpStream::State>();
    state->responder = [](std::string_view, std::string_view) {
        return std::string{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"};
    };
    auto config = fake_client_config(state);
    config.keep_alive = false;
    config.max_connections_per_host = 1;
    corosio::io_context context{1};
    Client client{context, config};
    std::shared_ptr<ClientStream> first;
    Error first_ec{};
    Error second_ec{};
    bool second_done = false;
    bool second_waited = false;
    bool done = false;
    auto task = [&]() -> capy::task<> {
        StreamOptions options;
        options.method = Method::Get;
        auto [ec, stream] = co_await client.open_stream("http://origin.test/one", options);
        first_ec = ec;
        first = std::move(stream);
        auto second = [&]() -> capy::task<> {
            auto [second_task_ec, response] = co_await client.get("http://origin.test/two").send();
            (void)response;
            second_ec = second_task_ec;
            second_done = true;
            co_return;
        };
        capy::run_async(context.get_executor())(second());
        co_await corosio::delay(std::chrono::milliseconds{50});
        second_waited = !second_done;
        first.reset();
        for (int i = 0; i < 300 && !second_done; ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        done = true;
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(task());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(first_ec == Error{});
    CHECK(second_waited);
    CHECK(second_done);
    CHECK(second_ec == Error{});
    CHECK(state->requests.size() == 2);
}

TEST_CASE("P1-18: H1 keep-alive stops dispatching buffered requests once draining", "[review][server][h1][shutdown]") {
    using namespace simple_http::review_test;
    ScriptedStream stream;
    stream.hold_reads->store(true);
    stream.in = "GET /one HTTP/1.1\r\nHost: x\r\n\r\nGET /two HTTP/1.1\r\nHost: x\r\n\r\n";
    Router router;
    std::atomic<int> dispatched{0};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    router.get("/one", [&](Request &, Response &res) -> capy::task<> {
        ++dispatched;
        entered.store(true);
        while (!release.load()) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        res.status(200).content_type("text/plain");
        co_await res.send("one");
    });
    router.get("/two", [&](Request &, Response &res) -> capy::task<> {
        ++dispatched;
        res.status(200).content_type("text/plain");
        co_await res.send("two");
    });

    corosio::io_context context{1};
    std::atomic<bool> draining{false};
    bool done = false;
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, H1Limits{}, "peer", {}, false, std::nullopt, &context,
                             std::nullopt, nullptr, &draining);
        done = true;
        context.stop();
        co_return;
    };
    auto driver = [&]() -> capy::task<> {
        for (int i = 0; i < 500 && !entered.load(); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        draining.store(true);
        release.store(true);
        co_return;
    };
    capy::run_async(context.get_executor())(session());
    capy::run_async(context.get_executor())(driver());
    auto watchdog = [&]() -> capy::task<> {
        co_await corosio::delay(std::chrono::milliseconds{500});
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(done);
    CHECK(dispatched.load() == 1);
}

TEST_CASE("P1-03: moved H1 Body stays valid after the handler/session returns", "[review][server][h1][body]") {
    using namespace simple_http::review_test;
    corosio::io_context context{1};
    ScriptedStream stream;
    stream.in = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
    Router router;
    std::atomic<bool> background_done{false};
    bool background_started = false;
    Error background_ec{};
    std::string background_body;
    router.post("/", [&](Request &req, Response &res) -> capy::task<> {
        auto body = std::make_shared<Body>(std::move(req.body()));
        background_started = true;
        capy::run_async(context.get_executor())(
            delayed_read_body(body, background_done, background_ec, background_body));
        res.status(200).content_type("text/plain");
        co_await res.send("ok");
    });

    bool session_done = false;
    auto session = [&]() -> capy::task<> {
        co_await h1::session(std::move(stream), router, H1Limits{}, "peer", {}, false, std::nullopt, &context);
        session_done = true;
        co_return;
    };
    capy::run_async(context.get_executor())(session());
    auto watchdog = [&]() -> capy::task<> {
        for (int i = 0; i < 1500 && !(background_done.load() && session_done); ++i) {
            co_await corosio::delay(std::chrono::milliseconds{1});
        }
        context.stop();
        co_return;
    };
    capy::run_async(context.get_executor())(watchdog());
    context.run();
    CHECK(session_done);
    CHECK(background_started);
    CHECK(background_done.load());
    CHECK(background_ec == Error{});
    CHECK(background_body == "hello");
}
