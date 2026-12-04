// h2c prior-knowledge end-to-end test: preface, HEADERS/DATA, HPACK, one-shots.

#include <simple_http/server.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

template <typename Stream> http::capy::task<bool> write_all(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, written] = co_await stream.write_some(http::capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || written == 0) {
            co_return false;
        }
        bytes.remove_prefix(written);
    }
    co_return true;
}

template <typename Stream> http::capy::task<bool> read_exact(Stream &stream, std::string &out, std::size_t size) {
    out.resize(size);
    std::size_t have = 0;
    while (have < size) {
        auto [ec, n] = co_await stream.read_some(http::capy::mutable_buffer(out.data() + have, size - have));
        if (ec || n == 0) {
            co_return false;
        }
        have += n;
    }
    co_return true;
}

template <typename Stream>
http::capy::task<bool> send_frame(Stream &stream, http::codec::H2FrameType type, std::uint8_t flags, std::uint32_t id,
                                  std::string_view payload) {
    std::string frame;
    frame.reserve(http::codec::kH2FrameHeaderSize + payload.size());
    http::codec::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()),
                                        static_cast<std::uint8_t>(type), flags, id);
    frame.append(payload);
    co_return co_await write_all(stream, frame);
}

template <typename Stream>
http::capy::task<bool> read_frame(Stream &stream, http::codec::H2FrameHeader &header, std::string &payload) {
    std::string head;
    if (!co_await read_exact(stream, head, http::codec::kH2FrameHeaderSize)) {
        co_return false;
    }
    if (!http::codec::parse_frame_header(head, header)) {
        co_return false;
    }
    if (!co_await read_exact(stream, payload, header.length)) {
        co_return false;
    }
    co_return true;
}

std::string request_headers(std::string_view method, std::string_view path) {
    std::string block;
    http::codec::hpack_append_literal(block, ":method", method);
    http::codec::hpack_append_literal(block, ":path", path);
    http::codec::hpack_append_literal(block, ":scheme", "http");
    http::codec::hpack_append_literal(block, ":authority", "test");
    return block;
}

// Reads frames for one stream until END_STREAM, answering SETTINGS/PING.
template <typename Stream>
http::capy::task<bool> read_response(Stream &stream, std::uint32_t wanted, int &status, std::string &body) {
    http::codec::HpackDecoder decoder;
    for (;;) {
        http::codec::H2FrameHeader header;
        std::string payload;
        if (!co_await read_frame(stream, header, payload)) {
            co_return false;
        }
        switch (static_cast<http::codec::H2FrameType>(header.type)) {
        case http::codec::H2FrameType::Settings:
            if ((header.flags & http::codec::H2_FLAG_ACK) == 0) {
                if (!co_await send_frame(stream, http::codec::H2FrameType::Settings, http::codec::H2_FLAG_ACK, 0, {})) {
                    co_return false;
                }
            }
            break;
        case http::codec::H2FrameType::Ping:
            if ((header.flags & http::codec::H2_FLAG_ACK) == 0) {
                if (!co_await send_frame(stream, http::codec::H2FrameType::Ping, http::codec::H2_FLAG_ACK, 0,
                                         payload)) {
                    co_return false;
                }
            }
            break;
        case http::codec::H2FrameType::Headers: {
            if (header.stream_id != wanted) {
                break;
            }
            std::vector<http::codec::HpackHeader> fields;
            if (!decoder.decode(payload, fields)) {
                co_return false;
            }
            for (const auto &field : fields) {
                if (field.name == ":status") {
                    status = std::stoi(field.value);
                }
            }
            if ((header.flags & http::codec::H2_FLAG_END_STREAM) != 0) {
                co_return true;
            }
            break;
        }
        case http::codec::H2FrameType::Data:
            if (header.stream_id != wanted) {
                break;
            }
            body.append(payload);
            if ((header.flags & http::codec::H2_FLAG_END_STREAM) != 0) {
                co_return true;
            }
            break;
        case http::codec::H2FrameType::Goaway:
            co_return false;
        default:
            break;
        }
    }
}

