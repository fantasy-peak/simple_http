// Concurrency / teardown harness for sanitizer runs.
//
// It is a normal test binary, but it exists for ASan and TSan:
//
//   * one Server with several worker threads,
//   * several clients, each with its own single-threaded io_context (model A),
//   * a shared RateLimiter, compression middleware, WebSocket and a
//     cross-executor response write,
//   * a thread that keeps replacing the global log sink.
//
// ASan catches use-after-free during client/server teardown and any WebSocket
// pump lifetime mistakes. TSan catches races in handler-layer shared state,
// the log-sink replacement and the cross-executor write hop.
//
//   xmake build test_sanitizer_concurrency
//   ./build/linux/x86_64/release/test_sanitizer_concurrency [port]

#include <simple_http/client/client.h>
#include <simple_http/middleware/middleware.h>
#include <simple_http/middleware/rate_limit.h>
#include <simple_http/server/server.h>

#include "../support/ws_test_support.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

constexpr int kThreads = 6;
constexpr int kIterations = 50;
constexpr std::size_t kCompressedBodySize = 4096;

std::atomic<int> g_failures{0};
std::atomic<bool> g_streaming_logs{true};

void check(bool ok, std::string_view what) {
    if (!ok) {
        g_failures.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "FAIL %.*s\n", static_cast<int>(what.size()), what.data());
    }
}

void check_transport(const http::Error &ec, std::string_view what) {
    if (ec) {
        g_failures.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "FAIL %.*s: %s\n", static_cast<int>(what.size()), what.data(), ec.message().c_str());
    }
}

// Keeps a context's run() alive while work may still be posted from other
// threads. corosio exposes the executor work hooks but no work_guard class.
class WorkGuard {
  public:
    explicit WorkGuard(corosio::io_context &context) : m_executor(context.get_executor()) {
        m_executor.on_work_started();
    }
    ~WorkGuard() { m_executor.on_work_finished(); }

    WorkGuard(const WorkGuard &) = delete;
    WorkGuard &operator=(const WorkGuard &) = delete;
    WorkGuard(WorkGuard &&) = delete;
    WorkGuard &operator=(WorkGuard &&) = delete;

  private:
    corosio::io_context::executor_type m_executor;
};

capy::task<> signal_ready(std::promise<void> promise) {
    promise.set_value();
    co_return;
}

capy::task<> run_client(std::uint16_t port, int id, int iterations, corosio::io_context &context) {
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    http::ClientConfig config;
    config.default_version = http::HttpVersionPolicy::Http11;
    config.request_timeout = std::chrono::milliseconds{5000};
    http::Client client{context, config};

    for (int i = 0; i < iterations; ++i) {
        {
            auto [ec, response] = co_await client.get(base + "/plain").send();
            check_transport(ec, "GET /plain transport");
            if (!ec) {
                check(response.status == 200, "GET /plain status");
                check(response.body == "ok", "GET /plain body");
            }
        }
        {
            const std::string payload = "body-" + std::to_string(id) + "-" + std::to_string(i);
            auto [ec, response] = co_await client.post(base + "/echo").body(payload).send();
            check_transport(ec, "POST /echo transport");
            if (!ec) {
                check(response.body == payload, "POST /echo body");
            }
        }
        {
            auto [ec, response] = co_await client.get(base + "/compress").send();
            check_transport(ec, "GET /compress transport");
            if (!ec) {
                check(response.status == 200, "GET /compress status");
                check(response.body.size() == kCompressedBodySize, "GET /compress body size");
            }
        }
        {
            // 200 or 429 are both correct: the shared limiter may be saturated.
            auto [ec, response] = co_await client.get(base + "/rate").send();
            check_transport(ec, "GET /rate transport");
            (void)response;
        }
        {
            auto [ec, response] = co_await client.get(base + "/cross").send();
            check_transport(ec, "GET /cross transport");
            if (!ec) {
                check(response.status == 200, "GET /cross status");
                check(response.body == "cross done\n", "GET /cross body");
            }
        }
    }

    // WebSocket lifecycle: open, exchange a few messages, close.
    auto [ws_ec, ws] = co_await client.open_websocket("ws://127.0.0.1:" + std::to_string(port) + "/ws");
    check(!ws_ec && ws != nullptr, "WebSocket open");
    if (!ws_ec && ws) {
        for (int i = 0; i < 5; ++i) {
            const std::string message = "ws-" + std::to_string(id) + "-" + std::to_string(i);
            check(!co_await ws->write_text(message), "WebSocket write");
            auto [read_ec, reply] = co_await ws->read();
            check(!read_ec && reply.has_value(), "WebSocket read");
            if (!read_ec && reply) {
                check(reply->data == message, "WebSocket echo");
            }
        }
        (void)co_await ws->close();
    }
}

