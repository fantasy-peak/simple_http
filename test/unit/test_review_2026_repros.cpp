// Reproductions for the 2026-12-12 review. Each case asserts the correct
// behavior, so it fails before the corresponding fix and passes after.

#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <sys/time.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/ssl.h>

#include <simple_http.h>
#include <simple_http/engine/h3/client.h>

#include "coro_test_support.h"
#include "review_test_support.h"
#include "wire_test_support.h"

namespace http = simple_http;
namespace h2 = simple_http::h2;

namespace {

constexpr std::string_view kWebSocketKey = "dGhlIHNhbXBsZSBub25jZQ==";
constexpr std::uint32_t kStreamId = 1;
constexpr std::uint8_t kFinBit = 0x80;
constexpr std::uint8_t kMaskBit = 0x80;
constexpr std::uint8_t kOpcodeBinary = 0x2;
constexpr std::uint8_t kOpcodeClose = 0x8;
constexpr std::uint8_t kLength16 = 126;
constexpr auto kPollStep = std::chrono::milliseconds{10};
constexpr int kPollTries = 300;

// One masked client WebSocket frame (RFC 6455 §5.2).
std::string masked_ws_frame(std::uint8_t opcode, bool fin, std::string_view payload) {
    std::string out;
    out.push_back(static_cast<char>((fin ? kFinBit : 0) | opcode));
    const std::size_t size = payload.size();
    if (size < kLength16) {
        out.push_back(static_cast<char>(kMaskBit | static_cast<std::uint8_t>(size)));
    } else {
        out.push_back(static_cast<char>(kMaskBit | kLength16));
        out.push_back(static_cast<char>((size >> 8) & 0xFF));
        out.push_back(static_cast<char>(size & 0xFF));
    }
    constexpr unsigned char mask[4] = {0x11, 0x22, 0x33, 0x44};
    for (const unsigned char byte : mask) {
        out.push_back(static_cast<char>(byte));
    }
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % sizeof mask]));
    }
    return out;
}

http::capy::task<> ws_echo(http::Request &req, http::Response &res) {
    if (!req.is_websocket()) {
        res.status(426).header("upgrade", "websocket");
        co_await res.send("expected websocket\n");
        co_return;
    }
    auto [ec, ws] = co_await http::WebSocketUpgrade::accept(req, res);
    if (ec) {
        co_return;
    }
    for (;;) {
        auto [read_ec, message] = co_await ws->read();
        if (read_ec || !message) {
            break;
        }
        if (auto write_ec = co_await ws->write_binary(message->data); write_ec) {
            break;
        }
    }
}

struct H2WebSocketServer {
    explicit H2WebSocketServer(std::size_t max_body_bytes = 0) {
        config.h2_only = true;
        config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
        if (max_body_bytes != 0) {
            config.h2_limits.max_body_bytes = max_body_bytes;
        }
        server = std::make_unique<http::Server>(std::move(config));
        server->router().route({http::Method::Get, http::Method::Connect}, "/ws", ws_echo);
        REQUIRE(!server->start());
        port = server->port();
    }
    ~H2WebSocketServer() {
        if (server) {
            server->stop();
        }
    }
    H2WebSocketServer(const H2WebSocketServer &) = delete;
    H2WebSocketServer &operator=(const H2WebSocketServer &) = delete;

    http::ServerConfig config;
    std::unique_ptr<http::Server> server;
    std::uint16_t port = 0;
};

std::vector<std::pair<std::string, std::string>> ws_connect_fields(bool with_version) {
    std::vector<std::pair<std::string, std::string>> fields{
        {":method", "CONNECT"}, {":protocol", "websocket"},  {":scheme", "http"},
        {":path", "/ws"},       {":authority", "localhost"}, {"sec-websocket-key", std::string(kWebSocketKey)},
    };
    if (with_version) {
        fields.emplace_back("sec-websocket-version", "13");
    }
    return fields;
}

// A HEADERS payload carrying the PRIORITY flag: 4-byte dependency + weight,
// then the (possibly empty) HPACK block.
std::string priority_header_block(std::uint32_t dependency,
                                  const std::vector<std::pair<std::string, std::string>> &fields = {}) {
    std::string out;
    out.push_back(static_cast<char>((dependency >> 24) & 0xFF));
    out.push_back(static_cast<char>((dependency >> 16) & 0xFF));
    out.push_back(static_cast<char>((dependency >> 8) & 0xFF));
    out.push_back(static_cast<char>(dependency & 0xFF));
    out.push_back(static_cast<char>(0x0F)); // weight 16
    for (const auto &[name, value] : fields) {
        h2::hpack_append_literal(out, name, value);
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> request_fields(std::string_view method, std::string_view path) {
    return {{":method", std::string(method)},
            {":scheme", "http"},
            {":path", std::string(path)},
            {":authority", "localhost"}};
}

// Returns the :status of the first response HEADERS on `stream_id`, or -1.
int h2_status_on(next_test::H2Conn &conn, std::uint32_t stream_id) {
    h2::HpackDecoder decoder;
    for (;;) {
        next_test::H2Frame frame;
        if (!conn.read_frame(frame)) {
            return -1;
        }
        if (frame.stream_id != stream_id || frame.type != static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            continue;
        }
        std::vector<h2::HpackHeader> fields;
        if (!decoder.decode(frame.payload, fields)) {
            return -1;
        }
        for (const auto &field : fields) {
            if (field.name == ":status") {
                return std::stoi(field.value);
            }
        }
        return -1;
    }
}

int read_h2_status(next_test::H2Conn &conn) { return h2_status_on(conn, kStreamId); }

enum class StreamOutcome { timeout, data, data_end, rst, goaway };

// Next frame on `stream_id`; plain DATA is `data`, END_STREAM is `data_end`.
StreamOutcome wait_stream_frame(next_test::H2Conn &conn) {
    for (;;) {
        next_test::H2Frame frame;
        if (!conn.read_frame(frame)) {
            return StreamOutcome::timeout;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Goaway)) {
            return StreamOutcome::goaway;
        }
        if (frame.stream_id != kStreamId) {
            continue;
        }
        const bool end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::RstStream)) {
            return StreamOutcome::rst;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Data)) {
            return end_stream ? StreamOutcome::data_end : StreamOutcome::data;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers) && end_stream) {
            return StreamOutcome::data_end;
        }
    }
}

struct H2Reject {
    int status = -1;
    bool end_stream = false;
    bool got_rst = false;
    std::uint32_t rst_code = 0;
};

// Reads the response HEADERS and the following RST_STREAM on stream 1.
H2Reject read_h2_reject(next_test::H2Conn &conn) {
    H2Reject out;
    h2::HpackDecoder decoder;
    for (;;) {
        next_test::H2Frame frame;
        if (!conn.read_frame(frame)) {
            break;
        }
        if (frame.stream_id != kStreamId) {
            continue;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Headers)) {
            std::vector<h2::HpackHeader> fields;
            if (decoder.decode(frame.payload, fields)) {
                for (const auto &field : fields) {
                    if (field.name == ":status") {
                        out.status = std::stoi(field.value);
                    }
                }
            }
            out.end_stream = (frame.flags & h2::H2_FLAG_END_STREAM) != 0;
        } else if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && frame.payload.size() == 4) {
            out.rst_code = h2::read_u32(frame.payload, 0);
            out.got_rst = true;
            break;
        }
    }
    return out;
}

struct H2BodyLimitServer {
    H2BodyLimitServer() {
        config.h2_only = true;
        config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
        config.h2_limits.max_body_bytes = 1024;
        server = std::make_unique<http::Server>(std::move(config));
        server->router().post("/", [](http::Request &req, http::Response &res) -> http::Task {
            auto [ec, body] = co_await req.body().read_all();
            if (ec) {
                co_return;
            }
            co_await res.send("ok");
        });
        REQUIRE(!server->start());
        port = server->port();
    }
    ~H2BodyLimitServer() {
        if (server) {
            server->stop();
        }
    }
    H2BodyLimitServer(const H2BodyLimitServer &) = delete;
    H2BodyLimitServer &operator=(const H2BodyLimitServer &) = delete;

    http::ServerConfig config;
    std::unique_ptr<http::Server> server;
    std::uint16_t port = 0;
};

bool upgrade_h2_websocket(next_test::H2Conn &conn, bool with_version = true) {
    return conn.handshake() && conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS, ws_connect_fields(with_version)) &&
           read_h2_status(conn) == 200;
}

} // namespace

TEST_CASE("P1-1 keep-alive EOF closes without a synthetic 400", "[review2026][p1]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::Server server(std::move(config));
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    next_test::H1Conn conn(server.port());
    REQUIRE(conn.valid());
    REQUIRE(conn.send("GET /hello HTTP/1.1\r\nHost: test\r\n\r\n"));

    next_test::H1Response response;
    REQUIRE(conn.read_response(true, response));
    REQUIRE(response.status == 200);
    REQUIRE(response.body == "hello");

    conn.shutdown_write();
    const std::string rest = conn.read_to_eof();
    CHECK(rest.find("400") == std::string::npos);
    CHECK(rest.empty());

    server.stop();
}

TEST_CASE("P1-2 client keeps an EOF-delimited response body", "[review2026][p1]") {
    next_test::OneShotServer backend("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello-world");
    std::error_code result_ec;
    std::string result_body;

    http::corosio::io_context ioc(1);
    auto task = [&]() -> http::Task {
        http::ClientConfig config;
        config.verify_peer = false;
        http::Client client(ioc, std::move(config));
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(backend.port()) + "/").send();
        result_ec = ec;
        result_body = std::move(response.body);
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK_FALSE(result_ec);
    CHECK(result_body == "hello-world");
}

