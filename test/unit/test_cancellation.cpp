// Request-scoped cancellation (proto/request.h) and the deadline middleware
// built on it (middleware::timeout): the Go r.Context() / axum CancellationToken
// shape, adapted to asio coroutines.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <string>

#include "test_support.h"
#include <simple_http/core/asio_compat.h>
#include <simple_http/handler/builtin_middleware.h>
#include <simple_http/handler/router_static.h>

using namespace simple_http;
using namespace simple_http::test;

namespace {

RequestPtr make_request(asio::io_context &ctx, std::string path = "/") {
    auto req = std::make_shared<Request>(Version::Http11, ctx.get_executor(), asio::ip::tcp::endpoint{});
    req->set_target(std::move(path));
    req->body().finish();
    return req;
}

// Spawns a coroutine that cancels `req` after `delay`, so a test can drive the
// signal from "another coroutine on the same executor".
void cancel_after(asio::io_context &ctx, RequestPtr req, std::chrono::milliseconds delay) {
    asio::co_spawn(
        ctx,
        [req, delay]() -> asio::awaitable<void> {
            asio::steady_timer t{co_await asio::this_coro::executor};
            t.expires_after(delay);
            co_await t.async_wait(asio::as_tuple(asio::use_awaitable));
            req->cancel();
        },
        asio::detached);
}

std::shared_ptr<FakeResponseSink> run_chain(asio::io_context &ctx, Router &router, RequestPtr req) {
    auto writer = std::make_shared<FakeResponseSink>(ctx.get_executor());
    auto res = std::make_shared<ResponseWriter>(writer);
    REQUIRE(run_on(ctx, await_dispatch(router, req, res)));
    return writer;
}

} // namespace

TEST_CASE("request: cancel() flips the flag and is idempotent", "[cancellation]") {
    asio::io_context ctx;
    auto req = make_request(ctx);
    CHECK_FALSE(req->cancelled());
    req->cancel();
    CHECK(req->cancelled());
    req->cancel(); // idempotent
    CHECK(req->cancelled());
}

TEST_CASE("request: a slot-bound operation is cancelled from another coroutine", "[cancellation]") {
    asio::io_context ctx;
    auto req = make_request(ctx);

    error_code outcome = make_error_code(asio::error::would_block);
    cancel_after(ctx, req, std::chrono::milliseconds(20));
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        asio::steady_timer slow{co_await asio::this_coro::executor};
        slow.expires_after(std::chrono::seconds(30));
        auto [ec] = co_await slow.async_wait(
            asio::bind_cancellation_slot(req->cancellation_slot(), asio::as_tuple(asio::use_awaitable)));
        outcome = ec;
    }()));
    CHECK(outcome == asio::error::operation_aborted);
    CHECK(req->cancelled());
}

TEST_CASE("request: an operation not bound to the slot is unaffected", "[cancellation]") {
    asio::io_context ctx;
    auto req = make_request(ctx);
    req->cancel();

    bool completed = false;
    REQUIRE(run_on(ctx, [&]() -> asio::awaitable<void> {
        asio::steady_timer quick{co_await asio::this_coro::executor};
        quick.expires_after(std::chrono::milliseconds(5));
        auto [ec] = co_await quick.async_wait(asio::as_tuple(asio::use_awaitable));
        completed = !ec;
    }()));
    CHECK(completed);
}

TEST_CASE("middleware: timeout answers 504 when the handler overruns", "[cancellation]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(30)));
    router.route({Method::Get}, "/slow", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        asio::steady_timer t{co_await asio::this_coro::executor};
        t.expires_after(std::chrono::seconds(5));
        co_await t.async_wait(asio::use_awaitable); // the deadline must cancel this
        co_await res->status(status::ok).async_send("too late", asio::use_awaitable);
    });

    asio::io_context ctx;
    auto writer = run_chain(ctx, router, make_request(ctx, "/slow"));
    CHECK(writer->last_status == status::gateway_timeout);
    CHECK(writer->last_body == "Gateway Timeout");
    // Exactly one reply: the handler's aborted await must NOT be turned into a
    // 500 by invoke_handler before the middleware answers (that would be a second
    // send — response-splitting on HTTP/1.1).
    CHECK(writer->calls == 1);
}

TEST_CASE("middleware: timeout leaves a handler that finishes in time alone", "[cancellation]") {
    Router router;
    router.use(middleware::timeout(std::chrono::seconds(5)));
    router.route({Method::Get}, "/fast", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        co_await res->status(status::ok).async_send("ok", asio::use_awaitable);
    });

    asio::io_context ctx;
    auto writer = run_chain(ctx, router, make_request(ctx, "/fast"));
    CHECK(writer->last_status == status::ok);
    CHECK(writer->last_body == "ok");
}

