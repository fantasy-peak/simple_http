// Core observer seam: server/client exchange lifecycle, route templates,
// body byte counters and optional body events. No OpenTelemetry dependency.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>

#include <simple_http/client/client.h>
#include <simple_http/core/observer.h>
#include <simple_http/engine/h1/session.h>
#include <simple_http/engine/h2/session.h>
#include <simple_http/server/server.h>
#include <simple_http/websocket/upgrade.h>
#include <simple_http/websocket/websocket.h>

#include "review_test_support.h"

namespace {

using namespace std::chrono_literals;
using simple_http::Client;
using simple_http::ClientConfig;
using simple_http::ClientExchangeInfo;
using simple_http::ClientExchangeResult;
using simple_http::ClientObserver;
using simple_http::Error;
using simple_http::Headers;
using simple_http::Method;
using simple_http::Request;
using simple_http::Response;
using simple_http::Router;
using simple_http::Server;
using simple_http::ServerConfig;
using simple_http::ServerExchangeInfo;
using simple_http::ServerExchangeResult;
using simple_http::ServerObserver;
using simple_http::Task;
using simple_http::Version;
using simple_http::review_test::run_session_watched;
using simple_http::review_test::ScriptedStream;

struct ServerCapture : ServerObserver {
    bool skip = false;
    bool events = false;

    std::mutex mutex;
    int started = 0;
    int finished = 0;
    std::string method_token;
    std::string scheme;
    std::string authority;
    std::string path;
    std::string query;
    std::string target;
    std::string peer;
    std::string route_at_start;
    std::string finish_route;
    int finish_status = 0;
    bool finish_started = false;
    bool finish_upgraded = false;
    bool finish_cancelled = false;
    bool has_read_error = false;
    bool has_write_error = false;
    std::uint64_t request_body_bytes = 0;
    std::uint64_t response_body_bytes = 0;
    std::size_t request_events = 0;
    std::size_t response_events = 0;
    std::vector<std::size_t> request_event_sizes;
    std::vector<std::size_t> response_event_sizes;

    bool wants_body_events() const noexcept override { return events; }

    bool on_server_start(ServerExchangeInfo &info) override {
        std::lock_guard lock(mutex);
        ++started;
        if (skip) {
            return false;
        }
        method_token = std::string(info.method_token);
        scheme = std::string(info.scheme);
        authority = std::string(info.authority);
        path = std::string(info.path);
        query = std::string(info.query);
        target = std::string(info.target);
        peer = std::string(info.peer_address);
        route_at_start = std::string(info.route_pattern);
        return true;
    }

    void on_server_finish(const ServerExchangeInfo &, const ServerExchangeResult &result) override {
        std::lock_guard lock(mutex);
        ++finished;
        finish_status = result.status;
        finish_started = result.started;
        finish_upgraded = result.upgraded;
        finish_cancelled = result.cancelled;
        finish_route = std::string(result.route_pattern);
        has_read_error = static_cast<bool>(result.read_error);
        has_write_error = static_cast<bool>(result.write_error);
        request_body_bytes = result.request_body_bytes;
        response_body_bytes = result.response_body_bytes;
    }

    void on_request_body_read(const ServerExchangeInfo &, std::size_t n) override {
        std::lock_guard lock(mutex);
        request_events += n;
        request_event_sizes.push_back(n);
    }

    void on_response_write(const ServerExchangeInfo &, std::size_t n) override {
        std::lock_guard lock(mutex);
        response_events += n;
        response_event_sizes.push_back(n);
    }
};

struct ClientCapture : ClientObserver {
    bool skip = false;
    bool inject = false;
    bool events = false;
    std::string inject_value = "trace-1";

    std::mutex mutex;
    int started = 0;
    int finished = 0;
    int heads = 0;
    std::vector<int> hops;
    std::vector<int> statuses;
    std::vector<std::string> paths;
    std::vector<int> retry_attempts;
    std::vector<int> finish_statuses;
    std::string scheme;
    std::string authority;
    std::string method_token;
    std::uintptr_t user_context = 0;
    bool via_proxy = false;
    ClientExchangeResult last_result;
    std::size_t request_events = 0;
    std::size_t response_events = 0;

    bool wants_body_events() const noexcept override { return events; }

