// Protocol/client regression tests for the 2026-12-23 include/ review fixes.

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/tcp_socket.hpp>

#include "simple_http/client/client.h"
#include "simple_http/engine/h2/frame.h"
#include "simple_http/engine/h2/hpack_decoder.h"
#include "simple_http/http/upload.h"
#include "simple_http/proxy/websocket_tunnel.h"
#include "simple_http/server/server.h"
#include "simple_http/server/unix_listener.h"
#include "simple_http/websocket/upgrade.h"

#include "coro_test_support.h"
#include "review_test_support.h"
#include "wire_test_support.h"

namespace {

using namespace simple_http;

template <typename T> T run_on(corosio::io_context &ctx, capy::task<T> task) {
    std::optional<T> result;
    auto runner = [&result, task = std::move(task)]() mutable -> capy::task<> {
        result.emplace(co_await std::move(task));
        co_return;
    };
    capy::run_async(ctx.get_executor())(runner());
    ctx.run();
    return std::move(*result);
}

struct TestServer {
    Server server;
    explicit TestServer(ServerConfig cfg, std::function<void(Router &)> configure) : server(std::move(cfg)) {
        configure(server.router());
        REQUIRE(!server.start());
    }
    ~TestServer() { server.stop(); }
    [[nodiscard]] std::uint16_t port() const noexcept { return server.port(); }
};

ServerConfig h2_config(H2Limits limits = {}) {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 0);
    cfg.h2_only = true;
    cfg.h2_limits = limits;
    return cfg;
}

bool read_until(int fd, std::string &buf, std::string_view delim, int timeout_ms = 2000) {
    pollfd pfd{fd, POLLIN, 0};
    while (buf.find(delim) == std::string::npos) {
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return false;
        }
        char tmp[4096];
        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) {
            return false;
        }
        buf.append(tmp, static_cast<std::size_t>(n));
    }
    return true;
}

bool read_exact(int fd, std::string &buf, std::size_t n, std::string &out, int timeout_ms = 2000) {
    pollfd pfd{fd, POLLIN, 0};
    while (buf.size() < n) {
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return false;
        }
        char tmp[4096];
        const ssize_t got = ::recv(fd, tmp, sizeof(tmp), 0);
        if (got <= 0) {
            return false;
        }
        buf.append(tmp, static_cast<std::size_t>(got));
    }
    out.assign(buf, 0, n);
    buf.erase(0, n);
    return true;
}

class HoldServer {
  public:
    HoldServer(std::chrono::milliseconds hold, std::string response_head) : m_response(std::move(response_head)) {
        m_listen = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(m_listen >= 0);
        int reuse = 1;
        (void)::setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        REQUIRE(::bind(m_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(m_listen, 4) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(m_listen, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this, hold] {
            const int fd = ::accept(m_listen, nullptr, nullptr);
            if (fd < 0) {
                return;
            }
            std::string head;
            char buf[4096];
            while (head.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) {
                    break;
                }
                head.append(buf, static_cast<std::size_t>(n));
            }
            if (!m_response.empty()) {
                (void)next_test::send_all(fd, m_response);
            }
            std::this_thread::sleep_for(hold);
            ::close(fd);
        });
    }
    ~HoldServer() {
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_listen >= 0) {
            ::close(m_listen);
        }
    }
    [[nodiscard]] std::uint16_t port() const noexcept { return m_port; }

  private:
    int m_listen = -1;
    std::uint16_t m_port = 0;
    std::string m_response;
    std::thread m_thread;
};

} // namespace

TEST_CASE("[review-fix] h1 unread fixed request body drained before response head", "[h1][integration]") {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 0);
    cfg.h1_limits = H1Limits::go_defaults();
    TestServer server{cfg, [](Router &r) {
                          r.post("/x", [](Request &, Response &res) -> capy::task<> {
                              res.content_type("text/plain");
                              co_await res.send("ok");
                          });
                      }};
    const int fd = next_test::connect_to(server.port());
    REQUIRE(fd >= 0);
    REQUIRE(next_test::send_all(fd, "POST /x HTTP/1.1\r\nhost: t\r\ncontent-length: 10\r\n\r\n"));
    pollfd pfd{fd, POLLIN, 0};
    REQUIRE(::poll(&pfd, 1, 80) == 0); // server must wait for the body before writing the head
    REQUIRE(next_test::send_all(fd, "0123456789"));
    std::string got;
    char buf[512];
    for (int i = 0; i < 50 && got.find("ok") == std::string::npos; ++i) {
        if (::poll(&pfd, 1, 100) > 0) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                got.append(buf, static_cast<std::size_t>(n));
            }
        }
    }
    REQUIRE(got.find("200") != std::string::npos);
    REQUIRE(got.find("ok") != std::string::npos);
    ::close(fd);
}

