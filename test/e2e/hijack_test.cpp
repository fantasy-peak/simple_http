// http.Hijacker e2e: HTTP/1.1 raw takeover with buffered input replay, rejection
// after response start, and operation_not_supported on HTTP/2.

#include <simple_http/client/client.h>
#include <simple_http/http/hijack.h>
#include <simple_http/middleware/compression.h>
#include <simple_http/middleware/etag.h>
#include <simple_http/server/server.h>

#include <zlib.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

#if !defined(_WIN32)
int connect_loopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    timeval timeout{5, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string read_all_fd(int fd) {
    std::string out;
    char buf[512];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}
#endif

http::Task raw_handler(http::Request &req, http::Response &res, std::atomic<bool> &send_after_failed,
                       std::atomic<bool> &body_after_failed) {
    auto [ec, conn] = co_await http::hijack(req, res);
    if (ec || !conn) {
        co_return;
    }
    res.status(200); // must still be rejected after hijack
    send_after_failed.store(static_cast<bool>(co_await res.send("not-written")));
    auto [body_ec, body] = co_await req.body().read();
    (void)body;
    body_after_failed.store(body_ec == std::errc::operation_not_permitted);

    std::string received;
    std::array<char, 64> buf{};
    while (received.size() < 10) {
        auto [read_ec, n] = co_await conn->read_some(http::capy::mutable_buffer(buf.data(), buf.size()));
        if (read_ec || n == 0) {
            break;
        }
        received.append(buf.data(), n);
    }
    const std::string response = "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(received.size()) +
                                 "\r\nconnection: close\r\n\r\n" + received;
    std::size_t offset = 0;
    while (offset < response.size()) {
        auto [write_ec, n] =
            co_await conn->write_some(http::capy::const_buffer(response.data() + offset, response.size() - offset));
        if (write_ec || n == 0) {
            break;
        }
        offset += n;
    }
}

bool inflate_gzip_prefix(std::string_view data, std::string &out) {
    z_stream zs{};
    if (::inflateInit2(&zs, 15 + 16) != Z_OK) {
        return false;
    }
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
    zs.avail_in = static_cast<uInt>(data.size());
    out.clear();
    std::array<unsigned char, 256> buf{};
    bool ok = false;
    for (;;) {
        zs.next_out = buf.data();
        zs.avail_out = static_cast<uInt>(buf.size());
        const int rc = ::inflate(&zs, Z_NO_FLUSH);
        out.append(reinterpret_cast<const char *>(buf.data()), buf.size() - zs.avail_out);
        if (rc == Z_STREAM_END) {
            ok = true;
            break;
        }
        if (rc == Z_OK || rc == Z_BUF_ERROR) {
            if (zs.avail_in == 0 && zs.avail_out != 0) {
                ok = true;
                break;
            }
            continue;
        }
        break;
    }
    ::inflateEnd(&zs);
    return ok;
}

} // namespace