    bool on_exchange_start(ClientExchangeInfo &info) override {
        std::lock_guard lock(mutex);
        ++started;
        hops.push_back(info.redirect_hop);
        paths.emplace_back(info.path_query);
        retry_attempts.push_back(info.retry_attempt);
        scheme = std::string(info.scheme);
        authority = std::string(info.authority);
        method_token = std::string(info.method_token);
        via_proxy = info.via_proxy;
        user_context = reinterpret_cast<std::uintptr_t>(info.user_context.get());
        if (skip) {
            return false;
        }
        if (inject && info.request_headers != nullptr && !info.request_headers->contains("x-inject")) {
            info.request_headers->add("x-inject", inject_value);
        }
        return true;
    }

    void on_response_head(const ClientExchangeInfo &, int status, const Headers &) override {
        std::lock_guard lock(mutex);
        ++heads;
        statuses.push_back(status);
    }

    void on_exchange_finish(const ClientExchangeInfo &, const ClientExchangeResult &result) override {
        std::lock_guard lock(mutex);
        ++finished;
        last_result = result;
        finish_statuses.push_back(result.status);
    }

    void on_request_body_write(const ClientExchangeInfo &, std::size_t n) override {
        std::lock_guard lock(mutex);
        request_events += n;
    }

    void on_response_body_read(const ClientExchangeInfo &, std::size_t n) override {
        std::lock_guard lock(mutex);
        response_events += n;
    }
};

template <class Fn> void run_client_task(simple_http::corosio::io_context &ioc, Fn fn) {
    auto task = fn();
    std::atomic<bool> done{false};
    auto wrapper = [&]() -> Task {
        co_await std::move(task);
        done.store(true);
        ioc.stop();
        co_return;
    };
    auto watchdog = [&]() -> Task {
        co_await simple_http::corosio::delay(4000ms);
        ioc.stop();
        co_return;
    };
    simple_http::capy::run_async(ioc.get_executor())(wrapper());
    simple_http::capy::run_async(ioc.get_executor())(watchdog());
    ioc.run();
    REQUIRE(done.load());
}

} // namespace

// 模块: core/observer + server；层级: 快速单测
TEST_CASE("observer: server captures template route, body bytes and events", "[observer][server]") {
    auto observer = std::make_shared<ServerCapture>();
    observer->events = true;
    Router router;
    router.set_server_observer(observer);
    router.post("/items/{id}", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        res.status(ec ? 400 : 201).content_type("text/plain");
        co_await res.begin();
        (void)co_await res.write("he");
        (void)co_await res.finish("llo");
    });

    ScriptedStream stream;
    stream.in = "POST /items/42?q=1 HTTP/1.1\r\nHost: example.test\r\nContent-Length: 5\r\n\r\nhello";
    stream.hold_reads->store(true);
    const auto out = stream.out;
    simple_http::corosio::io_context context{1};
    run_session_watched(context, 100ms,
                        simple_http::h1::session(std::move(stream), router, simple_http::H1Limits{}, "127.0.0.1:4567"));

    CHECK(out->find("HTTP/1.1 201 Created") != std::string::npos);
    CHECK(observer->started == 1);
    CHECK(observer->finished == 1);
    CHECK(observer->method_token == "POST");
    CHECK(observer->scheme == "http");
    CHECK(observer->authority == "example.test");
    CHECK(observer->path == "/items/42");
    CHECK(observer->query == "q=1");
    CHECK(observer->target == "/items/42?q=1");
    CHECK(observer->peer == "127.0.0.1:4567");
    CHECK(observer->route_at_start.empty());
    CHECK(observer->finish_route == "/items/{id}");
    CHECK(observer->finish_status == 201);
    CHECK(observer->finish_started);
    CHECK_FALSE(observer->finish_upgraded);
    CHECK_FALSE(observer->finish_cancelled);
    CHECK_FALSE(observer->has_read_error);
    CHECK_FALSE(observer->has_write_error);
    CHECK(observer->request_body_bytes == 5);
    CHECK(observer->response_body_bytes == 5);
    CHECK(observer->request_events == 5);
    CHECK(observer->response_events == 5);
}