TEST_CASE("P1-2b client enforces max_body_bytes on an EOF-delimited body", "[review2026][p1]") {
    next_test::OneShotServer backend("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello-world");
    std::error_code result_ec;

    http::corosio::io_context ioc(1);
    auto task = [&]() -> http::Task {
        http::ClientConfig config;
        config.verify_peer = false;
        http::Client client(ioc, std::move(config));
        auto [ec, response] =
            co_await client.get("http://127.0.0.1:" + std::to_string(backend.port()) + "/").max_body_bytes(4).send();
        (void)response;
        result_ec = ec;
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(result_ec == std::errc::message_size);
}

TEST_CASE("P1-3 TLS close does not wait forever for the peer close_notify", "[review2026][p1]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    config.tls = std::move(tls);
    http::Server server(std::move(config));
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> handshake_ok{false};
    std::thread client([&] {
        const int fd = next_test::connect_to(server.port(), std::chrono::milliseconds{3000});
        if (fd < 0) {
            ready = true;
            return;
        }
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        SSL *ssl = SSL_new(ctx);
        SSL_set_fd(ssl, fd);
        if (SSL_connect(ssl) == 1) {
            constexpr std::string_view request = "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
            (void)SSL_write(ssl, request.data(), static_cast<int>(request.size()));
            std::string response;
            char buffer[1024];
            while (response.find("hello") == std::string::npos) {
                const int n = SSL_read(ssl, buffer, sizeof buffer);
                if (n <= 0) {
                    break;
                }
                response.append(buffer, static_cast<std::size_t>(n));
            }
            handshake_ok = response.find("hello") != std::string::npos;
        }
        ready = true;
        while (!stop.load()) {
            std::this_thread::sleep_for(kPollStep);
        }
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        ::close(fd);
    });
    struct JoinGuard {
        std::thread &thread;
        std::atomic<bool> &stop;
        ~JoinGuard() {
            stop = true;
            if (thread.joinable()) {
                thread.join();
            }
        }
    } join{client, stop};

    for (int i = 0; i < kPollTries && !ready.load(); ++i) {
        std::this_thread::sleep_for(kPollStep);
    }
    REQUIRE(ready.load());
    REQUIRE(handshake_ok.load());

    bool closed = false;
    for (int i = 0; i < kPollTries; ++i) {
        if (server.active_connections() == 0) {
            closed = true;
            break;
        }
        std::this_thread::sleep_for(kPollStep);
    }
    CHECK(closed);
}

TEST_CASE("h2 TLS teardown does not wait forever for the peer close_notify", "[review2026][p1]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_limits.idle_timeout = std::chrono::milliseconds{150};
    http::TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    tls.alpn_http2 = true;
    config.tls = std::move(tls);
    http::Server server(std::move(config));
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> h2_ok{false};
    std::thread client([&] {
        const int fd = next_test::connect_to(server.port(), std::chrono::milliseconds{3000});
        if (fd < 0) {
            ready = true;
            return;
        }
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        SSL *ssl = SSL_new(ctx);
        SSL_set_fd(ssl, fd);
        const unsigned char alpn[] = {2, 'h', '2'};
        (void)SSL_set_alpn_protos(ssl, alpn, sizeof alpn);
        if (SSL_connect(ssl) == 1) {
            const std::string preface{simple_http::h2::kH2ClientPreface};
            std::string settings;
            simple_http::h2::serialize_frame_header(
                settings, 0, static_cast<std::uint8_t>(simple_http::h2::H2FrameType::Settings), 0, 0);
            (void)SSL_write(ssl, preface.data(), static_cast<int>(preface.size()));
            (void)SSL_write(ssl, settings.data(), static_cast<int>(settings.size()));
            const unsigned char *selected = nullptr;
            unsigned int selected_len = 0;
            SSL_get0_alpn_selected(ssl, &selected, &selected_len);
            h2_ok = selected_len == 2 && selected != nullptr && selected[0] == 'h' && selected[1] == '2';
        }
        ready = true;
        // Keep the TLS session open and never answer the server's close_notify.
        while (!stop.load()) {
            std::this_thread::sleep_for(kPollStep);
        }
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        ::close(fd);
    });
    struct JoinGuard {
        std::thread &thread;
        std::atomic<bool> &stop;
        ~JoinGuard() {
            stop = true;
            if (thread.joinable()) {
                thread.join();
            }
        }
    } join{client, stop};

    for (int i = 0; i < kPollTries && !ready.load(); ++i) {
        std::this_thread::sleep_for(kPollStep);
    }
    REQUIRE(ready.load());
    REQUIRE(h2_ok.load());

    const auto began = std::chrono::steady_clock::now();
    bool closed = false;
    for (int i = 0; i < kPollTries; ++i) {
        if (server.active_connections() == 0) {
            closed = true;
            break;
        }
        std::this_thread::sleep_for(kPollStep);
    }
    CHECK(closed);
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{2});
    server.stop();
}

TEST_CASE("P1-4 h2 WebSocket is not capped by H2Limits::max_body_bytes", "[review2026][p1]") {
    H2WebSocketServer server(1024);
    next_test::H2Conn conn(server.port);
    REQUIRE(conn.valid());
    REQUIRE(upgrade_h2_websocket(conn));

    const std::string payload(2048, 'x');
    REQUIRE(conn.send_frame(h2::H2FrameType::Data, 0, kStreamId, masked_ws_frame(kOpcodeBinary, true, payload)));

    const StreamOutcome outcome = wait_stream_frame(conn);
    CHECK(outcome == StreamOutcome::data);
}

TEST_CASE("P1-5 h2 WebSocket stream ends after the peer half-closes", "[review2026][p1]") {
    H2WebSocketServer server;
    next_test::H2Conn conn(server.port);
    REQUIRE(conn.valid());
    REQUIRE(upgrade_h2_websocket(conn));

    REQUIRE(conn.send_frame(h2::H2FrameType::Data, h2::H2_FLAG_END_STREAM, kStreamId,
                            masked_ws_frame(kOpcodeClose, true, {})));

    for (;;) {
        const StreamOutcome outcome = wait_stream_frame(conn);
        if (outcome == StreamOutcome::data_end || outcome == StreamOutcome::rst) {
            CHECK(true);
            return;
        }
        REQUIRE(outcome == StreamOutcome::data);
    }
}

TEST_CASE("H1-2.3 one leading CRLF before the request line is ignored", "[review2026][p2]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::Server server(std::move(config));
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    next_test::H1Conn conn(server.port());
    REQUIRE(conn.valid());
    REQUIRE(conn.send("\r\nGET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"));

    next_test::H1Response response;
    REQUIRE(conn.read_response(true, response));
    CHECK(response.status == 200);
    CHECK(response.body == "hello");

    server.stop();
}

TEST_CASE("H2-2.3 self-dependent PRIORITY on an open stream is a stream error", "[review2026][p2]") {
    auto gate = std::make_shared<std::atomic<bool>>(false);
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().route(http::Method::Post, "/park", [gate](http::Request &, http::Response &res) -> http::Task {
        while (!gate->load()) {
            co_await http::corosio::delay(std::chrono::milliseconds{5});
        }
        co_await res.send("done");
    });
    REQUIRE(!server.start());

    next_test::H2Conn conn(server.port(), std::chrono::milliseconds{1000});
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    // The stream must be open (HEADERS received) for a stream error to be
    // signalled: RFC 9113 §5.1/§6.4 forbid RST_STREAM on an idle stream.
    REQUIRE(conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS, request_fields("POST", "/park")));

    // dependency = 1 (itself), weight byte arbitrary.
    const std::string payload{0x00, 0x00, 0x00, 0x01, 0x0F};
    REQUIRE(conn.send_frame(h2::H2FrameType::Priority, 0, kStreamId, payload));

    bool rst = false;
    bool goaway = false;
    for (;;) {
        next_test::H2Frame frame;
        if (!conn.read_frame(frame)) {
            break;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Goaway)) {
            goaway = true;
            break;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && frame.stream_id == kStreamId) {
            rst = true;
            break;
        }
    }
    CHECK(rst);
    CHECK_FALSE(goaway);
    gate->store(true);
    server.stop();
}

TEST_CASE("H2-2.3b self-dependent PRIORITY on an idle stream is still a stream error", "[review2026][p2]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    next_test::H2Conn conn(server.port(), std::chrono::milliseconds{500});
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());

    // PRIORITY does not open a stream, but RFC 9113 §5.3.1 still requires a
    // stream error. Go's processPriority reports it unconditionally and
    // resetStream writes RST_STREAM even for an idle stream; h2spec's
    // 5.3.1/2 case requires this observable error.
    const std::string payload{0x00, 0x00, 0x00, 0x03, 0x0F};
    REQUIRE(conn.send_frame(h2::H2FrameType::Priority, 0, 3, payload));

    bool rst = false;
    bool goaway = false;
    for (;;) {
        next_test::H2Frame frame;
        if (!conn.read_frame(frame)) {
            break;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::Goaway)) {
            goaway = true;
            break;
        }
        if (frame.type == static_cast<std::uint8_t>(h2::H2FrameType::RstStream) && frame.stream_id == 3) {
            rst = true;
            break;
        }
    }
    CHECK(rst);
    CHECK_FALSE(goaway);

    // The connection stays healthy: a later request on a fresh stream works.
    REQUIRE(conn.send_headers(5, h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, request_fields("GET", "/hello")));
    CHECK(h2_status_on(conn, 5) == 200);
    server.stop();
}

TEST_CASE("H2-2.3c header PRIORITY state does not leak to the next stream", "[review2026][p2]") {
    auto gate = std::make_shared<std::atomic<bool>>(false);
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().route(http::Method::Post, "/park", [gate](http::Request &, http::Response &res) -> http::Task {
        while (!gate->load()) {
            co_await http::corosio::delay(std::chrono::milliseconds{5});
        }
        co_await res.send("done");
    });
    server.router().get("/hello",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("hello"); });
    REQUIRE(!server.start());

    next_test::H2Conn conn(server.port(), std::chrono::milliseconds{1000});
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());

    // Stream 1 ends its side but the handler keeps running, so the stream stays
    // in the connection map with remote_end set.
    REQUIRE(conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM,
                              request_fields("POST", "/park")));
    // A trailer HEADERS with a self-dependent PRIORITY takes the
    // "closed/half-closed stream, decode for HPACK" branch, which must not
    // leave the pending stream error set for the next header block.
    REQUIRE(conn.send_frame(h2::H2FrameType::Headers,
                            h2::H2_FLAG_PRIORITY | h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, kStreamId,
                            priority_header_block(kStreamId)));

    REQUIRE(conn.send_headers(3, h2::H2_FLAG_END_HEADERS | h2::H2_FLAG_END_STREAM, request_fields("GET", "/hello")));
    CHECK(h2_status_on(conn, 3) == 200);
    gate->store(true);
    server.stop();
}

