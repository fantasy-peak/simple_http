// Regression tests for the HTTP/1.1 connection pool and the persistent HTTP/2
// session introduced in "feat(client): pool and multiplex connections like Go
// net/http". Each case corresponds to a review finding from that change.

#include <simple_http.h>

#include <boost/corosio/tcp_acceptor.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

namespace {

int failures = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                       \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

template <typename Stream> http::capy::task<bool> write_all(Stream &stream, std::string_view data) {
    while (!data.empty()) {
        auto [ec, written] = co_await stream.write_some(http::capy::const_buffer(data.data(), data.size()));
        if (ec || written == 0) {
            co_return false;
        }
        data.remove_prefix(written);
    }
    co_return true;
}

// Buffered reader so frame reads may over-read across boundaries.
struct Reader {
    corosio::tcp_socket &socket;
    std::string buffer;

    http::capy::task<bool> read_exact(std::size_t size, std::string &out) {
        while (buffer.size() < size) {
            std::array<char, 4096> chunk{};
            auto [ec, got] = co_await socket.read_some(http::capy::mutable_buffer(chunk.data(), chunk.size()));
            if (ec || got == 0) {
                co_return false;
            }
            buffer.append(chunk.data(), got);
        }
        out.assign(buffer, 0, size);
        buffer.erase(0, size);
        co_return true;
    }
};

enum class FakeMode { Window, Header };

// Minimal HTTP/2 peer. It advertises unlimited concurrent streams and either
// (Window) returns flow-control credit while recording the largest in-flight
// connection window, or (Header) answers with a header value containing CRLF.
struct FakePeer : std::enable_shared_from_this<FakePeer> {
    corosio::io_context &ioc;
    corosio::tcp_acceptor acceptor;
    FakeMode mode;
    std::atomic<std::size_t> peak{0};
    std::atomic<bool> violation{false};

    FakePeer(corosio::io_context &context, FakeMode m)
        : ioc(context), acceptor(context, corosio::endpoint{}), mode(m) {}

    [[nodiscard]] std::uint16_t port() const { return acceptor.local_endpoint().port(); }

    void start() { http::capy::run_async(ioc.get_executor())(accept_once(shared_from_this())); }

    static http::capy::task<void> accept_once(std::shared_ptr<FakePeer> self) {
        auto [ec, socket] = co_await self->acceptor.accept();
        if (ec) {
            co_return;
        }
        co_await self->serve(std::move(socket));
    }

    http::capy::task<> serve(corosio::tcp_socket socket) {
        Reader reader{socket, {}};
        std::string preface;
        if (!co_await reader.read_exact(http::h2::kH2ClientPreface.size(), preface)) {
            co_return;
        }
        std::string settings;
        settings.push_back(0);
        settings.push_back(static_cast<char>(http::h2::H2_SETTINGS_MAX_CONCURRENT_STREAMS));
        http::h2::append_u32(settings, 1000);
        if (!co_await send_frame(socket, http::h2::H2FrameType::Settings, 0, 0, settings)) {
            co_return;
        }
        std::size_t outstanding = 0;
        for (;;) {
            std::string head;
            if (!co_await reader.read_exact(9, head)) {
                co_return;
            }
            http::h2::H2FrameHeader frame;
            http::h2::parse_frame_header(head, frame);
            std::string payload;
            if (!co_await reader.read_exact(frame.length, payload)) {
                co_return;
            }
            switch (static_cast<http::h2::H2FrameType>(frame.type)) {
            case http::h2::H2FrameType::Settings:
                if ((frame.flags & http::h2::H2_FLAG_ACK) == 0 &&
                    !co_await send_frame(socket, http::h2::H2FrameType::Settings, http::h2::H2_FLAG_ACK, 0, {})) {
                    co_return;
                }
                break;
            case http::h2::H2FrameType::Headers:
                if (mode == FakeMode::Header) {
                    std::string block;
                    http::h2::hpack_append_literal(block, ":status", "200");
                    http::h2::hpack_append_literal(block, "x-note", "a\r\nSet-Cookie: injected=1");
                    if (!co_await send_frame(socket, http::h2::H2FrameType::Headers,
                                             http::h2::H2_FLAG_END_HEADERS | http::h2::H2_FLAG_END_STREAM,
                                             frame.stream_id, block)) {
                        co_return;
                    }
                }
                break;
            case http::h2::H2FrameType::Data: {
                const std::size_t now = outstanding + payload.size();
                outstanding = now;
                std::size_t seen = peak.load();
                while (now > seen && !peak.compare_exchange_weak(seen, now)) {
                }
                if (now > 65535) {
                    violation.store(true);
                }
                // Return credit immediately so the requests can finish once the
                // first wave has exposed (or not) an over-commit.
                if (!payload.empty()) {
                    if (!co_await send_window_update(socket, 0, payload.size()) ||
                        !co_await send_window_update(socket, frame.stream_id, payload.size())) {
                        co_return;
                    }
                    outstanding -= payload.size();
                }
                if ((frame.flags & http::h2::H2_FLAG_END_STREAM) != 0) {
                    std::string block;
                    http::h2::hpack_append_literal(block, ":status", "200");
                    if (!co_await send_frame(socket, http::h2::H2FrameType::Headers,
                                             http::h2::H2_FLAG_END_HEADERS | http::h2::H2_FLAG_END_STREAM,
                                             frame.stream_id, block)) {
                        co_return;
                    }
                }
                break;
            }
            default:
                break;
            }
        }
    }

