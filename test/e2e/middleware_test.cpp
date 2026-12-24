#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>

// End-to-end tests for the coroutine-native built-in middleware.
// Uses a raw POSIX client (like next/test/h1_test.cpp) so the checks exercise
// the real wire behavior: headers, status codes and bodies.

// Include the HTTP/1 server slice directly rather than the umbrella: the
// umbrella also pulls in the in-progress HTTP/2 tree, which is unrelated here.
#include <simple_http/engine/h1/session.h>
#include <simple_http/middleware/middleware.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace coro = simple_http;
namespace middleware = simple_http::middleware;

namespace {

// Minimal HTTP/1 server harness. Kept local so the test does not depend on the
// umbrella header while the HTTP/2 session tree is being built beside it; the
// accept/dispatch shape mirrors net/server.h.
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
            std::string peer_text = coro::h1::detail::peer_string(peer);
            coro::capy::run_async(context.get_executor())(
                coro::h1::session(std::move(peer), router, coro::H1Limits{}, std::move(peer_text)));
        }
    }

    coro::Router m_router;
    coro::corosio::io_context m_context{1};
    std::optional<coro::corosio::tcp_acceptor> m_acceptor;
    std::thread m_thread;
    bool m_started = false;
};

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

std::optional<std::size_t> content_length(std::string_view headers) {
    const std::size_t pos = headers.find("\r\ncontent-length:");
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    const std::size_t begin = pos + std::string_view("\r\ncontent-length:").size();
    const std::size_t end = headers.find("\r\n", begin);
    return static_cast<std::size_t>(std::stoul(std::string(headers.substr(begin, end - begin))));
}

bool chunked(std::string_view headers) { return headers.find("transfer-encoding: chunked") != std::string_view::npos; }

// Reads one response. `expect_body == false` covers HEAD and bodyless statuses.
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

// Field lookup on the raw response head (names are compared case-insensitively).
std::optional<std::string> header_value(std::string_view headers, std::string_view name) {
    std::size_t pos = 0;
    while (pos < headers.size()) {
        std::size_t end = headers.find("\r\n", pos);
        if (end == std::string_view::npos) {
            end = headers.size();
        }
        const std::string_view line = headers.substr(pos, end - pos);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos && coro::iequals_ci(line.substr(0, colon), name)) {
            std::string_view value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') {
                value.remove_prefix(1);
            }
            return std::string{value};
        }
        pos = end + 2;
    }
    return std::nullopt;
}

std::string lower(std::string text) {
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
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

bool start(TestServer &server, const char *name) {
    if (auto ec = server.start()) {
        std::fprintf(stderr, "%s: server start failed: %s\n", name, ec.message().c_str());
        ++failures;
        return false;
    }
    return true;
}

} // namespace

