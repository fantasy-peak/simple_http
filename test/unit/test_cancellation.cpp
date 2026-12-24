// Explicit cancellation model: CancelToken state, parent/child propagation,
// std::stop_token interop, and Request handler/transport token separation.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <memory>
#include <stop_token>
#include <string_view>

#include <simple_http/core/cancel_token.h>
#include <simple_http/http/request.h>

using namespace simple_http;

namespace {

Request make_request(corosio::io_context *context = nullptr) {
    return Request(Method::Get, "GET", Version::Http11, "/", Headers{}, Body(Body::Reader{}), "", false, false,
                   context);
}

template <typename T>
concept HasValueApi = requires(T &t) { t.template value<int>(); };
template <typename T>
concept HasDeadlineApi = requires(T &t) { t.deadline(); };
template <typename T>
concept HasTimeoutApi = requires(T &t) { t.with_timeout(std::chrono::milliseconds{1}); };

static_assert(!HasValueApi<CancelToken>);
static_assert(!HasDeadlineApi<CancelToken>);
static_assert(!HasTimeoutApi<CancelToken>);

} // namespace

TEST_CASE("cancel token: clone shares state, parent propagates, first cause wins", "[cancel][token]") {
    CancelToken root = CancelToken::root();
    CHECK(root.valid());
    CHECK_FALSE(root.cancelled());
    CHECK(root.cause() == CancelReason::None);
    CHECK_FALSE(root.stop_token().stop_requested());

    CancelToken clone = root.clone();
    CancelToken child = root.child();
    CHECK(clone.valid());
    CHECK(child.valid());
    CHECK_FALSE(child.cancelled());

    root.cancel(CancelReason::ServerShutdown);
    CHECK(root.cancelled());
    CHECK(root.cause() == CancelReason::ServerShutdown);
    CHECK(clone.cancelled());
    CHECK(clone.cause() == CancelReason::ServerShutdown);
    CHECK(child.cancelled());
    CHECK(child.cause() == CancelReason::ServerShutdown);
    CHECK(child.stop_token().stop_requested());

    // Idempotent: a later reason must not overwrite the first cause.
    root.cancel(CancelReason::CallerCanceled);
    CHECK(root.cause() == CancelReason::ServerShutdown);
    CHECK(clone.cause() == CancelReason::ServerShutdown);
    CHECK(child.cause() == CancelReason::ServerShutdown);
}

TEST_CASE("cancel token: child cancel does not affect parent", "[cancel][token]") {
    CancelToken root = CancelToken::root();
    CancelToken child = root.child();
    CancelToken sibling = root.child();

    child.cancel(CancelReason::RequestTimeout);
    CHECK(child.cancelled());
    CHECK(child.cause() == CancelReason::RequestTimeout);
    CHECK(child.stop_token().stop_requested());
    CHECK_FALSE(root.cancelled());
    CHECK(root.cause() == CancelReason::None);
    CHECK_FALSE(root.stop_token().stop_requested());
    CHECK_FALSE(sibling.cancelled());
}

TEST_CASE("cancel token: pre-cancelled parent propagates on child creation", "[cancel][token]") {
    CancelToken root = CancelToken::root();
    root.cancel(CancelReason::PeerReset);
    CancelToken child = root.child();
    CHECK(child.cancelled());
    CHECK(child.cause() == CancelReason::PeerReset);
    CHECK(child.stop_token().stop_requested());
}

TEST_CASE("cancel token: invalid token is a no-op and stop_token interop works", "[cancel][token]") {
    CancelToken invalid;
    CHECK_FALSE(invalid.valid());
    CHECK_FALSE(invalid.cancelled());
    CHECK(invalid.cause() == CancelReason::None);
    CHECK_FALSE(invalid.stop_token().stop_requested());
    invalid.cancel(CancelReason::HandlerAbort);
    CHECK_FALSE(invalid.cancelled());

    CancelToken root = CancelToken::root();
    bool notified = false;
    std::stop_callback callback{root.stop_token(), [&notified] { notified = true; }};
    CHECK_FALSE(notified);
    root.cancel();
    CHECK(notified);
    CHECK(root.cause() == CancelReason::CallerCanceled);
}

