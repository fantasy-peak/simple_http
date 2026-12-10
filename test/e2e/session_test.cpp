#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

// End-to-end test for the coroutine-native session, CSRF and rate-limit
// middleware. Uses a raw POSIX client (like next/test/h1_test.cpp) so the
// checks exercise real wire behavior: Set-Cookie, Cookie, 403, 429 and
// Retry-After.

// Include the middleware headers and the HTTP/1 server slice directly rather
// than the umbrella: the umbrella also pulls in the in-progress HTTP/2 tree,
// which is unrelated here (same rationale as next/test/middleware_test.cpp).
#include <simple_http/detail/h1_session.h>
#include <simple_http/middleware/csrf.h>
#include <simple_http/middleware/rate_limit.h>
#include <simple_http/middleware/session.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace coro = simple_http;
namespace middleware = simple_http::middleware;

namespace {

int connect_to(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{2, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), 0);
        if (n <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

struct Response {
    int status = 0;
    std::string headers;
    std::string body;
};

bool read_more(int fd, std::string &buffer) {
    char chunk[4096];
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
        return false;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
    return true;
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::optional<std::size_t> content_length(std::string_view headers) {
    const std::string lowered = lower(headers);
    const std::size_t pos = lowered.find("content-length:");
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t begin = pos + std::string_view("content-length:").size();
    const std::size_t end = lowered.find("\r\n", begin);
    return static_cast<std::size_t>(std::stoul(lowered.substr(begin, end - begin)));
}

bool chunked(std::string_view headers) {
    return lower(headers).find("transfer-encoding: chunked") != std::string::npos;
}

bool read_response(int fd, bool expect_body, Response &response) {
    response = Response{};
    std::string buffer;
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        header_end = buffer.find("\r\n\r\n");
        if (header_end != std::string::npos) {
            break;
        }
        if (!read_more(fd, buffer)) {
            return false;
        }
    }

    response.headers = buffer.substr(0, header_end + 2);
    const std::size_t space = response.headers.find(' ');
    if (space == std::string::npos) {
        return false;
    }
    response.status = std::stoi(response.headers.substr(space + 1, 3));

    std::string rest = buffer.substr(header_end + 4);
    if (!expect_body) {
        response.body = std::move(rest);
        return true;
    }

    if (chunked(response.headers)) {
        for (;;) {
            const std::size_t line_end = rest.find("\r\n");
            if (line_end == std::string::npos) {
                if (!read_more(fd, rest)) {
                    return false;
                }
                continue;
            }
            const std::size_t size = std::stoul(rest.substr(0, line_end), nullptr, 16);
            if (size == 0) {
                return true;
            }
            while (rest.size() < line_end + 2 + size + 2) {
                if (!read_more(fd, rest)) {
                    return false;
                }
            }
            response.body.append(rest.substr(line_end + 2, size));
            rest.erase(0, line_end + 2 + size + 2);
        }
    }

    const auto length = content_length(response.headers);
    if (!length.has_value()) {
        response.body = std::move(rest);
        char chunk[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return true;
            }
            response.body.append(chunk, static_cast<std::size_t>(n));
        }
    }

    while (rest.size() < *length) {
        if (!read_more(fd, rest)) {
            return false;
        }
    }
    response.body = rest.substr(0, *length);
    return true;
}

bool exchange(std::uint16_t port, std::string_view request, bool expect_body, Response &response) {
    const int fd = connect_to(port);
    if (fd < 0) {
        return false;
    }
    const bool ok = send_all(fd, request) && read_response(fd, expect_body, response);
    ::close(fd);
    return ok;
}

std::optional<std::string> header_value(std::string_view headers, std::string_view name) {
    const std::string lowered = lower(headers);
    const std::string key = lower(name) + ":";
    const std::size_t pos = lowered.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t begin = pos + key.size();
    const std::size_t end = lowered.find("\r\n", begin);
    std::string_view value = std::string_view{headers}.substr(begin, end - begin);
    while (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
    }
    return std::string{value};
}

// The value part of a Set-Cookie field ("sid=abc; Path=/" -> "abc").
std::string cookie_value(std::string_view set_cookie) {
    const std::size_t eq = set_cookie.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const std::size_t semi = set_cookie.find(';', eq + 1);
    return std::string{
        set_cookie.substr(eq + 1, semi == std::string_view::npos ? std::string_view::npos : semi - eq - 1)};
}

int failures = 0;

void check(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++failures;
    } else {
        std::printf("PASS: %s\n", name);
    }
}