TEST_CASE("WS-2.1 h2 extended CONNECT requires Sec-WebSocket-Version: 13", "[review2026][p2]") {
    H2WebSocketServer server;
    next_test::H2Conn conn(server.port);
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS, ws_connect_fields(false)));

    CHECK(read_h2_status(conn) != 200);
}

TEST_CASE("WS-2.4 Upgrade is matched as a token list", "[review2026][p2]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::Server server(std::move(config));
    server.router().route({http::Method::Get, http::Method::Connect}, "/ws", ws_echo);
    REQUIRE(!server.start());

    next_test::H1Conn conn(server.port());
    REQUIRE(conn.valid());
    std::string request = "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: foo, websocket\r\nConnection: Upgrade\r\n"
                          "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ";
    request.append(kWebSocketKey);
    request += "\r\n\r\n";
    REQUIRE(conn.send(request));

    next_test::H1Response response;
    REQUIRE(conn.read_response(false, response));
    CHECK(response.status == 101);

    server.stop();
}

TEST_CASE("WS-2.8 permessage-deflate sees every extension header", "[review2026][p2]") {
    auto request = simple_http::coro_test::make_request(
        "/ws", http::Method::Get,
        {{"sec-websocket-extensions", "foo"},
         {"sec-websocket-extensions", "permessage-deflate; client_no_context_takeover; server_no_context_takeover"}});
    const auto negotiated = simple_http::detail::websocket_negotiate_deflate(*request, true);
    CHECK(negotiated.has_value());
}

TEST_CASE("P1-6 h3 client advertises the response-flow window on bidi_local", "[review2026][p1]") {
    http::h3::H3ClientConfig config;
    const auto qcfg = http::h3::detail::make_h3_client_quic_config(config);
    CHECK(qcfg.initial_max_stream_data_bidi_local == (1u << 20));
}

TEST_CASE("H2-2.5 RST_STREAM keeps the error taxonomy", "[review2026][p2]") {
    const auto rst = [](std::uint32_t code) {
        std::string payload(4, '\0');
        payload[0] = static_cast<char>((code >> 24) & 0xFF);
        payload[1] = static_cast<char>((code >> 16) & 0xFF);
        payload[2] = static_cast<char>((code >> 8) & 0xFF);
        payload[3] = static_cast<char>(code & 0xFF);
        return simple_http::detail::h2_rst_stream_error(payload);
    };
    CHECK(rst(h2::H2_REFUSED_STREAM) == std::errc::connection_refused);
    CHECK(rst(h2::H2_CANCEL) == std::errc::operation_canceled);
    CHECK(rst(h2::H2_ENHANCE_YOUR_CALM) == std::errc::resource_unavailable_try_again);
    CHECK(rst(h2::H2_PROTOCOL_ERROR) == std::errc::protocol_error);
}

TEST_CASE("WS-2.3 accept key matches the RFC 6455 example", "[review2026][p2]") {
    const auto accept = http::websocket_accept_key(kWebSocketKey);
    REQUIRE(accept.has_value());
    CHECK(*accept == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST_CASE("WS-2.5 tunnel drops framing headers from configured headers", "[review2026][p2]") {
    http::WebSocketReverseProxyTarget target;
    target.host = "127.0.0.1";
    target.port = 1;
    target.headers.add("host", "evil.example");
    target.headers.add("content-length", "1");
    target.headers.add("x-ok", "yes");

    auto request = simple_http::coro_test::make_request(
        "/ws", http::Method::Get, {{"host", "front.example"}, {"sec-websocket-key", std::string(kWebSocketKey)}});
    const std::string head =
        simple_http::detail::build_websocket_tunnel_head(*request, target, "/ws", std::string(kWebSocketKey));

    CHECK(head.find("x-ok: yes") != std::string::npos);
    CHECK(head.find("evil.example") == std::string::npos);
    CHECK(head.find("content-length") == std::string::npos);
}

// The h2 writer is a detached task without the session's stop token, so on
// cancellation it can outlive session()'s coroutine frame. The connection must
// own the stream; this releases the write gate after session() completes and
// checks the writer did not observe the stream being destroyed.
TEST_CASE("h2 cancel keeps the session stream alive for the writer", "[review2026][lifetime]") {
    simple_http::review_test::ScriptedStream stream;
    stream.hold_reads = std::make_shared<std::atomic<bool>>(true);
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    auto out = stream.out;
    auto gate = stream.write_gate;
    auto saw_destroyed = stream.writer_saw_destroyed;
    auto writer_exited = stream.writer_exited;
    stream.in = std::string(h2::kH2ClientPreface);

    http::corosio::io_context context{1};
    std::stop_source stop;
    std::atomic<bool> session_done{false};

    http::Router router;
    http::H2Limits limits;
    limits.idle_timeout = std::chrono::milliseconds{0};

    auto session_body = [&]() -> http::Task {
        co_await h2::session(std::move(stream), router, limits, "peer", context);
        session_done = true;
    };
    http::capy::run_async(context.get_executor(), stop.get_token())(session_body());

    auto controller_body = [&]() -> http::Task {
        co_await http::corosio::delay(std::chrono::milliseconds{50}); // writer blocked on the gate
        stop.request_stop();
        co_await http::corosio::delay(std::chrono::milliseconds{100}); // writer observes the token
        gate->store(true);
        co_await http::corosio::delay(std::chrono::milliseconds{20});
        context.stop();
    };
    http::capy::run_async(context.get_executor())(controller_body());

    context.run();

    CHECK(session_done.load());
    CHECK(writer_exited->load());       // the writer exited on cancellation
    CHECK(out->empty());                // it did not write after session() returned
    CHECK_FALSE(saw_destroyed->load()); // and never observed stream destruction
}

TEST_CASE("WS write timeout is independent of the read timeout", "[review2026][ws][lifetime]") {
    simple_http::review_test::ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    http::WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{40};
    options.read_timeout = std::chrono::milliseconds{0}; // must not govern writes
    options.mask_frames = false;
    http::WebSocket ws(http::capy::any_stream(std::move(stream)), options);

    http::corosio::io_context context{1};
    http::Error write_ec{};
    const auto start = std::chrono::steady_clock::now();
    auto task = [&]() -> http::Task {
        write_ec = co_await ws.write_text("x");
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(write_ec == std::errc::timed_out);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds{500});
}

TEST_CASE("WS per-call write timeout overrides the default", "[review2026][ws][lifetime]") {
    simple_http::review_test::ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    http::WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{0}; // disabled by default
    options.mask_frames = false;
    http::WebSocket ws(http::capy::any_stream(std::move(stream)), options);

    http::corosio::io_context context{1};
    http::Error write_ec{};
    auto task = [&]() -> http::Task {
        write_ec = co_await ws.write_text("x", std::chrono::milliseconds{40});
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(write_ec == std::errc::timed_out);
}

TEST_CASE("WS per-call read timeout overrides the default", "[review2026][ws][lifetime]") {
    simple_http::review_test::ScriptedStream stream;
    stream.hold_reads = std::make_shared<std::atomic<bool>>(true);
    http::WebSocketOptions options;
    options.read_timeout = std::chrono::milliseconds{0}; // disabled by default
    options.mask_frames = false;
    http::WebSocket ws(http::capy::any_stream(std::move(stream)), options);

    http::corosio::io_context context{1};
    http::Error read_ec{};
    bool got_message = true;
    auto task = [&]() -> http::Task {
        auto [ec, message] = co_await ws.read(std::chrono::milliseconds{40});
        read_ec = ec;
        got_message = message.has_value();
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(read_ec == std::errc::timed_out);
    CHECK_FALSE(got_message);
}

TEST_CASE("WS write_timeout=0 disables writes without falling back to read_timeout", "[review2026][ws][lifetime]") {
    simple_http::review_test::ScriptedStream stream;
    stream.write_gate = std::make_shared<std::atomic<bool>>(false);
    auto gate = stream.write_gate;
    http::WebSocketOptions options;
    options.write_timeout = std::chrono::milliseconds{0}; // disabled, not read_timeout
    options.read_timeout = std::chrono::milliseconds{10}; // must not be used for writes
    options.mask_frames = false;
    http::WebSocket ws(http::capy::any_stream(std::move(stream)), options);

    http::corosio::io_context context{1};
    http::Error write_ec{};
    bool completed = false;
    auto task = [&]() -> http::Task {
        auto opener = [&]() -> http::Task {
            co_await http::corosio::delay(std::chrono::milliseconds{60});
            gate->store(true);
        };
        http::capy::run_async(context.get_executor())(opener());
        write_ec = co_await ws.write_text("x");
        completed = true;
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(completed);
    CHECK_FALSE(write_ec); // the write waited out the read_timeout and completed
}

TEST_CASE("H2-2.1 open_sse closes its stream on a non-200 response and keeps the session pooled",
          "[review2026][h2-2.1]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().get("/sse", [](http::Request &, http::Response &res) -> http::Task {
        res.status(404).content_type("text/plain");
        co_await res.begin();
        // Larger than the client's flow-control window and never finished: the
        // client returns from open_sse() without reading, so this write parks.
        co_await res.write(std::string(128 * 1024, 'x'));
        co_return;
    });
    REQUIRE(!server.start());

    http::corosio::io_context ioc(1);
    std::error_code sse_ec;
    std::size_t conns_after = 0;
    std::size_t conns_after_shutdown = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.enable_http2 = true;
        http::Client client(ioc, std::move(client_config));
        http::SseOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [ec, sse] =
            co_await client.open_sse("http://127.0.0.1:" + std::to_string(server.port()) + "/sse", std::move(options));
        sse_ec = ec;
        (void)sse;
        co_await http::corosio::delay(std::chrono::milliseconds{200});
        conns_after = server.active_connections();
        client.shutdown();
        co_await http::corosio::delay(std::chrono::milliseconds{200});
        conns_after_shutdown = server.active_connections();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(sse_ec);
    CHECK(conns_after == 1); // the failed stream resets; the shared h2 session stays pooled
    CHECK(conns_after_shutdown == 0);
    server.stop();
}

TEST_CASE("client: open_stream and open_sse multiplex streams on one persistent HTTP/2 session",
          "[review2026][h2][stream][multiplex]") {
    http::ServerConfig config;
    config.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    http::Server server(std::move(config));
    server.router().post("/upload", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(1 << 20);
        if (ec) {
            res.status(400);
            co_await res.send("bad");
            co_return;
        }
        co_await res.send(std::to_string(body.size()));
    });
    server.router().get("/data",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("data-body"); });
    server.router().get("/events", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        co_await res.send("event: tick\ndata: one\n\n");
    });
    server.router().get("/buffered",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("buffered-body"); });
    REQUIRE(!server.start());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string upload_reply;
    std::string data_reply;
    std::string sse_data;
    std::string buffered_reply;
    std::size_t conns = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.enable_http2 = true;
        http::Client client(ioc, client_config);
        const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

        http::StreamOptions upload_options;
        upload_options.method = http::Method::Post;
        upload_options.version = http::HttpVersionPolicy::Http2;
        auto [up_ec, upload] = co_await client.open_stream(base + "/upload", upload_options);
        if (up_ec || !upload) {
            error = up_ec;
            ioc.stop();
            co_return;
        }
        if (auto ec = co_await upload->write("ab"); ec) {
            error = ec;
            ioc.stop();
            co_return;
        }

        // Open and consume a second stream while the upload stream is still
        // open. With one session both share a single TCP connection.
        http::StreamOptions get_options;
        get_options.method = http::Method::Get;
        get_options.version = http::HttpVersionPolicy::Http2;
        auto [get_ec, get] = co_await client.open_stream(base + "/data", get_options);
        if (get_ec || !get) {
            error = get_ec;
            ioc.stop();
            co_return;
        }
        (void)co_await get->finish();
        auto [data_ec, data] = co_await get->read_all(4096);
        if (data_ec) {
            error = data_ec;
            ioc.stop();
            co_return;
        }
        data_reply = std::move(data);

        http::SseOptions sse_options;
        sse_options.version = http::HttpVersionPolicy::Http2;
        auto [sse_ec, sse] = co_await client.open_sse(base + "/events", sse_options);
        if (sse_ec || !sse) {
            error = sse_ec;
            ioc.stop();
            co_return;
        }
        auto [event_ec, event] = co_await sse->read();
        if (event_ec || !event.has_value()) {
            error = event_ec;
            ioc.stop();
            co_return;
        }
        sse_data = event->data;

        auto [buffered_ec, buffered] =
            co_await client.get(base + "/buffered").version(http::HttpVersionPolicy::Http2).send();
        if (buffered_ec) {
            error = buffered_ec;
            ioc.stop();
            co_return;
        }
        buffered_reply = std::move(buffered.body);

        if (auto ec = co_await upload->write("c"); ec) {
            error = ec;
            ioc.stop();
            co_return;
        }
        if (auto ec = co_await upload->finish(); ec) {
            error = ec;
            ioc.stop();
            co_return;
        }
        auto [reply_ec, reply] = co_await upload->read_all(4096);
        if (reply_ec) {
            error = reply_ec;
            ioc.stop();
            co_return;
        }
        upload_reply = std::move(reply);
        conns = server.active_connections();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK_FALSE(error);
    CHECK(upload_reply == "3");
    CHECK(data_reply == "data-body");
    CHECK(sse_data == "one");
    CHECK(buffered_reply == "buffered-body");
    CHECK(conns == 1);
    server.stop();
}