int main() {
    std::atomic<bool> send_after_failed{false};
    std::atomic<bool> body_after_failed{false};
    std::atomic<bool> started_hijack_ok{false};
    std::atomic<bool> started_stream_ok{false};
    std::atomic<bool> deadline_failed{false};
    std::atomic<bool> shutdown_ok{false};
    std::atomic<bool> close_write_failed{false};

    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.h2c = true;
    http::Server server{config};
    server.route(http::Method::Get, "/raw", [&](http::Request &req, http::Response &res) -> http::Task {
        co_await raw_handler(req, res, send_after_failed, body_after_failed);
    });
    server.route(http::Method::Get, "/started", [&](http::Request &req, http::Response &res) -> http::Task {
        co_await res.send("early");
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        started_hijack_ok.store(true);
        const std::string_view tail = "|RAW-AFTER";
        (void)co_await raw->write_some(http::capy::const_buffer(tail.data(), tail.size()));
    });
    server.route(http::Method::Get, "/started-stream", [&](http::Request &req, http::Response &res) -> http::Task {
        co_await res.begin();
        co_await res.write("chunk");
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        started_stream_ok.store(true);
        const std::string_view tail = "|RAW";
        (void)co_await raw->write_some(http::capy::const_buffer(tail.data(), tail.size()));
    });
    server.route(http::Method::Get, "/deadline", [&](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        (void)raw->set_write_deadline(std::chrono::steady_clock::now());
        const std::string_view one = "x";
        auto [wec, one_n] = co_await raw->write_some(http::capy::const_buffer(one.data(), one.size()));
        (void)one_n;
        deadline_failed.store(wec == std::errc::timed_out);
        (void)raw->set_write_deadline(std::nullopt);
        const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\nconnection: close\r\n\r\ndl";
        (void)co_await raw->write_some(http::capy::const_buffer(reply.data(), reply.size()));
    });
    server.route(http::Method::Get, "/shutdown", [&](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 4\r\nconnection: close\r\n\r\nstop";
        (void)co_await raw->write_some(http::capy::const_buffer(reply.data(), reply.size()));
        const http::Error sec = co_await raw->shutdown(true, false);
        shutdown_ok.store(!sec);
    });
    server.route(http::Method::Get, "/close", [&](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 6\r\nconnection: close\r\n\r\nclosed";
        (void)co_await raw->write_some(http::capy::const_buffer(reply.data(), reply.size()));
        raw->close();
        const std::string_view extra = "x";
        auto [wec, extra_n] = co_await raw->write_some(http::capy::const_buffer(extra.data(), extra.size()));
        (void)extra_n;
        close_write_failed.store(static_cast<bool>(wec));
    });
    server.use(http::middleware::compression(http::CompressionConfig{.min_bytes = 0}, [](const http::Request &req) {
        return req.path() != "/compressed" && req.path() != "/etag-compressed";
    }));
    server.use(http::middleware::etag());
    server.route(http::Method::Get, "/compressed", [](http::Request &req, http::Response &res) -> http::Task {
        res.content_type("text/plain");
        co_await res.begin();
        co_await res.write("hello");
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        const std::string_view tail = "|RAW";
        (void)co_await raw->write_some(http::capy::const_buffer(tail.data(), tail.size()));
    });
    std::atomic<bool> body_hijack_ok{false};
    std::atomic<bool> close_pending_failed{false};
    server.route(http::Method::Post, "/body", [&](http::Request &req, http::Response &res) -> http::Task {
        auto [bec, body] = co_await req.body().read_all();
        if (bec || body != "abc") {
            co_return;
        }
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        std::array<char, 8> buf{};
        auto [rec, n] = co_await raw->read_some(http::capy::mutable_buffer(buf.data(), buf.size()));
        std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(n) + "\r\nconnection: close\r\n\r\n";
        reply.append(buf.data(), n);
        (void)rec;
        (void)co_await raw->write_some(http::capy::const_buffer(reply.data(), reply.size()));
        body_hijack_ok.store(n == 1 && buf[0] == 'Z');
    });
    server.route(http::Method::Get, "/close-pending", [&](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        raw->close();
        std::array<char, 8> buf{};
        auto [rec, n] = co_await raw->read_some(http::capy::mutable_buffer(buf.data(), buf.size()));
        close_pending_failed.store(static_cast<bool>(rec) && n == 0);
    });
    server.route(http::Method::Get, "/etag-compressed", [](http::Request &req, http::Response &res) -> http::Task {
        res.content_type("text/plain");
        co_await res.begin();
        co_await res.write("hello");
        auto [ec, raw] = co_await http::hijack(req, res);
        if (ec || !raw) {
            co_return;
        }
        const std::string_view tail = "|RAW";
        (void)co_await raw->write_some(http::capy::const_buffer(tail.data(), tail.size()));
    });
    server.route(http::Method::Get, "/h2", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, conn] = co_await http::hijack(req, res);
        if (ec == std::errc::operation_not_supported && !conn) {
            res.status(501);
            co_await res.send("unsupported");
            co_return;
        }
        res.status(500);
        co_await res.send("unexpected");
    });
    if (auto ec = server.start()) {
        std::fprintf(stderr, "hijack server start: %s\n", ec.message().c_str());
        return 1;
    }

    bool ok = true;