TEST_CASE("[review-fix] max_connections is enforced across worker threads", "[server][integration]") {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 0);
    cfg.worker_threads = 4;
    cfg.max_connections = 1;
    TestServer server{
        cfg, [](Router &r) { r.get("/", [](Request &, Response &res) -> capy::task<> { co_await res.send("ok"); }); }};
    std::vector<int> fds;
    for (int i = 0; i < 16; ++i) {
        const int fd = next_test::connect_to(server.port(), std::chrono::milliseconds{200});
        if (fd >= 0) {
            fds.push_back(fd);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    REQUIRE(server.server.active_connections() <= 1);
    for (const int fd : fds) {
        ::close(fd);
    }
}

TEST_CASE("[review-fix] unix cleanup identity check rejects replaced path", "[unix][unit]") {
    const auto path = std::filesystem::temp_directory_path() / "simple_http_review_unix_test.sock";
    std::filesystem::remove(path);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string native = path.string();
    REQUIRE(native.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, native.c_str(), native.size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    ::close(fd);

    struct stat st{};
    REQUIRE(::lstat(native.c_str(), &st) == 0);
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto ino = static_cast<std::uint64_t>(st.st_ino);
    REQUIRE(detail::unix_path_is_bound_socket(native, dev, ino));
    REQUIRE(std::filesystem::remove(path));
    {
        std::ofstream out(path);
        out << "replacement";
    }
    REQUIRE_FALSE(detail::unix_path_is_bound_socket(native, dev, ino));
    std::filesystem::remove(path);
}

TEST_CASE("[review-fix] h1 streaming response over unread chunked body advertises close", "[h1][integration]") {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 0);
    cfg.h1_limits = H1Limits::go_defaults();
    // Keep the default RST-avoidance delay: this test writes a large unread
    // chunked body, and closing immediately lets an RST discard the response
    // before the client reads it.
    TestServer server{cfg, [](Router &r) {
                          r.post("/y", [](Request &, Response &res) -> capy::task<> {
                              res.content_type("text/plain");
                              if (auto ec = co_await res.begin()) {
                                  co_return;
                              }
                              (void)co_await res.write("ok");
                              (void)co_await res.finish();
                          });
                      }};
    next_test::H1Conn conn{server.port()};
    REQUIRE(conn.valid());
    const std::string chunk(400000, 'C');
    std::thread writer([&] {
        (void)conn.send("POST /y HTTP/1.1\r\nhost: t\r\ntransfer-encoding: chunked\r\n\r\n" +
                        std::to_string(chunk.size()) + "\r\n" + chunk + "\r\n0\r\n\r\n");
    });
    next_test::H1Response resp;
    REQUIRE(conn.read_response(true, resp));
    writer.join();
    REQUIRE(resp.status == 200);
    REQUIRE(resp.connection_close);
}

TEST_CASE("[review-fix] h2c upgrade replay strips connection-nominated headers", "[h1][h2][integration]") {
    ServerConfig cfg;
    cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 0);
    cfg.h2c = true;
    cfg.h1_limits = H1Limits::go_defaults();
    TestServer server{cfg, [](Router &r) {
                          r.fallback([](Request &req, Response &res) -> capy::task<> {
                              res.content_type("text/plain");
                              co_await res.send(req.headers().contains("x-foo") ? "leaked" : "clean");
                          });
                      }};
    const int fd = next_test::connect_to(server.port());
    REQUIRE(fd >= 0);

    std::string initial = "GET / HTTP/1.1\r\nhost: t\r\n"
                          "connection: Upgrade, HTTP2-Settings, x-foo\r\n"
                          "upgrade: h2c\r\nhttp2-settings: AAMAAABkAAQAAP__\r\nx-foo: bar\r\n\r\n";
    initial += std::string(simple_http::h2::kH2ClientPreface);
    simple_http::h2::serialize_frame_header(initial, 0,
                                            static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Settings), 0, 0);
    REQUIRE(next_test::send_all(fd, initial));

    std::string buf;
    REQUIRE(read_until(fd, buf, "\r\n\r\n"));
    const std::size_t head_end = buf.find("\r\n\r\n");
    REQUIRE(buf.find(" 101 ") != std::string::npos);
    buf.erase(0, head_end + 4);

    simple_http::h2::HpackDecoder decoder;
    std::string body;
    bool done = false;
    for (int frames = 0; frames < 20 && !done; ++frames) {
        std::string header;
        REQUIRE(read_exact(fd, buf, 9, header));
        simple_http::h2::H2FrameHeader frame{};
        REQUIRE(simple_http::h2::parse_frame_header(header, frame));
        std::string payload;
        if (frame.length != 0) {
            REQUIRE(read_exact(fd, buf, frame.length, payload));
        }
        if (frame.stream_id != 1) {
            continue;
        }
        if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Headers)) {
            std::string_view block{payload};
            if ((frame.flags & simple_http::h2::H2_FLAG_PADDED) != 0) {
                const std::size_t pad = static_cast<unsigned char>(block.front());
                block.remove_prefix(1);
                block.remove_suffix(pad);
            }
            if ((frame.flags & simple_http::h2::H2_FLAG_PRIORITY) != 0) {
                block.remove_prefix(5);
            }
            std::vector<simple_http::h2::HpackHeader> decoded;
            REQUIRE(decoder.decode(block, decoded));
            if ((frame.flags & simple_http::h2::H2_FLAG_END_STREAM) != 0) {
                done = true;
            }
        } else if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Data)) {
            body += payload;
            if ((frame.flags & simple_http::h2::H2_FLAG_END_STREAM) != 0) {
                done = true;
            }
        }
    }
    ::close(fd);
    REQUIRE(done);
    REQUIRE(body == "clean");
}

