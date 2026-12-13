// End-to-end test for the coroutine-native HTTP/1.1 server slice.

#include <simple_http.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#include <chrono>

namespace coro = simple_http;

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

int failures = 0;

void check(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++failures;
    } else {
        std::printf("PASS: %s\n", name);
    }
}

} // namespace

int main() {
    coro::Server server;
    server.router()
        .get("/hello",
             [](coro::Request &, coro::Response &response) -> coro::Task {
                 response.content_type("text/plain");
                 co_await response.send("hello");
             })
        .get("/users/{id}",
             [](coro::Request &request, coro::Response &response) -> coro::Task {
                 co_await response.send("user:" + std::string(request.path_param("id")));
             })
        .post("/echo",
              [](coro::Request &request, coro::Response &response) -> coro::Task {
                  auto [ec, body] = co_await request.body().read_all(4096);
                  if (ec) {
                      response.status(400);
                      co_await response.send("bad body");
                      co_return;
                  }
                  co_await response.send(std::move(body));
              })
        .get("/stream",
             [](coro::Request &, coro::Response &response) -> coro::Task {
                 co_await response.begin();
                 co_await response.write("a");
                 co_await response.finish("b");
             })
        .get("/nobody",
             [](coro::Request &, coro::Response &response) -> coro::Task {
                 response.status(204);
                 co_await response.send({});
             })
        .get("/cancel", [](coro::Request &request, coro::Response &) -> coro::Task {
            request.cancel();
            co_return;
        });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    const std::uint16_t port = server.port();

    Response response;
    check(exchange(port, "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
              response.status == 200 && response.body == "hello",
          "GET one-shot");

    check(exchange(port, "POST /echo HTTP/1.1\r\nHost: test\r\nConnection: close\r\nContent-Length: 5\r\n\r\nabcde",
                   true, response) &&
              response.status == 200 && response.body == "abcde",
          "POST content-length body");

    check(exchange(port,
                   "POST /echo HTTP/1.1\r\nHost: test\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n"
                   "5\r\nabcde\r\n0\r\n\r\n",
                   true, response) &&
              response.status == 200 && response.body == "abcde",
          "POST chunked body");

    check(exchange(port, "GET /users/42 HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
              response.status == 200 && response.body == "user:42",
          "path parameter");

    {
        const bool stream_ok =
            exchange(port, "GET /stream HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
            response.status == 200 && response.body == "ab";
        if (!stream_ok) {
            std::fprintf(stderr, "stream debug: status=%d body=[%s] headers=[%s]\n", response.status,
                         response.body.c_str(), response.headers.c_str());
        }
        check(stream_ok, "streaming chunked response");
    }

    check(exchange(port, "HEAD /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", false, response) &&
              response.status == 200 && response.body.empty() && content_length(response.headers) == 5,
          "HEAD reports length without body");

    check(exchange(port, "GET /missing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", true, response) &&
              response.status == 404,
          "404");

    check(exchange(port, "POST /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", true,
                   response) &&
              response.status == 405 && lower(response.headers).find("allow: get, head") != std::string::npos,
          "405 with Allow");

    check(exchange(port, "GET /nobody HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n", false, response) &&
              response.status == 204 && response.body.empty(),
          "204 has no body");

    // Keep-alive: three requests on one connection.
    {
        const int fd = connect_to(port);
        bool ok = fd >= 0;
        if (ok) {
            ok = send_all(fd, "GET /hello HTTP/1.1\r\nHost: test\r\n\r\n") && read_response(fd, true, response) &&
                 response.body == "hello";
            ok = ok && send_all(fd, "GET /users/7 HTTP/1.1\r\nHost: test\r\n\r\n") &&
                 read_response(fd, true, response) && response.body == "user:7";
            ok = ok && send_all(fd, "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n") &&
                 read_response(fd, true, response) && response.body == "hello";
            ::close(fd);
        }
        check(ok, "keep-alive pipelines three requests");
    }

    // Handler cancellation closes the connection and suppresses the fallback
    // 500, so the peer reads EOF instead of a response.
    {
        const int fd = connect_to(port);
        bool ok = fd >= 0 && send_all(fd, "GET /cancel HTTP/1.1\r\nHost: test\r\n\r\n");
        char byte = 0;
        const ssize_t n = ok ? ::recv(fd, &byte, 1, 0) : -1;
        if (fd >= 0) {
            ::close(fd);
        }
        check(ok && n == 0, "handler cancel closes the connection");
    }

    server.stop();

    // A fresh connection that sends no request is bounded by
    // ReadHeaderTimeout (Go); IdleTimeout only applies between requests. It
    // must not count as an active request.
    {
        coro::ServerConfig idle_config;
        idle_config.h1_limits.read_header_timeout = std::chrono::milliseconds(100);
        coro::Server idle_server(std::move(idle_config));
        if (auto ec = idle_server.start()) {
            std::fprintf(stderr, "idle server start failed: %s\n", ec.message().c_str());
            ++failures;
        } else {
            const int fd = connect_to(idle_server.port());
            const auto started = std::chrono::steady_clock::now();
            char byte = 0;
            const ssize_t n = fd >= 0 ? ::recv(fd, &byte, 1, 0) : -1;
            const auto elapsed = std::chrono::steady_clock::now() - started;
            if (fd >= 0) {
                ::close(fd);
            }
            idle_server.stop();
            const bool timely = elapsed < std::chrono::seconds(1);
            check(n == 0 && timely && idle_server.active_requests() == 0, "idle connection closed by timeout");
        }
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d coro h1 test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("coro h1 tests PASSED\n");
    return 0;
}