#if !defined(_WIN32)
    const auto raw_request = [&](const std::string &path, std::string_view tail = {}) -> std::string {
        const int fd = connect_loopback(server.port());
        if (fd < 0) {
            std::fprintf(stderr, "raw connect failed for %s\n", path.c_str());
            return {};
        }
        const std::string request =
            "GET " + path + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" + std::string{tail};
        const ssize_t sent = ::send(fd, request.data(), request.size(), 0);
        std::string response = sent == static_cast<ssize_t>(request.size()) ? read_all_fd(fd) : std::string{};
        ::close(fd);
        return response;
    };
    {
        const std::string response = raw_request("/raw", "TAIL-BYTES");
        const std::string expected = "HTTP/1.1 200 OK\r\ncontent-length: 10\r\nconnection: close\r\n\r\nTAIL-BYTES";
        if (response != expected) {
            std::fprintf(stderr, "raw hijack response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const std::string response = raw_request("/started");
        if (response.find("early") == std::string::npos || response.find("early|RAW-AFTER") == std::string::npos) {
            std::fprintf(stderr, "started response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const std::string response = raw_request("/started-stream");
        if (response.find("transfer-encoding: chunked") == std::string::npos ||
            response.find("5\r\nchunk\r\n|RAW") == std::string::npos) {
            std::fprintf(stderr, "started-stream response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const std::string response = raw_request("/deadline");
        if (response.find("dl") == std::string::npos) {
            std::fprintf(stderr, "deadline response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const std::string response = raw_request("/shutdown");
        if (response.find("stop") == std::string::npos) {
            std::fprintf(stderr, "shutdown response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const std::string response = raw_request("/close");
        if (response.find("closed") == std::string::npos) {
            std::fprintf(stderr, "close response mismatch: [%s]\n", response.c_str());
            ok = false;
        }
    }
    {
        const int fd = connect_loopback(server.port());
        if (fd < 0) {
            std::fprintf(stderr, "body hijack connect failed\n");
            ok = false;
        } else {
            const std::string request = "POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n"
                                        "Connection: close\r\n\r\nabcZ";
            const ssize_t sent = ::send(fd, request.data(), request.size(), 0);
            const std::string response = sent == static_cast<ssize_t>(request.size()) ? read_all_fd(fd) : std::string{};
            ::close(fd);
            if (response.find("\r\n\r\nZ") == std::string::npos || !body_hijack_ok.load()) {
                std::fprintf(stderr, "body hijack response mismatch: [%s]\n", response.c_str());
                ok = false;
            }
        }
    }
    {
        const int fd = connect_loopback(server.port());
        if (fd < 0) {
            std::fprintf(stderr, "close-pending connect failed\n");
            ok = false;
        } else {
            const std::string request = "GET /close-pending HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\nTAIL";
            const ssize_t sent = ::send(fd, request.data(), request.size(), 0);
            (void)sent;
            ::close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            if (!close_pending_failed.load()) {
                std::fprintf(stderr, "close-pending did not reject reads\n");
                ok = false;
            }
        }
    }
    {
        const int fd = connect_loopback(server.port());
        if (fd < 0) {
            std::fprintf(stderr, "etag-compressed hijack connect failed\n");
            ok = false;
        } else {
            const std::string request = "GET /etag-compressed HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n"
                                        "Connection: close\r\n\r\n";
            const ssize_t sent = ::send(fd, request.data(), request.size(), 0);
            std::string response = sent == static_cast<ssize_t>(request.size()) ? read_all_fd(fd) : std::string{};
            ::close(fd);
            const std::size_t head_end = response.find("\r\n\r\n");
            std::string compressed;
            bool parsed = head_end != std::string::npos;
            if (parsed) {
                std::size_t pos = head_end + 4;
                while (pos < response.size() && response[pos] != '|') {
                    const std::size_t line_end = response.find("\r\n", pos);
                    if (line_end == std::string::npos) {
                        parsed = false;
                        break;
                    }
                    unsigned long chunk_size = 0;
                    try {
                        chunk_size = std::stoul(response.substr(pos, line_end - pos), nullptr, 16);
                    } catch (...) {
                        parsed = false;
                        break;
                    }
                    pos = line_end + 2;
                    if (chunk_size == 0 || pos + chunk_size + 2 > response.size()) {
                        parsed = false;
                        break;
                    }
                    compressed.append(response, pos, chunk_size);
                    pos += chunk_size;
                    if (response.compare(pos, 2, "\r\n") != 0) {
                        parsed = false;
                        break;
                    }
                    pos += 2;
                }
            }
            std::string inflated;
            if (!parsed || compressed.empty() || !inflate_gzip_prefix(compressed, inflated) ||
                inflated.rfind("hello", 0) != 0) {
                std::fprintf(stderr, "etag-compressed hijack mismatch: [%s]\n", response.c_str());
                ok = false;
            }
        }
    }
    {
        const int fd = connect_loopback(server.port());
        if (fd < 0) {
            std::fprintf(stderr, "compressed hijack connect failed\n");
            ok = false;
        } else {
            const std::string request = "GET /compressed HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n"
                                        "Connection: close\r\n\r\n";
            const ssize_t sent = ::send(fd, request.data(), request.size(), 0);
            std::string response = sent == static_cast<ssize_t>(request.size()) ? read_all_fd(fd) : std::string{};
            ::close(fd);
            const std::size_t head_end = response.find("\r\n\r\n");
            if (head_end == std::string::npos || response.find("content-encoding: gzip", 0) == std::string::npos ||
                response.find("transfer-encoding: chunked", 0) == std::string::npos) {
                std::fprintf(stderr, "compressed hijack headers mismatch: [%s]\n", response.c_str());
                ok = false;
            } else {
                std::size_t pos = head_end + 4;
                std::string compressed;
                bool chunk_error = false;
                while (pos < response.size() && response[pos] != '|') {
                    const std::size_t line_end = response.find("\r\n", pos);
                    if (line_end == std::string::npos) {
                        chunk_error = true;
                        break;
                    }
                    unsigned long chunk_size = 0;
                    try {
                        chunk_size = std::stoul(response.substr(pos, line_end - pos), nullptr, 16);
                    } catch (...) {
                        chunk_error = true;
                        break;
                    }
                    pos = line_end + 2;
                    if (chunk_size == 0 || pos + chunk_size + 2 > response.size()) {
                        chunk_error = true;
                        break;
                    }
                    compressed.append(response, pos, chunk_size);
                    pos += chunk_size;
                    if (response.compare(pos, 2, "\r\n") != 0) {
                        chunk_error = true;
                        break;
                    }
                    pos += 2;
                }
                std::string decoded;
                if (chunk_error || response.substr(pos) != "|RAW" || compressed.empty() ||
                    !inflate_gzip_prefix(compressed, decoded) || decoded != "hello") {
                    std::fprintf(stderr, "compressed hijack flush mismatch: compressed=%zu decoded=[%s] tail=[%s]\n",
                                 compressed.size(), decoded.c_str(), response.substr(pos).c_str());
                    ok = false;
                }
            }
        }
    }
#endif
    if (!send_after_failed.load()) {
        std::fprintf(stderr, "res.send after hijack unexpectedly succeeded\n");
        ok = false;
    }
    if (!body_after_failed.load()) {
        std::fprintf(stderr, "req.body() after hijack did not return operation_not_permitted\n");
        ok = false;
    }
    if (!started_hijack_ok.load()) {
        std::fprintf(stderr, "hijack after completed response failed\n");
        ok = false;
    }
    if (!started_stream_ok.load()) {
        std::fprintf(stderr, "hijack after streaming response start failed\n");
        ok = false;
    }
    if (!deadline_failed.load()) {
        std::fprintf(stderr, "write deadline on HijackedStream was not enforced\n");
        ok = false;
    }
    if (!shutdown_ok.load()) {
        std::fprintf(stderr, "HijackedStream shutdown failed\n");
        ok = false;
    }
    if (!close_write_failed.load()) {
        std::fprintf(stderr, "write after HijackedStream close unexpectedly succeeded\n");
        ok = false;
    }

    {
        corosio::io_context ioc{1};
        http::ClientConfig client_config;
        client_config.default_version = http::HttpVersionPolicy::Http2;
        http::Client client{ioc, client_config};
        bool h2_ok = false;
        http::capy::run_async(ioc.get_executor())([&]() -> http::capy::task<> {
            auto [ec, response] =
                co_await client.get("http://127.0.0.1:" + std::to_string(server.port()) + "/h2").send();
            h2_ok = !ec && response.status == 501 && response.body == "unsupported";
            if (!h2_ok) {
                std::fprintf(stderr, "h2 hijack: %s status=%d body=[%s]\n", ec.message().c_str(), response.status,
                             response.body.c_str());
            }
            ioc.stop();
            co_return;
        }());
        ioc.run();
        if (!h2_ok) {
            ok = false;
        }
    }

    server.stop();
    if (!ok) {
        std::fprintf(stderr, "hijack tests FAILED\n");
        return 1;
    }
    std::printf("hijack tests PASSED\n");
    return 0;
}