void client_thread(std::uint16_t port, int id, int iterations) {
    corosio::io_context context{1};
    capy::run_async(context.get_executor())(run_client(port, id, iterations, context));
    context.run();
}

} // namespace

int main(int argc, char **argv) {
    http::set_log_sink(http::make_stderr_sink(http::LogLevel::Error));
    const auto requested_port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 0);

    corosio::io_context cross_context{1};
    WorkGuard cross_guard{cross_context};
    std::thread cross_thread{[&cross_context] { cross_context.run(); }};

    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::loopback(), requested_port);
    config.worker_threads = 4;
    config.h1_limits.max_body_bytes = 1 << 20;
    http::Server server{config};

    auto limiter = std::make_shared<http::middleware::RateLimiter>(/*rate=*/1000.0, /*burst=*/10000,
                                                                   /*max_keys=*/64);
    server.router().get("/plain", [](http::Request &, http::Response &res) -> capy::task<> {
        res.status(200);
        co_await res.send("ok");
    });
    server.router().post("/echo", [](http::Request &req, http::Response &res) -> capy::task<> {
        auto [ec, body] = co_await req.body().read_all();
        res.status(200);
        co_await res.send(ec ? std::string{} : std::move(body));
    });
    http::CompressionConfig compression;
    compression.min_bytes = 1;
    server.router().route(http::Method::Get, "/compress", {http::middleware::compression(compression)},
                          [](http::Request &, http::Response &res) -> capy::task<> {
                              res.status(200).content_type("text/plain");
                              co_await res.send(std::string(kCompressedBodySize, 'c'));
                          });
    server.router().route(http::Method::Get, "/rate", {http::middleware::rate_limit(limiter)},
                          [](http::Request &, http::Response &res) -> capy::task<> {
                              res.status(200);
                              co_await res.send("ok");
                          });

    // The handler runs on the connection executor but hands one step to a
    // different io_context and waits for it. Model A requires the response to
    // be touched only on the connection executor, so the hop completes before
    // the next response operation.
    server.router().get("/cross", [&cross_context](http::Request &, http::Response &res) -> capy::task<> {
        res.status(200).content_type("text/plain");
        if (auto ec = co_await res.begin()) {
            co_return;
        }
        {
            std::promise<void> promise;
            auto future = promise.get_future();
            capy::run_async(cross_context.get_executor())(signal_ready(std::move(promise)));
            future.wait();
        }
        (void)co_await res.write("cross ");
        (void)co_await res.finish("done\n");
    });
    http::ws_test::ws(server.router(), "/ws", [](http::Request &, http::WebSocket &ws) -> capy::task<> {
        for (;;) {
            auto [ec, message] = co_await ws.read();
            if (ec || !message) {
                break;
            }
            if (co_await ws.write_text(message->data)) {
                break;
            }
        }
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server failed to start: %s\n", ec.message().c_str());
        cross_context.stop();
        cross_thread.join();
        return 1;
    }
    const std::uint16_t port = server.port();
    if (port == 0) {
        std::fprintf(stderr, "server started without a bound port\n");
        server.stop();
        cross_context.stop();
        cross_thread.join();
        return 1;
    }

    // Concurrent log-sink replacement while requests are logging.
    std::thread sink_thread{[] {
        bool stdout_sink = true;
        while (g_streaming_logs.load(std::memory_order_relaxed)) {
            http::set_log_sink(stdout_sink ? http::make_stdout_sink(http::LogLevel::Error)
                                           : http::make_stderr_sink(http::LogLevel::Error));
            stdout_sink = !stdout_sink;
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }};

    std::vector<std::thread> clients;
    clients.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        clients.emplace_back(client_thread, port, i, kIterations);
    }
    for (auto &client : clients) {
        client.join();
    }

    g_streaming_logs.store(false, std::memory_order_relaxed);
    sink_thread.join();

    server.stop();
    cross_context.stop();
    cross_thread.join();

    const int failures = g_failures.load(std::memory_order_relaxed);
    std::printf("concurrency: %d clients x %d iterations, failures=%d\n", kThreads, kIterations, failures);
    return failures == 0 ? 0 : 1;
}
