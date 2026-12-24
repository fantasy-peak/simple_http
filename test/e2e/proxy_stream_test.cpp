// Streaming HTTP reverse proxy e2e: unbuffered delivery, trailers, >64 MiB
// request/response bodies, early upstream responses, mid-stream aborts and
// unified WebSocket Upgrade through the same proxy handler.

#include <simple_http.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>

#include "../support/ws_test_support.h"

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

constexpr std::size_t kLargeBytes = 64u * 1024 * 1024 + 1;

http::capy::task<bool> write_all(corosio::tcp_socket &socket, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, n] = co_await socket.write_some(http::capy::const_buffer(bytes.data(), bytes.size()));
        if (ec || n == 0) {
            co_return false;
        }
        bytes.remove_prefix(n);
    }
    co_return true;
}

http::capy::task<std::string> read_until_eof(corosio::tcp_socket &socket) {
    std::string out;
    char buf[4096];
    for (;;) {
        auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(buf, sizeof(buf)));
        if (ec == capy::cond::eof || n == 0) {
            break;
        }
        if (ec) {
            break;
        }
        out.append(buf, n);
    }
    co_return out;
}

capy::task<> run_client(corosio::io_context &ioc, std::uint16_t front_port, std::atomic<bool> &stream_gate, bool &ok) {
    http::ClientConfig client_cfg;
    client_cfg.max_body_bytes = 0;
    http::Client client{ioc, client_cfg};
    const std::string base = "http://127.0.0.1:" + std::to_string(front_port);

    // 1. Chunked stream must deliver the first chunk before the backend finishes.
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/stream", options);
        if (ec || !stream) {
            std::fprintf(stderr, "open /stream failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            auto start = std::chrono::steady_clock::now();
            std::string first;
            for (;;) {
                auto [rec, chunk] = co_await stream->read();
                if (rec) {
                    std::fprintf(stderr, "/stream read failed: %s\n", rec.message().c_str());
                    ok = false;
                    break;
                }
                if (!chunk.data.empty()) {
                    first = chunk.data;
                    break;
                }
                if (chunk.eof) {
                    break;
                }
            }
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            stream_gate.store(true);
            std::string rest;
            for (;;) {
                auto [rec, chunk] = co_await stream->read();
                if (rec) {
                    ok = false;
                    break;
                }
                if (chunk.eof) {
                    break;
                }
                rest += chunk.data;
            }
            if (first != "one" || rest != "two" || elapsed.count() >= 1000) {
                std::fprintf(stderr, "/stream mismatch first=[%s] rest=[%s] elapsed=%lldms\n", first.c_str(),
                             rest.c_str(), static_cast<long long>(elapsed.count()));
                ok = false;
            }
        }
    }

    // 2. Response trailers are forwarded.
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/trailer", options);
        if (ec || !stream) {
            std::fprintf(stderr, "open /trailer failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            auto [body_ec, body] = co_await stream->read_all();
            if (body_ec || body != "body") {
                std::fprintf(stderr, "/trailer body failed: %s [%s]\n", body_ec.message().c_str(), body.c_str());
                ok = false;
            }
            const auto trailer = stream->trailers().get("x-trailer");
            if (!trailer.has_value() || *trailer != "done") {
                std::fprintf(stderr, "/trailer missing trailer\n");
                ok = false;
            }
        }
    }

    // 3. Large response (>64 MiB) streams without a buffering cap.
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/large", options);
        if (ec || !stream) {
            std::fprintf(stderr, "open /large failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            std::size_t total = 0;
            for (;;) {
                auto [rec, chunk] = co_await stream->read();
                if (rec) {
                    std::fprintf(stderr, "/large read failed: %s\n", rec.message().c_str());
                    ok = false;
                    break;
                }
                if (chunk.eof) {
                    break;
                }
                total += chunk.data.size();
            }
            if (total != kLargeBytes) {
                std::fprintf(stderr, "/large bytes=%zu want=%zu\n", total, kLargeBytes);
                ok = false;
            }
        }
    }

    // 4. Large fixed-length request upload (>64 MiB) reaches the backend intact.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = true;
        options.request_content_length = kLargeBytes;
        auto [ec, stream] = co_await client.open_stream(base + "/echo-len", options);
        if (ec || !stream) {
            std::fprintf(stderr, "open /echo-len failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            std::string chunk(64 * 1024, 'x');
            std::size_t remaining = kLargeBytes;
            bool upload_ok = true;
            while (remaining > 0) {
                const std::size_t take = std::min(remaining, chunk.size());
                if (const auto wec = co_await stream->write(std::string_view(chunk.data(), take))) {
                    std::fprintf(stderr, "/echo-len write failed: %s\n", wec.message().c_str());
                    upload_ok = false;
                    break;
                }
                remaining -= take;
            }
            if (upload_ok) {
                if (const auto fec = co_await stream->finish()) {
                    std::fprintf(stderr, "/echo-len finish failed: %s\n", fec.message().c_str());
                    upload_ok = false;
                }
            }
            if (upload_ok) {
                auto [body_ec, body] = co_await stream->read_all();
                const std::string want = std::to_string(kLargeBytes);
                if (body_ec || body != want) {
                    std::fprintf(stderr, "/echo-len body failed: %s [%s] want=%s\n", body_ec.message().c_str(),
                                 body.c_str(), want.c_str());
                    ok = false;
                }
            } else {
                ok = false;
            }
        }
    }

    // 5. Early upstream response while the client is still uploading.
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            std::fprintf(stderr, "early connect failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            const std::string head = "POST /early HTTP/1.1\r\nHost: test\r\nContent-Length: 1000000\r\n\r\n"
                                     "0123456789";
            (void)co_await write_all(socket, head);
            const std::string response = co_await read_until_eof(socket);
            if (response.find("HTTP/1.1 413") == std::string::npos || response.find("too big") == std::string::npos) {
                std::fprintf(stderr, "early response mismatch: [%s]\n", response.c_str());
                ok = false;
            }
        }
    }

    // 5b. Informational (103 Early Hints) responses are forwarded before the final head.
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            ok = false;
        } else {
            (void)co_await write_all(socket, "GET /hints HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            if (response.find("HTTP/1.1 103") == std::string::npos ||
                response.find("link: </x>; rel=preload") == std::string::npos ||
                response.find("HTTP/1.1 200") == std::string::npos || response.find("ok") == std::string::npos) {
                std::fprintf(stderr, "/hints response mismatch: [%s]\n", response.c_str());
                ok = false;
            }
        }
    }

    // 5c. Expect: 100-continue is handled end to end.
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            ok = false;
        } else {
            (void)co_await write_all(socket, "POST /expect HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                             "Expect: 100-continue\r\nContent-Length: 5\r\n\r\n");
            std::string interim;
            char buf[1024];
            while (interim.find("\r\n\r\n") == std::string::npos) {
                auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(buf, sizeof(buf)));
                if (ec || n == 0) {
                    break;
                }
                interim.append(buf, n);
            }
            if (interim.find("HTTP/1.1 100") == std::string::npos) {
                std::fprintf(stderr, "/expect missing 100 Continue: [%s]\n", interim.c_str());
                ok = false;
            }
            (void)co_await write_all(socket, "hello");
            std::string rest = interim.substr(
                interim.find("\r\n\r\n") == std::string::npos ? interim.size() : interim.find("\r\n\r\n") + 4);
            rest += co_await read_until_eof(socket);
            if (rest.find("HTTP/1.1 200") == std::string::npos || rest.find("got:5") == std::string::npos) {
                std::fprintf(stderr, "/expect final mismatch: [%s]\n", rest.c_str());
                ok = false;
            }
        }
    }

    // 6. Mid-stream upstream failure aborts the downstream response.
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            ok = false;
        } else {
            (void)co_await write_all(socket, "GET /abort HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            if (response.find("HTTP/1.1 200") == std::string::npos || response.find("half") == std::string::npos ||
                response.find("0\r\n\r\n") != std::string::npos) {
                std::fprintf(stderr, "/abort response mismatch: [%s]\n", response.c_str());
                ok = false;
            }
        }
    }

    // 7. WebSocket through the same proxy handler.
    {
        auto [ec, ws] = co_await client.open_websocket("ws://127.0.0.1:" + std::to_string(front_port) + "/echo");
        if (ec || !ws) {
            std::fprintf(stderr, "proxy ws open failed: %s\n", ec.message().c_str());
            ok = false;
        } else {
            if (co_await ws->write_text("hello")) {
                ok = false;
            } else {
                auto [rec, msg] = co_await ws->read();
                if (rec || !msg || msg->data != "hello") {
                    std::fprintf(stderr, "proxy ws echo failed\n");
                    ok = false;
                }
            }
            (void)co_await ws->close(1000);
        }
    }

    ioc.stop();
    co_return;
}

} // namespace

