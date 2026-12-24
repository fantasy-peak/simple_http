// Comprehensive reverse proxy matrix: header/forwarding policies, hooks,
// HTTP semantics (HEAD/204/304/302/cookies/binary), limits, timeout/error
// mapping, request/response trailers, h2 downstream/upstream, generic Upgrade
// and unified WebSocket upgrade policies.

#include <simple_http.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../support/ws_test_support.h"

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

namespace {

using namespace std::chrono_literals;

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

template <http::ByteStream Stream> http::capy::task<bool> write_all_stream(Stream &stream, std::string_view bytes) {
    while (!bytes.empty()) {
        auto [ec, n] = co_await stream.write_some(http::capy::const_buffer(bytes.data(), bytes.size()));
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
        if (ec == capy::cond::eof || n == 0 || ec) {
            break;
        }
        out.append(buf, n);
    }
    co_return out;
}

std::string strip_prefix(std::string_view path, std::string_view query, std::string_view prefix) {
    std::string out;
    if (path.size() > prefix.size() && path.starts_with(prefix)) {
        out.assign(path.substr(prefix.size()));
    } else if (path == prefix) {
        out = "/";
    } else {
        out.assign(path);
    }
    if (!out.empty() && out.front() != '/') {
        out.insert(out.begin(), '/');
    }
    if (!query.empty()) {
        out.push_back('?');
        out.append(query);
    }
    return out;
}

std::string echo_summary(const http::Request &req, const std::string &body) {
    std::string out;
    out += "method=" + std::string(req.method_token()) + "\n";
    out += "target=" + std::string(req.target()) + "\n";
    auto add = [&](std::string_view label, std::string_view name) {
        out += label;
        out += "=";
        const auto v = req.header(name);
        if (v.has_value()) {
            out.append(*v);
        }
        out += "\n";
    };
    add("host", "host");
    add("xff", "x-forwarded-for");
    add("xfh", "x-forwarded-host");
    add("xfp", "x-forwarded-proto");
    add("x-test", "x-test");
    add("x-rewritten", "x-rewritten");
    add("x-drop", "x-drop");
    add("keep-alive", "keep-alive");
    add("connection", "connection");
    out += "body=" + body + "\n";
    for (const auto &[name, value] : req.trailers().fields()) {
        out += "trailer." + name + "=" + value + "\n";
    }
    return out;
}

std::string header_line(const http::Headers &headers, std::string_view name) {
    const auto v = headers.get(name);
    return v.has_value() ? std::string(*v) : std::string{};
}

// Reads through one full HTTP/1.1 head; returns {head, remainder}.
http::capy::task<std::pair<int, std::string>> read_head(corosio::tcp_socket &socket) {
    std::string response;
    char buf[2048];
    while (response.find("\r\n\r\n") == std::string::npos) {
        auto [ec, n] = co_await socket.read_some(http::capy::mutable_buffer(buf, sizeof(buf)));
        if (ec || n == 0) {
            break;
        }
        response.append(buf, n);
    }
    if (response.rfind("HTTP/1.1 ", 0) != 0) {
        co_return std::pair<int, std::string>{0, response};
    }
    const int status = std::stoi(response.substr(9, 3));
    co_return std::pair<int, std::string>{status, response};
}

http::capy::task<int> raw_status(corosio::io_context &ioc, std::uint16_t port, std::string_view request) {
    corosio::tcp_socket socket(ioc);
    if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), port)); ec) {
        co_return 0;
    }
    if (!co_await write_all(socket, request)) {
        co_return 0;
    }
    auto [status, _] = co_await read_head(socket);
    co_return status;
}

struct TestObserver final : http::proxy::ProxyObserver {
    std::atomic<int> starts{0};
    std::atomic<int> upstreams{0};
    std::atomic<int> requests{0};
    std::atomic<int> responses{0};
    std::atomic<int> upgraded{0};
    std::atomic<int> trailers{0};
    std::atomic<int> finishes{0};
    std::atomic<int> last_status{0};
    std::atomic<std::size_t> last_request_bytes{0};
    std::atomic<std::size_t> last_response_bytes{0};
    std::atomic<std::size_t> max_response_bytes{0};

    void on_exchange_start(const http::proxy::ProxyExchangeInfo &) override { ++starts; }
    void on_upstream_attempt(const http::proxy::ProxyExchangeInfo &, bool) override { ++upstreams; }
    void on_request_committed(const http::proxy::ProxyExchangeInfo &) override { ++requests; }
    void on_response_committed(const http::proxy::ProxyExchangeInfo &) override { ++responses; }
    void on_upgraded(const http::proxy::ProxyExchangeInfo &, std::string_view) override { ++upgraded; }
    void on_trailers(const http::proxy::ProxyExchangeInfo &) override { ++trailers; }
    void on_exchange_finish(const http::proxy::ProxyExchangeInfo &,
                            const http::proxy::ProxyExchangeResult &result) override {
        ++finishes;
        last_status = result.status;
        last_request_bytes = result.request_bytes;
        last_response_bytes = result.response_bytes;
        auto current = max_response_bytes.load();
        while (result.response_bytes > current &&
               !max_response_bytes.compare_exchange_weak(current, result.response_bytes)) {
        }
    }
};