TEST_CASE("middleware: timeout does not kill a stream that keeps producing", "[cancellation]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(50)));
    router.route({Method::Get}, "/stream", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        co_await res->status(status::ok).content_type("text/plain").async_begin(asio::use_awaitable);
        // Ten chunks, 20 ms apart: ~200 ms total, four times the deadline, but
        // never idle for more than 20 ms — the stream must survive.
        for (int i = 0; i < 10; ++i) {
            asio::steady_timer t{co_await asio::this_coro::executor};
            t.expires_after(std::chrono::milliseconds(20));
            co_await t.async_wait(asio::use_awaitable);
            co_await res->async_write("x", asio::use_awaitable);
        }
        co_await res->async_finish(asio::use_awaitable);
    });

    asio::io_context ctx;
    auto writer = run_chain(ctx, router, make_request(ctx, "/stream"));
    CHECK(writer->begun);
    CHECK(writer->finished);
    CHECK(writer->chunks.size() == 11); // 10 writes + the final chunk
}

TEST_CASE("middleware: timeout aborts a stream that goes silent", "[cancellation]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(50)));
    router.route({Method::Get}, "/stall", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        co_await res->status(status::ok).content_type("text/plain").async_begin(asio::use_awaitable);
        co_await res->async_write("first", asio::use_awaitable);
        asio::steady_timer t{co_await asio::this_coro::executor};
        t.expires_after(std::chrono::seconds(5)); // then silence
        co_await t.async_wait(asio::use_awaitable);
        co_await res->async_finish(asio::use_awaitable);
    });

    asio::io_context ctx;
    auto writer = run_chain(ctx, router, make_request(ctx, "/stall"));
    CHECK(writer->begun);
    CHECK_FALSE(writer->finished); // never completed
    CHECK_FALSE(writer->open);     // aborted with close(), not a 504
}

TEST_CASE("middleware: timeout fires the token for work the handler left running", "[cancellation]") {
    Router router;
    router.use(middleware::timeout(std::chrono::milliseconds(30)));

    auto detached_saw_cancel = std::make_shared<bool>(false);
    router.route(
        {Method::Get}, "/detached", [detached_saw_cancel](RequestPtr req, ResponsePtr res) -> asio::awaitable<void> {
            auto exec = co_await asio::this_coro::executor;
            // A coroutine the handler spawns and does not join is not part of the
            // chain `operator||` cancels — the token is how it learns to stop.
            asio::co_spawn(
                exec,
                [req, detached_saw_cancel]() -> asio::awaitable<void> {
                    asio::steady_timer wait{co_await asio::this_coro::executor};
                    wait.expires_after(std::chrono::seconds(30));
                    auto [ec] = co_await wait.async_wait(
                        asio::bind_cancellation_slot(req->cancellation_slot(), asio::as_tuple(asio::use_awaitable)));
                    *detached_saw_cancel = (ec == asio::error::operation_aborted);
                },
                asio::detached);
            asio::steady_timer t{exec};
            t.expires_after(std::chrono::seconds(5));
            co_await t.async_wait(asio::use_awaitable); // the deadline must cancel this
            co_await res->status(status::ok).async_send("too late", asio::use_awaitable);
        });

    asio::io_context ctx;
    auto writer = run_chain(ctx, router, make_request(ctx, "/detached"));
    CHECK(writer->last_status == status::gateway_timeout);
    CHECK(*detached_saw_cancel);
}

TEST_CASE("request: cancellation registrations are released", "[cancellation]") {
    asio::io_context ctx;
    auto req = make_request(ctx);
    CHECK(req->active_cancellation_slots() == 0);
    {
        auto registration = req->cancellation_registration();
        CHECK(registration.slot().is_connected());
        CHECK(req->active_cancellation_slots() == 1);
        auto moved = std::move(registration);
        CHECK(req->active_cancellation_slots() == 1);
    }
    CHECK(req->active_cancellation_slots() == 0);

    // The legacy accessor intentionally keeps its signal until the Request is
    // destroyed; new code should use a registration.
    auto legacy = req->cancellation_slot();
    CHECK(legacy.is_connected());
    CHECK(req->active_cancellation_slots() == 1);
}

TEST_CASE("request: a coroutine handler releases its registration", "[cancellation]") {
    Router router;
    router.route({Method::Get}, "/reg", [](RequestPtr, ResponsePtr res) -> asio::awaitable<void> {
        co_await res->status(status::ok).async_send("ok", asio::use_awaitable);
    });

    asio::io_context ctx;
    auto req = make_request(ctx, "/reg");
    CHECK(req->active_cancellation_slots() == 0);
    auto writer = run_chain(ctx, router, req);
    CHECK(writer->last_status == status::ok);
    CHECK(req->active_cancellation_slots() == 0);
}

TEST_CASE("response: started() flips once the head goes out", "[cancellation]") {
    asio::io_context ctx;
    auto sink = std::make_shared<FakeResponseSink>(ctx.get_executor());
    ResponseWriter res{sink};
    CHECK_FALSE(res.started());
    REQUIRE(run([&]() -> asio::awaitable<void> { co_await res.async_send("x", asio::use_awaitable); }()));
    CHECK(res.started());
}
