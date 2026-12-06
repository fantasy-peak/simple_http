# simple_http

**A header-only HTTP server and client for C++23, built on Boost.Corosio.**

`simple_http` implements HTTP/1.0, HTTP/1.1, HTTP/2 (TLS, h2c Upgrade and h2c
prior knowledge), optional HTTP/3 over QUIC, and WebSocket — both server and
client — behind one version-agnostic request/response model.

The asynchronous API is native coroutines: every operation returns a
`capy::task<T>` and is consumed with `co_await`. There are no completion tokens,
callbacks or `asio::awaitable` overloads. Failures are `std::error_code`s, often
carried as `Result<T>` / `Result<T, U>`. The library is header-only: `include/`
contains no `.cpp` files.

- **Version:** 0.9.1
- **License:** MIT
- **Minimum standard:** C++23
- **Umbrella header:** `#include <simple_http.h>`
- **Glaze-free aggregate:** `#include <simple_http/basic.h>`
- **Server-only aggregate:** `#include <simple_http/server.h>`
- **Client-only aggregate:** `#include <simple_http/client.h>`
- **Core + proto aggregate:** `#include <simple_http/proto.h>`

**Compile time:** `<simple_http.h>` also pulls JSON, OpenAPI and JWT (and with
them glaze). Without typed JSON, prefer `<simple_http/basic.h>`: server, client,
routing and middleware, no glaze (about 30% cheaper to parse). A translation
unit that needs only one side should include `simple_http/server.h` or
`simple_http/client.h`. `config.h` no longer re-exports the corosio umbrella —
include the concrete `boost/corosio/...` header you use.

---

## Contents