namespace {

namespace corosio = boost::corosio;
using simple_http::detail::H2ClientSession;
using simple_http::detail::H2SessionStreamTransport;
using simple_http::review_test::h2_frame;

std::string mplex_status_block(int status) {
    std::string block;
    h2::hpack_append_literal(block, ":status", std::to_string(status));
    return block;
}

std::string mplex_response_headers(std::uint32_t stream_id, int status, bool end_stream) {
    std::string block = mplex_status_block(status);
    return h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers),
                    static_cast<std::uint8_t>(h2::H2_FLAG_END_HEADERS | (end_stream ? h2::H2_FLAG_END_STREAM : 0)),
                    stream_id, block);
}

std::string mplex_response(std::uint32_t stream_id, int status, std::string_view body) {
    std::string out = mplex_response_headers(stream_id, status, body.empty());
    if (!body.empty()) {
        out += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), h2::H2_FLAG_END_STREAM, stream_id, body);
    }
    return out;
}

bool wire_has_rst(const std::string &wire, std::uint32_t stream_id, std::uint32_t code) {
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader header{};
    while (wire.size() - off >= h2::kH2FrameHeaderSize &&
           h2::parse_frame_header(std::string_view{wire}.substr(off, h2::kH2FrameHeaderSize), header) &&
           wire.size() - off >= h2::kH2FrameHeaderSize + header.length) {
        const std::string_view payload{wire.data() + off + h2::kH2FrameHeaderSize, header.length};
        if (static_cast<h2::H2FrameType>(header.type) == h2::H2FrameType::RstStream && header.stream_id == stream_id &&
            header.length == 4 && h2::read_u32(payload, 0) == code) {
            return true;
        }
        off += h2::kH2FrameHeaderSize + header.length;
    }
    return false;
}

bool wire_has_window_update(const std::string &wire, std::uint32_t stream_id, std::uint32_t increment) {
    std::size_t off = h2::kH2ClientPreface.size();
    h2::H2FrameHeader header{};
    while (wire.size() - off >= h2::kH2FrameHeaderSize &&
           h2::parse_frame_header(std::string_view{wire}.substr(off, h2::kH2FrameHeaderSize), header) &&
           wire.size() - off >= h2::kH2FrameHeaderSize + header.length) {
        const std::string_view payload{wire.data() + off + h2::kH2FrameHeaderSize, header.length};
        if (static_cast<h2::H2FrameType>(header.type) == h2::H2FrameType::WindowUpdate &&
            header.stream_id == stream_id && header.length == 4 && h2::read_u32(payload, 0) == increment) {
            return true;
        }
        off += h2::kH2FrameHeaderSize + header.length;
    }
    return false;
}

http::capy::task<std::string>
read_transport_all(const std::shared_ptr<simple_http::detail::H2SessionStreamTransport> &transport, http::Error &ec) {
    std::string body;
    for (;;) {
        auto [chunk_ec, chunk] = co_await transport->read_body();
        if (chunk_ec) {
            ec = chunk_ec;
            co_return body;
        }
        if (chunk.eof) {
            co_return body;
        }
        body += chunk.data;
    }
}

} // namespace

TEST_CASE("client: a malformed h2 response resets only its stream", "[review2026][h2][stream][multiplex]") {
    simple_http::review_test::ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto out = scripted.out;
    auto feed = scripted.feed;

    corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error bad_ec{};
    http::Error good_ec{};
    int good_status = 0;
    std::string good_body;
    auto task = [&]() -> http::Task {
        auto bad = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/bad", http::StreamOptions{},
                                                              config, true);
        auto good = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/good",
                                                               http::StreamOptions{}, config, true);
        if (const auto ec = co_await bad->start(context)) {
            bad_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await good->start(context)) {
            bad_ec = ec;
            context.stop();
            co_return;
        }
        std::string bad_block = mplex_status_block(200);
        h2::hpack_append_literal(bad_block, "X-Bad", "v");
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Headers), h2::H2_FLAG_END_HEADERS, 1, bad_block);
        frames += mplex_response(3, 200, "good");
        *feed += frames;

        bad_ec = co_await bad->read_head();
        good_ec = co_await good->read_head();
        if (!good_ec) {
            good_status = good->head().status;
            good_body = co_await read_transport_all(good, good_ec);
        }
        co_await corosio::delay(std::chrono::milliseconds{5});
        bad->close();
        good->close();
        session->close();
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(bad_ec == std::make_error_code(std::errc::protocol_error));
    CHECK(good_ec == http::Error{});
    CHECK(good_status == 200);
    CHECK(good_body == "good");
    CHECK(wire_has_rst(*out, 1, h2::H2_PROTOCOL_ERROR));
    CHECK_FALSE(wire_has_rst(*out, 3, h2::H2_PROTOCOL_ERROR));
}

TEST_CASE("client: one h2 stream's timeout does not affect its siblings", "[review2026][h2][stream][multiplex]") {
    simple_http::review_test::ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto out = scripted.out;
    auto feed = scripted.feed;

    corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error bad_ec{};
    http::Error good_ec{};
    http::Error third_ec{};
    std::string third_body;
    auto task = [&]() -> http::Task {
        http::StreamOptions timeout_options;
        timeout_options.request_timeout = std::chrono::milliseconds{60};
        auto bad = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/hang", timeout_options,
                                                              config, true);
        auto good = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/good",
                                                               http::StreamOptions{}, config, true);
        if (const auto ec = co_await bad->start(context)) {
            bad_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await good->start(context)) {
            bad_ec = ec;
            context.stop();
            co_return;
        }
        *feed += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        *feed += mplex_response(3, 200, "good");
        good_ec = co_await good->read_head();
        if (!good_ec) {
            (void)co_await read_transport_all(good, good_ec);
        }
        bad_ec = co_await bad->read_head();
        co_await corosio::delay(std::chrono::milliseconds{5});

        // The session survives the timed-out stream: a fresh stream still works.
        auto third = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/third",
                                                                http::StreamOptions{}, config, true);
        if (const auto ec = co_await third->start(context)) {
            third_ec = ec;
        } else {
            *feed += mplex_response(5, 200, "third");
            third_ec = co_await third->read_head();
            if (!third_ec) {
                third_body = co_await read_transport_all(third, third_ec);
            }
            third->close();
        }
        bad->close();
        good->close();
        co_await corosio::delay(std::chrono::milliseconds{5});
        session->close();
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(bad_ec == std::make_error_code(std::errc::timed_out));
    CHECK(good_ec == http::Error{});
    CHECK(third_ec == http::Error{});
    CHECK(third_body == "third");
    CHECK(wire_has_rst(*out, 1, h2::H2_CANCEL));
    CHECK_FALSE(wire_has_rst(*out, 3, h2::H2_CANCEL));
}