    static http::capy::task<bool> send_window_update(corosio::tcp_socket &socket, std::uint32_t id,
                                                     std::size_t increment) {
        std::string payload;
        http::h2::append_u32(payload, static_cast<std::uint32_t>(increment));
        co_return co_await send_frame(socket, http::h2::H2FrameType::WindowUpdate, 0, id, payload);
    }

    static http::capy::task<bool> send_frame(corosio::tcp_socket &socket, http::h2::H2FrameType type,
                                             std::uint8_t flags, std::uint32_t id, std::string_view payload) {
        std::string frame;
        http::h2::serialize_frame_header(frame, static_cast<std::uint32_t>(payload.size()),
                                         static_cast<std::uint8_t>(type), flags, id);
        frame.append(payload);
        co_return co_await write_all(socket, frame);
    }
};

http::capy::task<> stop_after(corosio::io_context &ioc, std::chrono::milliseconds delay) {
    co_await corosio::delay(delay);
    ioc.stop();
}

// --- pool entry must survive a woken waiter -------------------------------
//
// Two requests race for the single per-host slot while the dial fails. The
// release path erases the map entry right after waking the parked waiter; the
// waiter's guard must still be able to dereference the (shared) pool state.
struct PoolRace {
    std::atomic<int> done{0};
};

// Accepts a connection, keeps it open briefly so the first request holds the
// only pool slot, then closes it: the response is not reusable, so `release`
// closes the connection and wakes the parked waiter.
struct ClosingServer : std::enable_shared_from_this<ClosingServer> {
    corosio::io_context &ioc;
    corosio::tcp_acceptor acceptor;

    explicit ClosingServer(corosio::io_context &context) : ioc(context), acceptor(context, corosio::endpoint{}) {}

    [[nodiscard]] std::uint16_t port() const { return acceptor.local_endpoint().port(); }

    void start() { http::capy::run_async(ioc.get_executor())(accept_loop(shared_from_this())); }

    static http::capy::task<> accept_loop(std::shared_ptr<ClosingServer> self) {
        for (;;) {
            auto [ec, socket] = co_await self->acceptor.accept();
            if (ec) {
                co_return;
            }
            http::capy::run_async(self->ioc.get_executor())(close_later(std::move(socket)));
        }
    }

