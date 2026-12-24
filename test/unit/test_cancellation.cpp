// Request-scoped cancellation: stop_source semantics and at-most-once handler.

#include <catch2/catch_test_macros.hpp>

#include <simple_http/http/request.h>

using namespace simple_http;

namespace {

Request make_request(corosio::io_context *context = nullptr) {
    return Request(Method::Get, "GET", Version::Http11, "/", Headers{}, Body(Body::Reader{}), "", false, false,
                   context);
}

} // namespace

TEST_CASE("request cancel: idempotent and handler runs at most once", "[cancel]") {
    auto request = make_request();
    int calls = 0;

    CHECK_FALSE(request.cancelled());
    request.set_cancel_handler([&calls] { ++calls; });

    request.cancel();
    CHECK(request.cancelled());
    request.cancel();
    request.cancel();

    CHECK(calls == 1);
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

TEST_CASE("request cancel: signals the stop token and runs the handler inline", "[cancel]") {
    auto request = make_request();
    bool ran = false;
    auto token = request.stop_token();
    request.set_cancel_handler([&] { ran = true; });

    request.cancel();
    CHECK(ran);
    CHECK(token.stop_requested());
}

TEST_CASE("request cancel: destroying the request drops the action", "[cancel]") {
    int calls = 0;
    {
        auto request = make_request();
        request.set_cancel_handler([&calls] { ++calls; });
        request.cancel();
        CHECK(calls == 1);
    }
    CHECK(calls == 1);
}
