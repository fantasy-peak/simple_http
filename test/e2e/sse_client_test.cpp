// Client SSE test: chunked streaming and fixed-length bodies.

#include <simple_http.h>

#include <cstdio>
#include <memory>
#include <string>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::Client client(ioc);
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto [ec, stream] = co_await client.open_sse(base + "/events");
    if (ec || !stream) {
        std::fprintf(stderr, "open_sse failed: %s\n", ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [ec1, first] = co_await stream->read();
    auto [ec2, second] = co_await stream->read();
    auto [ec3, end] = co_await stream->read();
    ok = !ec1 && first.has_value() && first->event == "tick" && first->data == "one" && !ec2 && second.has_value() &&
         second->event == "message" && second->data == "two" && !ec3 && !end.has_value();
    if (!ok) {
        std::fprintf(stderr, "chunked SSE mismatch: %s/%s/%s\n", ec1.message().c_str(), ec2.message().c_str(),
                     ec3.message().c_str());
    }

    auto [ec4, fixed] = co_await client.open_sse(base + "/events-fixed");
    if (!ok || ec4 || !fixed) {
        std::fprintf(stderr, "open_sse fixed failed: %s\n", ec4.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [ec5, event] = co_await fixed->read();
    ok = !ec5 && event.has_value() && event->data == "three";

    // HTTP/2 prior knowledge: the same event streams over a dedicated h2 stream.
    {
        http::SseOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_ec, h2_stream] = co_await client.open_sse(base + "/events", options);
        if (h2_ec || !h2_stream) {
            std::fprintf(stderr, "h2 open_sse failed: %s\n", h2_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        auto [h2_ec1, h2_first] = co_await h2_stream->read();
        auto [h2_ec2, h2_second] = co_await h2_stream->read();
        auto [h2_ec3, h2_end] = co_await h2_stream->read();
        ok = ok && !h2_ec1 && h2_first.has_value() && h2_first->event == "tick" && h2_first->data == "one" && !h2_ec2 &&
             h2_second.has_value() && h2_second->event == "message" && h2_second->data == "two" && !h2_ec3 &&
             !h2_end.has_value();
        if (!ok) {
            std::fprintf(stderr, "h2 SSE mismatch: %s/%s/%s\n", h2_ec1.message().c_str(), h2_ec2.message().c_str(),
                         h2_ec3.message().c_str());
        }
    }
    {
        http::SseOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_ec, h2_fixed] = co_await client.open_sse(base + "/events-fixed", options);
        if (h2_ec || !h2_fixed) {
            std::fprintf(stderr, "h2 open_sse fixed failed: %s\n", h2_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        auto [h2_event_ec, h2_event] = co_await h2_fixed->read();
        ok = ok && !h2_event_ec && h2_event.has_value() && h2_event->data == "three";
    }
    // A long-lived SSE stream must not inherit ClientConfig::max_body_bytes as a
    // lifetime cap (h1 has no such cap either).
    {
        http::ClientConfig small_config;
        small_config.max_body_bytes = 1024;
        http::Client small_client{ioc, small_config};
        http::SseOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [long_ec, long_stream] = co_await small_client.open_sse(base + "/events-long", options);
        if (long_ec || !long_stream) {
            std::fprintf(stderr, "h2 open_sse long failed: %s\n", long_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        std::size_t events = 0;
        http::Error read_ec{};
        for (;;) {
            auto [event_ec, event] = co_await long_stream->read();
            if (event_ec) {
                read_ec = event_ec;
                break;
            }
            if (!event.has_value()) {
                break;
            }
            ++events;
        }
        if (read_ec || events != 200) {
            std::fprintf(stderr, "h2 long SSE: events=%zu ec=%s\n", events, read_ec.message().c_str());
            ok = false;
        }
    }
    ioc.stop();
}

} // namespace

int main() {
    http::ServerConfig config;
    config.h2c = true; // same port serves h1 SSE and h2c prior knowledge
    http::Server server{config};
    server.router().get("/events", [](http::Request &, http::Response &response) -> http::Task {
        response.content_type("text/event-stream");
        co_await response.begin();
        co_await response.write("event: tick\ndata: one\n\n");
        co_await response.finish("data: two\n\n");
    });
    server.router().get("/events-fixed", [](http::Request &, http::Response &response) -> http::Task {
        response.content_type("text/event-stream");
        co_await response.send("data: three\n\n");
    });
    server.router().get("/events-long", [](http::Request &, http::Response &response) -> http::Task {
        response.content_type("text/event-stream");
        co_await response.begin();
        for (int i = 0; i < 200; ++i) {
            co_await response.write("data: " + std::string(96, 'e') + "\n\n");
        }
        co_await response.finish("");
    });
    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        return 1;
    }

    bool ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), ok));
        ioc.run();
    }
    server.stop();
    if (!ok) {
        std::fprintf(stderr, "SSE client test FAILED\n");
        return 1;
    }
    std::printf("SSE client tests PASSED\n");
    return 0;
}
