// Reproductions for the 2026-12-12 review. Each case asserts the correct
// behavior, so it fails before the corresponding fix and passes after.

#include <catch2/catch_test_macros.hpp>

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
#include <simple_http/detail/h3_client.h>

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

TEST_CASE("H2-2.1 open_sse closes its transport on a non-200 response", "[review2026][h2-2.1]") {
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
        ioc.stop();
    };
    http::capy::run_async(ioc.get_executor())(task());
    ioc.run();

    CHECK(sse_ec);
    CHECK(conns_after == 0); // without close(), the transport keeps the connection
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