// Minimal HTTP/1 server harness, mirroring next/test/middleware_test.cpp.
class TestServer {
  public:
    TestServer() = default;
    TestServer(const TestServer &) = delete;
    TestServer &operator=(const TestServer &) = delete;
    ~TestServer() { stop(); }

    [[nodiscard]] coro::Router &router() noexcept { return m_router; }

    [[nodiscard]] coro::Error start() {
        if (m_started) {
            return make_error_code(std::errc::invalid_argument);
        }
        try {
            if (m_context.stopped()) {
                m_context.restart();
            }
            m_acceptor.reset();
            m_acceptor.emplace(m_context, coro::corosio::endpoint{});
            coro::capy::run_async(m_context.get_executor())(accept_loop(m_context, *m_acceptor, m_router));
            m_thread = std::thread([this] { m_context.run(); });
            m_started = true;
        } catch (const std::system_error &error) {
            return error.code();
        }
        return coro::Error{};
    }

    void stop() noexcept {
        if (!m_started) {
            return;
        }
        m_started = false;
        m_context.stop();
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_acceptor.has_value()) {
            m_acceptor->close();
        }
    }

    [[nodiscard]] std::uint16_t port() const noexcept {
        return m_acceptor.has_value() ? m_acceptor->local_endpoint().port() : 0;
    }

  private:
    static coro::capy::task<> accept_loop(coro::corosio::io_context &context, coro::corosio::tcp_acceptor &acceptor,
                                          coro::Router &router) {
        for (;;) {
            auto [ec, peer] = co_await acceptor.accept();
            if (ec) {
                co_return;
            }
            (void)peer.set_option(coro::corosio::socket_option::no_delay{true});
            const std::string peer_text = coro::h1::detail::peer_string(peer);
            coro::capy::run_async(context.get_executor())(
                coro::h1::session(std::move(peer), router, coro::H1Limits{}, peer_text));
        }
    }

    coro::Router m_router;
    coro::corosio::io_context m_context{1};
    std::optional<coro::corosio::tcp_acceptor> m_acceptor;
    std::thread m_thread;
    bool m_started = false;
};

void test_session() {
    TestServer server;
    auto store = std::make_shared<coro::MemorySessionStore>();
    server.router().use(middleware::session(store, coro::SessionConfig{.cookie_name = "sid", .secure = false}));
    server.router()
        .get("/set",
             [](coro::Request &req, coro::Response &res) -> coro::Task {
                 coro::Session *s = coro::session(req);
                 if (s == nullptr) {
                     res.status(500);
                     co_await res.send("no session");
                     co_return;
                 }
                 s->set("uid", "42");
                 co_await res.send("stored");
             })
        .get("/get", [](coro::Request &req, coro::Response &res) -> coro::Task {
            const coro::Session *s = coro::session(req);
            const auto uid = s != nullptr ? s->get("uid") : std::nullopt;
            co_await res.send(uid ? std::string{*uid} : std::string{"none"});
        });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "session server start failed: %s\n", ec.message().c_str());
        ++failures;
        return;
    }
    const std::uint16_t port = server.port();

    Response response;
    const bool first_ok =
        exchange(port, "GET /set HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
        response.status == 200 && response.body == "stored";
    check(first_ok, "session: first request stores data");
    const auto set_cookie = header_value(response.headers, "set-cookie");
    check(set_cookie.has_value(), "session: Set-Cookie emitted");
    const std::string id = set_cookie ? cookie_value(*set_cookie) : std::string{};
    check(!id.empty(), "session: cookie carries a non-empty id");
    check(set_cookie && lower(*set_cookie).find("path=/") != std::string::npos &&
              lower(*set_cookie).find("httponly") != std::string::npos,
          "session: cookie attributes");
    // The middleware commits before the response head goes out, so the entry
    // is already visible when the client can see the response.
    check(store->size() == 1, "session: store holds one entry");

    const std::string request =
        "GET /get HTTP/1.1\r\nHost: test\r\nConnection: close\r\nCookie: sid=" + id + "\r\n\r\n";
    const bool second_ok = exchange(port, request, true, response) && response.status == 200 && response.body == "42";
    check(second_ok, "session: data remembered across requests");
    check(header_value(response.headers, "set-cookie").has_value(), "session: rolling refresh emits Set-Cookie");

    // An unknown id starts a fresh session instead of adopting the stale id.
    const bool unknown_ok =
        exchange(port, "GET /get HTTP/1.1\r\nHost: test\r\nConnection: close\r\nCookie: sid=does-not-exist\r\n\r\n",
                 true, response) &&
        response.status == 200 && response.body == "none";
    check(unknown_ok, "session: unknown id starts fresh");
    check(header_value(response.headers, "set-cookie").has_value(), "session: unknown id gets a new cookie");

    server.stop();
}