TEST_CASE("[review-fix] h2 server does not reset stream 1 on client GOAWAY", "[h2][integration]") {
    TestServer server{h2_config(), [](Router &r) {
                          r.get("/slow", [](Request &, Response &res) -> capy::task<> {
                              co_await corosio::delay(std::chrono::milliseconds{60});
                              res.content_type("text/plain");
                              co_await res.send("ok");
                          });
                      }};
    next_test::H2Conn conn{server.port()};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, simple_http::h2::H2_FLAG_END_HEADERS | simple_http::h2::H2_FLAG_END_STREAM,
                              {{":method", "GET"}, {":scheme", "http"}, {":path", "/slow"}, {":authority", "t"}}));
    std::string goaway(8, '\0'); // last-stream-id=0, NO_ERROR
    REQUIRE(conn.send_frame(simple_http::h2::H2FrameType::Goaway, 0, 0, goaway));
    std::vector<simple_http::h2::HpackHeader> fields;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data));
    REQUIRE(data == "ok");
}

TEST_CASE("[review-fix] h2 short request body resets stream even when handler did not read", "[h2][integration]") {
    TestServer server{h2_config(), [](Router &r) {
                          r.post("/", [](Request &, Response &res) -> capy::task<> {
                              res.content_type("text/plain");
                              co_await res.send("ok");
                          });
                      }};
    next_test::H2Conn conn{server.port()};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(
        1, simple_http::h2::H2_FLAG_END_HEADERS,
        {{":method", "POST"}, {":scheme", "http"}, {":path", "/"}, {":authority", "t"}, {"content-length", "5"}}));
    REQUIRE(conn.send_frame(simple_http::h2::H2FrameType::Data, simple_http::h2::H2_FLAG_END_STREAM, 1, "abc"));
    std::vector<simple_http::h2::HpackHeader> fields;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data));
    next_test::H2Frame frame;
    bool saw_rst = false;
    while (conn.read_frame(frame)) {
        if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::RstStream) && frame.stream_id == 1) {
            saw_rst = true;
            REQUIRE(simple_http::h2::read_u32(frame.payload, 0) == simple_http::h2::H2_PROTOCOL_ERROR);
            break;
        }
    }
    REQUIRE(saw_rst);
}