class CountingTransport final : public http::proxy::ProxyTransport {
  public:
    CountingTransport(corosio::io_context &ctx, std::atomic<int> &opens) : m_client(ctx), m_opens(opens) {}

    http::capy::task<http::Result<std::unique_ptr<http::ClientStream>>>
    open_stream(std::string url, http::StreamOptions options) override {
        ++m_opens;
        co_return co_await m_client.open_stream(std::move(url), std::move(options));
    }

    void shutdown() noexcept override { m_client.shutdown(); }

  private:
    http::Client m_client;
    std::atomic<int> &m_opens;
};

capy::task<> run_client(corosio::io_context &ioc, std::uint16_t front_port, bool &ok) {
    http::ClientConfig client_cfg;
    client_cfg.auto_decompress = false;
    client_cfg.max_body_bytes = 0;
    client_cfg.max_redirects = 0;
    http::Client client{ioc, client_cfg};
    const std::string base = "http://127.0.0.1:" + std::to_string(front_port);

    auto check = [&](bool cond, const char *what, const std::string &detail = {}) {
        if (!cond) {
            std::fprintf(stderr, "FAIL %s %s\n", what, detail.c_str());
            ok = false;
        }
    };

    // Header policy: hop-by-hop filtered, XFF/XFH/XFP rewritten, prefix stripped.
    {
        http::Headers headers;
        headers.add("x-test", "yes");
        headers.add("x-forwarded-for", "198.51.100.1");
        auto [ec, r] = co_await client.send(http::Method::Get, base + "/base/echo?a=1", std::move(headers), "", {});
        check(!ec && r.status == 200, "base echo");
        check(r.body.find("target=/echo?a=1") != std::string::npos, "prefix stripped", r.body);
        check(r.body.find("x-test=yes") != std::string::npos, "end-to-end header kept", r.body);
        check(r.body.find("xff=127.0.0.1") != std::string::npos && r.body.find("198.51.100.1") == std::string::npos,
              "xff rewritten to peer", r.body);
        check(r.body.find("xfh=127.0.0.1:" + std::to_string(front_port)) != std::string::npos, "xfh", r.body);
        check(r.body.find("xfp=http") != std::string::npos, "xfp", r.body);
        check(r.body.find("host=127.0.0.1:") != std::string::npos, "host rewritten to backend", r.body);
    }
    // Connection-nominated headers are stripped (raw request: the client API
    // does not send Connection tokens).
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            ok = false;
        } else {
            (void)co_await write_all(socket, "GET /base/echo HTTP/1.1\r\nHost: test\r\nConnection: close, x-drop\r\n"
                                             "x-drop: bad\r\nkeep-alive: timeout=5\r\nx-test: yes\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            check(response.find("HTTP/1.1 200") != std::string::npos, "raw echo status", response);
            check(response.find("x-drop=bad") == std::string::npos, "connection token header removed", response);
            check(response.find("keep-alive=timeout=5") == std::string::npos, "keep-alive removed", response);
            check(response.find("x-test=yes") != std::string::npos, "end-to-end kept", response);
        }
    }
    // TE: trailers is forwarded to the backend (raw request; Client strips TE).
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port));
            !ec) {
            (void)co_await write_all(socket, "GET /base/te-trailers HTTP/1.1\r\nHost: test\r\nConnection: close\r\n"
                                             "TE: trailers\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            check(response.find("te=trailers") != std::string::npos, "te trailers forwarded", response);
        } else {
            ok = false;
        }
    }
    // Custom Transport injection.
    {
        auto [ec, r] = co_await client.get(base + "/custom/echo").send();
        check(!ec && r.status == 200 && r.body.find("target=/echo") != std::string::npos, "custom transport", r.body);
    }
    // Append policy keeps inbound XFF and appends the peer.
    {
        http::Headers headers;
        headers.add("x-forwarded-for", "198.51.100.1");
        auto [ec, r] = co_await client.send(http::Method::Get, base + "/append/echo", std::move(headers), "", {});
        check(!ec && r.body.find("xff=198.51.100.1, 127.0.0.1") != std::string::npos, "append xff", r.body);
    }
    // Preserve policy + preserve_host keeps everything as sent.
    {
        http::Headers headers;
        headers.add("x-forwarded-for", "198.51.100.1");
        headers.add("x-forwarded-host", "old.example");
        auto [ec, r] = co_await client.send(http::Method::Get, base + "/preserve/echo", std::move(headers), "", {});
        check(!ec && r.body.find("xff=198.51.100.1\n") != std::string::npos, "preserve xff", r.body);
        check(r.body.find("xfh=old.example\n") != std::string::npos, "preserve xfh", r.body);
        check(r.body.find("host=127.0.0.1:" + std::to_string(front_port)) != std::string::npos, "preserve host",
              r.body);
    }
    // Host header override.
    {
        auto [ec, r] = co_await client.get(base + "/hosthdr/echo").send();
        check(!ec && r.body.find("host=custom.example\n") != std::string::npos, "host_header", r.body);
    }
    // Hooks: rewrite adds a header; ModifyResponse sees filtered headers and
    // changes status/headers; ModifyTrailers adds a trailer.
    {
        auto [ec, r] = co_await client.get(base + "/modify/hop-response").send();
        check(!ec && r.status == 201, "modify_response status", std::to_string(r.status));
        check(r.header("x-mod") == std::optional<std::string_view>{"1"}, "modify_response header");
        check(r.header("x-keep") == std::optional<std::string_view>{"yes"}, "response header kept");
        auto [ec2, r2] = co_await client.get(base + "/modify/echo").send();
        check(!ec2 && r2.status == 200, "modify echo status");
        check(r2.body.find("x-rewritten=1") != std::string::npos, "rewrite_request header", r2.body);
    }
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/modify/trailer", options);
        check(!ec && stream != nullptr, "modify trailer open");
        if (stream) {
            auto [bec, body] = co_await stream->read_all();
            check(!bec && body == "body", "modify trailer body");
            check(stream->trailers().get("x-final") == std::optional<std::string_view>{"done"}, "upstream trailer");
            check(stream->trailers().get("x-mod-trailer") == std::optional<std::string_view>{"1"}, "modified trailer");
        }
    }
    // HTTP semantics: cookies, redirect not followed, HEAD, 204, 304, binary.
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/base/dup-cookie", options);
        check(!ec && stream != nullptr, "cookie open");
        if (stream) {
            check(co_await stream->read_head() == http::Error{}, "cookie head");
            check(stream->head().headers.get_all("set-cookie").size() == 2, "duplicate set-cookie");
            (void)co_await stream->read_all();
        }
        auto [rec, redir] = co_await client.get(base + "/base/redirect").send();
        check(!rec && redir.status == 302, "redirect status");
        check(redir.header("location") == std::optional<std::string_view>{"/login"}, "redirect location");
        auto [hec, head] = co_await client.head(base + "/base/head-body").send();
        check(!hec && head.status == 200 && head.body.empty(), "HEAD empty body");
        check(head.header("content-length") == std::optional<std::string_view>{"9"}, "HEAD content-length");
        auto [ec204, r204] = co_await client.get(base + "/base/no-content").send();
        check(!ec204 && r204.status == 204 && r204.body.empty(), "204");
        auto [ec304, r304] = co_await client.get(base + "/base/not-modified").send();
        check(!ec304 && r304.status == 304 && r304.body.empty(), "304");
        const std::string binary("\x00\x01\xff\x7f", 4);
        auto [bindex, rbin] = co_await client.get(base + "/base/binary").send();
        check(!bindex && rbin.status == 200 && rbin.body == binary, "binary body");
    }
    // Content-Encoding passes through untouched (no proxy decompression).
    {
        auto [ec, r] = co_await client.get(base + "/base/gzip-raw").send();
        check(!ec && r.status == 200, "gzip raw status");
        check(r.header("content-encoding") == std::optional<std::string_view>{"gzip"}, "gzip encoding kept");
        check(r.body == std::string("\x1f\x8b\x08raw", 6), "gzip bytes raw");
    }
    // Request trailers are forwarded to the backend.
    {
        http::StreamOptions options;
        options.method = http::Method::Post;
        options.version = http::HttpVersionPolicy::Http11;
        options.request_has_body = true;
        auto [ec, stream] = co_await client.open_stream(base + "/base/req-trailer", options);
        check(!ec && stream != nullptr, "req trailer open");
        if (stream) {
            check(co_await stream->write("abc") == http::Error{}, "req trailer write");
            http::Headers trailers;
            trailers.add("x-req-trailer", "abc");
            check(co_await stream->finish_trailers(std::move(trailers)) == http::Error{}, "req trailer finish");
            auto [bec, body] = co_await stream->read_all();
            check(!bec && body == "trailer=abc", "req trailer backend", body);
        }
    }
    // Limits: oversized request is 413; oversized declared response is 502;
    // oversized chunked response aborts mid-stream.
    {
        auto [ec, r] = co_await client.post(base + "/limit/req-ok").body("123456789").send();
        check(!ec && r.status == 413, "request limit 413", std::to_string(r.status) + " " + r.body);
        auto [ec2, r2] = co_await client.post(base + "/limit/req-ok").body("12345678").send();
        check(!ec2 && r2.status == 200 && r2.body == "ok:8", "request at limit",
              std::to_string(r2.status) + " " + r2.body);
        auto [ec3, r3] = co_await client.get(base + "/limit/large-small").send();
        check(!ec3 && r3.status == 502, "declared response limit 502", std::to_string(r3.status));
    }
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port));
            !ec) {
            (void)co_await write_all(socket,
                                     "GET /limit/chunked-big HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            check(response.find("HTTP/1.1 200") != std::string::npos, "chunked limit head sent", response);
            check(response.find("\r\n0\r\n\r\n") == std::string::npos, "chunked limit aborted without terminator",
                  response);
        } else {
            ok = false;
        }
    }
    // Error mapping: 502 from unreachable backend (custom hook) and 504 from
    // response header timeout.
    {
        auto [ec, r] = co_await client.get(base + "/down/echo").send();
        check(!ec && r.status == 502 && r.body == "custom502", "custom error handler", r.body);
        auto [tec, tr] = co_await client.get(base + "/timeout/slow-head").send();
        check(!tec && tr.status == 504, "response header timeout 504", std::to_string(tr.status));
    }
    // Upgrade policies and generic h1 Upgrade tunnel.
    {
        const std::string upgrade_req = "GET /reject/generic-upgrade HTTP/1.1\r\nHost: test\r\n"
                                        "Connection: Upgrade\r\nUpgrade: echo\r\n\r\n";
        check(co_await raw_status(ioc, front_port, upgrade_req) == 426, "upgrade reject policy");
        const std::string allow_req = "GET /allow/generic-upgrade HTTP/1.1\r\nHost: test\r\n"
                                      "Connection: Upgrade\r\nUpgrade: echo\r\n\r\n";
        check(co_await raw_status(ioc, front_port, allow_req) == 426, "upgrade allowlist rejects echo");
        const std::string guard_req = "GET /guard/generic-upgrade HTTP/1.1\r\nHost: test\r\n"
                                      "Connection: Upgrade\r\nUpgrade: echo\r\n\r\n";
        check(co_await raw_status(ioc, front_port, guard_req) == 403, "upgrade guard 403");
        const std::string ws_refuse = "GET /base/ws-refuse HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\n"
                                      "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                      "Sec-WebSocket-Version: 13\r\n\r\n";
        check(co_await raw_status(ioc, front_port, ws_refuse) == 401, "ws refusal relayed");
        // Generic upgrade echo.
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port)); ec) {
            ok = false;
        } else {
            check(co_await write_all(socket, "GET /base/generic-upgrade HTTP/1.1\r\nHost: test\r\n"
                                             "Connection: Upgrade\r\nUpgrade: echo\r\n\r\n"),
                  "generic upgrade write");
            auto [status, head] = co_await read_head(socket);
            check(status == 101, "generic upgrade 101", std::to_string(status));
            check(co_await write_all(socket, "ping"), "generic tunnel write");
            std::string echoed;
            char buf[128];
            while (echoed.find("echo:ping") == std::string::npos) {
                auto [rec, n] = co_await socket.read_some(http::capy::mutable_buffer(buf, sizeof(buf)));
                if (rec || n == 0) {
                    break;
                }
                echoed.append(buf, n);
            }
            check(echoed == "echo:ping", "generic tunnel echo", echoed);
            socket.close();
        }
    }
    // WebSocket through the unified proxy handler (allowlist + websocket).
    {
        const std::string ws_base = "ws://127.0.0.1:" + std::to_string(front_port);
        auto [ec, ws] = co_await client.open_websocket(ws_base + "/allow/ws");
        check(!ec && ws != nullptr, "allowlist ws open", ec.message());
        if (ws) {
            check(!co_await ws->write_text("hello"), "ws write");
            auto [rec, msg] = co_await ws->read();
            check(!rec && msg.has_value() && msg->data == "hello", "ws echo");
            (void)co_await ws->close(1000);
        }
    }
    // Response body transform hook (streaming, preserves length/trailers).
    {
        auto [ec, r] = co_await client.get(base + "/transform/echo").send();
        check(!ec && r.status == 200, "transform status");
        check(r.body.find("METHOD=GET") != std::string::npos, "transform upper", r.body);
        check(r.body.find("method=GET") == std::string::npos, "transform replaced", r.body);
        http::StreamOptions tr;
        tr.method = http::Method::Get;
        tr.version = http::HttpVersionPolicy::Http11;
        tr.request_has_body = false;
        auto [tec, tstream] = co_await client.open_stream(base + "/transform/trailer", tr);
        check(!tec && tstream != nullptr, "transform trailer open");
        if (tstream) {
            auto [bec, body] = co_await tstream->read_all();
            check(!bec && body == "BODY", "transform trailer body", body);
            check(tstream->trailers().get("x-final") == std::optional<std::string_view>{"done"},
                  "transform trailer forwarded");
        }
    }
    // Rewrite hook applies to the WebSocket upstream handshake headers too.
    {
        const std::string ws_base = "ws://127.0.0.1:" + std::to_string(front_port);
        auto [ec, ws] = co_await client.open_websocket(ws_base + "/modify/ws");
        check(!ec && ws != nullptr, "modify ws open", ec.message());
        if (ws) {
            check(!co_await ws->write_text("hi"), "modify ws write");
            auto [rec, msg] = co_await ws->read();
            check(!rec && msg.has_value() && msg->data == "rw:hi", "rewrite header reaches ws backend",
                  msg.has_value() ? msg->data : "");
            (void)co_await ws->close(1000);
        }
        // h2 upstream extended CONNECT (h1 downstream -> h2 upstream WS).
        auto [h2ec, h2ws] = co_await client.open_websocket(ws_base + "/h2ws/ws");
        check(!h2ec && h2ws != nullptr, "h2 upstream ws open", h2ec.message());
        if (h2ws) {
            check(!co_await h2ws->write_text("over-h2"), "h2 upstream ws write");
            auto [rec, msg] = co_await h2ws->read();
            check(!rec && msg.has_value() && msg->data == "over-h2", "h2 upstream ws echo",
                  msg.has_value() ? msg->data : "");
            (void)co_await h2ws->close(1000);
        }
    }
    // Body idle timeout aborts an after-head stalled upstream body.
    {
        corosio::tcp_socket socket(ioc);
        if (auto [ec] = co_await socket.connect(corosio::endpoint(corosio::ipv4_address::loopback(), front_port));
            !ec) {
            (void)co_await write_all(socket, "GET /idle/slow-body HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
            const std::string response = co_await read_until_eof(socket);
            check(response.find("HTTP/1.1 200") != std::string::npos, "idle head sent", response);
            check(response.find("b") == std::string::npos || response.find("\r\n0\r\n\r\n") == std::string::npos,
                  "idle aborted", response);
            check(response.find("\r\n0\r\n\r\n") == std::string::npos, "idle no terminator", response);
        } else {
            ok = false;
        }
    }
    // max_inflight_exchanges=1 rejects the concurrent second request with 503.
    {
        corosio::tcp_socket first(ioc);
        corosio::tcp_socket second(ioc);
        const auto ep = corosio::endpoint(corosio::ipv4_address::loopback(), front_port);
        if (auto [ec] = co_await first.connect(ep); ec) {
            ok = false;
        } else if (auto [ec2] = co_await second.connect(ep); ec2) {
            ok = false;
        } else {
            (void)co_await write_all(first, "GET /ilimit/slow-head HTTP/1.1\r\nHost: test\r\n\r\n");
            (void)co_await corosio::delay(20ms);
            (void)co_await write_all(second, "GET /ilimit/slow-head HTTP/1.1\r\nHost: test\r\n\r\n");
            auto [s1, h1] = co_await read_head(first);
            auto [s2, h2] = co_await read_head(second);
            check(s1 == 200, "inflight first 200", std::to_string(s1));
            check(s2 == 503, "inflight second 503", std::to_string(s2));
            first.close();
            second.close();
        }
    }
    // max_active_tunnels=1 rejects a second concurrent Upgrade with 503.
    {
        const std::string ws_base = "ws://127.0.0.1:" + std::to_string(front_port);
        auto [ec, ws] = co_await client.open_websocket(ws_base + "/tlimit/ws");
        check(!ec && ws != nullptr, "tunnel limit first ws", ec.message());
        if (ws) {
            const std::string req = "GET /tlimit/ws HTTP/1.1\r\nHost: test\r\nConnection: Upgrade\r\n"
                                    "Upgrade: websocket\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                    "Sec-WebSocket-Version: 13\r\n\r\n";
            const int status = co_await raw_status(ioc, front_port, req);
            check(status == 503, "tunnel limit second 503", std::to_string(status));
            (void)co_await ws->close(1000);
        }
    }
    // h2 downstream streaming.
    {
        http::StreamOptions options;
        options.method = http::Method::Get;
        options.version = http::HttpVersionPolicy::Http2;
        options.request_has_body = false;
        auto [ec, stream] = co_await client.open_stream(base + "/base/echo", options);
        check(!ec && stream != nullptr, "h2 downstream open", ec.message());
        if (stream) {
            auto [bec, body] = co_await stream->read_all();
            check(!bec && body.find("target=/echo") != std::string::npos, "h2 downstream body", body);
        }
        http::StreamOptions tr;
        tr.method = http::Method::Get;
        tr.version = http::HttpVersionPolicy::Http2;
        tr.request_has_body = false;
        auto [tec, tstream] = co_await client.open_stream(base + "/base/trailer", tr);
        check(!tec && tstream != nullptr, "h2 downstream trailer open");
        if (tstream) {
            auto [bec, body] = co_await tstream->read_all();
            check(!bec && body == "body", "h2 trailer body");
            check(tstream->trailers().get("x-final") == std::optional<std::string_view>{"done"}, "h2 trailers");
        }
    }
    // h2 upstream (prior knowledge plaintext).
    {
        auto [ec, r] = co_await client.get(base + "/h2/echo").send();
        check(!ec && r.status == 200 && r.body.find("target=/echo") != std::string::npos, "h2 upstream", r.body);
        auto [ec2, r2] = co_await client.get(base + "/h2/echo?b=2").send();
        check(!ec2 && r2.status == 200 && r2.body.find("target=/echo?b=2") != std::string::npos, "h2 upstream 2");
    }

    ioc.stop();
    co_return;
}

} // namespace