// 模块: core/observer + server；层级: 快速单测
TEST_CASE("observer: server records 405/404, regex route and thrown handler fallback", "[observer][server]") {
    auto observer = std::make_shared<ServerCapture>();
    Router router;
    router.set_server_observer(observer);
    router.post("/only-post", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    router.route_regex(Method::Get, "/re/[0-9]+", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("re");
    });
    router.get("/boom", [](Request &, Response &) -> Task { throw std::runtime_error("boom"); });

    auto request = [&](std::string raw) {
        ScriptedStream stream;
        stream.in = std::move(raw);
        const auto out = stream.out;
        simple_http::corosio::io_context context{1};
        run_session_watched(context, 60ms,
                            simple_http::h1::session(std::move(stream), router, simple_http::H1Limits{}, "peer"));
        return *out;
    };

    auto out = request("GET /only-post HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    CHECK(out.find("HTTP/1.1 405") != std::string::npos);
    CHECK(observer->finish_status == 405);
    CHECK(observer->finish_route.empty());

    out = request("GET /missing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    CHECK(out.find("HTTP/1.1 404") != std::string::npos);
    CHECK(observer->finish_status == 404);
    CHECK(observer->finish_route.empty());

    out = request("GET /re/55 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    CHECK(out.find("HTTP/1.1 200") != std::string::npos);
    CHECK(observer->finish_status == 200);
    CHECK(observer->finish_route == "/re/[0-9]+");

    out = request("GET /boom HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    CHECK(out.find("HTTP/1.1 500") != std::string::npos);
    CHECK(observer->finish_status == 500);
    CHECK(observer->finish_started);
    CHECK(observer->finish_route == "/boom");
    CHECK(observer->finished == 4);
}

// 模块: core/observer + server；层级: 快速单测
TEST_CASE("observer: server start filter skips instrumentation without changing response", "[observer][server]") {
    auto observer = std::make_shared<ServerCapture>();
    observer->skip = true;
    observer->events = true;
    Router router;
    router.set_server_observer(observer);
    router.get("/", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("ok");
    });
    auto request = simple_http::review_test::make_request("/", Method::Get);
    auto sink = simple_http::review_test::dispatch(router, request);
    CHECK(sink->status == 200);
    CHECK(sink->body == "ok");
    CHECK(observer->started == 1);
    CHECK(observer->finished == 0);
    CHECK(observer->request_events == 0);
    CHECK(observer->response_events == 0);
}

// 模块: core/observer + client/server；层级: 协议集成测试（本机回环）
TEST_CASE("observer: client buffered exchanges, redirects, retries and filters", "[observer][client]") {
    std::atomic<int> retry_count{0};
    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().post("/echo", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        const std::string trace(req.header("x-inject").value_or("none"));
        res.status(ec ? 400 : 200).content_type("text/plain");
        co_await res.send(std::string("echo:") + body + ":" + trace);
    });
    server.router().get("/redirect", [](Request &, Response &res) -> Task {
        res.status(302).header("location", "/final");
        co_await res.send("");
    });
    server.router().get("/final", [](Request &, Response &res) -> Task {
        res.status(200).content_type("text/plain");
        co_await res.send("final");
    });
    server.router().get("/retry", [&retry_count](Request &, Response &res) -> Task {
        if (retry_count.fetch_add(1) == 0) {
            res.status(503);
            co_await res.send("busy");
        } else {
            res.status(200);
            co_await res.send("retry-ok");
        }
    });
    REQUIRE(server.start() == Error{});
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    {
        auto observer = std::make_shared<ClientCapture>();
        observer->inject = true;
        observer->events = true;
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        simple_http::corosio::io_context ioc{1};
        auto context = std::make_shared<int>(7);
        Error out_ec;
        simple_http::ClientResponse response;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, r] =
                co_await client.post(base + "/echo").header("x-a", "b").body("hello").user_context(context).send();
            out_ec = ec;
            response = std::move(r);
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(response.status == 200);
        CHECK(response.body == "echo:hello:trace-1");
        CHECK(observer->started == 1);
        CHECK(observer->finished == 1);
        CHECK(observer->heads == 1);
        CHECK(observer->statuses == std::vector<int>{200});
        CHECK(observer->finish_statuses == std::vector<int>{200});
        CHECK(observer->hops == std::vector<int>{0});
        CHECK(observer->paths == std::vector<std::string>{"/echo"});
        CHECK(observer->method_token == "POST");
        CHECK(observer->scheme == "http");
        CHECK(observer->authority == "127.0.0.1:" + std::to_string(server.port()));
        CHECK(observer->user_context == reinterpret_cast<std::uintptr_t>(context.get()));
        CHECK_FALSE(observer->via_proxy);
        CHECK(observer->last_result.status == 200);
        CHECK(observer->last_result.version == Version::Http11);
        CHECK(observer->last_result.headers_received);
        CHECK(observer->last_result.response_eof);
        CHECK_FALSE(observer->last_result.cancelled);
        CHECK(observer->last_result.request_body_bytes == 5);
        CHECK(observer->last_result.response_body_bytes == response.body.size());
        CHECK(observer->request_events == 5);
        CHECK(observer->response_events == response.body.size());
    }

    {
        auto observer = std::make_shared<ClientCapture>();
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        simple_http::ClientResponse response;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, r] = co_await client.get(base + "/redirect").send();
            out_ec = ec;
            response = std::move(r);
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(response.status == 200);
        CHECK(response.body == "final");
        CHECK(observer->started == 2);
        CHECK(observer->finished == 2);
        CHECK(observer->heads == 2);
        CHECK(observer->hops == (std::vector<int>{0, 1}));
        CHECK(observer->finish_statuses == (std::vector<int>{302, 200}));
        CHECK(observer->paths == (std::vector<std::string>{"/redirect", "/final"}));
    }

    {
        auto observer = std::make_shared<ClientCapture>();
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        cfg.retry_statuses = {503};
        cfg.max_retries = 1;
        cfg.retry_initial_backoff = 0ms;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        simple_http::ClientResponse response;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, r] = co_await client.get(base + "/retry").send();
            out_ec = ec;
            response = std::move(r);
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(response.status == 200);
        CHECK(response.body == "retry-ok");
        CHECK(observer->started == 1);
        CHECK(observer->finished == 1);
        CHECK(observer->heads == 1);
        CHECK(observer->finish_statuses == std::vector<int>{200});
    }

    {
        auto observer = std::make_shared<ClientCapture>();
        observer->skip = true;
        observer->events = true;
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        simple_http::ClientResponse response;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, r] = co_await client.post(base + "/echo").body("x").send();
            out_ec = ec;
            response = std::move(r);
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(response.status == 200);
        CHECK(response.body == "echo:x:none");
        CHECK(observer->started == 1);
        CHECK(observer->finished == 0);
        CHECK(observer->heads == 0);
        CHECK(observer->request_events == 0);
        CHECK(observer->response_events == 0);
    }

    server.stop();
}