TEST_CASE("cancel token: drop guard cancels on scope exit unless dismissed", "[cancel][token]") {
    CancelToken guarded = CancelToken::root();
    {
        auto guard = guarded.drop_guard(CancelReason::ClientShutdown);
        CHECK_FALSE(guarded.cancelled());
    }
    CHECK(guarded.cancelled());
    CHECK(guarded.cause() == CancelReason::ClientShutdown);

    CancelToken dismissed = CancelToken::root();
    {
        auto guard = dismissed.drop_guard(CancelReason::ClientShutdown);
        guard.dismiss();
    }
    CHECK_FALSE(dismissed.cancelled());
}

TEST_CASE("request token: handler token cancel does not abort transport", "[cancel][token][request]") {
    auto request = make_request();
    CancelToken root = request.cancel_token();
    CancelToken handler = root.child();
    request.set_cancel_token(handler);

    handler.cancel(CancelReason::RequestTimeout);
    CHECK(request.cancelled());
    CHECK(request.cancel_reason() == CancelReason::RequestTimeout);
    CHECK(request.cancel_token().stop_token().stop_requested());
    CHECK_FALSE(request.transport_cancelled());
    CHECK_FALSE(request.transport_stop_token().stop_requested());

    request.finish_handler_context();
    CHECK_FALSE(request.transport_cancelled());

    auto aborted = make_request();
    CancelToken aborted_handler = aborted.cancel_token().child();
    aborted.set_cancel_token(aborted_handler);
    aborted.cancel(CancelReason::HandlerAbort);
    CHECK(aborted.cancelled());
    CHECK(aborted.cancel_reason() == CancelReason::HandlerAbort);
    CHECK(aborted.transport_cancelled());
    CHECK(aborted_handler.cancelled());
    CHECK(aborted_handler.cause() == CancelReason::HandlerAbort);

    auto normal = make_request();
    CancelToken normal_handler = normal.cancel_token();
    normal.finish_handler_context();
    CHECK(normal_handler.cancelled());
    CHECK(normal_handler.cause() == CancelReason::HandlerDone);
    CHECK(normal.cancelled());
    CHECK(normal.cancel_reason() == CancelReason::HandlerDone);
    CHECK_FALSE(normal.transport_cancelled());
}

TEST_CASE("request deadline: independent deadline value can be set and restored", "[cancel][token][request]") {
    auto request = make_request();
    CHECK_FALSE(request.deadline().has_value());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    request.set_deadline(deadline);
    CHECK(request.deadline() == deadline);
    request.set_deadline(std::nullopt);
    CHECK_FALSE(request.deadline().has_value());
}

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
    auto token = request.cancel_token().stop_token();
    request.set_cancel_handler([&] { ran = true; });

    request.cancel();
    CHECK(ran);
    CHECK(token.stop_requested());
}

TEST_CASE("request cancel: records the first cancel reason and abort alias", "[cancel]") {
    auto request = make_request();
    CHECK(request.cancel_reason() == CancelReason::None);
    CHECK(std::string_view{to_string(request.cancel_reason())} == "none");

    request.cancel(CancelReason::PeerReset);
    CHECK(request.cancelled());
    CHECK(request.cancel_reason() == CancelReason::PeerReset);
    CHECK(std::string_view{to_string(request.cancel_reason())} == "peer_reset");

    // Idempotent: a later reason must not overwrite the first cause.
    request.cancel(CancelReason::ServerShutdown);
    CHECK(request.cancel_reason() == CancelReason::PeerReset);

    auto aborted = make_request();
    aborted.abort();
    CHECK(aborted.cancelled());
    CHECK(aborted.cancel_reason() == CancelReason::HandlerAbort);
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
