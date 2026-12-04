// Streaming client test: chunked upload and incremental response reads.

#include <simple_http.h>

#include <cstdio>
#include <string>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, bool &ok) {
    http::Client client(ioc);
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto [up_ec, up] = co_await client.open_stream(base + "/upload", http::Method::Post);
    if (up_ec || !up) {
        std::fprintf(stderr, "open upload failed: %s\n", up_ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    if ((co_await up->write("abc")).operator bool() || (co_await up->write("def")).operator bool() ||
        (co_await up->finish()).operator bool()) {
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [up_body_ec, up_body] = co_await up->read_all(4096);
    if (up_body_ec || up_body != "6:abcdef") {
        std::fprintf(stderr, "upload response: status=%d headers=%zu body=[%s] ec=%s\n", up->status(),
                     up->head().headers.size(), up_body.c_str(), up_body_ec.message().c_str());
        if (const auto cl = up->head().headers.get("content-length")) {
            std::fprintf(stderr, "content-length=[%.*s]\n", static_cast<int>(cl->size()), cl->data());
        }
        ok = false;
        ioc.stop();
        co_return;
    }

    auto [down_ec, down] = co_await client.open_stream(base + "/big", http::Method::Get);
    if (down_ec || !down) {
        std::fprintf(stderr, "open big failed: %s\n", down_ec.message().c_str());
        ok = false;
        ioc.stop();
        co_return;
    }
    auto [down_body_ec, down_body] = co_await down->read_all(4096);
    ok = !down_body_ec && down_body == "abcd" && down->status() == 200;
    if (!ok) {
        std::fprintf(stderr, "down response: %s [%s]\n", down_body_ec.message().c_str(), down_body.c_str());
    }
    ioc.stop();
}

} // namespace

int main() {
    http::Server server;
    server.router()
        .post("/upload",
              [](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, body] = co_await request.body().read_all(4096);
                  if (ec) {
                      response.status(400);
                      co_await response.send("bad");
                      co_return;
                  }
                  co_await response.send(std::to_string(body.size()) + ":" + body);
              })
        .get("/big", [](http::Request &, http::Response &response) -> http::Task {
            co_await response.begin();
            co_await response.write("ab");
            co_await response.finish("cd");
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
        std::fprintf(stderr, "client stream test FAILED\n");
        return 1;
    }
    std::printf("client stream tests PASSED\n");
    return 0;
}