TEST_CASE("[review-fix] h2 CONNECT method token is case-sensitive", "[h2][integration]") {
    TestServer server{h2_config(), [](Router &r) {
                          r.fallback([](Request &, Response &res) -> capy::task<> {
                              res.content_type("text/plain");
                              co_await res.send("other");
                          });
                      }};
    next_test::H2Conn conn{server.port()};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, simple_http::h2::H2_FLAG_END_HEADERS | simple_http::h2::H2_FLAG_END_STREAM,
                              {{":method", "connect"}, {":scheme", "http"}, {":path", "/"}, {":authority", "t"}}));
    std::vector<simple_http::h2::HpackHeader> fields;
    std::string data;
    REQUIRE(conn.read_stream(1, fields, data));
    REQUIRE(data == "other");
}

TEST_CASE("[review-fix] h2 CONNECT with Content-Length is rejected", "[h2][integration]") {
    TestServer server{h2_config(), [](Router &) {}};
    next_test::H2Conn conn{server.port()};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, simple_http::h2::H2_FLAG_END_HEADERS | simple_http::h2::H2_FLAG_END_STREAM,
                              {{":method", "CONNECT"}, {":authority", "example.com:443"}, {"content-length", "0"}}));
    next_test::H2Frame frame;
    bool saw_rst = false;
    while (conn.read_frame(frame)) {
        if (frame.stream_id != 1) {
            continue;
        }
        saw_rst = true;
        REQUIRE(frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::RstStream));
        REQUIRE(simple_http::h2::read_u32(frame.payload, 0) == simple_http::h2::H2_PROTOCOL_ERROR);
        break;
    }
    REQUIRE(saw_rst);
}

TEST_CASE("[review-fix] h2 oversized Content-Length validates pseudo-headers first", "[h2][integration]") {
    TestServer server{h2_config(), [](Router &) {}};
    next_test::H2Conn conn{server.port()};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, simple_http::h2::H2_FLAG_END_HEADERS | simple_http::h2::H2_FLAG_END_STREAM,
                              {{"content-length", "67108865"}}));
    next_test::H2Frame frame;
    bool saw_rst = false;
    while (conn.read_frame(frame)) {
        if (frame.stream_id != 1) {
            continue;
        }
        saw_rst = true;
        REQUIRE(frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::RstStream));
        REQUIRE(simple_http::h2::read_u32(frame.payload, 0) == simple_http::h2::H2_PROTOCOL_ERROR);
        break;
    }
    REQUIRE(saw_rst);
}

TEST_CASE("[review-fix] h2 single-frame trailing HEADERS obeys block limit", "[h2][integration]") {
    H2Limits limits;
    limits.max_header_list_size = 1024;
    TestServer server{h2_config(limits), [](Router &r) {
                          r.get("/", [](Request &, Response &res) -> capy::task<> {
                              co_await corosio::delay(std::chrono::milliseconds{150});
                              res.content_type("text/plain");
                              co_await res.send("ok");
                          });
                      }};
    next_test::H2Conn conn{server.port(), std::chrono::milliseconds{1500}};
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(1, simple_http::h2::H2_FLAG_END_HEADERS,
                              {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "t"}}));
    std::string big;
    simple_http::h2::hpack_append_literal(big, "x-trailer", std::string(3000, 'v'));
    REQUIRE(conn.send_frame(simple_http::h2::H2FrameType::Headers,
                            simple_http::h2::H2_FLAG_END_HEADERS | simple_http::h2::H2_FLAG_END_STREAM, 1, big));
    next_test::H2Frame frame;
    bool saw_goaway = false;
    while (conn.read_frame(frame)) {
        if (frame.type == static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Goaway)) {
            saw_goaway = true;
            REQUIRE(simple_http::h2::read_u32(frame.payload, 4) == simple_http::h2::H2_ENHANCE_YOUR_CALM);
            break;
        }
    }
    REQUIRE(saw_goaway);
}

TEST_CASE("[review-fix] ws tunnel response headers reject malformed names/values", "[ws][unit]") {
    REQUIRE_FALSE(detail::websocket_tunnel_header_allowed("bad name", "v"));
    REQUIRE_FALSE(detail::websocket_tunnel_header_allowed("x:y", "v"));
    REQUIRE_FALSE(detail::websocket_tunnel_header_allowed("x", std::string(1, '\x7f')));
    REQUIRE(detail::websocket_tunnel_header_allowed("x-good", "1"));
}