TEST_CASE("client: a slow h2 stream does not block siblings and returns stream credit on consume",
          "[review2026][h2][stream][multiplex]") {
    simple_http::review_test::ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto out = scripted.out;
    auto feed = scripted.feed;

    corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error slow_ec{};
    http::Error fast_ec{};
    std::string fast_body;
    std::size_t first_chunk = 0;
    bool connection_credit = false;
    bool stream_credit_before_consume = true;
    bool stream_credit_after_consume = false;
    auto task = [&]() -> http::Task {
        auto slow = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/slow",
                                                               http::StreamOptions{}, config, true);
        auto fast = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/fast",
                                                               http::StreamOptions{}, config, true);
        if (const auto ec = co_await slow->start(context)) {
            slow_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await fast->start(context)) {
            slow_ec = ec;
            context.stop();
            co_return;
        }
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += mplex_response_headers(1, 200, false);
        constexpr std::size_t frame_size = 16384;
        for (std::size_t sent = 0; sent < 65535; sent += frame_size) {
            const std::size_t n = std::min(frame_size, std::size_t{65535} - sent);
            frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Data), 0, 1, std::string(n, 's'));
        }
        frames += mplex_response(3, 200, "fast");
        *feed += frames;

        fast_ec = co_await fast->read_head();
        if (!fast_ec) {
            fast_body = co_await read_transport_all(fast, fast_ec);
        }
        co_await corosio::delay(std::chrono::milliseconds{5});
        // Connection-level credit is returned on arrival; stream 1 credit waits
        // for the application to consume the queued DATA.
        connection_credit = wire_has_window_update(*out, 0, static_cast<std::uint32_t>(frame_size));
        stream_credit_before_consume = wire_has_window_update(*out, 1, static_cast<std::uint32_t>(frame_size));

        slow_ec = co_await slow->read_head();
        if (!slow_ec) {
            auto [chunk_ec, chunk] = co_await slow->read_body();
            slow_ec = chunk_ec;
            first_chunk = chunk.data.size();
        }
        co_await corosio::delay(std::chrono::milliseconds{5});
        stream_credit_after_consume = wire_has_window_update(*out, 1, static_cast<std::uint32_t>(first_chunk));
        slow->close();
        fast->close();
        session->close();
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(slow_ec == http::Error{});
    CHECK(fast_ec == http::Error{});
    CHECK(fast_body == "fast");
    CHECK(first_chunk == 16384);
    CHECK(connection_credit);
    CHECK_FALSE(stream_credit_before_consume);
    CHECK(stream_credit_after_consume);
}

TEST_CASE("client: GOAWAY fails only streams above last-stream-id", "[review2026][h2][stream][multiplex]") {
    simple_http::review_test::ScriptedStream scripted;
    scripted.hold_reads->store(true);
    auto feed = scripted.feed;

    corosio::io_context context{1};
    http::ClientConfig config;
    auto session = std::make_shared<H2ClientSession>(
        context, std::make_unique<http::capy::any_stream>(std::move(scripted)), config, "example.com", "http");
    session->start();

    http::Error keep_ec{};
    http::Error drop_ec{};
    http::Error new_ec{};
    std::string keep_body;
    auto task = [&]() -> http::Task {
        auto keep = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/keep",
                                                               http::StreamOptions{}, config, true);
        auto drop = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/drop",
                                                               http::StreamOptions{}, config, true);
        if (const auto ec = co_await keep->start(context)) {
            keep_ec = ec;
            context.stop();
            co_return;
        }
        if (const auto ec = co_await drop->start(context)) {
            keep_ec = ec;
            context.stop();
            co_return;
        }
        std::string goaway;
        h2::append_u32(goaway, 1); // last-stream-id: stream 1 may finish, stream 3 is refused
        h2::append_u32(goaway, h2::H2_NO_ERROR);
        std::string frames = h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Settings), 0, 0, {});
        frames += h2_frame(static_cast<std::uint8_t>(h2::H2FrameType::Goaway), 0, 0, goaway);
        frames += mplex_response(1, 200, "keep");
        *feed += frames;

        drop_ec = co_await drop->read_head();
        keep_ec = co_await keep->read_head();
        if (!keep_ec) {
            keep_body = co_await read_transport_all(keep, keep_ec);
        }
        auto fresh = std::make_shared<H2SessionStreamTransport>(session, http::Method::Get, "/new",
                                                                http::StreamOptions{}, config, true);
        new_ec = co_await fresh->start(context);
        keep->close();
        drop->close();
        fresh->close();
        session->close();
        context.stop();
    };
    http::capy::run_async(context.get_executor())(task());
    context.run();

    CHECK(keep_ec == http::Error{});
    CHECK(keep_body == "keep");
    CHECK(drop_ec == std::make_error_code(std::errc::connection_reset));
    CHECK(new_ec == std::make_error_code(std::errc::connection_reset));
}

TEST_CASE("client: TLS ALPN h2 streaming multiplexes and keep_alive=false stays dedicated",
          "[review2026][h2][stream][multiplex][tls]") {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    http::TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    tls.alpn_http2 = true;
    config.tls = std::move(tls);
    http::Server server{std::move(config)};
    server.router().get("/data",
                        [](http::Request &, http::Response &res) -> http::Task { co_await res.send("data-body"); });
    server.router().get("/events", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        co_await res.send("data: one\n\n");
    });
    REQUIRE(!server.start());
    const std::string base = "https://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error shared_ec{};
    http::Error dedicated_ec{};
    std::string first_body;
    std::string dedicated_first_body;
    std::string second_body;
    std::string sse_data;
    std::size_t shared_conns = 0;
    std::size_t dedicated_conns = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.verify_peer = false;
        client_config.enable_http2 = true;
        http::Client client(ioc, client_config);
        http::StreamOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [ec1, first] = co_await client.open_stream(base + "/data", options);
        if (ec1 || !first) {
            shared_ec = ec1;
            ioc.stop();
            co_return;
        }
        (void)co_await first->finish();
        auto [b1_ec, b1] = co_await first->read_all(4096);
        shared_ec = b1_ec;
        first_body = std::move(b1);
        http::SseOptions sse_options;
        sse_options.version = http::HttpVersionPolicy::Http2;
        auto [sse_ec, sse] = co_await client.open_sse(base + "/events", sse_options);
        if (shared_ec || sse_ec || !sse) {
            shared_ec = shared_ec ? shared_ec : sse_ec;
            ioc.stop();
            co_return;
        }
        auto [ev_ec, ev] = co_await sse->read();
        if (ev_ec || !ev.has_value()) {
            shared_ec = ev_ec;
            ioc.stop();
            co_return;
        }
        sse_data = ev->data;
        shared_conns = server.active_connections();

        http::ClientConfig dedicated_config;
        dedicated_config.verify_peer = false;
        dedicated_config.enable_http2 = true;
        dedicated_config.keep_alive = false;
        http::Client dedicated(ioc, dedicated_config);
        auto [d1_ec, d1] = co_await dedicated.open_stream(base + "/data", options);
        if (d1_ec || !d1) {
            dedicated_ec = d1_ec;
            ioc.stop();
            co_return;
        }
        (void)co_await d1->finish();
        auto [db1_ec, db1] = co_await d1->read_all(4096);
        dedicated_ec = db1_ec;
        dedicated_first_body = std::move(db1);
        auto [d2_ec, d2] = co_await dedicated.open_stream(base + "/data", options);
        if (dedicated_ec || d2_ec || !d2) {
            dedicated_ec = dedicated_ec ? dedicated_ec : d2_ec;
            ioc.stop();
            co_return;
        }
        (void)co_await d2->finish();
        auto [db2_ec, db2] = co_await d2->read_all(4096);
        if (db2_ec) {
            dedicated_ec = db2_ec;
        } else {
            second_body = std::move(db2);
        }
        dedicated_conns = server.active_connections();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(shared_ec == http::Error{});
    CHECK(dedicated_ec == http::Error{});
    CHECK(first_body == "data-body");
    CHECK(dedicated_first_body == "data-body");
    CHECK(second_body == "data-body");
    CHECK(sse_data == "one");
    CHECK(shared_conns == 1);    // the multiplexed client holds one connection
    CHECK(dedicated_conns == 3); // shared + the two dedicated streams
    server.stop();
}

