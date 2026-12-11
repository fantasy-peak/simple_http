// Streaming client test: chunked upload and incremental response reads.

#include <simple_http.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, std::uint16_t tls_port, bool &ok) {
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

    // HTTP/2 prior knowledge: the same upload/download over a dedicated h2
    // stream (ALPN would select h2 for https).
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_up_ec, h2_up] = co_await client.open_stream(base + "/upload", options);
        if (h2_up_ec || !h2_up) {
            std::fprintf(stderr, "h2 open upload failed: %s\n", h2_up_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        if ((co_await h2_up->write("abc")).operator bool() || (co_await h2_up->write("def")).operator bool() ||
            (co_await h2_up->finish()).operator bool()) {
            std::fprintf(stderr, "h2 upload write failed\n");
            ok = false;
            ioc.stop();
            co_return;
        }
        auto [h2_up_body_ec, h2_up_body] = co_await h2_up->read_all(4096);
        if (h2_up_body_ec || h2_up_body != "6:abcdef" || h2_up->status() != 200) {
            std::fprintf(stderr, "h2 upload response: [%s] ec=%s status=%d\n", h2_up_body.c_str(),
                         h2_up_body_ec.message().c_str(), h2_up->status());
            ok = false;
        }
    }
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_down_ec, h2_down] = co_await client.open_stream(base + "/big", options);
        if (h2_down_ec || !h2_down) {
            std::fprintf(stderr, "h2 open big failed: %s\n", h2_down_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        // End the request stream; the handler answers without reading a body.
        (void)co_await h2_down->finish();
        auto [h2_body_ec, h2_body] = co_await h2_down->read_all(4096);
        if (h2_body_ec || h2_body != "abcd" || h2_down->status() != 200) {
            std::fprintf(stderr, "h2 download response: [%s] ec=%s status=%d\n", h2_body.c_str(),
                         h2_body_ec.message().c_str(), h2_down->status());
            ok = false;
        }
    }
    // Flow control both ways: a 128 KiB upload crosses the initial 64 KiB
    // stream window, and a 200 KiB response crosses it on the way back.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_ec, h2_stream] = co_await client.open_stream(base + "/sink", options);
        if (h2_ec || !h2_stream) {
            std::fprintf(stderr, "h2 open sink failed: %s\n", h2_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        const std::string chunk(8192, 'x');
        bool write_ok = true;
        for (int i = 0; i < 16 && write_ok; ++i) {
            write_ok = !(co_await h2_stream->write(chunk));
        }
        if (!write_ok || (co_await h2_stream->finish())) {
            std::fprintf(stderr, "h2 sink write failed\n");
            ok = false;
        } else {
            auto [sink_ec, sink_body] = co_await h2_stream->read_all(4096);
            if (sink_ec || sink_body != "131072") {
                std::fprintf(stderr, "h2 sink response: [%s] ec=%s\n", sink_body.c_str(), sink_ec.message().c_str());
                ok = false;
            }
        }
    }
    // Compression must be decoded while streaming, over both protocols.
    {
        http::StreamOptions options;
        options.version = http::HttpVersionPolicy::Http11;
        auto [gz_ec, gz_stream] = co_await client.open_stream(base + "/gz", options);
        if (gz_ec || !gz_stream) {
            std::fprintf(stderr, "h1 open gz failed: %s\n", gz_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        (void)co_await gz_stream->finish();
        auto [gz_body_ec, gz_body] = co_await gz_stream->read_all(4096);
        if (gz_body_ec || gz_body != "streamed-gzip-body") {
            std::fprintf(stderr, "h1 gz body: [%s] ec=%s\n", gz_body.c_str(), gz_body_ec.message().c_str());
            ok = false;
        }
    }
    {
        http::StreamOptions options;
        options.version = http::HttpVersionPolicy::Http2;
        auto [gz_ec, gz_stream] = co_await client.open_stream(base + "/gz", options);
        if (gz_ec || !gz_stream) {
            std::fprintf(stderr, "h2 open gz failed: %s\n", gz_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        (void)co_await gz_stream->finish();
        auto [gz_body_ec, gz_body] = co_await gz_stream->read_all(4096);
        if (gz_body_ec || gz_body != "streamed-gzip-body") {
            std::fprintf(stderr, "h2 gz body: [%s] ec=%s\n", gz_body.c_str(), gz_body_ec.message().c_str());
            ok = false;
        }
    }
    // TLS + ALPN h2: the same dedicated stream over an https origin.
    {
        http::ClientConfig tls_config;
        tls_config.verify_peer = false; // self-signed e2e certificate
        http::Client tls_client{ioc, tls_config};
        const std::string tls_base = "https://127.0.0.1:" + std::to_string(tls_port);
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        auto [tls_ec, tls_stream] = co_await tls_client.open_stream(tls_base + "/blob", options);
        if (tls_ec || !tls_stream) {
            std::fprintf(stderr, "h2 TLS open blob failed: %s\n", tls_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        (void)co_await tls_stream->finish();
        auto [tls_body_ec, tls_body] = co_await tls_stream->read_all(300000);
        if (tls_body_ec || tls_body.size() != 200000 || tls_stream->status() != 200) {
            std::fprintf(stderr, "h2 TLS blob: size=%zu ec=%s status=%d\n", tls_body.size(),
                         tls_body_ec.message().c_str(), tls_stream->status());
            ok = false;
        }
    }
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        auto [h2_ec, h2_stream] = co_await client.open_stream(base + "/blob", options);
        if (h2_ec || !h2_stream) {
            std::fprintf(stderr, "h2 open blob failed: %s\n", h2_ec.message().c_str());
            ok = false;
            ioc.stop();
            co_return;
        }
        (void)co_await h2_stream->finish();
        auto [blob_ec, blob] = co_await h2_stream->read_all(300000);
        if (blob_ec || blob.size() != 200000) {
            std::fprintf(stderr, "h2 blob response: size=%zu ec=%s\n", blob.size(), blob_ec.message().c_str());
            ok = false;
        }
    }
    ioc.stop();
}

} // namespace

int main() {
    http::ServerConfig config;
    config.h2c = true; // sniff the h2 preface so the same port serves h1 and h2c
    http::Server server{config};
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
    server.router().post("/sink", [](http::Request &request, http::Response &response) -> http::Task {
        auto [ec, body] = co_await request.body().read_all(1 << 20);
        if (ec) {
            response.status(400);
            co_await response.send("bad");
            co_return;
        }
        co_await response.send(std::to_string(body.size()));
    });
    server.router().get("/blob", [](http::Request &, http::Response &response) -> http::Task {
        co_await response.send(std::string(200000, 'z'));
    });
    server.router().get("/gz", [](http::Request &request, http::Response &response) -> http::Task {
        const std::string plain = "streamed-gzip-body";
        response.content_type("text/plain");
        const auto accept = request.header("accept-encoding");
        if (accept && accept->find("gzip") != std::string_view::npos) {
            response.header("content-encoding", "gzip");
            co_await response.send(http::compress_all(http::kEncodingGzip, plain, http::CompressionConfig{}));
        } else {
            co_await response.send(plain);
        }
    });
    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        return 1;
    }

    http::ServerConfig tls_config;
    tls_config.tls = http::TlsConfig{
        .certificate_chain_file = "test/tls_certificates/server_cert.pem",
        .private_key_file = "test/tls_certificates/server_key.pem",
        .alpn_http2 = true,
    };
    http::Server tls_server{std::move(tls_config)};
    tls_server.router().get("/blob", [](http::Request &, http::Response &response) -> http::Task {
        co_await response.send(std::string(200000, 'z'));
    });
    if (auto ec = tls_server.start()) {
        std::fprintf(stderr, "tls server: %s\n", ec.message().c_str());
        return 1;
    }

    bool ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run_client(ioc, server.port(), tls_server.port(), ok));
        ioc.run();
    }
    tls_server.stop();
    server.stop();
    if (!ok) {
        std::fprintf(stderr, "client stream test FAILED\n");
        return 1;
    }
    std::printf("client stream tests PASSED\n");
    return 0;
}
