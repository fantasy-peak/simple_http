// Regression tests for the six reproduced P2 findings fixed on 2027-01-02.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

#include <simple_http.h>

#include "coro_test_support.h"

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

namespace {

std::string padded(std::string prefix) {
    prefix.append(32, '\0');
    return prefix;
}

capy::task<bool> read_request_head(corosio::tcp_socket &socket) {
    std::array<char, 4096> buffer{};
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
        if (ec || n == 0) {
            co_return false;
        }
        head.append(buffer.data(), n);
    }
    co_return true;
}

http::Error run_stream_head_case(const http::ClientConfig &cfg) {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::string url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) + "/";
    http::Client client{ctx, cfg};
    http::Error result{};
    auto server = [&]() -> http::Task {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            co_return;
        }
        if (co_await read_request_head(peer)) {
            co_await corosio::delay(2s);
        }
    };
    auto run = [&]() -> http::Task {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.request_has_body = false;
        options.version = http::HttpVersionPolicy::Http11;
        auto [ec, stream] = co_await client.open_stream(url, std::move(options));
        if (!ec && stream) {
            result = co_await stream->read_head();
        } else {
            result = ec;
        }
        client.shutdown();
        ctx.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(server());
    capy::run_async(ctx.get_executor())(run());
    capy::run_async(ctx.get_executor())(watchdog());
    ctx.run();
    return result;
}

http::Error run_sse_head_case(const http::ClientConfig &cfg) {
    corosio::io_context ctx{1};
    corosio::tcp_acceptor acceptor{ctx, corosio::endpoint{corosio::ipv4_address::loopback(), 0}};
    REQUIRE(acceptor.is_open());
    const std::string url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) + "/events";
    http::Client client{ctx, cfg};
    http::Error result{};
    auto server = [&]() -> http::Task {
        auto [ec, peer] = co_await acceptor.accept();
        if (ec) {
            co_return;
        }
        if (co_await read_request_head(peer)) {
            co_await corosio::delay(2s);
        }
    };
    auto run = [&]() -> http::Task {
        auto [ec, stream] = co_await client.open_sse(url);
        (void)stream;
        result = ec;
        client.shutdown();
        ctx.stop();
    };
    auto watchdog = [&]() -> http::Task {
        co_await corosio::delay(2s);
        ctx.stop();
    };
    capy::run_async(ctx.get_executor())(server());
    capy::run_async(ctx.get_executor())(run());
    capy::run_async(ctx.get_executor())(watchdog());
    ctx.run();
    return result;
}

http::ClientConfig timeout_config(std::chrono::milliseconds response_header_timeout,
                                  std::chrono::milliseconds request_timeout) {
    http::ClientConfig cfg;
    cfg.response_header_timeout = response_header_timeout;
    cfg.request_timeout = request_timeout;
    return cfg;
}

} // namespace

TEST_CASE("p2: mime detects AIFF and AVI signatures", "[p2][mime]") {
    CHECK(http::mime::detect_content_type(padded(std::string("FORM") + std::string(4, '\0') + "AIFF")) == "audio/aiff");
    CHECK(http::mime::detect_content_type(padded(std::string("RIFF") + std::string(4, '\0') + "AVI ")) == "video/avi");
    CHECK(http::mime::detect_content_type(padded(std::string("RIFF") + std::string(4, '\0') + "WAVE")) == "audio/wave");
    CHECK(http::mime::detect_content_type(padded(std::string("RIFF") + std::string(4, '\0') + "WEBPVP8 ")) ==
          "image/webp");
}