TEST_CASE("client: shutdown fails active multiplexed streams and closes the session",
          "[review2026][h2][stream][multiplex][shutdown]") {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    config.h2_only = true;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::Server server{std::move(config)};
    server.router().post("/upload", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(1 << 20);
        (void)body;
        if (!ec) {
            (void)co_await res.send("done");
        }
    });
    server.router().get("/events", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        if (co_await res.begin()) {
            co_return;
        }
        for (int i = 0; i < 1000; ++i) {
            if (co_await res.write("data: tick\n\n")) {
                co_return;
            }
            co_await corosio::delay(std::chrono::milliseconds{10});
        }
        (void)co_await res.finish();
    });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error setup_ec{};
    http::Error upload_ec{};
    http::Error sse_ec{};
    std::size_t conns_after = 1;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.enable_http2 = true;
        http::Client client(ioc, client_config);
        http::StreamOptions upload_options;
        upload_options.method = http::Method::Post;
        upload_options.version = http::HttpVersionPolicy::Http2;
        auto [up_ec, upload] = co_await client.open_stream(base + "/upload", upload_options);
        if (up_ec || !upload) {
            setup_ec = up_ec;
            ioc.stop();
            co_return;
        }
        if (const auto ec = co_await upload->write("abc"); ec) {
            setup_ec = ec;
            ioc.stop();
            co_return;
        }
        http::SseOptions sse_options;
        sse_options.version = http::HttpVersionPolicy::Http2;
        auto [ev_ec, sse] = co_await client.open_sse(base + "/events", sse_options);
        if (ev_ec || !sse) {
            setup_ec = ev_ec;
            ioc.stop();
            co_return;
        }
        auto [first_ec, first] = co_await sse->read();
        if (first_ec || !first.has_value()) {
            setup_ec = first_ec;
            ioc.stop();
            co_return;
        }

        client.shutdown();
        upload_ec = co_await upload->write("x");
        for (int i = 0; i < 100; ++i) {
            auto [ec, event] = co_await sse->read();
            (void)event;
            if (ec) {
                sse_ec = ec;
                break;
            }
        }
        // The streams must be released for the closed session to drop its socket.
        upload.reset();
        sse.reset();
        co_await corosio::delay(std::chrono::milliseconds{200});
        conns_after = server.active_connections();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(setup_ec == http::Error{});
    CHECK(upload_ec != http::Error{});
    CHECK(sse_ec != http::Error{});
    CHECK(conns_after == 0);
    server.stop();
}

TEST_CASE("client: h1 streaming reuses idle pooled connections", "[review2026][h1][stream][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().post("/stream", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(1 << 20);
        if (ec) {
            res.status(400);
            co_await res.send("bad");
            co_return;
        }
        co_await res.send("stream:" + body);
    });
    server.router().get("/events", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        co_await res.send("data: one\n\n");
    });
    server.router().get("/close", [](http::Request &, http::Response &res) -> http::Task {
        res.header("connection", "close");
        co_await res.send("closed");
    });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string first_body;
    std::string second_body;
    std::string third_body;
    std::string sse_data;
    int accepted_after_stream = 0;
    int accepted_after_sse = 0;
    int accepted_after_close = 0;
    int accepted_after_next = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        http::Client client(ioc, client_config);
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->write("abc");
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            first_body = std::move(body);
        }
        accepted_after_stream = accepted.load();
        {
            http::SseOptions options;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, sse] = co_await client.open_sse(base + "/events", options);
            if (ec || !sse) {
                error = ec;
                ioc.stop();
                co_return;
            }
            auto [ev_ec, ev] = co_await sse->read();
            if (ev_ec || !ev.has_value()) {
                error = ev_ec;
                ioc.stop();
                co_return;
            }
            sse_data = ev->data;
        }
        accepted_after_sse = accepted.load();
        {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/close", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            second_body = std::move(body);
        }
        accepted_after_close = accepted.load();
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            third_body = std::move(body);
        }
        accepted_after_next = accepted.load();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(first_body == "stream:abc");
    CHECK(sse_data == "one");
    CHECK(second_body == "closed");
    CHECK(third_body == "stream:");
    CHECK(accepted_after_stream == 1);
    CHECK(accepted_after_sse == 1);
    CHECK(accepted_after_close == 1);
    CHECK(accepted_after_next == 2);
    server.stop();
}

TEST_CASE("client: h1 streaming does not reuse disabled or incomplete connections", "[review2026][h1][stream][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().post("/stream", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, body] = co_await req.body().read_all(1 << 20);
        if (ec) {
            co_return;
        }
        co_await res.send(body);
    });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    int accepted_after_disabled = 0;
    int accepted_after_abandoned = 0;
    int accepted_after_fresh = 0;
    auto task = [&]() -> http::Task {
        {
            http::ClientConfig client_config;
            client_config.keep_alive = false;
            http::Client client(ioc, client_config);
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->write("abc");
            (void)co_await stream->finish();
            (void)co_await stream->read_all(4096);
        }
        accepted_after_disabled = accepted.load();
        {
            http::ClientConfig client_config;
            http::Client client(ioc, client_config);
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            // Destroy without finishing the chunked request: not reusable.
            stream.reset();
        }
        co_await http::corosio::delay(std::chrono::milliseconds{100});
        accepted_after_abandoned = accepted.load();
        {
            http::ClientConfig client_config;
            http::Client client(ioc, client_config);
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->write("x");
            (void)co_await stream->finish();
            (void)co_await stream->read_all(4096);
        }
        co_await http::corosio::delay(std::chrono::milliseconds{100});
        accepted_after_fresh = accepted.load();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(accepted_after_disabled == 1);
    CHECK(accepted_after_abandoned == 2);
    CHECK(accepted_after_fresh == 3);
    server.stop();
}

TEST_CASE("client: idle h1 streaming connections expire and are redialed", "[review2026][h1][stream][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    int accepted_after_idle = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.idle_connection_timeout = std::chrono::milliseconds{80};
        http::Client client(ioc, client_config);
        for (int i = 0; i < 2; ++i) {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/x", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            if (i == 0) {
                co_await http::corosio::delay(std::chrono::milliseconds{400});
            }
        }
        accepted_after_idle = accepted.load();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(accepted_after_idle == 2);
    server.stop();
}

TEST_CASE("H2-2.6 declared body over the cap answers 413 then NO_ERROR", "[review2026][h2][h2-2.6]") {
    H2BodyLimitServer server;
    next_test::H2Conn conn(server.port);
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS,
                              {{":method", "POST"},
                               {":path", "/"},
                               {":scheme", "http"},
                               {":authority", "localhost"},
                               {"content-length", "2048"}}));

    const H2Reject result = read_h2_reject(conn);
    CHECK(result.status == 413);
    CHECK(result.end_stream);
    CHECK(result.got_rst);
    CHECK(result.rst_code == h2::H2_NO_ERROR);
}

TEST_CASE("H2-2.6 undeclared body over the cap answers 413 then NO_ERROR", "[review2026][h2][h2-2.6]") {
    H2BodyLimitServer server;
    next_test::H2Conn conn(server.port);
    REQUIRE(conn.valid());
    REQUIRE(conn.handshake());
    REQUIRE(conn.send_headers(kStreamId, h2::H2_FLAG_END_HEADERS,
                              {{":method", "POST"}, {":path", "/"}, {":scheme", "http"}, {":authority", "localhost"}}));
    REQUIRE(conn.send_frame(h2::H2FrameType::Data, 0, kStreamId, std::string(2048, 'x')));

    const H2Reject result = read_h2_reject(conn);
    CHECK(result.status == 413);
    CHECK(result.end_stream);
    CHECK(result.got_rst);
    CHECK(result.rst_code == h2::H2_NO_ERROR);
}

TEST_CASE("H3-2.2 early stream data is buffered until nghttp3 exists", "[review2026][h3]") {
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
    http::corosio::io_context ioc(1);
    auto exchange =
        std::make_shared<http::h3::detail::Exchange>(ioc, http::h3::H3ClientConfig{}, http::h3::H3Request{});
    const std::string settings(13, 's');
    exchange->on_stream_data(
        0, 3, http::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t *>(settings.data()), settings.size()});
    CHECK(exchange->pending_stream_bytes() == settings.size());

    // A finished exchange returns the credit instead of growing the buffer.
    exchange->shutdown();
    CHECK(exchange->pending_stream_bytes() == 0);
#else
    SUCCEED("HTTP/3 disabled");
#endif
}

TEST_CASE("H2 P3 HPACK rejects an overlong integer", "[review2026][p3]") {
    std::string block(10, static_cast<char>(0xFF));
    block.back() = '\x01';
    h2::HpackDecoder decoder;
    std::vector<h2::HpackHeader> fields;
    CHECK_FALSE(decoder.decode(block, fields));
}

TEST_CASE("client: h1 sse timeout must not return a half-read connection to the pool", "[review2026][h1][sse][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/sse", [](http::Request &, http::Response &res) -> http::Task {
        res.content_type("text/event-stream");
        co_await res.begin();
        co_await res.write("data: one\n\n");
        co_await http::corosio::delay(std::chrono::milliseconds{500});
        co_await res.finish("data: two\n\n");
    });
    server.router().post("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    http::Error read_timeout_ec{};
    http::Error repeat_error_ec{};
    http::Error second_ec{};
    std::string second_body;
    int accepted_after_sse = 0;
    int accepted_after_second = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        http::Client client(ioc, client_config);
        {
            http::SseOptions options;
            options.version = http::HttpVersionPolicy::Http11;
            options.request_timeout = std::chrono::milliseconds{200};
            auto [ec, sse] = co_await client.open_sse(base + "/sse", options);
            if (ec || !sse) {
                error = ec;
                ioc.stop();
                co_return;
            }
            auto [ev_ec, ev] = co_await sse->read();
            if (ev_ec || !ev.has_value()) {
                error = ev_ec;
                ioc.stop();
                co_return;
            }
            auto [timeout_ec, more] = co_await sse->read();
            read_timeout_ec = timeout_ec;
            auto [again_ec, again] = co_await sse->read();
            repeat_error_ec = again_ec;
            sse.reset();
        }
        accepted_after_sse = accepted.load();
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/x", options);
            if (ec || !stream) {
                second_ec = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            second_ec = read_ec;
            second_body = std::move(body);
        }
        accepted_after_second = accepted.load();
        co_await http::corosio::delay(std::chrono::milliseconds{600});
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(read_timeout_ec == std::errc::timed_out);
    CHECK(repeat_error_ec == std::errc::timed_out);
    CHECK(accepted_after_sse == 1);
    CHECK(second_ec == http::Error{});
    CHECK(second_body == "ok");
    CHECK(accepted_after_second == 2);
    server.stop();
}