int main() {
    // --- secure_headers ------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::secure_headers());
        server.router().get("/hello", [](coro::Request &, coro::Response &response) -> coro::Task {
            response.content_type("text/plain");
            co_await response.send("hello");
        });
        if (start(server, "secure_headers")) {
            Response response;
            const bool ok = exchange(server.port(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n",
                                     true, response) &&
                            response.status == 200;
            check(ok, "secure_headers: request succeeds");
            check(header_value(response.headers, "x-frame-options") == std::optional<std::string>{"DENY"},
                  "secure_headers: X-Frame-Options DENY");
            check(header_value(response.headers, "x-content-type-options") == std::optional<std::string>{"nosniff"},
                  "secure_headers: nosniff");
            check(header_value(response.headers, "referrer-policy") ==
                      std::optional<std::string>{"strict-origin-when-cross-origin"},
                  "secure_headers: Referrer-Policy");
            check(!header_value(response.headers, "content-security-policy").has_value(),
                  "secure_headers: CSP off by default");
            server.stop();
        }
    }

    // --- CORS -----------------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::cors(middleware::CorsConfig{
            .allow_origins = {"https://app.example"},
            .allow_credentials = true,
            .allow_methods = {"GET", "POST"},
            .allow_headers = {"x-token"},
            .expose_headers = {"x-result"},
            .max_age = std::chrono::seconds{600},
        }));
        server.router().get(
            "/thing", [](coro::Request &, coro::Response &response) -> coro::Task { co_await response.send("thing"); });
        server.router().add(
            coro::Method::Options, "/thing",
            [](coro::Request &, coro::Response &response) -> coro::Task { co_await response.send("handler-ran"); });
        if (start(server, "cors")) {
            Response response;
            const bool preflight_ok = exchange(server.port(),
                                               "OPTIONS /thing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                               "Origin: https://app.example\r\n"
                                               "Access-Control-Request-Method: POST\r\n"
                                               "Access-Control-Request-Headers: x-token\r\n\r\n",
                                               false, response) &&
                                      response.status == 204;
            check(preflight_ok, "cors: preflight answered 204");
            check(header_value(response.headers, "access-control-allow-origin") ==
                      std::optional<std::string>{"https://app.example"},
                  "cors: preflight mirrors allowed origin");
            check(header_value(response.headers, "access-control-allow-credentials") ==
                      std::optional<std::string>{"true"},
                  "cors: preflight allow-credentials");
            // rs/cors echoes the requested method, not the configured list.
            check(header_value(response.headers, "access-control-allow-methods") == std::optional<std::string>{"POST"},
                  "cors: preflight allow-methods");
            check(header_value(response.headers, "access-control-allow-headers") ==
                      std::optional<std::string>{"x-token"},
                  "cors: preflight allow-headers");
            check(header_value(response.headers, "access-control-max-age") == std::optional<std::string>{"600"},
                  "cors: preflight max-age");
            const auto vary = header_value(response.headers, "vary");
            check(vary.has_value() && lower(*vary).find("origin") != std::string::npos,
                  "cors: preflight Vary includes Origin");

            const bool simple_ok = exchange(server.port(),
                                            "GET /thing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                            "Origin: https://app.example\r\n\r\n",
                                            true, response) &&
                                   response.status == 200 && response.body == "thing";
            check(simple_ok, "cors: simple request reaches the route");
            check(header_value(response.headers, "access-control-allow-origin") ==
                      std::optional<std::string>{"https://app.example"},
                  "cors: simple request mirrors allowed origin");
            check(header_value(response.headers, "access-control-expose-headers") ==
                      std::optional<std::string>{"X-Result"},
                  "cors: simple request exposes headers");
            const auto simple_vary = header_value(response.headers, "vary");
            check(simple_vary.has_value() && lower(*simple_vary).find("origin") != std::string::npos,
                  "cors: simple request Vary includes Origin");

            const bool denied_ok = exchange(server.port(),
                                            "GET /thing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                            "Origin: https://evil.example\r\n\r\n",
                                            true, response) &&
                                   response.status == 200;
            check(denied_ok && !header_value(response.headers, "access-control-allow-origin").has_value(),
                  "cors: disallowed origin gets no CORS header");
            server.stop();
        }
    }

    // Credentials with an empty allowlist must fail closed.
    {
        TestServer server;
        server.router().use(middleware::cors(middleware::CorsConfig{.allow_credentials = true}));
        server.router().get(
            "/thing", [](coro::Request &, coro::Response &response) -> coro::Task { co_await response.send("thing"); });
        if (start(server, "cors-fail-closed")) {
            Response response;
            const bool ok = exchange(server.port(),
                                     "GET /thing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                     "Origin: https://any.example\r\n\r\n",
                                     true, response) &&
                            response.status == 200;
            check(ok && !header_value(response.headers, "access-control-allow-origin").has_value(),
                  "cors: empty allowlist + credentials fails closed");
            server.stop();
        }
    }

    // --- basic_auth -----------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::basic_auth("svc", "s3cret"));
        server.router().get("/private", [](coro::Request &, coro::Response &response) -> coro::Task {
            co_await response.send("secret");
        });
        if (start(server, "basic_auth")) {
            Response response;
            const bool missing_ok =
                exchange(server.port(), "GET /private HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 401;
            check(missing_ok, "basic_auth: missing credentials 401");
            check(header_value(response.headers, "www-authenticate") ==
                      std::optional<std::string>{"Basic realm=\"restricted\""},
                  "basic_auth: WWW-Authenticate challenge");

            const std::string credentials = coro::base64_encode("svc:s3cret");
            const std::string request = "GET /private HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                        "Authorization: Basic " +
                                        credentials + "\r\n\r\n";
            const bool good_ok =
                exchange(server.port(), request, true, response) && response.status == 200 && response.body == "secret";
            check(good_ok, "basic_auth: valid credentials 200");

            const std::string bad_request = "GET /private HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                            "Authorization: Basic " +
                                            coro::base64_encode("svc:wrong") + "\r\n\r\n";
            const bool bad_ok = exchange(server.port(), bad_request, true, response) && response.status == 401;
            check(bad_ok, "basic_auth: wrong credentials 401");
            server.stop();
        }
    }

    // --- strip_prefix ---------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::strip_prefix("/api"));
        server.router().get("/users", [](coro::Request &request, coro::Response &response) -> coro::Task {
            std::string body{request.path()};
            body += '|';
            body += request.query();
            co_await response.send(std::move(body));
        });
        server.router().get("/api", [](coro::Request &request, coro::Response &response) -> coro::Task {
            co_await response.send(std::string(request.path()));
        });
        server.router().get("/health", [](coro::Request &request, coro::Response &response) -> coro::Task {
            co_await response.send(std::string(request.path()));
        });
        if (start(server, "strip_prefix")) {
            Response response;
            const bool stripped_ok =
                exchange(server.port(), "GET /api/users?page=2 HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n",
                         true, response) &&
                response.status == 200 && response.body == "/users|page=2";
            check(stripped_ok, "strip_prefix: path stripped, query preserved");

            const bool bare_ok = exchange(server.port(), "GET /api HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n",
                                          true, response) &&
                                 response.status == 404;
            check(bare_ok, "strip_prefix: bare prefix maps to / (no route -> 404)");

            const bool outside_ok =
                exchange(server.port(), "GET /health HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 200 && response.body == "/health";
            check(outside_ok, "strip_prefix: outside prefix passes through");
            server.stop();
        }
    }

    // --- clean_path -----------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::clean_path());
        server.router().add(coro::Method::Get, "/{*rest}",
                            [](coro::Request &request, coro::Response &response) -> coro::Task {
                                std::string body{request.path()};
                                body += '|';
                                body += request.query();
                                co_await response.send(std::move(body));
                            });
        if (start(server, "clean_path")) {
            Response response;
            const bool normalized_ok =
                exchange(server.port(), "GET /a//./b?q=1 HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 200 && response.body == "/a/b|q=1";
            check(normalized_ok, "clean_path: double slash and dot segment collapse");

            const bool traversal_ok =
                exchange(server.port(), "GET /a/../etc/passwd HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n",
                         true, response) &&
                response.status == 400;
            check(traversal_ok, "clean_path: traversal refused with 400");

            const bool canonical_ok =
                exchange(server.port(), "GET /a/b HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 200 && response.body == "/a/b|";
            check(canonical_ok, "clean_path: canonical path untouched");
            server.stop();
        }
    }

    // --- real_ip --------------------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::real_ip({"127.0.0.1"}));
        server.router().get("/ip", [](coro::Request &request, coro::Response &response) -> coro::Task {
            co_await response.send(std::string(request.peer_address()));
        });
        if (start(server, "real_ip")) {
            Response response;
            const bool forwarded_ok = exchange(server.port(),
                                               "GET /ip HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                               "X-Forwarded-For: 203.0.113.7, 127.0.0.1\r\n\r\n",
                                               true, response) &&
                                      response.status == 200 && response.body == "203.0.113.7";
            check(forwarded_ok, "real_ip: rightmost untrusted hop wins");

            const bool x_real_ok = exchange(server.port(),
                                            "GET /ip HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                            "X-Real-IP: 203.0.113.9\r\n\r\n",
                                            true, response) &&
                                   response.status == 200 && response.body == "203.0.113.9";
            check(x_real_ok, "real_ip: X-Real-IP wins");

            const bool untrusted_ok =
                exchange(server.port(), "GET /ip HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 200 && response.body.starts_with("127.0.0.1");
            check(untrusted_ok, "real_ip: trusted peer without headers keeps the peer");
            server.stop();
        }
    }

    // --- redirect_slashes -----------------------------------------------------
    {
        TestServer server;
        server.router().use(middleware::redirect_slashes());
        server.router().get(
            "/pets/", [](coro::Request &, coro::Response &response) -> coro::Task { co_await response.send("pets"); });
        if (start(server, "redirect_slashes")) {
            Response response;
            const bool redirect_ok =
                exchange(server.port(), "GET /pets/?q=1 HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true,
                         response) &&
                response.status == 301;
            check(redirect_ok, "redirect_slashes: trailing slash 301s");
            check(header_value(response.headers, "location") == std::optional<std::string>{"/pets?q=1"},
                  "redirect_slashes: canonical Location with query");
            check(response.body.empty(), "redirect_slashes: empty body");
            server.stop();
        }
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d coro middleware test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("coro middleware tests PASSED\n");
    return 0;
}