// 模块: core/observer + client/server；层级: 协议集成测试（本机回环）
TEST_CASE("observer: client streaming, SSE and WebSocket handshake finish exactly once", "[observer][client]") {
    ServerConfig server_cfg;
    server_cfg.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    server_cfg.shutdown_grace = 100ms;
    Server server{server_cfg};
    server.router().post("/stream", [](Request &req, Response &res) -> Task {
        auto [ec, body] = co_await req.body().read_all();
        res.status(ec ? 400 : 200).content_type("text/plain");
        co_await res.begin();
        (void)co_await res.write("abc");
        (void)co_await res.finish("def");
    });
    server.router().get("/sse", [](Request &, Response &res) -> Task {
        res.status(200).content_type("text/event-stream");
        co_await res.send("data: hello\n\n");
    });
    server.router().route({Method::Get, Method::Connect}, "/ws", [](Request &req, Response &res) -> Task {
        if (!req.is_websocket()) {
            res.status(426);
            co_await res.send("");
            co_return;
        }
        auto [ec, ws] = co_await simple_http::WebSocketUpgrade::accept(req, res);
        if (!ec && ws) {
            (void)co_await ws->close();
        }
    });
    REQUIRE(server.start() == Error{});
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    const std::string ws_base = "ws://127.0.0.1:" + std::to_string(server.port());

    {
        auto observer = std::make_shared<ClientCapture>();
        observer->events = true;
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        std::string body;
        Error write_ec;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            simple_http::StreamOptions options;
            options.method = Method::Post;
            auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
            out_ec = ec;
            if (!ec && stream) {
                write_ec = co_await stream->write("hello");
                if (!write_ec) {
                    write_ec = co_await stream->finish();
                }
                auto [read_ec, data] = co_await stream->read_all();
                out_ec = read_ec;
                if (!read_ec) {
                    body = std::move(data);
                }
                stream.reset();
            }
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK_FALSE(write_ec);
        CHECK(body == "abcdef");
        CHECK(observer->started == 1);
        CHECK(observer->finished == 1);
        CHECK(observer->heads == 1);
        CHECK(observer->finish_statuses == std::vector<int>{200});
        CHECK(observer->last_result.status == 200);
        CHECK(observer->last_result.version == Version::Http11);
        CHECK(observer->last_result.response_eof);
        CHECK(observer->last_result.request_body_bytes == 5);
        CHECK(observer->last_result.response_body_bytes == 6);
        CHECK(observer->request_events == 5);
        CHECK(observer->response_events == 6);
    }

    {
        auto observer = std::make_shared<ClientCapture>();
        observer->events = true;
        ClientConfig cfg;
        cfg.observer = observer;
        cfg.default_version = simple_http::HttpVersionPolicy::Http11;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        std::string event_data;
        bool ended = false;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, stream] = co_await client.open_sse(base + "/sse");
            out_ec = ec;
            if (!ec && stream) {
                auto [read_ec, event] = co_await stream->read();
                if (!read_ec && event) {
                    event_data = event->data;
                } else {
                    out_ec = read_ec;
                }
                auto [end_ec, end_event] = co_await stream->read();
                if (end_ec) {
                    out_ec = end_ec;
                }
                ended = !end_ec && !end_event.has_value();
                stream.reset();
            }
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(event_data == "hello");
        CHECK(ended);
        CHECK(observer->started == 1);
        CHECK(observer->finished == 1);
        CHECK(observer->heads == 1);
        CHECK(observer->finish_statuses == std::vector<int>{200});
        CHECK(observer->last_result.response_eof);
        CHECK(observer->last_result.response_body_bytes == std::string_view("data: hello\n\n").size());
        CHECK(observer->response_events == observer->last_result.response_body_bytes);
    }

    {
        auto observer = std::make_shared<ClientCapture>();
        ClientConfig cfg;
        cfg.observer = observer;
        simple_http::corosio::io_context ioc{1};
        Error out_ec;
        bool opened = false;
        run_client_task(ioc, [&]() -> Task {
            Client client{ioc, cfg};
            auto [ec, ws] = co_await client.open_websocket(ws_base + "/ws");
            out_ec = ec;
            opened = !ec && ws != nullptr;
            ws.reset();
            client.shutdown();
            co_return;
        });
        CHECK_FALSE(out_ec);
        CHECK(opened);
        CHECK(observer->started == 1);
        CHECK(observer->finished == 1);
        CHECK(observer->heads == 1);
        CHECK(observer->finish_statuses == std::vector<int>{101});
        CHECK(observer->last_result.status == 101);
        CHECK(observer->last_result.headers_received);
        CHECK(observer->last_result.upgraded);
        CHECK_FALSE(observer->last_result.response_eof);
    }

    server.stop();
}