TEST_CASE("[review-fix] ws reverse proxy rejection framing rejects malformed Content-Length", "[ws][integration]") {
    next_test::OneShotServer upstream{"HTTP/1.1 200 OK\r\ncontent-length: 5x\r\n\r\nhello"};
    corosio::io_context ioc{1};
    Headers headers;
    headers.add("host", "front");
    headers.add("upgrade", "websocket");
    headers.add("connection", "Upgrade");
    headers.add("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
    headers.add("sec-websocket-version", "13");
    Request req(Method::Get, "GET", Version::Http11, "/chat", std::move(headers), Body(Body::Reader{}), "127.0.0.1:1",
                true, false, &ioc);
    WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = upstream.port();
    auto tunnel = run_on(ioc, detail::open_websocket_tunnel(ioc, req, target));
    REQUIRE(tunnel.ec == make_error_code(std::errc::protocol_error));
}

TEST_CASE("[review-fix] socks5 rejects unoffered method and bad auth version", "[client][unit]") {
    detail::ParsedUrl url;
    url.host = "example.com";
    url.port = 80;
    {
        review_test::ScriptedStream stream;
        stream.in = std::string("\x05\x02", 2);
        ProxyConfig proxy;
        proxy.kind = ProxyKind::Socks5;
        proxy.host = "127.0.0.1";
        proxy.port = 1080;
        const Error ec = review_test::run_result(detail::socks5_tunnel(stream, url, proxy));
        REQUIRE(ec == make_client_error(ClientErrc::proxy_error));
    }
    {
        review_test::ScriptedStream stream;
        stream.in = std::string("\x05\x02\x02\x00", 4);
        ProxyConfig proxy;
        proxy.kind = ProxyKind::Socks5;
        proxy.host = "127.0.0.1";
        proxy.port = 1080;
        proxy.username = "u";
        proxy.password = "p";
        const Error ec = review_test::run_result(detail::socks5_tunnel(stream, url, proxy));
        REQUIRE(ec == make_client_error(ClientErrc::proxy_error));
    }
}

TEST_CASE("[review-fix] h2c fallback honors body idle_timeout", "[client][integration]") {
    HoldServer server{std::chrono::milliseconds{300}, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\n"};
    corosio::io_context ioc{1};
    Client client{ioc, ClientConfig{}};
    const auto start = std::chrono::steady_clock::now();
    auto [ec, resp] = run_on(ioc, client.get("http://127.0.0.1:" + std::to_string(server.port()) + "/")
                                      .version(HttpVersionPolicy::Http2Upgrade)
                                      .timeout(std::chrono::milliseconds{0}, std::chrono::milliseconds{50})
                                      .send());
    REQUIRE(is_client_error(ec, ClientErrc::body_idle_timeout));
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds{220});
}

TEST_CASE("[review-fix] client keep_alive=false request_timeout covers dial and head", "[client][integration]") {
    HoldServer server{std::chrono::milliseconds{300}, ""};
    corosio::io_context ioc{1};
    ClientConfig cfg;
    cfg.keep_alive = false;
    cfg.dial_context = [&](std::string_view, std::string_view) -> capy::task<Result<ClientByteStream>> {
        co_await corosio::delay(std::chrono::milliseconds{80});
        corosio::tcp_socket socket(ioc);
        auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), server.port()));
        if (ec) {
            co_return Result<ClientByteStream>{ec, ClientByteStream{}};
        }
        co_return Result<ClientByteStream>{Error{}, ClientByteStream{std::move(socket)}};
    };
    Client client{ioc, cfg};
    StreamOptions opt;
    opt.request_timeout = std::chrono::milliseconds{100};
    const auto start = std::chrono::steady_clock::now();
    auto [open_ec, read_ec] = run_on(ioc, [&]() -> capy::task<std::pair<Error, Error>> {
        auto [ec, stream] = co_await client.open_stream("http://example.test/", opt);
        if (ec) {
            co_return std::pair<Error, Error>{ec, Error{}};
        }
        Error read_error = co_await stream->read_head();
        co_return std::pair<Error, Error>{ec, read_error};
    }());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    WARN("open_ec=" << open_ec.value() << " read_ec=" << read_ec.value() << " elapsed_ns=" << elapsed.count());
    REQUIRE_FALSE(open_ec);
    REQUIRE(read_ec.value() == static_cast<int>(std::errc::timed_out));
    REQUIRE(elapsed < std::chrono::milliseconds{170});
}