    static http::capy::task<> close_later(corosio::tcp_socket socket) {
        co_await corosio::delay(50ms);
        socket.close();
    }
};

http::capy::task<> pool_race_one(http::Client &client, const std::string &url, PoolRace &race) {
    auto [ec, response] = co_await client.get(url).send();
    (void)ec;
    (void)response;
    race.done.fetch_add(1);
}

http::capy::task<> run_pool_race(corosio::io_context &ioc, std::string url, PoolRace &race) {
    http::ClientConfig config;
    config.max_connections_per_host = 1;
    config.request_timeout = 5s;
    http::Client client(ioc, config);
    http::capy::run_async(ioc.get_executor())(pool_race_one(client, url, race));
    http::capy::run_async(ioc.get_executor())(pool_race_one(client, url, race));
    while (race.done.load() < 2) {
        co_await corosio::delay(1ms);
    }
    ioc.stop();
}

// --- head timeout covers only the head, not the body ---------------------
struct BodyResult {
    std::error_code ec;
    std::string body;
    std::chrono::milliseconds elapsed{};
};

http::capy::task<> get_slow_body(corosio::io_context &ioc, std::uint16_t port, BodyResult &out) {
    http::Client client(ioc, http::ClientConfig{});
    const auto start = std::chrono::steady_clock::now();
    auto [ec, response] =
        co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/slow").timeout(100ms, 5s).send();
    out.ec = ec;
    out.body = std::move(response.body);
    out.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    ioc.stop();
}

// --- per-request timeout applies to the pooled h2 path -------------------
http::capy::task<> get_slow_h2(corosio::io_context &ioc, std::uint16_t port, BodyResult &out) {
    http::ClientConfig config;
    config.enable_http2 = true;
    http::Client client(ioc, config);
    const auto start = std::chrono::steady_clock::now();
    auto [ec, response] =
        co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/slowh2").timeout(100ms, 5s).send();
    out.ec = ec;
    out.body = std::move(response.body);
    out.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    ioc.stop();
}

// --- ~Client closes pooled h1 loops --------------------------------------
http::capy::task<> one_request_then_destroy(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    {
        http::ClientConfig config;
        config.idle_connection_timeout = 1500ms;
        http::Client client(ioc, config);
        auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/hello").send();
        ok = !ec && response.body == "hello";
    }
    // The reader/writer/timer loops must have been closed with the Client.
    co_return;
}

// --- concurrent h2 streams must not over-commit the connection window ----
struct WindowRace {
    std::atomic<int> done{0};
};

http::capy::task<> upload_one(http::Client &client, const std::string &url, WindowRace &race) {
    auto [ec, response] = co_await client.post(url).body(std::string(16384, 'w')).send();
    (void)ec;
    (void)response;
    race.done.fetch_add(1);
}

http::capy::task<> run_window_race(corosio::io_context &ioc, std::uint16_t port, WindowRace &race) {
    http::ClientConfig config;
    config.enable_http2 = true;
    http::Client client(ioc, config);
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/upload";
    for (int i = 0; i < 8; ++i) {
        http::capy::run_async(ioc.get_executor())(upload_one(client, url, race));
    }
    while (race.done.load() < 8) {
        co_await corosio::delay(10ms);
    }
    ioc.stop();
}

// --- pooled h2 response headers must be validated -----------------------
struct HeaderResult {
    std::error_code ec;
    bool injected = false;
};

http::capy::task<> get_injected(corosio::io_context &ioc, std::uint16_t port, HeaderResult &out) {
    http::ClientConfig config;
    config.enable_http2 = true;
    http::Client client(ioc, config);
    auto [ec, response] = co_await client.get("http://127.0.0.1:" + std::to_string(port) + "/inject").send();
    out.ec = ec;
    const auto note = response.headers.get("x-note");
    out.injected = note.has_value() && note->find('\r') != std::string_view::npos;
    ioc.stop();
}

// --- an early h2 response must stop the body upload ---------------------
struct UploadResult {
    std::atomic<bool> completed{false};
    std::error_code ec;
    int status = 0;
};

http::capy::task<> post_early(corosio::io_context &ioc, std::uint16_t port, UploadResult &out) {
    http::ClientConfig config;
    config.enable_http2 = true; // request_timeout stays 0
    http::Client client(ioc, config);
    auto [ec, response] = co_await client.post("http://127.0.0.1:" + std::to_string(port) + "/early")
                              .body(std::string(10u << 20, 'u'))
                              .send();
    out.ec = ec;
    out.status = response.status;
    out.completed.store(true);
    ioc.stop();
}

// --- ALPN h1 fallback must not dial twice -------------------------------
struct FallbackResult {
    std::atomic<int> ok{0};
};

http::capy::task<> fallback_requests(corosio::io_context &ioc, std::uint16_t port, FallbackResult &out) {
    http::ClientConfig config;
    config.enable_http2 = true;
    config.verify_peer = false;
    http::Client client(ioc, config);
    const std::string url = "https://127.0.0.1:" + std::to_string(port) + "/hello";
    for (int i = 0; i < 2; ++i) {
        auto [ec, response] = co_await client.get(url).send();
        if (!ec && response.body == "hello") {
            out.ok.fetch_add(1);
        } else {
            std::fprintf(stderr, "fallback request %d: ec=%s body=[%s]\n", i, ec.message().c_str(),
                         response.body.c_str());
        }
    }
    ioc.stop();
}

} // namespace