// 模块: core/observer + server；层级: 协议集成测试（本机回环）
TEST_CASE("observer: per-listener observer overrides ServerConfig observer", "[observer][server]") {
    auto global = std::make_shared<ServerCapture>();
    auto listener_observer = std::make_shared<ServerCapture>();
    ServerConfig cfg;
    cfg.observer = global;
    cfg.shutdown_grace = 100ms;
    simple_http::TcpListenerConfig listener;
    listener.listen = simple_http::corosio::endpoint{simple_http::corosio::ipv4_address::loopback(), 0};
    listener.observer = listener_observer;
    cfg.listeners.push_back(listener);
    Server server{cfg};
    server.router().get("/ping", [](Request &, Response &res) -> Task {
        res.status(200);
        co_await res.send("pong");
    });
    REQUIRE(server.start() == Error{});
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port(0)) + "/ping";

    ClientConfig client_cfg;
    client_cfg.default_version = simple_http::HttpVersionPolicy::Http11;
    simple_http::corosio::io_context ioc{1};
    Error out_ec;
    simple_http::ClientResponse response;
    run_client_task(ioc, [&]() -> Task {
        Client client{ioc, client_cfg};
        auto [ec, r] = co_await client.get(url).send();
        out_ec = ec;
        response = std::move(r);
        client.shutdown();
        co_return;
    });
    CHECK_FALSE(out_ec);
    CHECK(response.status == 200);
    CHECK(response.body == "pong");
    server.stop(); // join workers before reading observer state
    CHECK(listener_observer->started == 1);
    CHECK(listener_observer->finished == 1);
    CHECK(listener_observer->finish_status == 200);
    CHECK(global->started == 0);
    CHECK(global->finished == 0);
}
