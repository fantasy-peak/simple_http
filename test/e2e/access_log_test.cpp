// Access log + request id test.

#include <simple_http.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace http = simple_http;

namespace {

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

class CaptureSink final : public http::LogSink {
  public:
    bool enabled(http::LogLevel) const noexcept override { return true; }

    void log(const http::LogRecord &record) override {
        std::lock_guard<std::mutex> lock(m_mutex);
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
            }
            captured.attrs.emplace_back(std::string(attr.key), std::move(value));
        }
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

int connect_to(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{2, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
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

std::string exchange(std::uint16_t port) {
    const int fd = connect_to(port);
    if (fd < 0) {
        return {};
    }
    constexpr std::string_view request = "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    (void)::send(fd, request.data(), request.size(), 0);
    std::string out;
    char buffer[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            break;
        }
        out.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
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
    auto sink = std::make_shared<CaptureSink>();
    http::set_log_sink(sink);

    http::Server server;
    auto &router = server.router();
    router.use(http::middleware::request_id());
    router.use(http::middleware::access_log());
    router.get("/hello",
               [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); });
    if (auto ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }

    const std::string response = exchange(server.port());
    check(response.find("HTTP/1.1 200") == 0 && response.find("hello") != std::string::npos, "request served");
    check(response.find("x-request-id:") != std::string::npos, "request id header echoed");

    std::vector<Captured> records;
    for (int i = 0; i < 100 && records.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        records = sink->records();
    }
    server.stop();
    http::set_log_sink(nullptr);

    check(!records.empty(), "access record emitted");
    if (!records.empty()) {
        const auto &record = records.front();
        check(record.category == "access" && record.message == "request", "access record shape");
        check(record.attr("method") == "GET" && record.attr("path") == "/hello", "method/path attrs");
        check(record.attr("status") == "200", "status attr");
        check(!record.attr("request_id").empty(), "request id attr");
        check(!record.attr("duration_ms").empty(), "duration attr");
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d access log test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("access log tests PASSED\n");
    return 0;
}
