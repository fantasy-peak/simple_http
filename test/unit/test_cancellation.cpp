// Request-scoped cancellation: stop_source semantics, at-most-once handler,
// and cross-thread marshalling to the connection executor.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <thread>

#include <simple_http/request.h>

using namespace simple_http;

namespace {

Request make_request(corosio::io_context *context = nullptr) {
    return Request(Method::Get, "GET", Version::Http11, "/", Headers{}, Body(Body::Reader{}), "", false, false,
                   context);
}

} // namespace

TEST_CASE("request cancel: idempotent and handler runs at most once", "[cancel]") {
    auto request = make_request();
    std::atomic<int> calls{0};

    CHECK_FALSE(request.cancelled());
    request.set_cancel_handler([&calls] { calls.fetch_add(1); });

    request.cancel();
    CHECK(request.cancelled());
    request.cancel();
    request.cancel();

    CHECK(calls.load() == 1);
}

TEST_CASE("request cancel: handler set after cancel runs immediately once", "[cancel]") {
    auto request = make_request();
    int calls = 0;

    request.cancel();
    CHECK(request.cancelled());

    request.set_cancel_handler([&calls] { ++calls; });
    CHECK(calls == 1);

    request.cancel();
    CHECK(calls == 1);
}

TEST_CASE("request cancel: handler is marshalled to the io_context thread", "[cancel]") {
    corosio::io_context ioc;
    const auto executor = ioc.get_executor();
    executor.on_work_started(); // keep run() alive between the post and the task
    std::thread runner([&ioc] { ioc.run(); });

    auto request = make_request(&ioc);
    std::atomic<bool> ran{false};
    std::thread::id handler_thread;
    request.set_cancel_handler([&] {
        handler_thread = std::this_thread::get_id();
        ran.store(true, std::memory_order_release);
    });

    request.cancel();
    for (int i = 0; i < 400 && !ran.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ran.load(std::memory_order_acquire));
    CHECK(handler_thread == runner.get_id());

    ioc.stop();
    runner.join();
    executor.on_work_finished();
}

TEST_CASE("request cancel: destroying the request drops the action", "[cancel]") {
    std::atomic<int> calls{0};
    {
        auto request = make_request();
        request.set_cancel_handler([&calls] { calls.fetch_add(1); });
        request.cancel();
        CHECK(calls.load() == 1);
    }
    CHECK(calls.load() == 1);
}
