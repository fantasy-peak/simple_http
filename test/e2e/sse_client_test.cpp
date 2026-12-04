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
    ioc.stop();
}

} // namespace

int main() {
    http::Server server;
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