void test_csrf() {
    TestServer server;
    server.router().use(middleware::csrf(coro::CsrfConfig{.cookie_name = "csrf", .secure = false}));
    server.router()
        .get("/token",
             [](coro::Request &req, coro::Response &res) -> coro::Task {
                 co_await res.send(std::string{coro::csrf_token(req)});
             })
        .post("/submit", [](coro::Request &, coro::Response &res) -> coro::Task { co_await res.send("submitted"); });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "csrf server start failed: %s\n", ec.message().c_str());
        ++failures;
        return;
    }
    const std::uint16_t port = server.port();

    Response response;
    const bool token_ok =
        exchange(port, "GET /token HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
        response.status == 200;
    check(token_ok, "csrf: safe request succeeds");
    const auto set_cookie = header_value(response.headers, "set-cookie");
    const std::string token = set_cookie ? cookie_value(*set_cookie) : std::string{};
    check(!token.empty(), "csrf: safe request sets a token cookie");
    check(response.body == token, "csrf: handler sees the same token");

    check(exchange(port, "POST /submit HTTP/1.1\r\nHost: test\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", true,
                   response) &&
              response.status == 403,
          "csrf: missing header is 403");

    const std::string cookie_header = "Cookie: csrf=" + token + "\r\n";
    check(exchange(port,
                   "POST /submit HTTP/1.1\r\nHost: test\r\nConnection: close\r\n" + cookie_header +
                       "x-csrf-token: wrong\r\nContent-Length: 0\r\n\r\n",
                   true, response) &&
              response.status == 403,
          "csrf: invalid header is 403");

    check(exchange(port,
                   "POST /submit HTTP/1.1\r\nHost: test\r\nConnection: close\r\n" + cookie_header +
                       "x-csrf-token: " + token + "\r\nContent-Length: 0\r\n\r\n",
                   true, response) &&
              response.status == 200 && response.body == "submitted",
          "csrf: matching cookie and header pass");

    server.stop();
}

void test_rate_limit() {
    TestServer server;
    server.router().use(middleware::rate_limit(middleware::make_token_bucket(/*rate=*/0.01, /*burst=*/1)));
    server.router().get("/work", [](coro::Request &, coro::Response &res) -> coro::Task { co_await res.send("ok"); });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "rate limit server start failed: %s\n", ec.message().c_str());
        ++failures;
        return;
    }
    const std::uint16_t port = server.port();

    Response response;
    check(exchange(port, "GET /work HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
              response.status == 200 && response.body == "ok",
          "rate limit: first request is admitted");

    check(exchange(port, "GET /work HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
              response.status == 429 && response.body == "too many requests",
          "rate limit: exhausted bucket is 429");
    const auto retry_after = header_value(response.headers, "retry-after");
    check(retry_after.has_value() && !retry_after->empty() && std::stoll(*retry_after) > 0,
          "rate limit: 429 carries Retry-After");

    server.stop();
}

} // namespace

int main() {
    test_session();
    test_csrf();
    test_rate_limit();

    if (failures != 0) {
        std::fprintf(stderr, "%d coro session test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("coro session tests PASSED\n");
    return 0;
}