- [Why simple_http](#why-simple_http)
- [Protocol support](#protocol-support)
- [Requirements](#requirements)
- [Building](#building)
- [Quick start: server](#quick-start-server)
- [Quick start: client](#quick-start-client)
- [Routing and middleware](#routing-and-middleware)
- [Extraction and validation](#extraction-and-validation)
- [Request, response and body](#request-response-and-body)
- [WebSocket](#websocket)
- [HTTP/3 and 0-RTT](#http3-and-0-rtt)
- [Testing](#testing)
- [Known limitations](#known-limitations)

---

## Why simple_http

- **One model on both sides of the wire.** Server requests and client requests
  use the same `Request` type; responses use the same `Response` facade.
  Handlers never branch on the HTTP version.
- **Coroutine-native.** `capy::task<T>` everywhere, including middleware,
  WebSocket and streaming bodies. The server owns the reactor and worker
  threads; application code just `co_await`s.
- **Bounded and backpressured.** Header/body limits, per-stream HTTP/2 flow
  control, and output watermarks are part of the design rather than an
  afterthought.
- **Single-threaded connection affinity.** Each worker owns one single-threaded
  `corosio::io_context` and one acceptor (`SO_REUSEPORT` shares the listen
  port); a connection is accepted and served on that same thread. Engines,
  sinks and handlers for that connection run on one thread, so the protocol
  paths need no mutexes. Handler-side objects (`Request`, `Body`, `Response`,
  `WebSocket`, middleware/extraction helpers) must be used on the connection
  executor; a `Client` is likewise bound to the `io_context` passed to its
  constructor.
- **No exceptions for control flow.** Fallible operations return `Error` or
  `Result`. Client failures are never thrown.
- **Pluggable edges.** DNS resolution, logging, TLS context construction,
  session storage and route lookup are injectable.

## Protocol support

### Server

| Capability | Status |
|---|---|
| HTTP/1.0, HTTP/1.1 | Yes |
| HTTP/2 over TLS via ALPN | Yes |
| h2c Upgrade (HTTP/1.1 `Upgrade: h2c`) | Yes |
| h2c prior knowledge | Yes |
| HTTP/3 over QUIC | Optional (`SIMPLE_HTTP_ENABLE_HTTP3`) |
| HTTP/3 0-RTT | Yes |
| WebSocket over HTTP/1.1 | Yes |
| WebSocket over HTTP/2 (RFC 8441) | Yes |
| WebSocket over HTTP/3 | No |
| SSE | Yes (`sse_writer.h`) |
| UNIX-domain listeners | No |

### Client

| Capability | Status |
|---|---|
| HTTP/1.1 | Yes |
| HTTP/2 via ALPN or prior knowledge | Yes |
| h2c Upgrade | Yes (`HttpVersionPolicy::Http2Upgrade`, plaintext only) |
| HTTP/3 | Optional, opt-in via `HttpVersionPolicy::Http3` |
| HTTP/3 0-RTT | Yes (`get_0rtt` / `head_0rtt` / `allow_0rtt`, GET/HEAD only) |
| WebSocket (ws/wss) | Yes |
| SSE | Yes (`Client::open_sse`) |
| Streaming upload/download | Yes |
| Cookies, redirects, status retries, gzip/br | Yes |
| Outbound proxies (HTTP CONNECT, SOCKS5) | Yes |
| Connection pool | HTTP/1.1 idle connections and a persistent multiplexed h2 session per host; h3 tickets cached |

## Requirements

- C++23 compiler.
- CMake or xmake.
- Boost.Corosio + Boost.Capy (pinned in `xmake-repo`; both are built from
  source by xmake).
- OpenSSL, zlib, brotli.
- glaze (JSON, OpenAPI, typed extraction, JWT).
- Optional HTTP/3: ngtcp2 (built with `ENABLE_OPENSSL=ON`) and nghttp3.

## Building

xmake is the primary build:

```sh
xmake f -m release
xmake build -j 12

xmake build test_unit
xmake build fixture_conformance_server
xmake build diff_server_cpp
```

CMake package mode:

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

The CMake target requires the `boost_capy` / `boost_corosio` config packages
plus OpenSSL, ZLIB, Brotli and glaze. Define
`-DSIMPLE_HTTP_ENABLE_HTTP3=ON` to pull in ngtcp2/nghttp3 and compile the QUIC
listener.

## Quick start: server

```cpp
#include <simple_http.h>

#include <cstdio>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

int main() {
    http::ServerConfig config;
    config.listen = corosio::endpoint(corosio::ipv4_address::any(), 8080);
    config.worker_threads = 4;

    http::Server server{config};
    server.router().get("/hello", [](http::Request &, http::Response &res) -> capy::task<> {
        res.status(200).content_type("text/plain");
        co_await res.send("hello, world\n");
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "start failed: %s\n", ec.message().c_str());
        return 1;
    }
    // The server runs on its own worker threads.
    server.stop();
    return 0;
}
```

### Plaintext protocols and listeners

```cpp
http::ServerConfig config;
config.listen = corosio::endpoint(corosio::ipv4_address::any(), 8080);
config.h2c = true;      // sniff the HTTP/2 preface; fall back to HTTP/1.1
config.h2_only = false; // true: reject non-HTTP/2 on this port

config.listeners.push_back(http::TcpListenerConfig{
    .name = "plain",
    .listen = corosio::endpoint(corosio::ipv4_address::any(), 8081),
    .plaintext = http::PlaintextProtocols::Http1,
});
```

### TLS

```cpp
config.tls = http::TlsConfig{
    .certificate_chain_file = "server_cert.pem",
    .private_key_file = "server_key.pem",
    .handshake_timeout = std::chrono::seconds{10}, // <= 0 disables
};

// HTTP/3 (requires SIMPLE_HTTP_ENABLE_HTTP3):
config.quic.enable = true;
config.quic.port = 8443;
config.quic.tls.cert_chain_file = "server_cert.pem";
config.quic.tls.private_key_file = "server_key.pem";
```

## Quick start: client

```cpp
#include <simple_http.h>

namespace http = simple_http;
namespace capy = boost::capy;
namespace corosio = boost::corosio;

http::capy::task<> fetch(corosio::io_context &context) {
    http::Client client{context, http::ClientConfig{}};

    auto [ec, response] = co_await client.get("http://127.0.0.1:8080/hello").send();
    if (!ec && response.ok()) {
        std::printf("%s", response.body.c_str());
    }

    auto [post_ec, post] = co_await client.post("http://127.0.0.1:8080/echo")
                                        .content_type("text/plain")
                                        .body("payload")
                                        .send();
}

int main() {
    corosio::io_context context{1};
    capy::run_async(context.get_executor())(fetch(context));
    context.run();
}
```

`Client` must outlive the operations and is bound to `context`. The client
follows redirects (10 by default), applies cookies, retries configured status
codes (429/503) and decompresses gzip/br automatically.

## Routing and middleware

```cpp
using Handler    = std::function<capy::task<void>(Request &, Response &)>;
using WsHandler  = std::function<capy::task<void>(Request &, WebSocket &)>;
using Next       = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

server.router()
    .use(http::middleware::access_log())
    .use(http::middleware::secure_headers())
    .get("/users/{id}", [](http::Request &req, http::Response &res) -> capy::task<> {
        co_await res.send("user " + std::string(req.param("id")));
    })
    .route(http::Method::Post, "/admin", {http::middleware::basic_auth("svc", "s3cret")},
           [](http::Request &, http::Response &res) -> capy::task<> {
               co_await res.send("ok");
           });
```

- `{name}` matches one non-empty segment; a trailing `{*rest}` captures the
  remainder. GET also serves HEAD. A known path with the wrong method answers
  405 with `Allow` (and `OPTIONS` is answered automatically).
- Built-in middleware: `access_log`, `request_id`, `recovery`, `timeout`,
  `basic_auth`, `real_ip`, `clean_path`, `strip_prefix`, `redirect_slashes`,
  `secure_headers`, CORS, `compress`, `decompress_request`, `conditionals`,
  `rate_limit`, `session`, `csrf`, `jwt`, `require_scope`, `require_role`,
  `ws_origin`.
- `route(method, pattern, {middleware...}, handler)` wraps only that route;
  `group(prefix, middleware, registrar)` nests a prefix.

## Extraction and validation

```cpp
struct UserParams { std::string id; };
struct CreateUser { std::string name; };

server.router().route(http::Method::Post, "/users/{id}",
    http::extract<http::Path<UserParams>, http::Valid<http::Json<CreateUser>>>(
        [](const UserParams &params, CreateUser in, http::Request &, http::Response &res) -> capy::task<> {
            co_await res.send(params.id + ":" + in.name);
        }));
```

Extracted values come before `Request &` / `Response &`, in template order. At
most one body extractor (`Json` / `Form`) per extraction. `Path` / `Query` /
`Json` / `Form` require glaze. `Validator<T>` provides
`static ValidationResult validate(const T &)`; `ValidationResult` has `.errors`,
`has_value()` and `operator bool`.

## Request, response and body

```cpp
req.method(); req.method_token(); req.version(); req.target();
req.path(); req.query(); req.header("host"); req.headers(); req.trailers();
req.cookie("sid"); req.param("id"); req.peer();
req.used_0rtt(); req.cancel(); req.cancelled(); req.stop_token();

auto [ec, body] = co_await req.body().read_all();       // Result<std::string>
auto [ec2, chunk] = co_await req.body().read();         // Result<ReadResult>
```

```cpp
res.status(200).content_type("text/plain");
co_await res.send("hello");    // one-shot
co_await res.begin();          // streaming
co_await res.write("chunk");
co_await res.finish("last");
res.header("x-trace", "1").trailer("grpc-status", "0");
```

A response sends exactly one head; `status()` accepts 100..599. `send()` adds
`Date`, `Server` and `Content-Type` and strips hop-by-hop fields. Trailers need
streaming framing (and are dropped for HTTP/1.0, which keeps Content-Length).

## WebSocket

```cpp
server.router().ws("/chat", [](http::Request &, http::WebSocket &ws) -> capy::task<> {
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

// client
auto [ws_ec, ws] = co_await client.open_websocket("ws://127.0.0.1:8080/chat");
```

`read()` reassembles fragments, answers Ping with Pong, validates UTF-8
incrementally and handles the closing handshake. The server supports HTTP/1.1
Upgrade and HTTP/2 extended CONNECT (RFC 8441); permessage-deflate is opt-in.

## HTTP/3 and 0-RTT

Build with `SIMPLE_HTTP_ENABLE_HTTP3`. The server enables QUIC with
`config.quic.enable = true`. The client must opt in per request:

```cpp
http::ClientConfig config;
config.default_version = http::HttpVersionPolicy::Http3;

auto [ec, response] = co_await client.get_0rtt("https://example.com/").send();
if (http::is_client_error(ec, http::ClientErrc::zero_rtt_rejected)) {
    // The early request was refused; it is not retried automatically.
}
```

0-RTT is limited to GET/HEAD. The server reports
`Request::used_0rtt()`, which is true only when the header section completes
before the handshake (a request retransmitted at 1-RTT reports false).

## Testing

`test/run.sh` is the only entry point:

```sh
test/run.sh fast        # unit
test/run.sh standard    # unit + e2e + openapi
test/run.sh full        # + client/server/0-RTT diff + conformance + stress
test/run.sh list
test/run.sh doctor
```

| Suite | Covers |
|---|---|
| `unit` | Catch2 suite (412 cases) |
| `e2e` | HTTP/1, h2, WebSocket, TLS, client, h3, proxy, static, helpers |
| `openapi` | OAS 3.1 document and route contract, Swagger UI |
| `client-diff` / `server-diff` | Differential tests against Go `net/http` |
| `0rtt` | C++ ↔ quic-go 0-RTT cross-checks |
| `concurrency` | Multi-client/thread teardown harness |
| `conformance` | h2spec / h1spec / h3spec / Autobahn |
| `stress` | h2load / k6 |

Also: `test/run.sh sanitize asan|tsan|ubsan`, `test/coverage.sh`,
`test/fuzz/run.sh`.

## Known limitations

- HTTP/3 has no server WebSocket, request trailers, `Expect: 100-continue` or
  server push; the h3 client has no proxies, request trailers or 1xx handling.
- 0-RTT has no replay protection; rejected early requests are not retried. The
  ticket cache is per-`Client` and not shared across processes.
- Malformed HTTP/3 fields are judged by nghttp3, so the error granularity
  differs from quic-go; the differences are recorded in
  `test/diff/known_diffs.json`.
- The client reuses idle HTTP/1.1 connections (two per host by default, 90s
  idle timeout) and keeps one persistent multiplexed HTTP/2 session per host;
  h3 caches session tickets per origin. Set `keep_alive = false` to dial per
  exchange.
- h2c Upgrade is explicit, plaintext-only, and needs a fully buffered request
  body.
- `NO_PROXY` does not support CIDR or wildcards; `CookieJar` has no built-in
  PSL data.
- CORS does not cover WebSocket upgrades (use `ws_origin`). Host routing
  applies to HTTP dispatch only.
- JWT verifies HS256/RS256/ES256 only; `aud` is a single string; no automatic
  JWKS refresh.
- Request decompression is opt-in and supports one gzip/br coding; client
  auto-decompress advertises gzip by default.
- `async_send_file`, `async_read_body_to_file` and streaming multipart file
  reads use synchronous I/O.
- The reverse proxy is buffered (response cap 64 MiB).
- No UNIX-domain server listener.

## License

MIT.
