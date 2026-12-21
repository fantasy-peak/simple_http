// Real-world smoke test for the coroutine-native simple_http::Client.
// Exercises real public endpoints directly and through a local HTTP proxy.
#include <simple_http.h>

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/delay.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;
using namespace std::chrono_literals;

namespace {

constexpr const char *kCaBundle = "/etc/ssl/certs/ca-certificates.crt";
constexpr const char *kUserAgent = "simple_http-realworld/1.0";

struct Report {
    int passed = 0;
    int failed = 0;
    void ok(const std::string &name) {
        ++passed;
        std::printf("PASS  %s\n", name.c_str());
    }
    void fail(const char *name, const std::string &detail) {
        ++failed;
        std::printf("FAIL  %s: %s\n", name, detail.c_str());
    }
};

std::string snippet(const std::string &s, std::size_t n = 140) {
    std::string out = s.substr(0, std::min(n, s.size()));
    for (char &c : out) {
        if (c == '\n' || c == '\r' || c == '\t')
            c = ' ';
    }
    if (s.size() > n)
        out += "...";
    return out;
}

std::string version_str(http::Version v) { return std::string(http::to_string(v)); }

bool has(const std::string &haystack, std::string_view needle) { return haystack.find(needle) != std::string::npos; }

std::string ec_str(const http::Error &ec) {
    return ec.message() + " [" + ec.category().name() + ":" + std::to_string(ec.value()) + "]";
}

http::ClientConfig base_config() {
    http::ClientConfig cfg;
    cfg.ca_file = kCaBundle;
    cfg.enable_http2 = true;
    cfg.request_timeout = 30000ms;
    cfg.connect_timeout = 15000ms;
    cfg.tls_handshake_timeout = 15000ms;
    cfg.response_header_timeout = 15000ms;
    return cfg;
}

http::ClientConfig proxy_config(std::string proxy_host, std::uint16_t proxy_port) {
    auto cfg = base_config();
    cfg.proxy.kind = http::ProxyKind::Http;
    cfg.proxy.host = std::move(proxy_host);
    cfg.proxy.port = proxy_port;
    return cfg;
}

// -- named coroutines for concurrent requests ------------------------------

struct ConcurrentState {
    int remaining = 0;
    std::vector<std::string> results;
    bool all_ok = true;
};

http::Task concurrent_one(std::shared_ptr<http::Client> client, std::string url, std::shared_ptr<ConcurrentState> state,
                          int index) {
    auto [ec, r] = co_await client->get(std::move(url)).header("user-agent", kUserAgent).send();
    if (ec) {
        state->results.push_back("req" + std::to_string(index) + "=ERR:" + ec_str(ec));
        state->all_ok = false;
    } else {
        state->results.push_back("req" + std::to_string(index) + "=" + std::to_string(r.status) + "/" +
                                 version_str(r.version) + "/" + std::to_string(r.body.size()));
        if (!r.ok())
            state->all_ok = false;
    }
    --state->remaining;
}

struct ShutdownState {
    int remaining = 0;
    http::Error ec{};
    int status = 0;
};

http::Task shutdown_request_one(std::shared_ptr<http::Client> client, std::string url,
                                std::shared_ptr<ShutdownState> state) {
    auto [ec, r] = co_await client->get(std::move(url)).header("user-agent", kUserAgent).send();
    state->ec = ec;
    state->status = r.status;
    --state->remaining;
}

// -- test body -------------------------------------------------------------

http::Task run(corosio::io_context &ioc, Report &rep, std::string proxy_host, std::uint16_t proxy_port) {
    auto direct_cfg = base_config();
    auto proxied_cfg = proxy_config(proxy_host, proxy_port);
    auto br_cfg = proxy_config(proxy_host, proxy_port);
    br_cfg.accept_encodings = {"br", "gzip"};

    http::Client direct{ioc, direct_cfg};
    http::Client proxied{ioc, proxied_cfg};
    http::Client br_client{ioc, br_cfg};

    // 1. HTTP/1.1 forced GET example.com (direct).
    {
        auto [ec, r] = co_await direct.get("https://example.com/")
                           .version(http::HttpVersionPolicy::Http11)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec || !r.ok() || r.version != http::Version::Http11 || r.body.empty())
            rep.fail("h1_example_direct",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " ver=" + version_str(r.version));
        else
            rep.ok("h1_example_direct");
    }

