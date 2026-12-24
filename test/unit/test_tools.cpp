// tools: URL encoding, real_ip CIDR trust, and the structured access log.
//
// Ported from test/unit/test_tools.cpp. The two conditional-request cases are
// already migrated in test_middleware_extras_next.cpp (same assertions plus the
// weak-comparison case); the "completion is submitted, not inline" case tested
// the Asio token model and has no coroutine counterpart.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <simple_http/core/async_types.h>
#include <simple_http/core/http_status.h>
#include <simple_http/core/logging.h>
#include <simple_http/core/types.h>
#include <simple_http/core/url_encoding.h>
#include <simple_http/http/params.h>
#include <simple_http/http/request.h>
#include <simple_http/http/response.h>
#include <simple_http/http/router.h>
#include <simple_http/middleware/access_log.h>
#include <simple_http/middleware/middleware.h>

using namespace simple_http;

namespace {

class CaptureSink final : public ResponseSink {
  public:
    int last_status = 0;
    std::string last_body;

    capy::task<Error> send_head(int status_code, Headers, std::optional<std::size_t>, bool) override {
        last_status = status_code;
        co_return Error{};
    }
    capy::task<Error> write_body(std::string_view data) override {
        last_body.append(data);
        co_return Error{};
    }
    capy::task<Error> finish_body(std::string_view last) override {
        last_body.append(last);
        co_return Error{};
    }
    [[nodiscard]] bool head_request() const noexcept override { return false; }
    [[nodiscard]] bool keep_alive() const noexcept override { return true; }
    void close_after() noexcept override {}
};

std::shared_ptr<Request> make_request(std::string path, Method method = Method::Get,
                                      std::vector<std::pair<std::string, std::string>> fields = {},
                                      std::string peer = "0.0.0.0") {
    Headers headers;
    for (auto &[name, value] : fields) {
        headers.add(std::move(name), std::move(value));
    }
    return std::make_shared<Request>(method, std::string(to_string(method)), Version::Http11, std::move(path),
                                     std::move(headers), Body(Body::Reader{}), std::move(peer), true);
}

capy::task<> run_dispatch(Router &router, Request &req, Response &res) { co_await router.dispatch(req, res); }

std::shared_ptr<CaptureSink> dispatch(Router &router, const std::shared_ptr<Request> &req) {
    auto sink = std::make_shared<CaptureSink>();
    Response res(*sink, false);
    corosio::io_context context(1);
    capy::run_async(context.get_executor())(run_dispatch(router, *req, res));
    context.run();
    return sink;
}

struct Captured {
    std::string category;
    std::string message;
    std::vector<std::pair<std::string, std::string>> attrs;

    std::string attr(std::string_view key) const {
        for (const auto &[k, v] : attrs) {
            if (k == key) {
                return v;
            }
        }
        return {};
    }
};

class LogCapture final : public LogSink {
  public:
    bool enabled(LogLevel) const noexcept override { return true; }

    void log(const LogRecord &record) override {
        Captured captured;
        captured.category = std::string(record.category);
        captured.message = std::string(record.message);
        for (const auto &attr : record.attrs) {
            std::string value;
            if (const auto *text = std::get_if<std::string_view>(&attr.value)) {
                value = std::string(*text);
            } else if (const auto *number = std::get_if<std::int64_t>(&attr.value)) {
                value = std::to_string(*number);
            } else if (const auto *number = std::get_if<std::uint64_t>(&attr.value)) {
                value = std::to_string(*number);
            } else if (const auto *number = std::get_if<double>(&attr.value)) {
                value = std::to_string(*number);
            } else if (const auto *flag = std::get_if<bool>(&attr.value)) {
                value = *flag ? "true" : "false";
            }
            captured.attrs.emplace_back(std::string(attr.key), std::move(value));
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_records.push_back(std::move(captured));
    }

    std::vector<Captured> records() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_records;
    }

  private:
    mutable std::mutex m_mutex;
    std::vector<Captured> m_records;
};

// Restores the previously installed sink on scope exit.
struct SinkGuard {
    std::shared_ptr<LogSink> previous = log_sink();
    ~SinkGuard() { set_log_sink(std::move(previous)); }
};

} // namespace

// --- URL encoding ------------------------------------------------------------

TEST_CASE("url encoding: query_escape and path_escape", "[tools]") {
    // Unreserved and letters pass through; space is '+' only in query form.
    CHECK(query_escape("a b") == "a+b");
    CHECK(query_escape("q=\"x&y\"") == "q%3D%22x%26y%22");
    CHECK(query_escape("café") == "caf%C3%A9");
    // Path escaping keeps '/' and writes space as %20.
    CHECK(path_escape("/a/b c") == "/a/b%20c");
    CHECK(path_escape("x&y") == "x%26y");

    // A constructed query survives a round-trip through the parser.
    const std::string q = "tag=" + query_escape("socks & shoes");
    const auto parsed = QueryParams::parse(q);
    REQUIRE(parsed.get("tag").has_value());
    CHECK(*parsed.get("tag") == "socks & shoes");
}

// --- real_ip ----------------------------------------------------------------

TEST_CASE("real_ip: trusted entries accept CIDR prefixes", "[tools]") {
    Router router;
    std::string seen;
    router.use(middleware::real_ip({"10.0.0.0/8", "192.168.1.1"}));
    router.route(Method::Get, "/ip", [&](Request &req, Response &res) -> Task {
        seen = std::string(req.peer_address());
        res.status(status::ok);
        co_await res.send("ok");
    });

    {
        // "10.5.5.5" is inside 10.0.0.0/8, so the hop before it is chosen.
        dispatch(router, make_request("/ip", Method::Get, {{"x-forwarded-for", "203.0.113.7, 10.5.5.5"}}, "10.5.5.5"));
        CHECK(seen == "203.0.113.7");
    }
    {
        // "11.5.5.5" is outside the CIDR: it is the first untrusted hop.
        dispatch(router, make_request("/ip", Method::Get, {{"x-forwarded-for", "203.0.113.7, 11.5.5.5"}}, "10.5.5.5"));
        CHECK(seen == "11.5.5.5");
    }
    {
        // An exact trusted address still works.
        dispatch(router,
                 make_request("/ip", Method::Get, {{"x-forwarded-for", "203.0.113.7, 192.168.1.1"}}, "10.5.5.5"));
        CHECK(seen == "203.0.113.7");
    }
}

// --- access_log -------------------------------------------------------------

TEST_CASE("access_log: the request id is included when request_id ran", "[tools]") {
    SinkGuard guard;
    auto capture = std::make_shared<LogCapture>();
    set_log_sink(capture);

    Router router;
    // request_id inside access_log, so the id is set before the after-phase.
    router.use(middleware::access_log());
    router.use(middleware::request_id());
    router.route(Method::Get, "/ok", [](Request &, Response &res) -> Task {
        res.status(status::ok);
        co_await res.send("ok");
    });

    dispatch(router, make_request("/ok"));

    const auto records = capture->records();
    REQUIRE(records.size() >= 1);
    const auto &record = records.front();
    CHECK(record.message == "request");
    CHECK(record.attr("request_id").size() == 32); // 16 random bytes, hex
    CHECK(record.attr("path") == "/ok");
}