// Opens a plain TCP connection and sends nothing; the server must close it
// once the HTTP/2 preface idle timer expires.
bool idle_connection_closes(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    timeval timeout{2, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    char byte = 0;
    const ssize_t n = ::recv(fd, &byte, 1, 0);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ::close(fd);
    return n == 0 && elapsed < std::chrono::seconds(1);
}

// Reads frames until the server resets `wanted`, answering control frames.
template <typename Stream> http::capy::task<bool> read_until_reset(Stream &stream, std::uint32_t wanted) {
    for (;;) {
        http::codec::H2FrameHeader header;
        std::string payload;
        if (!co_await read_frame(stream, header, payload)) {
            co_return false;
        }
        switch (static_cast<http::codec::H2FrameType>(header.type)) {
        case http::codec::H2FrameType::Settings:
            if ((header.flags & http::codec::H2_FLAG_ACK) == 0 &&
                !co_await send_frame(stream, http::codec::H2FrameType::Settings, http::codec::H2_FLAG_ACK, 0, {})) {
                co_return false;
            }
            break;
        case http::codec::H2FrameType::Ping:
            if ((header.flags & http::codec::H2_FLAG_ACK) == 0 &&
                !co_await send_frame(stream, http::codec::H2FrameType::Ping, http::codec::H2_FLAG_ACK, 0, payload)) {
                co_return false;
            }
            break;
        case http::codec::H2FrameType::RstStream:
            if (header.stream_id == wanted) {
                co_return true;
            }
            break;
        case http::codec::H2FrameType::Goaway:
            co_return false;
        default:
            break;
        }
    }
}

http::capy::task<> client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        ioc.stop();
        co_return;
    }
    if (!co_await write_all(socket, http::codec::kH2ClientPreface)) {
        ioc.stop();
        co_return;
    }
    if (!co_await send_frame(socket, http::codec::H2FrameType::Settings, 0, 0, {})) {
        ioc.stop();
        co_return;
    }

    std::string get_block = request_headers("GET", "/hello");
    if (!co_await send_frame(socket, http::codec::H2FrameType::Headers,
                             http::codec::H2_FLAG_END_HEADERS | http::codec::H2_FLAG_END_STREAM, 1, get_block)) {
        ioc.stop();
        co_return;
    }
    int status1 = 0;
    std::string body1;
    const bool first = co_await read_response(socket, 1, status1, body1);

    std::string post_block = request_headers("POST", "/echo");
    if (!first || !co_await send_frame(socket, http::codec::H2FrameType::Headers, http::codec::H2_FLAG_END_HEADERS, 3,
                                       post_block)) {
        ioc.stop();
        co_return;
    }
    if (!co_await send_frame(socket, http::codec::H2FrameType::Data, http::codec::H2_FLAG_END_STREAM, 3, "abc")) {
        ioc.stop();
        co_return;
    }
    int status2 = 0;
    std::string body2;
    const bool second = co_await read_response(socket, 3, status2, body2);

    // Stream 5: the handler cancels itself, so the server must reset only that
    // stream and keep the connection serving stream 7.
    std::string cancel_block = request_headers("GET", "/cancel");
    if (!first || !second ||
        !co_await send_frame(socket, http::codec::H2FrameType::Headers,
                             http::codec::H2_FLAG_END_HEADERS | http::codec::H2_FLAG_END_STREAM, 5, cancel_block)) {
        ioc.stop();
        co_return;
    }
    const bool reset = co_await read_until_reset(socket, 5);

    std::string hello_block = request_headers("GET", "/hello");
    if (!reset ||
        !co_await send_frame(socket, http::codec::H2FrameType::Headers,
                             http::codec::H2_FLAG_END_HEADERS | http::codec::H2_FLAG_END_STREAM, 7, hello_block)) {
        ioc.stop();
        co_return;
    }
    int status3 = 0;
    std::string body3;
    const bool third = co_await read_response(socket, 7, status3, body3);

    ok = first && second && reset && third && status1 == 200 && body1 == "hello" && status2 == 200 && body2 == "abc" &&
         status3 == 200 && body3 == "hello";
    socket.close();
    ioc.stop();
}

} // namespace

int main() {
    http::ServerConfig config;
    config.h2c = true;
    http::Server server(std::move(config));
    server.router()
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .post("/echo",
              [](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, body] = co_await request.body().read_all(4096);
                  if (ec) {
                      response.status(400);
                      co_await response.send("bad body");
                      co_return;
                  }
                  co_await response.send(std::move(body));
              })
        .get("/cancel", [](http::Request &request, http::Response &) -> http::Task {
            request.cancel();
            co_return;
        });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "h2 server start failed: %s\n", ec.message().c_str());
        return 1;
    }

    corosio::io_context ioc(1);
    bool ok = false;
    http::capy::run_async(ioc.get_executor())(client(ioc, server.port(), ok));
    ioc.run();
    server.stop();

    // h2-only goes straight to the h2 session (no preface sniffing read), so
    // the idle timeout applies from the first frame.
    {
        http::ServerConfig idle_config;
        idle_config.h2_only = true;
        idle_config.h2.idle_timeout = std::chrono::milliseconds(100);
        http::Server idle_server(std::move(idle_config));
        if (auto ec = idle_server.start()) {
            std::fprintf(stderr, "h2 idle server start failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            ok = ok && idle_connection_closes(idle_server.port());
            idle_server.stop();
        }
    }

    if (!ok) {
        std::fprintf(stderr, "h2 test FAILED\n");
        return 1;
    }
    std::printf("h2 test PASSED\n");
    return 0;
}