    // 2. HTTP/2 forced GET example.com (direct, ALPN).
    {
        auto [ec, r] = co_await direct.get("https://example.com/")
                           .version(http::HttpVersionPolicy::Http2)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec || !r.ok() || r.version != http::Version::Http2)
            rep.fail("h2_example_direct",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " ver=" + version_str(r.version));
        else
            rep.ok("h2_example_direct");
    }

    // 3. Auto ALPN h2 to cloudflare.com (direct).
    {
        auto [ec, r] = co_await direct.get("https://www.cloudflare.com/").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || r.body.empty())
            rep.fail("auto_cloudflare_direct", ec ? ec_str(ec) : "status=" + std::to_string(r.status));
        else
            rep.ok("auto_cloudflare_direct(" + version_str(r.version) + ")");
    }

    // 4. GitHub API over auto HTTP/2 (direct, requires User-Agent).
    {
        auto [ec, r] = co_await direct.get("https://api.github.com/zen").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || r.body.empty())
            rep.fail("auto_github_api_direct", ec ? ec_str(ec) : "status=" + std::to_string(r.status));
        else
            rep.ok("auto_github_api_direct");
    }

    // 5. Plain HTTP direct.
    {
        auto [ec, r] = co_await direct.get("http://example.com/")
                           .version(http::HttpVersionPolicy::Http11)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec || !r.ok() || r.body.empty())
            rep.fail("plain_http_direct", ec ? ec_str(ec) : "status=" + std::to_string(r.status));
        else
            rep.ok("plain_http_direct");
    }

    // 6. Plain HTTP through HTTP proxy (absolute-form).
    {
        auto [ec, r] = co_await proxied.get("http://httpbin.org/get")
                           .version(http::HttpVersionPolicy::Http11)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec || !r.ok() || r.body.find("http://httpbin.org/get") == std::string::npos)
            rep.fail("plain_http_proxy_absolute_form",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " body=" + snippet(r.body));
        else
            rep.ok("plain_http_proxy_absolute_form");
    }

    // 7. Redirect chain via proxy.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/redirect/2").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || r.body.find("\"url\"") == std::string::npos)
            rep.fail("redirect_2_hops_proxy",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " body=" + snippet(r.body));
        else
            rep.ok("redirect_2_hops_proxy");
    }

    // 8. Automatic gzip decode via proxy.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/gzip").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || !r.uncompressed || r.body.find("\"gzipped\": true") == std::string::npos)
            rep.fail("gzip_auto_decode_proxy", ec ? ec_str(ec)
                                                  : "status=" + std::to_string(r.status) +
                                                        " decompressed=" + std::string(r.uncompressed ? "yes" : "no") +
                                                        " body=" + snippet(r.body));
        else
            rep.ok("gzip_auto_decode_proxy");
    }

    // 9. Brotli decode when accept_encodings advertises br.
    {
        auto [ec, r] = co_await br_client.get("https://httpbin.org/brotli").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || !r.uncompressed || r.body.find("\"brotli\": true") == std::string::npos)
            rep.fail("brotli_decode_proxy", ec ? ec_str(ec)
                                               : "status=" + std::to_string(r.status) +
                                                     " decompressed=" + std::string(r.uncompressed ? "yes" : "no") +
                                                     " body=" + snippet(r.body));
        else
            rep.ok("brotli_decode_proxy");
    }

    // 10. HEAD request.
    {
        auto [ec, r] = co_await direct.head("https://example.com/").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || !r.body.empty())
            rep.fail("head_example_direct",
                     ec ? ec_str(ec)
                        : "status=" + std::to_string(r.status) + " body_bytes=" + std::to_string(r.body.size()));
        else
            rep.ok("head_example_direct");
    }

    // 11. POST JSON via proxy.
    {
        const std::string payload = R"({"hello":"simple_http","n":42})";
        auto [ec, r] = co_await proxied.post("https://httpbin.org/post")
                           .content_type("application/json")
                           .header("user-agent", kUserAgent)
                           .body(payload)
                           .send();
        if (ec || !r.ok() || r.body.find("simple_http") == std::string::npos)
            rep.fail("post_json_proxy",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " body=" + snippet(r.body));
        else
            rep.ok("post_json_proxy");
    }

    // 12. Streaming GET over HTTP/1.1 (direct).
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await direct.open_stream("https://example.com/", opt);
        if (ec || !stream) {
            rep.fail("stream_h1_example_direct", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("stream_h1_example_direct", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
            if (rec || stream->status() != 200 || body.empty())
                rep.fail("stream_h1_example_direct",
                         rec ? ec_str(rec)
                             : "status=" + std::to_string(stream->status()) + " bytes=" + std::to_string(body.size()));
            else
                rep.ok("stream_h1_example_direct");
        }
    }

    // 13. Streaming GET over HTTP/2 via proxy.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http2;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await proxied.open_stream("https://httpbin.org/anything", opt);
        if (ec || !stream) {
            rep.fail("stream_h2_httpbin_proxy", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("stream_h2_httpbin_proxy", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
            if (rec || stream->status() != 200 || body.find("httpbin.org/anything") == std::string::npos)
                rep.fail("stream_h2_httpbin_proxy", rec ? ec_str(rec)
                                                        : "status=" + std::to_string(stream->status()) +
                                                              " ver=" + version_str(stream->head().version) +
                                                              " body=" + snippet(body));
            else
                rep.ok("stream_h2_httpbin_proxy(" + version_str(stream->head().version) + ")");
        }
    }

    // 14. Large streamed download (1 MiB) direct.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await direct.open_stream("https://speed.cloudflare.com/__down?bytes=1048576", opt);
        if (ec || !stream) {
            rep.fail("large_stream_download_direct", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("large_stream_download_direct", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(8 * 1024 * 1024);
            if (rec || stream->status() != 200 || body.size() < 1024 * 1024)
                rep.fail("large_stream_download_direct",
                         rec ? ec_str(rec)
                             : "status=" + std::to_string(stream->status()) + " bytes=" + std::to_string(body.size()));
            else
                rep.ok("large_stream_download_direct(" + std::to_string(body.size()) + " bytes)");
        }
    }

    // 15. Concurrent HTTP/2 streams on a persistent session.
    {
        auto h2_cfg = base_config();
        auto h2_client = std::make_shared<http::Client>(ioc, h2_cfg);
        auto state = std::make_shared<ConcurrentState>();
        state->remaining = 3;
        for (int i = 0; i < 3; ++i)
            http::capy::run_async(ioc.get_executor())(concurrent_one(h2_client, "https://example.com/", state, i));
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (state->remaining > 0 && std::chrono::steady_clock::now() < deadline)
            co_await corosio::delay(20ms);
        if (state->remaining != 0 || !state->all_ok) {
            std::string detail = "remaining=" + std::to_string(state->remaining);
            for (const auto &line : state->results)
                detail += " " + line;
            rep.fail("h2_concurrent_direct", detail);
        } else {
            rep.ok("h2_concurrent_direct");
        }
        h2_client->shutdown();
    }

    // 16. Untrusted CA must be rejected.
    {
        http::ClientConfig bad_cfg = base_config();
        bad_cfg.ca_file = "test/tls_certificates/ca_cert.pem";
        http::Client bad{ioc, bad_cfg};
        auto [ec, r] = co_await bad.get("https://example.com/").header("user-agent", kUserAgent).send();
        if (!ec)
            rep.fail("bad_ca_rejected", "UNEXPECTED SUCCESS status=" + std::to_string(r.status));
        else
            rep.ok("bad_ca_rejected(" + ec_str(ec) + ")");
        bad.shutdown();
    }

    // 17. Real WebSocket echo over proxy.
    {
        http::WebSocketOptions ws_opt;
        ws_opt.read_timeout = 15000ms;
        ws_opt.write_timeout = 15000ms;
        ws_opt.handshake_timeout = 20000ms;
        auto [ec, ws] = co_await proxied.open_websocket("wss://echo.websocket.org/", ws_opt);
        if (ec || !ws) {
            rep.fail("websocket_echo_proxy", ec ? ec_str(ec) : "null websocket");
        } else {
            bool echoed = false;
            std::string detail;
            if (auto wec = co_await ws->write_text("hello simple_http realworld")) {
                detail = "write: " + ec_str(wec);
            } else {
                for (int i = 0; i < 6; ++i) {
                    auto [rec, msg] = co_await ws->read();
                    if (rec) {
                        detail = "read: " + ec_str(rec);
                        break;
                    }
                    if (!msg.has_value()) {
                        detail = "closed before echo";
                        break;
                    }
                    if (msg->data.find("hello simple_http realworld") != std::string::npos) {
                        echoed = true;
                        break;
                    }
                    detail += "got=[" + snippet(msg->data, 60) + "] ";
                }
            }
            (void)co_await ws->close(1000);
            if (!echoed)
                rep.fail("websocket_echo_proxy", detail);
            else
                rep.ok("websocket_echo_proxy");
        }
    }

    // 18. Real SSE stream (Wikimedia recent changes) over proxy.
    {
        http::SseOptions sse_opt;
        sse_opt.headers.add("user-agent", kUserAgent);
        sse_opt.request_timeout = 25000ms;
        auto [ec, sse] = co_await proxied.open_sse("https://stream.wikimedia.org/v2/stream/recentchange", sse_opt);
        if (ec || !sse) {
            rep.fail("sse_wikimedia_proxy", ec ? ec_str(ec) : "null sse");
        } else {
            int received = 0;
            std::string detail;
            for (int i = 0; i < 2; ++i) {
                auto [rec, ev] = co_await sse->read();
                if (rec) {
                    detail = "read: " + ec_str(rec);
                    break;
                }
                if (!ev.has_value()) {
                    detail = "stream ended early";
                    break;
                }
                ++received;
                if (i == 0)
                    detail = "first event=" + ev->event + " data=" + snippet(ev->data, 60);
            }
            if (received < 2)
                rep.fail("sse_wikimedia_proxy", detail);
            else
                rep.ok("sse_wikimedia_proxy(" + std::to_string(received) + " events)");
        }
    }

    // 19. HTTP/3 over QUIC direct (optional build).
#ifdef SIMPLE_HTTP_ENABLE_HTTP3
    {
        auto [ec, r] = co_await direct.get("https://www.cloudflare.com/")
                           .version(http::HttpVersionPolicy::Http3)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec || !r.ok() || r.version != http::Version::Http3)
            rep.fail("h3_cloudflare_direct",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " ver=" + version_str(r.version));
        else
            rep.ok("h3_cloudflare_direct");
    }
#endif

    // 20. 4xx/5xx are normal responses, not transport errors.
    {
        auto [e404, r404] =
            co_await proxied.get("https://httpbin.org/status/404").header("user-agent", kUserAgent).send();
        auto [e500, r500] =
            co_await proxied.get("https://httpbin.org/status/500").header("user-agent", kUserAgent).send();
        if (e404 || r404.status != 404 || e500 || r500.status != 500)
            rep.fail("error_status_not_transport_error",
                     "404=" + (e404 ? ec_str(e404) : std::to_string(r404.status)) +
                         " 500=" + (e500 ? ec_str(e500) : std::to_string(r500.status)));
        else
            rep.ok("error_status_not_transport_error");
    }

    // 21. 204/304 are bodyless responses and still succeed.
    {
        auto [e204, r204] =
            co_await proxied.get("https://httpbin.org/status/204").header("user-agent", kUserAgent).send();
        auto [e304, r304] =
            co_await proxied.get("https://httpbin.org/status/304").header("user-agent", kUserAgent).send();
        if (e204 || r204.status != 204 || !r204.body.empty() || e304 || r304.status != 304 || !r304.body.empty())
            rep.fail(
                "bodyless_204_304_proxy",
                "204=" + (e204 ? ec_str(e204) : std::to_string(r204.status) + "/" + std::to_string(r204.body.size())) +
                    " 304=" +
                    (e304 ? ec_str(e304) : std::to_string(r304.status) + "/" + std::to_string(r304.body.size())));
        else
            rep.ok("bodyless_204_304_proxy");
    }

    // 22. Per-request head timeout fires before a slow server answers.
    {
        const auto t0 = std::chrono::steady_clock::now();
        auto [ec, r] = co_await proxied.get("https://httpbin.org/delay/5")
                           .timeout(1200ms, 1200ms)
                           .header("user-agent", kUserAgent)
                           .send();
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (!ec || ms > 4000)
            rep.fail("request_head_timeout_delay_proxy",
                     ec ? "timeout took too long: " + std::to_string(ms) + "ms"
                        : "expected timeout, got status=" + std::to_string(r.status));
        else
            rep.ok("request_head_timeout_delay_proxy(" + ec_str(ec) + ", " + std::to_string(ms) + "ms)");
    }

    // 23. DNS failure surfaces as an error quickly.
    {
        auto cfg = base_config();
        cfg.connect_timeout = 3000ms;
        cfg.request_timeout = 5000ms;
        http::Client dns_client{ioc, cfg};
        const auto t0 = std::chrono::steady_clock::now();
        auto [ec, r] = co_await dns_client.get("https://this-host-does-not-exist.invalid/")
                           .header("user-agent", kUserAgent)
                           .send();
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        dns_client.shutdown();
        if (!ec || ms > 4000)
            rep.fail("dns_failure_direct", ec ? "took too long: " + std::to_string(ms) + "ms"
                                              : "unexpected success status=" + std::to_string(r.status));
        else
            rep.ok("dns_failure_direct(" + ec_str(ec) + ", " + std::to_string(ms) + "ms)");
    }

    // 24. Unreachable endpoint is bounded by connect_timeout/request_timeout.
    {
        auto cfg = base_config();
        cfg.connect_timeout = 800ms;
        cfg.request_timeout = 3000ms;
        http::Client dead_client{ioc, cfg};
        const auto t0 = std::chrono::steady_clock::now();
        auto [ec, r] = co_await dead_client.get("http://127.0.0.1:1/").header("user-agent", kUserAgent).send();
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        dead_client.shutdown();
        if (!ec || ms > 3000)
            rep.fail("connect_timeout_loopback", ec ? "took too long: " + std::to_string(ms) + "ms"
                                                    : "unexpected success status=" + std::to_string(r.status));
        else
            rep.ok("connect_timeout_loopback(" + ec_str(ec) + ", " + std::to_string(ms) + "ms)");
    }

    // 25. Streaming whole-request timeout covers body reads.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        opt.request_timeout = 1200ms;
        const auto t0 = std::chrono::steady_clock::now();
        auto [ec, stream] =
            co_await proxied.open_stream("https://httpbin.org/drip?numbytes=1000&duration=5&delay=0", opt);
        std::string detail;
        bool timed_out = false;
        if (ec || !stream) {
            detail = ec ? ec_str(ec) : "null stream";
        } else if (auto fec = co_await stream->finish()) {
            detail = "finish: " + ec_str(fec);
        } else {
            auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (rec == std::errc::timed_out && ms < 4000)
                timed_out = true;
            else
                detail = rec ? ec_str(rec) : "unexpected success bytes=" + std::to_string(body.size());
        }
        if (!timed_out)
            rep.fail("stream_request_timeout_proxy", detail);
        else
            rep.ok("stream_request_timeout_proxy");
    }

    // 26. Redirect cap is reported as too_many_redirects.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/redirect/5")
                           .max_redirects(2)
                           .header("user-agent", kUserAgent)
                           .send();
        if (!http::is_client_error(ec, http::ClientErrc::too_many_redirects))
            rep.fail("max_redirects_exceeded", ec ? ec_str(ec) : "unexpected status=" + std::to_string(r.status));
        else
            rep.ok("max_redirects_exceeded");
    }

    // 27. CookieJar stores Set-Cookie from a redirect and replays it.
    {
        http::ClientConfig ccfg = proxy_config(proxy_host, proxy_port);
        http::Client cookie_client{ioc, ccfg};
        auto [ec1, r1] = co_await cookie_client.get("https://httpbin.org/cookies/set?simple_http_cookie=abc123")
                             .header("user-agent", kUserAgent)
                             .send();
        auto [ec2, r2] =
            co_await cookie_client.get("https://httpbin.org/cookies").header("user-agent", kUserAgent).send();
        const bool good = !ec1 && r1.ok() && has(r1.body, "simple_http_cookie") && has(r1.body, "abc123") && !ec2 &&
                          r2.ok() && has(r2.body, "simple_http_cookie") && has(r2.body, "abc123");
        cookie_client.shutdown();
        if (!good)
            rep.fail("cookies_jar_redirect_proxy",
                     "set=" + (ec1 ? ec_str(ec1) : std::to_string(r1.status) + " " + snippet(r1.body)) +
                         " get=" + (ec2 ? ec_str(ec2) : std::to_string(r2.status) + " " + snippet(r2.body)));
        else
            rep.ok("cookies_jar_redirect_proxy");
    }

    // 28. 307 preserves method and body across a redirect.
    {
        auto [ec, r] = co_await proxied.post("https://httpbin.org/redirect-to?url=/post&status_code=307")
                           .content_type("text/plain")
                           .header("user-agent", kUserAgent)
                           .body("hello307-body")
                           .send();
        if (ec || !r.ok() || !has(r.body, "\"method\": \"POST\"") || !has(r.body, "\"data\": \"hello307-body\"") ||
            !has(r.body, "https://httpbin.org/post"))
            rep.fail("redirect_307_preserves_post",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " body=" + snippet(r.body));
        else
            rep.ok("redirect_307_preserves_post");
    }

    // 29. 302 turns a POST into a bodyless GET.
    {
        auto [ec, r] = co_await proxied.post("https://httpbin.org/redirect-to?url=/get&status_code=302")
                           .content_type("text/plain")
                           .header("user-agent", kUserAgent)
                           .body("hello302-body")
                           .send();
        if (ec || !r.ok() || !has(r.body, "\"method\": \"GET\"") || !has(r.body, "https://httpbin.org/get") ||
            has(r.body, "hello302-body"))
            rep.fail("redirect_302_post_to_get",
                     ec ? ec_str(ec) : "status=" + std::to_string(r.status) + " body=" + snippet(r.body));
        else
            rep.ok("redirect_302_post_to_get");
    }

    // 30. Basic auth succeeds with credentials and 401s without.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/basic-auth/user/pass")
                           .basic_auth("user", "pass")
                           .header("user-agent", kUserAgent)
                           .send();
        auto [ec2, r2] =
            co_await proxied.get("https://httpbin.org/basic-auth/user/pass").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || !has(r.body, "\"authenticated\": true") || ec2 || r2.status != 401)
            rep.fail("basic_auth_ok_401_proxy",
                     "ok=" + (ec ? ec_str(ec) : std::to_string(r.status) + " " + snippet(r.body)) +
                         " noauth=" + (ec2 ? ec_str(ec2) : std::to_string(r2.status)));
        else
            rep.ok("basic_auth_ok_401_proxy");
    }

    // 31. Bearer auth succeeds with a token and 401s without.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/bearer")
                           .bearer_auth("sekret-token")
                           .header("user-agent", kUserAgent)
                           .send();
        auto [ec2, r2] = co_await proxied.get("https://httpbin.org/bearer").header("user-agent", kUserAgent).send();
        if (ec || !r.ok() || !has(r.body, "\"authenticated\": true") || ec2 || r2.status != 401)
            rep.fail("bearer_auth_ok_401_proxy",
                     "ok=" + (ec ? ec_str(ec) : std::to_string(r.status) + " " + snippet(r.body)) +
                         " noauth=" + (ec2 ? ec_str(ec2) : std::to_string(r2.status)));
        else
            rep.ok("bearer_auth_ok_401_proxy");
    }

    // 32. Per-request max_body_bytes caps the buffered response body.
    {
        auto [ec, r] = co_await proxied.get("https://httpbin.org/bytes/10000")
                           .max_body_bytes(1000)
                           .header("user-agent", kUserAgent)
                           .send();
        if (ec != std::errc::message_size)
            rep.fail("max_body_bytes_buffered", ec ? ec_str(ec)
                                                   : "unexpected success status=" + std::to_string(r.status) +
                                                         " bytes=" + std::to_string(r.body.size()));
        else
            rep.ok("max_body_bytes_buffered");
    }

    // 33. Sequential HTTP/1.1 requests exercise the keep-alive pool path.
    {
        int successes = 0;
        std::string detail;
        for (int i = 0; i < 3; ++i) {
            auto [ec, r] = co_await direct.get("https://example.com/")
                               .version(http::HttpVersionPolicy::Http11)
                               .header("user-agent", kUserAgent)
                               .send();
            if (ec || !r.ok() || r.body.empty())
                detail += " req" + std::to_string(i) + "=" + (ec ? ec_str(ec) : "status=" + std::to_string(r.status));
            else
                ++successes;
        }
        if (successes != 3)
            rep.fail("sequential_h1_keepalive_direct", detail);
        else
            rep.ok("sequential_h1_keepalive_direct");
    }

    // 34. Plain HTTP through the proxy where the response closes the connection.
    {
        int successes = 0;
        std::string detail;
        for (int i = 0; i < 2; ++i) {
            auto [ec, r] = co_await proxied.get("http://example.com/")
                               .version(http::HttpVersionPolicy::Http11)
                               .header("user-agent", kUserAgent)
                               .send();
            if (ec || !r.ok() || r.body.empty())
                detail += " req" + std::to_string(i) + "=" + (ec ? ec_str(ec) : "status=" + std::to_string(r.status));
            else
                ++successes;
        }
        if (successes != 2)
            rep.fail("connection_close_proxy_repeat", detail);
        else
            rep.ok("connection_close_proxy_repeat");
    }

    // 35. Incremental ClientStream::read() loop over HTTP/1.1.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await proxied.open_stream("https://httpbin.org/bytes/8192", opt);
        if (ec || !stream) {
            rep.fail("stream_incremental_read_proxy", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("stream_incremental_read_proxy", "finish: " + ec_str(fec));
        } else {
            std::string body;
            std::size_t chunks = 0;
            bool eof = false;
            http::Error rec{};
            for (;;) {
                auto [chunk_ec, chunk] = co_await stream->read();
                if (chunk_ec) {
                    rec = chunk_ec;
                    break;
                }
                if (chunk.eof) {
                    eof = true;
                    break;
                }
                if (!chunk.data.empty()) {
                    body.append(chunk.data);
                    ++chunks;
                }
            }
            if (rec || !eof || stream->status() != 200 || body.size() != 8192 || chunks == 0)
                rep.fail("stream_incremental_read_proxy", rec ? ec_str(rec)
                                                              : "eof=" + std::string(eof ? "yes" : "no") +
                                                                    " status=" + std::to_string(stream->status()) +
                                                                    " bytes=" + std::to_string(body.size()) +
                                                                    " chunks=" + std::to_string(chunks));
            else
                rep.ok("stream_incremental_read_proxy(" + std::to_string(chunks) + " chunks)");
        }
    }

    // 36. Streaming gzip decode over HTTP/1.1 strips content-encoding.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await proxied.open_stream("https://httpbin.org/gzip", opt);
        if (ec || !stream) {
            rep.fail("stream_gzip_decode_h1_proxy", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("stream_gzip_decode_h1_proxy", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
            const bool still_encoded = stream->head().headers.get("content-encoding").has_value();
            if (rec || stream->status() != 200 || !has(body, "\"gzipped\": true") || still_encoded)
                rep.fail("stream_gzip_decode_h1_proxy",
                         rec ? ec_str(rec)
                             : "status=" + std::to_string(stream->status()) + " encoded_header=" +
                                   std::string(still_encoded ? "yes" : "no") + " body=" + snippet(body));
            else
                rep.ok("stream_gzip_decode_h1_proxy");
        }
    }

    // 37. Streaming brotli decode over HTTP/2.
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http2;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await br_client.open_stream("https://httpbin.org/brotli", opt);
        if (ec || !stream) {
            rep.fail("stream_brotli_decode_h2_proxy", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("stream_brotli_decode_h2_proxy", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
            const bool still_encoded = stream->head().headers.get("content-encoding").has_value();
            if (rec || stream->status() != 200 || stream->head().version != http::Version::Http2 ||
                !has(body, "\"brotli\": true") || still_encoded)
                rep.fail("stream_brotli_decode_h2_proxy",
                         rec ? ec_str(rec)
                             : "status=" + std::to_string(stream->status()) +
                                   " ver=" + version_str(stream->head().version) + " encoded_header=" +
                                   std::string(still_encoded ? "yes" : "no") + " body=" + snippet(body));
            else
                rep.ok("stream_brotli_decode_h2_proxy");
        }
    }

    // 38. Streaming chunked POST upload over HTTP/1.1.
    {
        http::StreamOptions opt;
        opt.method = http::Method::Post;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.headers.add("user-agent", kUserAgent);
        opt.headers.add("content-type", "text/plain");
        auto [ec, stream] = co_await proxied.open_stream("https://httpbin.org/post", opt);
        if (ec || !stream) {
            rep.fail("stream_post_upload_h1_proxy", ec ? ec_str(ec) : "null stream");
        } else {
            std::string err;
            if (auto wec = co_await stream->write("abc"))
                err = "write1: " + ec_str(wec);
            else if (auto wec2 = co_await stream->write("def"))
                err = "write2: " + ec_str(wec2);
            else if (auto fec = co_await stream->finish())
                err = "finish: " + ec_str(fec);
            if (!err.empty()) {
                rep.fail("stream_post_upload_h1_proxy", err);
            } else {
                auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
                if (rec || stream->status() != 200 || !has(body, "\"method\": \"POST\"") ||
                    !has(body, "\"data\": \"abcdef\""))
                    rep.fail("stream_post_upload_h1_proxy",
                             rec ? ec_str(rec)
                                 : "status=" + std::to_string(stream->status()) + " body=" + snippet(body));
                else
                    rep.ok("stream_post_upload_h1_proxy");
            }
        }
    }

    // 39. Expect: 100-continue streaming upload.
    {
        http::StreamOptions opt;
        opt.method = http::Method::Post;
        opt.version = http::HttpVersionPolicy::Http11;
        opt.auto_expect_continue = true;
        opt.expect_continue_timeout = 2000ms;
        opt.headers.add("user-agent", kUserAgent);
        opt.headers.add("content-type", "text/plain");
        auto [ec, stream] = co_await proxied.open_stream("https://httpbin.org/post", opt);
        if (ec || !stream) {
            rep.fail("stream_expect_continue_proxy", ec ? ec_str(ec) : "null stream");
        } else {
            std::string err;
            if (auto wec = co_await stream->write("expect-stream-body"))
                err = "write: " + ec_str(wec);
            else if (auto fec = co_await stream->finish())
                err = "finish: " + ec_str(fec);
            if (!err.empty()) {
                rep.fail("stream_expect_continue_proxy", err);
            } else {
                auto [rec, body] = co_await stream->read_all(4 * 1024 * 1024);
                if (rec || stream->status() != 200 || !has(body, "expect-stream-body"))
                    rep.fail("stream_expect_continue_proxy",
                             rec ? ec_str(rec)
                                 : "status=" + std::to_string(stream->status()) + " body=" + snippet(body));
                else
                    rep.ok("stream_expect_continue_proxy");
            }
        }
    }

    // 40. Large streamed download over HTTP/2 (200 KiB, direct, crosses the
    // 64 KiB stream window).
    {
        http::StreamOptions opt;
        opt.version = http::HttpVersionPolicy::Http2;
        opt.headers.add("user-agent", kUserAgent);
        auto [ec, stream] = co_await direct.open_stream("https://httpbin.org/bytes/200000", opt);
        if (ec || !stream) {
            rep.fail("large_stream_download_h2_direct", ec ? ec_str(ec) : "null stream");
        } else if (auto fec = co_await stream->finish()) {
            rep.fail("large_stream_download_h2_direct", "finish: " + ec_str(fec));
        } else {
            auto [rec, body] = co_await stream->read_all(8 * 1024 * 1024);
            if (rec || stream->status() != 200 || stream->head().version != http::Version::Http2 ||
                body.size() != 200000)
                rep.fail("large_stream_download_h2_direct", rec ? ec_str(rec)
                                                                : "status=" + std::to_string(stream->status()) +
                                                                      " ver=" + version_str(stream->head().version) +
                                                                      " bytes=" + std::to_string(body.size()));
            else
                rep.ok("large_stream_download_h2_direct(" + std::to_string(body.size()) + " bytes)");
        }
    }

    // 41. SSE over HTTP/2 (httpbin ping stream).
    {
        http::SseOptions sse_opt;
        sse_opt.version = http::HttpVersionPolicy::Http2;
        sse_opt.headers.add("user-agent", kUserAgent);
        sse_opt.request_timeout = 15000ms;
        auto [ec, sse] = co_await proxied.open_sse("https://httpbin.org/sse", sse_opt);
        if (ec || !sse) {
            rep.fail("sse_h2_httpbin_proxy", ec ? ec_str(ec) : "null sse");
        } else {
            int received = 0;
            std::string detail;
            for (int i = 0; i < 2; ++i) {
                auto [rec, ev] = co_await sse->read();
                if (rec) {
                    detail = "read: " + ec_str(rec);
                    break;
                }
                if (!ev.has_value()) {
                    detail = "stream ended early";
                    break;
                }
                if (ev->event != "ping" || ev->data.empty()) {
                    detail = "event=" + ev->event + " data=" + snippet(ev->data, 60);
                    break;
                }
                ++received;
            }
            if (received != 2)
                rep.fail("sse_h2_httpbin_proxy", detail);
            else
                rep.ok("sse_h2_httpbin_proxy(" + std::to_string(received) + " events)");
        }
    }

    // 42. Client::shutdown() wakes an in-flight HTTP/2 request promptly.
    {
        auto client = std::make_shared<http::Client>(ioc, proxy_config(proxy_host, proxy_port));
        auto [warm_ec, warm_r] =
            co_await client->get("https://httpbin.org/get").header("user-agent", kUserAgent).send();
        if (warm_ec || !warm_r.ok()) {
            rep.fail("shutdown_inflight_h2", "warmup: " + (warm_ec ? ec_str(warm_ec) : std::to_string(warm_r.status)));
        } else {
            auto state = std::make_shared<ShutdownState>();
            state->remaining = 1;
            const auto t0 = std::chrono::steady_clock::now();
            http::capy::run_async(ioc.get_executor())(
                shutdown_request_one(client, "https://httpbin.org/delay/5", state));
            co_await corosio::delay(400ms);
            client->shutdown();
            const auto deadline = std::chrono::steady_clock::now() + 6s;
            while (state->remaining > 0 && std::chrono::steady_clock::now() < deadline)
                co_await corosio::delay(20ms);
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (state->remaining != 0 || !state->ec || ms > 3500)
                rep.fail("shutdown_inflight_h2", "remaining=" + std::to_string(state->remaining) +
                                                     " ec=" + (state->ec ? ec_str(state->ec) : std::string("none")) +
                                                     " elapsed=" + std::to_string(ms) + "ms");
            else
                rep.ok("shutdown_inflight_h2(" + ec_str(state->ec) + ", " + std::to_string(ms) + "ms)");
        }
        client->shutdown(); // idempotent
    }

    // 43. Requests after shutdown fail immediately instead of dialing.
    {
        auto client = std::make_shared<http::Client>(ioc, proxy_config(proxy_host, proxy_port));
        auto [first_ec, first_r] =
            co_await client->get("https://httpbin.org/get").header("user-agent", kUserAgent).send();
        client->shutdown();
        const auto t0 = std::chrono::steady_clock::now();
        auto [ec, r] = co_await client->get("https://httpbin.org/get").header("user-agent", kUserAgent).send();
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (first_ec || !first_r.ok() || !ec || ms > 1000)
            rep.fail("request_after_shutdown",
                     "first=" + (first_ec ? ec_str(first_ec) : std::to_string(first_r.status)) +
                         " after=" + (ec ? ec_str(ec) : "unexpected success status=" + std::to_string(r.status)) +
                         " elapsed=" + std::to_string(ms) + "ms");
        else
            rep.ok("request_after_shutdown(" + ec_str(ec) + ", " + std::to_string(ms) + "ms)");
    }

    direct.shutdown();
    proxied.shutdown();
    br_client.shutdown();
    ioc.stop();
    co_return;
}

} // namespace

int main(int argc, char **argv) {
    std::string proxy_host = "127.0.0.1";
    std::uint16_t proxy_port = 10808;
    if (argc >= 3) {
        proxy_host = argv[1];
        proxy_port = static_cast<std::uint16_t>(std::atoi(argv[2]));
    }
    std::printf("real-world client test: direct + proxy %s:%u, CA=%s\n", proxy_host.c_str(), proxy_port, kCaBundle);

    Report report;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(run(ioc, report, proxy_host, proxy_port));
        ioc.run();
    }

    std::printf("\nSUMMARY: %d passed, %d failed\n", report.passed, report.failed);
    return report.failed == 0 ? 0 : 1;
}