// Raw blocking peer: every pair of requests is answered with two writes in one
// poll turn, so both pooled connections complete in the same client batch.
class PairPeer {
  public:
    PairPeer() {
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        (void)::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || ::listen(listen_, 8) != 0) {
            ::close(listen_);
            listen_ = -1;
            return;
        }
        socklen_t len = sizeof(addr);
        (void)::getsockname(listen_, reinterpret_cast<sockaddr *>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }

    ~PairPeer() { stop(); }

    void stop() {
        running_.store(false);
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listen_ >= 0) {
            ::close(listen_);
            listen_ = -1;
        }
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

  private:
    void serve() {
        std::vector<int> fds;
        std::vector<std::string> buffers;
        int pending = -1;
        constexpr std::string_view kResponse = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
        while (running_.load()) {
            std::vector<pollfd> polled;
            polled.push_back({listen_, POLLIN, 0});
            for (const int fd : fds) {
                polled.push_back({fd, POLLIN, 0});
            }
            const int rc = ::poll(polled.data(), polled.size(), 5);
            if (rc < 0) {
                continue;
            }
            if ((polled[0].revents & POLLIN) != 0) {
                const int accepted = ::accept(listen_, nullptr, nullptr);
                if (accepted >= 0) {
                    (void)::fcntl(accepted, F_SETFL, O_NONBLOCK);
                    fds.push_back(accepted);
                    buffers.emplace_back();
                }
            }
            // A newly accepted fd has no entry in this round's polled array;
            // only visit the connections that were actually polled.
            const std::size_t polled_connections = polled.empty() ? 0 : polled.size() - 1;
            for (std::size_t i = 0; i < fds.size() && i < polled_connections; ++i) {
                if ((polled[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                    continue;
                }
                char chunk[4096];
                const ssize_t n = ::recv(fds[i], chunk, sizeof(chunk), 0);
                if (n <= 0) {
                    if (pending == fds[i]) {
                        pending = -1;
                    }
                    ::close(fds[i]);
                    fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
                    buffers.erase(buffers.begin() + static_cast<std::ptrdiff_t>(i));
                    --i;
                    continue;
                }
                buffers[i].append(chunk, static_cast<std::size_t>(n));
                for (;;) {
                    const std::size_t end = buffers[i].find("\r\n\r\n");
                    if (end == std::string::npos) {
                        break;
                    }
                    buffers[i].erase(0, end + 4);
                    if (pending < 0) {
                        pending = fds[i];
                    } else {
                        (void)::send(pending, kResponse.data(), kResponse.size(), MSG_NOSIGNAL);
                        (void)::send(fds[i], kResponse.data(), kResponse.size(), MSG_NOSIGNAL);
                        pending = -1;
                    }
                }
            }
        }
        for (const int fd : fds) {
            ::close(fd);
        }
    }

    int listen_{-1};
    std::uint16_t port_{0};
    std::atomic<bool> running_{true};
    std::thread thread_;
};

struct HandoffResult {
    std::atomic<bool> failed{false};
    std::atomic<int> finished{0};
    std::atomic<int> round{0};
};

// Named coroutine: a capturing lambda coroutine would capture its temporary
// closure, which dies before the frame runs.
http::capy::task<> one_sync_request(std::shared_ptr<http::Client> client, std::string url,
                                    std::shared_ptr<HandoffResult> result) {
    auto [ec, response] = co_await client->get(std::move(url)).timeout(1000ms).send();
    (void)response;
    if (ec) {
        std::fprintf(stderr, "H06 request failed round=%d: %s\n", result->round.load(), ec.message().c_str());
        result->failed.store(true);
    }
    result->finished.fetch_add(1);
    co_return;
}

// Four concurrent requests against max_connections_per_host=2: two run, two
// wait. If both connections are released before a waiter resumes, an overwritten
// handoff leaks a slot and the second wave can no longer pair at the barrier.
http::capy::task<> run_handoff_rounds(corosio::io_context &ioc, std::string url,
                                      std::shared_ptr<HandoffResult> result) {
    http::ClientConfig config;
    config.max_connections_per_host = 2;
    // Shared: a request parked in acquire may outlive this coroutine's stack.
    auto client = std::make_shared<http::Client>(ioc, config);
    for (int round = 0; round < 50 && !result->failed.load(); ++round) {
        result->round.store(round);
        result->finished.store(0);
        for (int i = 0; i < 4; ++i) {
            http::capy::run_async(ioc.get_executor())(one_sync_request(client, url, result));
        }
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (result->finished.load() < 4 && std::chrono::steady_clock::now() < deadline) {
            co_await corosio::delay(5ms);
        }
        if (result->finished.load() < 4) {
            result->failed.store(true);
            client->shutdown(); // wake requests parked in acquire
            const auto drain = std::chrono::steady_clock::now() + 2s;
            while (result->finished.load() < 4 && std::chrono::steady_clock::now() < drain) {
                co_await corosio::delay(5ms);
            }
            break;
        }
    }
    client->shutdown();
    ioc.stop();
    co_return;
}

int main() {
    // 1. Pool slot wake-up race: request A holds the only slot while B parks;
    //    the peer then closes the connection, so release() wakes B and erases
    //    the pool entry that B's guard still references.
    {
        corosio::io_context ioc(1);
        auto closing = std::make_shared<ClosingServer>(ioc);
        closing->start();
        PoolRace race;
        const std::string url = "http://127.0.0.1:" + std::to_string(closing->port()) + "/";
        http::capy::run_async(ioc.get_executor())(run_pool_race(ioc, url, race));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        CHECK(race.done.load() == 2);
    }

    // Plain HTTP/1.1 server shared by the head-timeout and teardown cases.
    http::Server plain_server;
    plain_server.router()
        .get("/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); })
        .get("/slow", [](http::Request &, http::Response &response) -> http::Task {
            co_await response.begin();
            co_await response.write("hello ");
            co_await corosio::delay(600ms);
            co_await response.finish("world");
        });
    if (auto ec = plain_server.start()) {
        std::fprintf(stderr, "plain server: %s\n", ec.message().c_str());
        return 1;
    }

    // 2. head_timeout(100ms) must not kill a 600ms body.
    {
        corosio::io_context ioc(1);
        BodyResult result;
        http::capy::run_async(ioc.get_executor())(get_slow_body(ioc, plain_server.port(), result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        CHECK(!result.ec);
        CHECK(result.body == "hello world");
        CHECK(result.elapsed >= 500ms);
    }

    // 3. ~Client must stop the pooled connection's loops.
    {
        corosio::io_context ioc(1);
        bool ok = false;
        const auto start = std::chrono::steady_clock::now();
        http::capy::run_async(ioc.get_executor())(one_request_then_destroy(ioc, plain_server.port(), ok));
        ioc.run();
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        CHECK(ok);
        CHECK(elapsed < 1000ms);
    }
    // 9. Two connections released in the same turn must not overwrite a handoff.
    {
        PairPeer peer;
        corosio::io_context ioc(1);
        auto result = std::make_shared<HandoffResult>();
        const std::string url = "http://127.0.0.1:" + std::to_string(peer.port()) + "/x";
        http::capy::run_async(ioc.get_executor())(run_handoff_rounds(ioc, url, result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 20s));
        ioc.run();
        CHECK(!result->failed.load());
    }
    plain_server.stop();

    // h2c server: one route answers late, one answers early without reading.
    http::ServerConfig h2_config;
    h2_config.h2c = true;
    http::TcpListenerConfig h2_listener;
    h2_listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    h2_listener.plaintext = http::PlaintextProtocols::Both;
    h2_config.listeners.push_back(std::move(h2_listener));
    http::Server h2_server(std::move(h2_config));
    h2_server.router()
        .get("/slowh2",
             [](http::Request &, http::Response &response) -> http::Task {
                 co_await corosio::delay(600ms);
                 co_await response.send("late");
             })
        .post("/early", [](http::Request &, http::Response &response) -> http::Task {
            response.status(413);
            co_await response.send("too large");
        });
    if (auto ec = h2_server.start()) {
        std::fprintf(stderr, "h2 server: %s\n", ec.message().c_str());
        return 1;
    }

    // 4. The persistent h2 session must honor the per-request head timeout.
    {
        corosio::io_context ioc(1);
        BodyResult result;
        http::capy::run_async(ioc.get_executor())(get_slow_h2(ioc, h2_server.port(), result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        CHECK(http::is_client_error(result.ec, http::ClientErrc::response_head_timeout));
        CHECK(result.elapsed < 500ms);
    }

    // 5. A response that ends the stream early must abort the body upload.
    {
        corosio::io_context ioc(1);
        UploadResult result;
        http::capy::run_async(ioc.get_executor())(post_early(ioc, h2_server.port(), result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 3s));
        ioc.run();
        CHECK(result.completed.load());
        CHECK(!result.ec || result.status == 413);
    }
    h2_server.stop();

    // 6. Eight concurrent 16 KiB uploads must not exceed the 65535-byte
    //    connection window.
    {
        corosio::io_context ioc(1);
        auto peer = std::make_shared<FakePeer>(ioc, FakeMode::Window);
        peer->start();
        WindowRace race;
        http::capy::run_async(ioc.get_executor())(run_window_race(ioc, peer->port(), race));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        CHECK(race.done.load() == 8);
        CHECK(!peer->violation.load());
        CHECK(peer->peak.load() <= 65535);
    }

    // 7. A CRLF in a pooled h2 response field is a protocol error.
    {
        corosio::io_context ioc(1);
        auto peer = std::make_shared<FakePeer>(ioc, FakeMode::Header);
        peer->start();
        HeaderResult result;
        http::capy::run_async(ioc.get_executor())(get_injected(ioc, peer->port(), result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        CHECK(result.ec == std::errc::protocol_error);
        CHECK(!result.injected);
    }

    // 8. ALPN choosing http/1.1 must reuse the negotiated connection and pool
    //    it, not dial a second one per request.
    {
        http::ServerConfig tls_config;
        std::atomic<int> dials{0};
        http::TcpListenerConfig tls_listener;
        tls_listener.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
        tls_listener.socket_setup = [&dials](corosio::tcp_socket &) { dials.fetch_add(1); };
        // Explicit listeners do not inherit ServerConfig::tls: TLS is a
        // per-listener option. `h2` stays false, so ALPN offers http/1.1 only.
        tls_listener.tls = http::TlsConfig{
            .certificate_chain_file = "test/tls_certificates/server_cert.pem",
            .private_key_file = "test/tls_certificates/server_key.pem",
        };
        tls_config.listeners.push_back(std::move(tls_listener));
        http::Server tls_server(std::move(tls_config));
        tls_server.router().get(
            "/hello", [](http::Request &, http::Response &response) -> http::Task { co_await response.send("hello"); });
        if (auto ec = tls_server.start()) {
            std::fprintf(stderr, "tls server: %s\n", ec.message().c_str());
            return 1;
        }
        corosio::io_context ioc(1);
        FallbackResult result;
        http::capy::run_async(ioc.get_executor())(fallback_requests(ioc, tls_server.port(), result));
        http::capy::run_async(ioc.get_executor())(stop_after(ioc, 5s));
        ioc.run();
        tls_server.stop();
        CHECK(result.ok.load() == 2);
        CHECK(dials.load() == 1);
    }

    if (failures != 0) {
        std::fprintf(stderr, "client pool tests FAILED (%d failures)\n", failures);
        return 1;
    }
    std::printf("client pool tests PASSED\n");
    return 0;
}
