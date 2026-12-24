// Regression tests for the fixes made after the 2026-12-14 review.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http/client/client.h>
#include <simple_http/detail/deadline.h>
#include <simple_http/http/response.h>

using namespace simple_http;

namespace {

capy::task<bool> write_all(corosio::tcp_socket &socket, std::string_view data) {
    while (!data.empty()) {
        auto [ec, n] = co_await socket.write_some(capy::const_buffer(data.data(), data.size()));
        if (ec || n == 0) {
            co_return false;
        }
        data.remove_prefix(n);
    }
    co_return true;
}

// Accepts the client preface, sends an empty SETTINGS frame (so the h2 session
// becomes ready) and then never answers the request HEADERS.
capy::task<> serve_silent_h2(corosio::tcp_acceptor &acceptor) {
    auto [accept_ec, peer] = co_await acceptor.accept();
    if (accept_ec) {
        co_return;
    }
    const std::array<char, 9> settings{0, 0, 0, 4, 0, 0, 0, 0, 0};
    (void)co_await write_all(peer, std::string_view(settings.data(), settings.size()));
    std::array<char, 4096> buffer{};
    for (;;) {
        auto [ec, n] = co_await peer.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            break;
        }
    }
}

class HalfSink final : public ResponseSink {
  public:
    bool read_called = false;
    bool write_called = false;
    Deadline written_deadline;

    capy::task<Error> send_head(int, Headers, std::optional<std::size_t>, bool) override { co_return Error{}; }
    capy::task<Error> write_body(std::string_view) override { co_return Error{}; }
    capy::task<Error> finish_body(std::string_view) override { co_return Error{}; }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}

    // A sink that can only express the read half must still get the write half
    // applied; a failure on one side must not leave the other untouched.
    Error set_read_deadline(Deadline) override {
        read_called = true;
        return make_error_code(std::errc::not_supported);
    }
    Error set_write_deadline(Deadline deadline) override {
        write_called = true;
        written_deadline = deadline;
        return Error{};
    }
};

} // namespace

TEST_CASE("Response::set_deadline applies both halves when one direction fails", "[response][controller]") {
    HalfSink sink;
    Response response{sink, false};
    const Deadline deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};

    const Error ec = response.set_deadline(deadline);

    CHECK(ec == make_error_code(std::errc::not_supported));
    CHECK(sink.read_called);
    CHECK(sink.write_called);
    CHECK(sink.written_deadline == deadline);
}

TEST_CASE("client: response_header_timeout bounds a transparent HTTP/2 send", "[client][h2][timeout]") {
    corosio::io_context context{1};
    corosio::tcp_acceptor acceptor{context, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const auto port = acceptor.local_endpoint().port();

    ClientConfig config;
    config.default_version = HttpVersionPolicy::Http2;
    config.response_header_timeout = std::chrono::milliseconds{80};
    Client client{context, config};

    bool completed = false;
    Error result{};
    auto serve_task = serve_silent_h2(acceptor);
    auto probe = [&]() -> capy::task<> {
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/").send();
        (void)response;
        result = ec;
        completed = true;
        (void)client.shutdown();
        context.stop();
    };
    auto probe_task = probe();
    auto watchdog = [&]() -> capy::task<> {
        (void)co_await corosio::delay(std::chrono::seconds{2});
        context.stop();
    };
    auto watchdog_task = watchdog();
    capy::run_async(context.get_executor())(std::move(serve_task));
    capy::run_async(context.get_executor())(std::move(probe_task));
    capy::run_async(context.get_executor())(std::move(watchdog_task));
    context.run();

    CHECK(completed);
    CHECK(result == make_client_error(ClientErrc::response_head_timeout));
}

TEST_CASE("deadline_after saturates a huge budget instead of overflowing", "[deadline]") {
    const Deadline deadline = detail::deadline_after(std::chrono::milliseconds::max());
    REQUIRE(deadline.has_value());
    CHECK(*deadline > std::chrono::steady_clock::now());
    CHECK_FALSE(detail::deadline_after(std::chrono::milliseconds{0}).has_value());
    CHECK_FALSE(detail::deadline_after(std::chrono::milliseconds{-1}).has_value());
}