TEST_CASE("p2: http_date accepts RFC 850 and asctime obs-dates", "[p2][http_date]") {
    const auto imf = http::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT");
    REQUIRE(imf.has_value());
    CHECK(*imf == 784111777);

    const auto rfc850 = http::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT");
    REQUIRE(rfc850.has_value());
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#if defined(_WIN32)
    REQUIRE(gmtime_s(&utc, &now) == 0);
#else
    REQUIRE(gmtime_r(&now, &utc) != nullptr);
#endif
    const int current_year = utc.tm_year + 1900;
    int expected_year = (current_year / 100) * 100 + 94;
    if (expected_year > current_year + 50) {
        expected_year -= 100;
    }
    const auto expected = http::parse_http_date("Sun, 06 Nov " + std::to_string(expected_year) + " 08:49:37 GMT");
    REQUIRE(expected.has_value());
    CHECK(*rfc850 == *expected);

    const auto asctime = http::parse_http_date("Sun Nov  6 08:49:37 1994");
    REQUIRE(asctime.has_value());
    CHECK(*asctime == 784111777);

    // Strictness is preserved: trailing junk, bad fields and wrong zone reject.
    CHECK_FALSE(http::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT ").has_value());
    CHECK_FALSE(http::parse_http_date("Sunday, 31-Feb-94 08:49:37 GMT").has_value());
    CHECK_FALSE(http::parse_http_date("Sun Nov  6 08:49:37 1994 ").has_value());
    CHECK_FALSE(http::parse_http_date("Sun Nov 32 08:49:37 1994").has_value());
    CHECK_FALSE(http::parse_http_date("Sun, 06 Nov 1994 08:49:37 UTC").has_value());
}

TEST_CASE("p2: validation date-time and duration follow RFC 3339 ABNF", "[p2][validation]") {
    using enum glz::detail::defined_formats;
    CHECK(http::detail::validate_format_value(datetime, "2020-01-01T00:00:00Z"));
    CHECK(http::detail::validate_format_value(datetime, "2020-01-01t00:00:00z"));
    CHECK_FALSE(http::detail::validate_format_value(datetime, "2020-01-01 00:00:00Z"));
    CHECK(http::detail::validate_format_value(duration, "P1W"));
    CHECK(http::detail::validate_format_value(duration, "P1D"));
    CHECK(http::detail::validate_format_value(duration, "PT1H"));
    CHECK(http::detail::validate_format_value(duration, "P1Y2M3DT4H5M6S"));
    CHECK_FALSE(http::detail::validate_format_value(duration, "P1D1W"));
    CHECK_FALSE(http::detail::validate_format_value(duration, "P1WT1H"));
    CHECK_FALSE(http::detail::validate_format_value(duration, "P1W1D"));
    CHECK_FALSE(http::detail::validate_format_value(duration, "P1WT"));
}

TEST_CASE("p2: h2 host and authority accept RFC 3986 sub-delims like H1", "[p2][h2]") {
    CHECK(http::h2::detail::h2_valid_host_value("a'b.example"));
    CHECK(http::h2::detail::h2_valid_host_value("example.com:8443"));
    CHECK_FALSE(http::h2::detail::h2_valid_host_value("a b"));
    CHECK_FALSE(http::h2::detail::h2_valid_host_value("a/b"));
    CHECK_FALSE(http::h2::detail::h2_valid_host_value("a@b"));
}

TEST_CASE("p2: body_limit restores the previous limit when the chain throws", "[p2][middleware][body_limit]") {
    using namespace http::coro_test;
    auto req = make_request("/x");
    req->set_body_limit(10);
    auto sink = std::make_shared<CaptureSink>();
    http::Response res(*sink, false);
    bool threw = false;
    auto task = [&]() -> http::Task {
        try {
            http::Next next = []() -> http::Task { throw std::runtime_error("boom"); };
            co_await http::middleware::body_limit(5)(*req, res, std::move(next));
        } catch (const std::runtime_error &) {
            threw = true;
        }
    };
    run_task(task());
    CHECK(threw);
    CHECK(req->body_limit() == std::optional<std::size_t>{10});
}

TEST_CASE("p2: h1 stream and SSE head timeout classify config request_timeout as timed_out", "[p2][client][stream]") {
    CHECK(run_stream_head_case(timeout_config(0ms, 50ms)) == make_error_code(std::errc::timed_out));
    CHECK(run_stream_head_case(timeout_config(50ms, 1000ms)) ==
          http::make_client_error(http::ClientErrc::response_head_timeout));
    CHECK(run_sse_head_case(timeout_config(0ms, 50ms)) == make_error_code(std::errc::timed_out));
    CHECK(run_sse_head_case(timeout_config(50ms, 1000ms)) ==
          http::make_client_error(http::ClientErrc::response_head_timeout));
}
