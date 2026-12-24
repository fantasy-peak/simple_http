// Static file serving test: prefix mount, index, traversal rejection, HEAD.

#include <simple_http/server/server.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace http = simple_http;

namespace {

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

std::string exchange(std::uint16_t port, std::string_view request) {
    const int fd = connect_to(port);
    if (fd < 0) {
        return {};
    }
    std::string out;
    if (send_all(fd, request)) {
        char buffer[4096];
        for (;;) {
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                break;
            }
            out.append(buffer, static_cast<std::size_t>(n));
        }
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

std::string header_value(const std::string &response, std::string_view name) {
    std::string lowered = response;
    for (char &c : lowered) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    const std::size_t pos = lowered.find(name);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t begin = pos + name.size();
    const std::size_t end = lowered.find("\r\n", begin);
    return response.substr(begin, end - begin);
}

} // namespace

int main() {
    const auto root = std::filesystem::temp_directory_path() / "simple_http_coro_static";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    std::ofstream(root / "hello.txt") << "static hello";
    std::ofstream(root / "index.html") << "index page";
    std::ofstream(root.parent_path() / "simple_http_secret.txt") << "secret";

    http::ServerConfig config;
    http::Server server(std::move(config));
    server.router().static_files("/assets", root);

    if (auto start_ec = server.start()) {
        std::fprintf(stderr, "server start failed: %s\n", start_ec.message().c_str());
        return 1;
    }
    const std::uint16_t port = server.port();

    const std::string file =
        exchange(port, "GET /assets/hello.txt HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    check(file.find("HTTP/1.1 200") == 0 && file.find("static hello") != std::string::npos, "serves file");
    check(header_value(file, "content-type:").find("text/plain") != std::string::npos, "content type");

    const std::string index = exchange(port, "GET /assets/ HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    check(index.find("HTTP/1.1 200") == 0 && index.find("index page") != std::string::npos, "serves index.html");

    const std::string missing =
        exchange(port, "GET /assets/nope.txt HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    check(missing.find("HTTP/1.1 404") == 0, "missing file 404");

    const std::string traversal =
        exchange(port, "GET /assets/../simple_http_secret.txt HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    // Router rejects malformed/traversal targets before static lookup.
    check(traversal.find("HTTP/1.1 400") == 0 && traversal.find("secret") == std::string::npos, "traversal rejected");

    const std::string head =
        exchange(port, "HEAD /assets/hello.txt HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    check(head.find("HTTP/1.1 200") == 0 && head.find("content-length: 12") != std::string::npos &&
              head.find("static hello") == std::string::npos,
          "HEAD length without body");

    server.stop();
    std::filesystem::remove_all(root, ec);
    std::filesystem::remove(root.parent_path() / "simple_http_secret.txt", ec);

    if (failures != 0) {
        std::fprintf(stderr, "%d static test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("static tests PASSED\n");
    return 0;
}