TEST_CASE("client: h1 streaming must not reuse a connection after an early final response to expect-continue",
          "[review2026][h1][stream][pool]") {
    struct RawServer {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::atomic<int> accepted{0};
        std::atomic<bool> reused_old{false};
        std::atomic<bool> stop{false};
        std::thread thread;

        RawServer() {
            listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            REQUIRE(listen_fd >= 0);
            int reuse = 1;
            (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = 0;
            (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
            REQUIRE(::listen(listen_fd, 4) == 0);
            socklen_t length = sizeof(address);
            REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
            port = ntohs(address.sin_port);
            thread = std::thread([this] { run(); });
        }
        ~RawServer() {
            stop.store(true);
            if (thread.joinable()) {
                thread.join();
            }
            if (listen_fd >= 0) {
                ::close(listen_fd);
            }
        }
        RawServer(const RawServer &) = delete;
        RawServer &operator=(const RawServer &) = delete;

        static void send_all(int fd, std::string_view bytes) {
            while (!bytes.empty()) {
                const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
                if (n <= 0) {
                    return;
                }
                bytes.remove_prefix(static_cast<std::size_t>(n));
            }
        }
        void run() {
            while (!stop.load()) {
                pollfd p{listen_fd, POLLIN, 0};
                if (::poll(&p, 1, 50) <= 0) {
                    continue;
                }
                const int fd = ::accept(listen_fd, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                const int index = accepted.fetch_add(1);
                handle(fd, index);
                ::close(fd);
            }
        }
        void handle(int fd, int index) {
            std::string request;
            char buffer[4096];
            while (request.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) {
                    return;
                }
                request.append(buffer, static_cast<std::size_t>(n));
            }
            if (index == 0) {
                // Final response without consuming the chunked request body.
                send_all(fd,
                         "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 3\r\nConnection: keep-alive\r\n\r\nbad");
                timeval timeout{0, 200000};
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                std::string seen;
                char extra[1024];
                while (seen.find("/next") == std::string::npos) {
                    const ssize_t n = ::recv(fd, extra, sizeof(extra), 0);
                    if (n <= 0) {
                        break;
                    }
                    seen.append(extra, static_cast<std::size_t>(n));
                }
                if (seen.find("/next") != std::string::npos) {
                    reused_old.store(true);
                }
            } else {
                // Wait for the chunked request terminator so closing after the
                // response cannot RST the client's still-in-flight request body.
                timeval timeout{0, 200000};
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                while (request.find("0\r\n\r\n") == std::string::npos) {
                    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                    if (n <= 0) {
                        break;
                    }
                    request.append(buffer, static_cast<std::size_t>(n));
                }
                send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            }
        }
    };

    RawServer server;
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    http::corosio::io_context ioc(1);
    http::Error error{};
    http::Error second_ec{};
    std::string first_body;
    std::string second_body;
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            options.auto_expect_continue = true;
            options.expect_continue_timeout = std::chrono::milliseconds{1000};
            auto [ec, stream] = co_await client.open_stream(base + "/early", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->write("abc");
            auto [read_ec, body] = co_await stream->read_all(4096);
            error = read_ec;
            first_body = std::move(body);
            stream.reset();
        }
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            options.request_timeout = std::chrono::milliseconds{2000};
            auto [ec, stream] = co_await client.open_stream(base + "/next", options);
            if (ec || !stream) {
                second_ec = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            second_ec = read_ec;
            second_body = std::move(body);
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(first_body == "bad");
    CHECK(second_ec == http::Error{});
    CHECK(second_body == "ok");
    CHECK(server.accepted.load() == 2);
    CHECK_FALSE(server.reused_old.load());
}

TEST_CASE("client: h1 streaming decode failure must not return the connection to the pool",
          "[review2026][h1][stream][pool]") {
    struct RawServer {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::atomic<int> accepted{0};
        std::atomic<bool> reused_old{false};
        std::atomic<bool> stop{false};
        std::thread thread;

        RawServer() {
            listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            REQUIRE(listen_fd >= 0);
            int reuse = 1;
            (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = 0;
            (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
            REQUIRE(::listen(listen_fd, 4) == 0);
            socklen_t length = sizeof(address);
            REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
            port = ntohs(address.sin_port);
            thread = std::thread([this] { run(); });
        }
        ~RawServer() {
            stop.store(true);
            if (thread.joinable()) {
                thread.join();
            }
            if (listen_fd >= 0) {
                ::close(listen_fd);
            }
        }
        RawServer(const RawServer &) = delete;
        RawServer &operator=(const RawServer &) = delete;

        static void send_all(int fd, std::string_view bytes) {
            while (!bytes.empty()) {
                const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
                if (n <= 0) {
                    return;
                }
                bytes.remove_prefix(static_cast<std::size_t>(n));
            }
        }
        void run() {
            while (!stop.load()) {
                pollfd p{listen_fd, POLLIN, 0};
                if (::poll(&p, 1, 50) <= 0) {
                    continue;
                }
                const int fd = ::accept(listen_fd, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                const int index = accepted.fetch_add(1);
                handle(fd, index);
                ::close(fd);
            }
        }
        void handle(int fd, int index) {
            std::string request;
            char buffer[4096];
            while (request.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) {
                    return;
                }
                request.append(buffer, static_cast<std::size_t>(n));
            }
            if (index == 0) {
                // Self-delimited body with a truncated gzip payload; the wire
                // framing completes but decoding fails.
                std::string response = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: 4\r\n"
                                       "Connection: keep-alive\r\n\r\n";
                response.append("\x1f\x8b\x08\x00", 4);
                send_all(fd, response);
                timeval timeout{0, 200000};
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                std::string seen;
                char extra[1024];
                while (seen.find("/next") == std::string::npos) {
                    const ssize_t n = ::recv(fd, extra, sizeof(extra), 0);
                    if (n <= 0) {
                        break;
                    }
                    seen.append(extra, static_cast<std::size_t>(n));
                }
                if (seen.find("/next") != std::string::npos) {
                    reused_old.store(true);
                }
            } else {
                timeval timeout{0, 200000};
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                while (request.find("0\r\n\r\n") == std::string::npos) {
                    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                    if (n <= 0) {
                        break;
                    }
                    request.append(buffer, static_cast<std::size_t>(n));
                }
                send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            }
        }
    };

    RawServer server;
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    http::corosio::io_context ioc(1);
    http::Error first_ec{};
    http::Error second_ec{};
    std::string second_body;
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            options.auto_decompress = true;
            auto [ec, stream] = co_await client.open_stream(base + "/gz", options);
            if (ec || !stream) {
                first_ec = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            first_ec = read_ec;
            stream.reset();
        }
        {
            http::StreamOptions options;
            options.method = http::Method::Post;
            options.version = http::HttpVersionPolicy::Http11;
            options.request_timeout = std::chrono::milliseconds{2000};
            auto [ec, stream] = co_await client.open_stream(base + "/next", options);
            if (ec || !stream) {
                second_ec = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            second_ec = read_ec;
            second_body = std::move(body);
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(first_ec == std::errc::protocol_error);
    CHECK(second_ec == http::Error{});
    CHECK(second_body == "ok");
    CHECK(server.accepted.load() == 2);
    CHECK_FALSE(server.reused_old.load());
}

TEST_CASE("client: h1 streaming retry keeps the original request_timeout budget", "[review2026][h1][stream][pool]") {
    struct RawServer {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::atomic<bool> stop{false};
        std::atomic<int> accepted{0};
        std::thread thread;

        RawServer() {
            listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            REQUIRE(listen_fd >= 0);
            int reuse = 1;
            (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = 0;
            (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
            REQUIRE(::listen(listen_fd, 4) == 0);
            socklen_t length = sizeof(address);
            REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
            port = ntohs(address.sin_port);
            thread = std::thread([this] { run(); });
        }
        ~RawServer() {
            stop.store(true);
            if (thread.joinable()) {
                thread.join();
            }
            if (listen_fd >= 0) {
                ::close(listen_fd);
            }
        }
        RawServer(const RawServer &) = delete;
        RawServer &operator=(const RawServer &) = delete;

        static void send_all(int fd, std::string_view bytes) {
            while (!bytes.empty()) {
                const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
                if (n <= 0) {
                    return;
                }
                bytes.remove_prefix(static_cast<std::size_t>(n));
            }
        }
        static bool read_until(int fd, std::string &seen, std::string_view needle) {
            char buffer[4096];
            while (seen.find(needle) == std::string::npos) {
                const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) {
                    return false;
                }
                seen.append(buffer, static_cast<std::size_t>(n));
            }
            return true;
        }
        void run() {
            int index = 0;
            while (!stop.load()) {
                pollfd p{listen_fd, POLLIN, 0};
                if (::poll(&p, 1, 50) <= 0) {
                    continue;
                }
                const int fd = ::accept(listen_fd, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                accepted.fetch_add(1);
                handle(fd, index++);
                ::close(fd);
            }
        }
        void handle(int fd, int index) {
            timeval timeout{0, 200000};
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            std::string seen;
            if (index == 0) {
                if (!read_until(fd, seen, "\r\n\r\n")) {
                    return;
                }
                send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 10\r\n"
                             "Connection: keep-alive\r\n\r\ndata: ok\n\n");
                if (!read_until(fd, seen, "/next")) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{150});
                return;
            }
            if (!read_until(fd, seen, "\r\n\r\n")) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{150});
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 10\r\n"
                         "Connection: close\r\n\r\ndata: ok\n\n");
        }
    };

    RawServer server;
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    http::corosio::io_context ioc(1);
    http::Error first_ec{};
    http::Error second_ec{};
    const auto started = std::chrono::steady_clock::now();
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        {
            http::SseOptions options;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, sse] = co_await client.open_sse(base + "/first", options);
            if (ec || !sse) {
                first_ec = ec;
                ioc.stop();
                co_return;
            }
            auto [ev_ec, ev] = co_await sse->read();
            if (ev_ec) {
                first_ec = ev_ec;
                ioc.stop();
                co_return;
            }
            auto [end_ec, end] = co_await sse->read();
            if (end_ec) {
                first_ec = end_ec;
            }
        }
        {
            http::SseOptions options;
            options.version = http::HttpVersionPolicy::Http11;
            options.request_timeout = std::chrono::milliseconds{200};
            auto [ec, sse] = co_await client.open_sse(base + "/next", options);
            second_ec = ec;
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

    CHECK(first_ec == http::Error{});
    CHECK(second_ec == std::errc::timed_out);
    // The stale reused connection failed after ~150ms; the retry dial must
    // actually happen and inherit the remaining budget (~50ms), not reset it.
    CHECK(server.accepted.load() == 2);
    CHECK(elapsed >= std::chrono::milliseconds{190});
    CHECK(elapsed < std::chrono::milliseconds{290});
}

TEST_CASE("client: h1 streaming pools the ALPN http/1.1 fallback connection", "[review2026][h1][stream][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    listener.tls = std::move(tls);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "https://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string first_body;
    std::string second_body;
    int accepted_after_first = 0;
    int accepted_after_second = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.verify_peer = false;
        client_config.enable_http2 = true;
        http::Client client(ioc, client_config);
        for (int i = 0; i < 2; ++i) {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Auto;
            auto [ec, stream] = co_await client.open_stream(base + "/x", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            if (i == 0) {
                first_body = std::move(body);
                accepted_after_first = accepted.load();
            } else {
                second_body = std::move(body);
                accepted_after_second = accepted.load();
            }
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(first_body == "ok");
    CHECK(second_body == "ok");
    CHECK(accepted_after_first == 1);
    CHECK(accepted_after_second == 1);
    server.stop();
}

TEST_CASE("client: h1 streaming and send pools share max_connections_per_host", "[review2026][h1][stream][pool]") {
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/slow", [](http::Request &, http::Response &res) -> http::Task {
        co_await http::corosio::delay(std::chrono::milliseconds{300});
        co_await res.send("slow");
    });
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error send_ec{};
    http::Error stream_ec{};
    std::atomic<bool> send_finished{false};
    std::atomic<bool> stream_opened_after_send{false};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.max_connections_per_host = 1;
        http::Client client(ioc, client_config);
        http::capy::async_event done;
        int remaining = 2;
        const auto finish_task = [&] {
            if (--remaining == 0) {
                done.set();
            }
        };
        auto slow = [&]() -> http::Task {
            auto [ec, response] = co_await client.get(base + "/slow").send();
            send_ec = ec;
            send_finished.store(true);
            finish_task();
        };
        auto stream = [&]() -> http::Task {
            co_await http::corosio::delay(std::chrono::milliseconds{50});
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, st] = co_await client.open_stream(base + "/x", options);
            stream_ec = ec;
            stream_opened_after_send.store(send_finished.load());
            if (!ec && st) {
                (void)co_await st->finish();
                auto [read_ec, body] = co_await st->read_all(4096);
                if (read_ec) {
                    stream_ec = read_ec;
                }
            }
            finish_task();
        };
        http::capy::run_async(ioc.get_executor())(slow());
        http::capy::run_async(ioc.get_executor())(stream());
        co_await done.wait();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(send_ec == http::Error{});
    CHECK(stream_ec == http::Error{});
    CHECK(stream_opened_after_send.load());
    server.stop();
}

TEST_CASE("client: h1 streaming reuses pooled TLS connections", "[review2026][h1][stream][pool][tls]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    http::TlsConfig tls;
    tls.certificate_chain_file = "test/tls_certificates/server_cert.pem";
    tls.private_key_file = "test/tls_certificates/server_key.pem";
    listener.tls = std::move(tls);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "https://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string first_body;
    std::string second_body;
    int accepted_after_first = 0;
    int accepted_after_second = 0;
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.verify_peer = false;
        http::Client client(ioc, client_config);
        for (int i = 0; i < 2; ++i) {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/x", options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            if (i == 0) {
                first_body = std::move(body);
                accepted_after_first = accepted.load();
            } else {
                second_body = std::move(body);
                accepted_after_second = accepted.load();
            }
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(first_body == "ok");
    CHECK(second_body == "ok");
    CHECK(accepted_after_first == 1);
    CHECK(accepted_after_second == 1);
    server.stop();
}

TEST_CASE("client: h1 streaming queues behind max_connections_per_host", "[review2026][h1][stream][pool]") {
    std::atomic<int> accepted{0};
    http::ServerConfig config;
    config.shutdown_grace = std::chrono::milliseconds{200};
    http::TcpListenerConfig listener;
    listener.listen = http::corosio::endpoint(http::corosio::ipv4_address::loopback(), 0);
    listener.socket_setup = [&accepted](http::corosio::tcp_socket &) { accepted.fetch_add(1); };
    config.listeners.push_back(std::move(listener));
    http::Server server{std::move(config)};
    server.router().get("/hold", [](http::Request &, http::Response &res) -> http::Task {
        co_await res.begin();
        co_await res.write("a");
        co_await http::corosio::delay(std::chrono::milliseconds{300});
        co_await res.finish("b");
    });
    server.router().get("/x", [](http::Request &, http::Response &res) -> http::Task { co_await res.send("ok"); });
    REQUIRE(!server.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string hold_body;
    std::string next_body;
    std::atomic<bool> hold_finished{false};
    std::atomic<bool> next_opened_after_hold{false};
    auto task = [&]() -> http::Task {
        http::ClientConfig client_config;
        client_config.max_connections_per_host = 1;
        http::Client client(ioc, client_config);
        http::capy::async_event done;
        int remaining = 2;
        const auto finish_task = [&] {
            if (--remaining == 0) {
                done.set();
            }
        };
        auto hold = [&]() -> http::Task {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/hold", options);
            if (ec || !stream) {
                error = ec;
                finish_task();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
            }
            hold_body = std::move(body);
            hold_finished.store(true);
            finish_task();
        };
        auto next = [&]() -> http::Task {
            co_await http::corosio::delay(std::chrono::milliseconds{50});
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + "/x", options);
            if (ec || !stream) {
                error = ec;
                finish_task();
                co_return;
            }
            next_opened_after_hold.store(hold_finished.load());
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
            }
            next_body = std::move(body);
            finish_task();
        };
        http::capy::run_async(ioc.get_executor())(hold());
        http::capy::run_async(ioc.get_executor())(next());
        co_await done.wait();
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(hold_body == "ab");
    CHECK(next_body == "ok");
    CHECK(next_opened_after_hold.load());
    CHECK(accepted.load() == 1);
    server.stop();
}

TEST_CASE("client: h1 streaming honors HTTP/1.0 keep-alive", "[review2026][h1][stream][pool]") {
    struct RawServer {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::atomic<int> accepted{0};
        std::atomic<bool> stop{false};
        std::thread thread;

        RawServer() {
            listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            REQUIRE(listen_fd >= 0);
            int reuse = 1;
            (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = 0;
            (void)::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
            REQUIRE(::listen(listen_fd, 4) == 0);
            socklen_t length = sizeof(address);
            REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
            port = ntohs(address.sin_port);
            thread = std::thread([this] { run(); });
        }
        ~RawServer() {
            stop.store(true);
            if (thread.joinable()) {
                thread.join();
            }
            if (listen_fd >= 0) {
                ::close(listen_fd);
            }
        }
        RawServer(const RawServer &) = delete;
        RawServer &operator=(const RawServer &) = delete;

        static void send_all(int fd, std::string_view bytes) {
            while (!bytes.empty()) {
                const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
                if (n <= 0) {
                    return;
                }
                bytes.remove_prefix(static_cast<std::size_t>(n));
            }
        }
        static bool read_until(int fd, std::string &seen, std::string_view needle) {
            char buffer[4096];
            while (seen.find(needle) == std::string::npos) {
                const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) {
                    return false;
                }
                seen.append(buffer, static_cast<std::size_t>(n));
            }
            return true;
        }
        void run() {
            while (!stop.load()) {
                pollfd p{listen_fd, POLLIN, 0};
                if (::poll(&p, 1, 50) <= 0) {
                    continue;
                }
                const int fd = ::accept(listen_fd, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                handle(fd, accepted.fetch_add(1));
                ::close(fd);
            }
        }
        void handle(int fd, int index) {
            timeval timeout{0, 200000};
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            std::string seen;
            if (!read_until(fd, seen, "\r\n\r\n")) {
                return;
            }
            const auto drain_tail = [&](std::size_t head_end) -> bool {
                while (seen.find("0\r\n\r\n", head_end) == std::string::npos) {
                    char buffer[4096];
                    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                    if (n <= 0) {
                        return false;
                    }
                    seen.append(buffer, static_cast<std::size_t>(n));
                }
                return true;
            };
            if (index == 0) {
                send_all(fd, "HTTP/1.0 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok");
                if (!read_until(fd, seen, "/next")) {
                    return;
                }
                const auto next_pos = seen.find("/next");
                while (seen.find("\r\n\r\n", next_pos) == std::string::npos) {
                    char buffer[4096];
                    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                    if (n <= 0) {
                        return;
                    }
                    seen.append(buffer, static_cast<std::size_t>(n));
                }
                const auto head_end = seen.find("\r\n\r\n", next_pos) + 4;
                if (!drain_tail(head_end)) {
                    return;
                }
                send_all(fd, "HTTP/1.0 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            } else {
                const auto head_end = seen.find("\r\n\r\n") + 4;
                if (!drain_tail(head_end)) {
                    return;
                }
                send_all(fd, "HTTP/1.0 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            }
        }
    };

    RawServer server;
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    http::corosio::io_context ioc(1);
    http::Error error{};
    std::string first_body;
    std::string second_body;
    auto task = [&]() -> http::Task {
        http::Client client(ioc, http::ClientConfig{});
        for (int i = 0; i < 2; ++i) {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            auto [ec, stream] = co_await client.open_stream(base + (i == 0 ? "/first" : "/next"), options);
            if (ec || !stream) {
                error = ec;
                ioc.stop();
                co_return;
            }
            (void)co_await stream->finish();
            auto [read_ec, body] = co_await stream->read_all(4096);
            if (read_ec) {
                error = read_ec;
                ioc.stop();
                co_return;
            }
            if (i == 0) {
                first_body = std::move(body);
            } else {
                second_body = std::move(body);
            }
        }
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(error == http::Error{});
    CHECK(first_body == "ok");
    CHECK(second_body == "ok");
    CHECK(server.accepted.load() == 1);
}