int main() {
    std::atomic<bool> stream_gate{false};
    http::ServerConfig backend_cfg;
    backend_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    backend_cfg.worker_threads = 1;
    backend_cfg.h1_limits.max_body_bytes = 0;
    http::Server backend{backend_cfg};
    backend.router()
        .get("/stream",
             [&stream_gate](http::Request &, http::Response &res) -> http::Task {
                 res.content_type("text/plain");
                 co_await res.begin();
                 co_await res.write("one");
                 (void)co_await res.flush();
                 for (int i = 0; i < 3000 && !stream_gate.load(); ++i) {
                     co_await corosio::delay(std::chrono::milliseconds{1});
                 }
                 co_await res.write("two");
                 (void)co_await res.finish();
             })
        .get("/trailer",
             [](http::Request &, http::Response &res) -> http::Task {
                 res.trailer("x-trailer", "done");
                 co_await res.begin();
                 co_await res.write("body");
                 co_await res.finish();
             })
        .get("/large",
             [](http::Request &, http::Response &res) -> http::Task {
                 res.content_type("application/octet-stream");
                 co_await res.begin();
                 const std::string chunk(64 * 1024, 'a');
                 std::size_t remaining = kLargeBytes;
                 while (remaining > 0) {
                     const std::size_t take = std::min(remaining, chunk.size());
                     const auto wec = co_await res.write(std::string_view(chunk.data(), take));
                     if (wec) {
                         co_return;
                     }
                     remaining -= take;
                 }
                 co_await res.finish();
             })
        .post("/echo-len",
              [](http::Request &req, http::Response &res) -> http::Task {
                  std::size_t total = 0;
                  for (;;) {
                      auto [ec, chunk] = co_await req.body().read();
                      if (ec || chunk.eof) {
                          break;
                      }
                      total += chunk.data.size();
                  }
                  co_await res.send(std::to_string(total));
              })
        .post("/early",
              [](http::Request &, http::Response &res) -> http::Task {
                  res.status(http::status::payload_too_large).content_type("text/plain");
                  co_await res.send("too big");
              })
        .post("/expect",
              [](http::Request &req, http::Response &res) -> http::Task {
                  std::size_t total = 0;
                  for (;;) {
                      auto [ec, chunk] = co_await req.body().read();
                      if (ec || chunk.eof) {
                          break;
                      }
                      total += chunk.data.size();
                  }
                  co_await res.send("got:" + std::to_string(total));
              })
        .get("/hints",
             [](http::Request &, http::Response &res) -> http::Task {
                 http::Headers hints;
                 hints.add("link", "</x>; rel=preload");
                 (void)co_await res.send_informational(103, std::move(hints));
                 co_await res.send("ok");
             })
        .get("/abort", [](http::Request &, http::Response &res) -> http::Task {
            res.content_type("text/plain");
            co_await res.begin();
            co_await res.write("half");
        });
    http::ws_test::ws(backend.router(), "/echo", [](http::Request &, http::WebSocket &ws) -> http::Task {
        auto [ec, msg] = co_await ws.read();
        if (!ec && msg.has_value()) {
            (void)co_await ws.write_text(msg->data);
        }
    });
    if (auto ec = backend.start()) {
        std::fprintf(stderr, "backend start: %s\n", ec.message().c_str());
        return 1;
    }

    http::ServerConfig front_cfg;
    front_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    front_cfg.worker_threads = 1;
    front_cfg.h1_limits.max_body_bytes = 0;
    http::Server front{front_cfg};
    http::proxy::ProxyConfig cfg;
    cfg.target.host = "127.0.0.1";
    cfg.target.port = backend.port();
    cfg.target.total_timeout = std::chrono::milliseconds{60000};
    cfg.target.response_header_timeout = std::chrono::milliseconds{10000};
    http::proxy::HttpReverseProxy proxy{cfg};
    front.router().fallback(proxy.handler());
    if (auto ec = front.start()) {
        std::fprintf(stderr, "front start: %s\n", ec.message().c_str());
        backend.stop();
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_client(ioc, front.port(), stream_gate, ok));
        ioc.run();
    }
    proxy.shutdown();
    front.stop();
    backend.stop();
    if (!ok) {
        std::fprintf(stderr, "proxy stream tests FAILED\n");
        return 1;
    }
    std::printf("proxy stream tests PASSED\n");
    return 0;
}