int main() {
    http::ServerConfig backend_cfg;
    backend_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    backend_cfg.worker_threads = 1;
    backend_cfg.h2c = true;
    backend_cfg.h1_limits.max_body_bytes = 0;
    http::Server backend{backend_cfg};
    backend.router().get("/generic-upgrade", [](http::Request &req, http::Response &res) -> http::Task {
        auto [ec, stream] = co_await http::hijack(req, res);
        if (ec || !stream) {
            co_return;
        }
        const std::string head = "HTTP/1.1 101 Switching Protocols\r\nconnection: Upgrade\r\nupgrade: echo\r\n\r\n";
        if (!co_await write_all_stream(*stream, head)) {
            co_return;
        }
        char buf[256];
        auto [rec, n] = co_await stream->read_some(http::capy::mutable_buffer(buf, sizeof(buf)));
        if (!rec && n > 0) {
            (void)co_await write_all_stream(*stream, "echo:" + std::string(buf, n));
        }
    });
    backend.router().fallback([](http::Request &req, http::Response &res) -> http::Task {
        const auto path = req.path();
        if (path == "/te-trailers") {
            std::string out = "te=";
            if (const auto v = req.header("te"); v.has_value()) {
                out.append(*v);
            }
            co_await res.send(out);
            co_return;
        }
        if (path == "/slow-head") {
            co_await corosio::delay(300ms);
            co_await res.send("slow");
            co_return;
        }
        if (path == "/slow-body") {
            res.content_type("text/plain");
            co_await res.begin();
            co_await res.write("a");
            co_await corosio::delay(300ms);
            co_await res.write("b");
            co_await res.finish();
            co_return;
        }
        if (path == "/ws-refuse") {
            res.status(http::status::unauthorized).content_type("text/plain");
            co_await res.send("refuse");
            co_return;
        }
        if (path == "/dup-cookie") {
            res.header("set-cookie", "a=1; Path=/").header("set-cookie", "a=1; Path=/");
            co_await res.send("cookies");
            co_return;
        }
        if (path == "/redirect") {
            res.status(http::status::found).header("location", "/login");
            co_await res.send("");
            co_return;
        }
        if (path == "/head-body") {
            co_await res.send("head-body");
            co_return;
        }
        if (path == "/no-content") {
            res.status(http::status::no_content);
            co_await res.send("");
            co_return;
        }
        if (path == "/not-modified") {
            res.status(http::status::not_modified);
            co_await res.send("");
            co_return;
        }
        if (path == "/binary") {
            co_await res.send(std::string("\x00\x01\xff\x7f", 4));
            co_return;
        }
        if (path == "/gzip-raw") {
            res.header("content-encoding", "gzip");
            co_await res.send(std::string("\x1f\x8b\x08raw", 6));
            co_return;
        }
        if (path == "/hop-response") {
            res.header("connection", "x-hop").header("x-hop", "bad").header("x-keep", "yes");
            co_await res.send("hop");
            co_return;
        }
        if (path == "/trailer") {
            res.trailer("x-final", "done");
            co_await res.begin();
            co_await res.write("body");
            co_await res.finish();
            co_return;
        }
        if (path == "/large-small" || path == "/chunked-big") {
            if (path == "/large-small") {
                co_await res.send("0123456789X");
            } else {
                co_await res.begin();
                co_await res.write("0123456789X");
                co_await res.finish();
            }
            co_return;
        }
        if (path == "/req-ok") {
            std::size_t total = 0;
            for (;;) {
                auto [ec, chunk] = co_await req.body().read();
                if (ec || chunk.eof) {
                    break;
                }
                total += chunk.data.size();
            }
            co_await res.send("ok:" + std::to_string(total));
            co_return;
        }
        if (path == "/req-trailer") {
            for (;;) {
                auto [ec, chunk] = co_await req.body().read();
                if (ec || chunk.eof) {
                    break;
                }
            }
            std::string out = "trailer=";
            if (const auto v = req.trailers().get("x-req-trailer"); v.has_value()) {
                out.append(*v);
            }
            co_await res.send(out);
            co_return;
        }
        std::string body;
        for (;;) {
            auto [ec, chunk] = co_await req.body().read();
            if (ec) {
                co_return;
            }
            if (chunk.eof) {
                break;
            }
            body += chunk.data;
        }
        co_await res.send(echo_summary(req, body));
    });
    http::ws_test::ws(backend.router(), "/ws", [](http::Request &req, http::WebSocket &ws) -> http::Task {
        auto [ec, msg] = co_await ws.read();
        if (!ec && msg.has_value()) {
            const bool rewritten = req.header("x-rewritten").has_value();
            (void)co_await ws.write_text((rewritten ? "rw:" : "") + msg->data);
        }
    });
    if (auto ec = backend.start()) {
        std::fprintf(stderr, "backend start: %s\n", ec.message().c_str());
        return 1;
    }

    http::ServerConfig front_cfg;
    front_cfg.listen = corosio::endpoint(corosio::ipv4_address::loopback(), 0);
    front_cfg.worker_threads = 1;
    front_cfg.h2c = true;
    front_cfg.h1_limits.max_body_bytes = 0;
    http::Server front{front_cfg};

    std::vector<std::shared_ptr<http::proxy::HttpReverseProxy>> proxies;
    std::atomic<int> h2_resolves{0};
    std::atomic<int> down_errors{0};
    std::atomic<int> custom_opens{0};

    auto mount = [&](std::string prefix, http::proxy::ProxyConfig cfg, bool stripping = true) {
        if (stripping) {
            cfg.rewrite_request = [prefix](const http::Request &, http::Request &outbound) {
                outbound.set_target(strip_prefix(outbound.path(), outbound.query(), prefix));
            };
        }
        cfg.target.host = "127.0.0.1";
        cfg.target.port = backend.port();
        if (cfg.target.response_header_timeout.count() == 0) {
            cfg.target.response_header_timeout = std::chrono::milliseconds{5000};
        }
        cfg.target.total_timeout = std::chrono::milliseconds{60000};
        auto proxy = std::make_shared<http::proxy::HttpReverseProxy>(std::move(cfg));
        proxies.push_back(proxy);
        const auto methods = std::vector<http::Method>{
            http::Method::Get,    http::Method::Head,    http::Method::Post,  http::Method::Put,
            http::Method::Delete, http::Method::Options, http::Method::Patch,
        };
        front.router().route_regex(methods, prefix + "(/.*)?", proxy->handler());
    };

    auto observer = std::make_shared<TestObserver>();
    mount("/base", http::proxy::ProxyConfig{});
    {
        http::proxy::ProxyConfig cfg;
        cfg.transport_factory =
            [&custom_opens](corosio::io_context &ctx) -> std::unique_ptr<http::proxy::ProxyTransport> {
            return std::make_unique<CountingTransport>(ctx, custom_opens);
        };
        mount("/custom", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.observer = observer;
        mount("/obs", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.modify_response_chunk = [](std::string_view chunk, bool, std::string &out, const http::Request &) {
            out.assign(chunk);
            for (char &c : out) {
                if (c >= 'a' && c <= 'z') {
                    c = static_cast<char>(c - 'a' + 'A');
                }
            }
            return http::Error{};
        };
        mount("/transform", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.target.body_idle_timeout = std::chrono::milliseconds{100};
        mount("/idle", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.pool.max_inflight_exchanges = 1;
        mount("/ilimit", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.pool.max_active_tunnels = 1;
        mount("/tlimit", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.target.version = http::HttpVersionPolicy::Http2;
        cfg.pool.enable_http2 = true;
        cfg.upgrade_transport = http::proxy::UpgradeTransport::Http2;
        mount("/h2ws", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.forwarded = http::proxy::ForwardedPolicy::Append;
        mount("/append", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.forwarded = http::proxy::ForwardedPolicy::Preserve;
        cfg.preserve_host = true;
        mount("/preserve", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.host_header = "custom.example";
        mount("/hosthdr", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.rewrite_request = [](const http::Request &, http::Request &outbound) {
            outbound.set_target(strip_prefix(outbound.path(), outbound.query(), "/modify"));
            outbound.headers().add("x-rewritten", "1");
        };
        cfg.modify_response = [](int &status, http::Headers &headers, const http::Request &) {
            if (headers.contains("connection") || headers.contains("keep-alive") ||
                headers.contains("transfer-encoding")) {
                return std::make_error_code(std::errc::protocol_error);
            }
            if (status == 200 && headers.contains("x-keep")) {
                status = 201;
                headers.add("x-mod", "1");
            }
            return http::Error{};
        };
        cfg.modify_trailers = [](http::Headers &trailers, const http::Request &) {
            trailers.add("x-mod-trailer", "1");
            return http::Error{};
        };
        mount("/modify", std::move(cfg), false);
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.max_request_body_bytes = 8;
        cfg.max_response_body_bytes = 8;
        mount("/limit", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.target.response_header_timeout = std::chrono::milliseconds{100};
        mount("/timeout", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.target.resolve =
            [](std::string, std::uint16_t) -> http::capy::task<http::capy::results<std::vector<corosio::endpoint>>> {
            co_return http::capy::results<std::vector<corosio::endpoint>>{
                std::make_error_code(std::errc::host_unreachable), {}};
        };
        cfg.error_response = [&down_errors](http::Response &res, const http::Request &, std::error_code) -> http::Task {
            ++down_errors;
            res.status(http::status::bad_gateway).content_type("text/plain");
            co_await res.send("custom502");
        };
        mount("/down", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.upgrade = http::proxy::UpgradePolicy::Reject;
        mount("/reject", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.upgrade = http::proxy::UpgradePolicy::Allowlist;
        cfg.allowed_upgrades = {"websocket"};
        mount("/allow", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.upgrade_guard = [](const http::Request &) { return false; };
        mount("/guard", std::move(cfg));
    }
    {
        http::proxy::ProxyConfig cfg;
        cfg.target.version = http::HttpVersionPolicy::Http2;
        cfg.pool.enable_http2 = true;
        cfg.target.resolve =
            [&h2_resolves, backend_port = backend.port()](
                std::string, std::uint16_t) -> http::capy::task<http::capy::results<std::vector<corosio::endpoint>>> {
            ++h2_resolves;
            co_return http::capy::results<std::vector<corosio::endpoint>>{
                http::Error{}, {corosio::endpoint(corosio::ipv4_address::loopback(), backend_port)}};
        };
        mount("/h2", std::move(cfg));
    }

    if (auto ec = front.start()) {
        std::fprintf(stderr, "front start: %s\n", ec.message().c_str());
        backend.stop();
        return 1;
    }

    bool ok = true;
    {
        corosio::io_context ioc(1);
        capy::run_async(ioc.get_executor())(run_client(ioc, front.port(), ok));
        ioc.run();
    }
    {
        corosio::io_context ioc(1);
        http::Client client{ioc};
        const std::string url = "http://127.0.0.1:" + std::to_string(front.port()) + "/obs/trailer";
        auto task = [&]() -> capy::task<> {
            http::StreamOptions options;
            options.method = http::Method::Get;
            options.version = http::HttpVersionPolicy::Http11;
            options.request_has_body = false;
            auto [ec, stream] = co_await client.open_stream(url, options);
            if (!ec && stream) {
                (void)co_await stream->read_all();
            }
            const std::string ws_url = "ws://127.0.0.1:" + std::to_string(front.port()) + "/obs/ws";
            auto [wec, ws] = co_await client.open_websocket(ws_url);
            if (!wec && ws) {
                (void)co_await ws->write_text("x");
                (void)co_await ws->read();
                (void)co_await ws->close(1000);
            }
            co_await corosio::delay(std::chrono::milliseconds{50});
            ioc.stop();
            co_return;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
    }
    if (observer->starts.load() < 2 || observer->upstreams.load() < 1 || observer->requests.load() < 1 ||
        observer->responses.load() < 1 || observer->trailers.load() < 1 || observer->upgraded.load() < 1 ||
        observer->finishes.load() < 2 || observer->max_response_bytes.load() == 0) {
        std::fprintf(stderr,
                     "observer events missing: starts=%d upstreams=%d requests=%d responses=%d trailers=%d "
                     "upgraded=%d finishes=%d bytes=%zu\n",
                     observer->starts.load(), observer->upstreams.load(), observer->requests.load(),
                     observer->responses.load(), observer->trailers.load(), observer->upgraded.load(),
                     observer->finishes.load(), observer->max_response_bytes.load());
        ok = false;
    }
    if (down_errors.load() != 1) {
        std::fprintf(stderr, "down error hook count=%d want 1\n", down_errors.load());
        ok = false;
    }
    if (h2_resolves.load() != 1) {
        std::fprintf(stderr, "h2 upstream resolves=%d want 1 (session reuse)\n", h2_resolves.load());
        ok = false;
    }
    if (custom_opens.load() != 1) {
        std::fprintf(stderr, "custom transport opens=%d want 1\n", custom_opens.load());
        ok = false;
    }
    for (auto &p : proxies) {
        p->shutdown();
    }
    front.stop();
    backend.stop();
    if (!ok) {
        std::fprintf(stderr, "proxy matrix tests FAILED\n");
        return 1;
    }
    std::printf("proxy matrix tests PASSED\n");
    return 0;
}
