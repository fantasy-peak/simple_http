# simple_http

[![CI](https://github.com/fantasy-peak/simple_http/actions/workflows/ci.yml/badge.svg)](https://github.com/fantasy-peak/simple_http/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

A coroutine-native C++23 HTTP server and client library: HTTP/1.1, HTTP/2,
HTTP/3, WebSocket, SSE, routing, middleware, OpenAPI, and more. Header-only,
built on [Boost.Corosio](https://github.com/cppalliance/corosio) and the
`capy::task` coroutine model.

```cpp
router.get("/hello", [](Request &, Response &res) -> Task {
    res.content_type("text/plain");
    co_await res.send("hello\n");
});
```

Headers and compile time:

- `#include <simple_http.h>` — the full API (server, client, OpenAPI, JWT/OAuth2/OIDC).
- `#include <simple_http/no_glaze.h>` — server, client, routing and middleware
  without glaze.
- `#include <simple_http/auth/jwt.h>` / `<simple_http/auth/oauth2.h>` / `<simple_http/auth/oidc.h>` —
  JWT issuance/verification, OAuth2 and OIDC primitives; `<simple_http/auth/auth.h>`
  aggregates them, while the middleware wrappers live in
  `<simple_http/middleware/auth/jwt.h>` / `<simple_http/middleware/auth/oidc.h>`
  (both glaze-gated).
- `#include <simple_http/server/server.h>` or `<simple_http/client/client.h>` — one direction only.
- `#include <simple_http/proto.h>` — lightweight version-agnostic model and core helpers
  (encoding/compression live in `<simple_http/encoding/encoding.h>`).
- `#include <simple_http/client/config.h>` — client configuration/response types without
  the full client implementation; per-module headers stay self-contained.
- C++20 toolchains without `std::span` / `std::format` automatically use the library
  fallbacks in `core/span.h` / `core/format.h` (`SIMPLE_HTTP_HAS_STD_SPAN=0` /
  `SIMPLE_HTTP_HAS_STD_FORMAT=0` force the fallback).

## Highlights

- **Native coroutines.** Every asynchronous operation returns `capy::task<T>`;
  there are no completion tokens or callback overloads.
- **Server:** HTTP/1.0 and 1.1, HTTP/2 over TLS/ALPN, h2c (prior knowledge and
  Upgrade), optional HTTP/3 over QUIC, WebSocket over HTTP/1.1 and HTTP/2
  (RFC 8441), SSE, static files, streaming HTTP/WebSocket reverse proxy and unified Upgrade.
- **Client:** HTTP/1.1 keep-alive pool, multiplexed persistent HTTP/2 sessions,
  optional HTTP/3 with 0-RTT for GET/HEAD, redirects, cookies, status-code
  retries, transparent gzip/brotli decoding, HTTP and SOCKS5 proxies.
- **Web framework:** path templates, middleware chains, typed extractors,
  validators, sessions (server-side and encrypted cookies), CSRF, Basic/API
  key/JWT (signing, verification, automatic JWKS refresh), OAuth2/OIDC login,
  rate limiting, CORS, compression.
- **OpenAPI:** per-route descriptors generate an OAS 3.1 document (typed
  components named after their C++ types, `required` derived from nullable
  fields, schema annotations for formats/bounds/examples); optional Swagger UI.
- **Predictable errors:** `std::error_code` plus `Result<T...>`; the library
  does not use exceptions for control flow.
- **One thread per connection context.** No locks on the request path; objects
  are owner-thread only and connections never migrate between workers.

## Requirements

- A C++23 compiler (GCC or Clang).
- Linux/POSIX is the primary target. HTTP/3 is Linux-only.
- [Boost.Corosio](https://github.com/cppalliance/corosio) and Boost.Capy
  (pinned by this repository's xmake packages).
- OpenSSL, zlib, Brotli.
- [RE2](https://github.com/google/re2) for linear-time route regexes and
  validation patterns.
- [glaze](https://github.com/stephenberry/glaze) for JSON, OpenAPI, JWT and
  typed parameters.
- Optional: ngtcp2 + nghttp3 for HTTP/3.
- xmake, or CMake ≥ 3.20 for consumers of an installed package.

## Quick start

### Server

```cpp
#include <simple_http.h>

int main() {
    simple_http::ServerConfig config;
    config.listen = simple_http::corosio::endpoint(
        simple_http::corosio::ipv4_address::any(), 7788);
    config.worker_threads = 4;
    config.io_backend = simple_http::IoBackend::Epoll; // or Uring
    config.thread_pool_size = 1;       // blocking file/DNS threads per worker
    config.h2c = true;                 // accept h2c on plaintext
    config.shutdown_grace = std::chrono::milliseconds{5000};

    simple_http::Server server{config};

    server.router().get("/hello", [](simple_http::Request &, simple_http::Response &res)
                                     -> simple_http::Task {
        res.content_type("text/plain");
        co_await res.send("hello\n");
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "start failed: %s\n", ec.message().c_str());
        return 1;
    }
    server.stop();   // graceful stop using ServerConfig::shutdown_grace
    // server.shutdown(5s) returns an Error (timed_out if requests remain);
    // server.close() force-closes immediately.
}
```

Routes are configured before `start()`. `start()` launches the worker threads;
there is no `run()`/`join()`.

#### Plaintext protocols and listeners

```cpp
config.h2c = true;       // sniff the HTTP/2 preface; fall back to HTTP/1.1
config.h2_only = false;  // true: require the HTTP/2 preface on this port

config.listeners.push_back(simple_http::TcpListenerConfig{
    .name = "plain",
    .listen = simple_http::corosio::endpoint(
        simple_http::corosio::ipv4_address::any(), 8081),
    .plaintext = simple_http::PlaintextProtocols::Http1,
});
```

Each listener can carry its own `H1Limits`, `H2Limits`, TLS settings, ALPN and
socket hooks.

UNIX-domain listeners are opt-in via an explicit header; default builds do
not parse the local-stream headers or implementation:

```cpp
#include <simple_http/server/unix_listener.h>

simple_http::UnixListenerConfig local;
local.path = "/run/app/http.sock";   // Linux abstract socket: '@name' or start with '\0'
local.plaintext = simple_http::PlaintextProtocols::Both;
local.unlink_existing = true;        // remove a stale socket file before bind
server.listen(local);
// or: server.listen_unix("/run/app/http.sock", local);  // Gin RunUnix style
```

A single acceptor on worker 0 distributes accepted connections across all
worker contexts (no `SO_REUSEPORT` for AF_UNIX). The socket path is unlinked on
`stop()` by default (`unlink_on_stop = true`); abstract sockets are never
unlinked. HTTP/1.1, h2c, WebSocket and TLS work over the local socket; proxies
and HTTP/3 are not supported over it. When Unix listeners are configured
through `listen`/`listen_unix` and no explicit `TcpListenerConfig` exists, no
legacy TCP listener is synthesized.

#### Hijacking (HTTP/1.x)

`simple_http/http/hijack.h` mirrors Go's `http.Hijacker` for HTTP/1.x handlers:

```cpp
#include <simple_http/http/hijack.h>

server.route(Method::Get, "/raw", [](Request &req, Response &res) -> capy::task<> {
    auto [ec, raw] = co_await simple_http::hijack(req, res);
    if (ec) co_return; // HTTP/2/3: operation_not_supported; started response: invalid_argument
    const std::string_view reply = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
    co_await raw->write_some(capy::const_buffer(reply.data(), reply.size()));
});
```

Hijack may be called before or after the response starts: any buffered
response bytes (including a compression sink) are flushed first, mirroring
Go's flush-then-hijack. It writes no HTTP headers itself; the handler owns the
raw stream for the rest of the request and must not use `res` afterwards.
After a successful takeover `req.body()` is invalidated (reads return
`operation_not_permitted`). Bytes already buffered after the request head are
replayed by `read_some`. `HijackedStream` also exposes `close()`,
`shutdown(send, receive)`, and `set_read_deadline` / `set_write_deadline` /
`set_deadline` (enforcing deadlines on subsequent I/O). Like server-side
WebSocket handlers, the stream is valid only while the handler is running:
returning from the handler half-closes and drains the connection. HTTP/2 and
HTTP/3 do not support Hijacker and return `operation_not_supported`.

#### Timeouts

Server deadlines follow Go `net/http`'s absolute-deadline model:

```cpp
simple_http::H1Limits h1;
h1.idle_timeout = std::chrono::seconds{120};        // keep-alive wait for Peek(4)
h1.read_header_timeout = std::chrono::seconds{10};  // head deadline only
h1.read_timeout = std::chrono::seconds{30};         // whole request, head + body
h1.write_timeout = std::chrono::milliseconds{0};    // absolute response deadline (off)
h1.write_byte_timeout = std::chrono::seconds{30};   // no-progress write budget
// 0 falls back to read_timeout for idle/header; negative disables.

simple_http::H2Limits h2;
h2.read_timeout = std::chrono::seconds{30};         // per stream, body reads fail
h2.write_timeout = std::chrono::milliseconds{0};    // per stream, resets it on expiry
h2.write_byte_timeout = std::chrono::seconds{30};   // connection writer progress
h2.idle_timeout = std::chrono::seconds{120};        // only with no open stream
```

`H1Limits::go_defaults()` / `H2Limits::go_defaults()` match `net/http`'s zero
values. Two behaviors are fixed by `net/http`: h2 `idle_timeout == 0` inherits
the listener's H1 idle/read timeout (use a negative value to disable), and the
first-SETTINGS guard is always 2s. The WebSocket upgrade uses
`H1Limits/H2Limits::websocket_handshake_timeout`: a positive value applies a
fresh absolute deadline to the upgrade response, while 0/negative means no
deadline (gorilla's default; `net/http` clears the HTTP deadlines on hijack).
`websocket_read_timeout` / `websocket_write_timeout` bound frames.
`Response::set_read_deadline()` / `set_write_deadline()` mirror Go's
`ResponseController`; `std::nullopt` clears the deadline.

#### TLS and HTTP/3

```cpp
config.tls = simple_http::TlsConfig{
    .certificate_chain_file = "server_cert.pem",
    .private_key_file = "server_key.pem",
    .handshake_timeout = std::chrono::seconds{10},
};

#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
config.quic.enable = true;
config.quic.port = 8443;
config.quic.tls.certificate_chain_file = "server_cert.pem";
config.quic.tls.private_key_file = "server_key.pem";
#endif
```

### Client

```cpp
#include <simple_http.h>

simple_http::Task fetch(simple_http::Client &client) {
    auto [ec, response] = co_await client.get("https://example.com/").send();
    if (ec) {
        std::fprintf(stderr, "request failed: %s\n", ec.message().c_str());
        co_return;
    }
    std::printf("%d, %zu bytes\n", response.status, response.body.size());
}

int main() {
    simple_http::corosio::io_context context{1};
    simple_http::Client client{context};
    simple_http::capy::run_async(context.get_executor())(fetch(client));
    context.run();
}
```

`Client` binds to one `io_context`; all requests and subsequent stream/SSE/
WebSocket operations must run on that thread. Call `client.shutdown()` while
the context is still running to close pooled connections/sessions, or
`client.close_idle_connections()` to only drop idle ones. `shutdown()` does not
cancel active streams held by the caller; cancel or close those explicitly.
Per-request
cancellation uses explicit `CancelToken` and `Deadline` values:
`req.cancel_token()` / `req.deadline()`, `.cancel_token(token).deadline(deadline)`
on `RequestBuilder`, or `cancel_token`/`deadline` on
`RequestOptions`/`StreamOptions`/`SseOptions`/`WebSocketOptions`. The token
stays bound to the returned stream; external cancellation returns
`operation_canceled`, deadline expiry returns `timed_out`, and aborted
connections are not reused. `ClientStream::cancel()`, `SseStream::cancel()`
and `WebSocket::cancel()` abort active streams (`WebSocket::close()` remains
graceful). Reverse-proxy forwarding (including WebSocket dial/handshake/tunnel)
propagates the downstream `req.cancel_token()` (and `req.deadline()` for HTTP
upstreams) to the upstream request/stream. `middleware::timeout()` installs a
child `CancelToken` and absolute deadline, then cancels the child with
`RequestTimeout`; the transport token is separate, so the 504 response can
still be written.

`ClientConfig::dial_context` is the Go `http.Transport.DialContext` equivalent:

```cpp
cfg.dial_context = [&ioc](std::string_view network, std::string_view address)
    -> capy::task<Result<ClientByteStream>> {
    // network is "tcp"; address is "host:port" (proxy address when proxied).
    corosio::local_stream_socket socket(ioc);
    auto [ep_ec, ep] = corosio::make_local_endpoint("/run/app/http.sock");
    if (ep_ec) co_return Result<ClientByteStream>{ep_ec, ClientByteStream{}};
    auto [ec] = co_await socket.connect(ep);
    co_return Result<ClientByteStream>{
        ec, ec ? ClientByteStream{} : ClientByteStream{std::move(socket)}};
};
```

The hook returns a raw byte stream; TLS/ALPN, proxy CONNECT/SOCKS5, pooling and
timeout cancellation stay in the client above it. Setting it bypasses the
default resolver/TCP socket (and `resolve`/TCP options). HTTP/3 uses separate
QUIC dialing and does not go through this hook. The URL still supplies the
scheme/host/port for TLS, SNI and the pool key. Streaming, SSE and WebSocket
use the same hook.

When the response head was parsed but the body fails (size limit, framing
error, early EOF, decompression), `send()` returns both `ec` and that
response: `status`/`headers` are valid and `body` may be partial, mirroring
Go's `resp` plus `Body.Read` error pair. A `status` of `0` means no head
arrived; redirect-policy failures still return no response.

Redirect handling mirrors Go: `Referer` is derived from the redirecting URL (an
auto-derived value is suppressed on an HTTPS-to-HTTP downgrade, while an
explicitly set one is carried across hops), and `Authorization`/`Cookie` are
kept while the target host is the initial host or a subdomain of it — scheme
and port are not compared. `RequestBuilder::max_redirects(0)` disables
following redirects for one request, overriding `ClientConfig::max_redirects`
(`async_fetch_jwks_json` uses this so an HTTPS JWKS URL cannot redirect to
plaintext).

Client timeouts map to Go: `ClientConfig::request_timeout` is
`http.Client.Timeout` (the whole exchange, including the body),
`response_header_timeout` is `Transport.ResponseHeaderTimeout` (HTTP/1 and
transparent HTTP/2; also bounds the `open_stream` / `open_sse` response head;
it starts after the request body is written and does not cover the
`ExpectContinueTimeout` wait), `expect_continue_timeout` is
`Transport.ExpectContinueTimeout`, and
`connect_timeout` / `tls_handshake_timeout` / `idle_connection_timeout`
correspond to the dialer, TLS and idle-pool budgets. Persistent HTTP/2 sessions
add `read_idle_timeout` / `ping_timeout` (PING health check) and
`write_byte_timeout` (writer progress). For streaming, `StreamOptions::request_timeout`
and `SseOptions::request_timeout` bound the whole stream; the per-request
`RequestBuilder::timeout(head, idle)` remains a finer-grained override.
`WebSocketOptions::handshake_timeout` defaults to 45s and bounds the upgrade
request plus the 101 response; frame deadlines are `read_timeout` /
`write_timeout`.

### WebSocket

```cpp
server.router().route({simple_http::Method::Get, simple_http::Method::Connect}, "/chat",
    [](simple_http::Request &req, simple_http::Response &res) -> simple_http::Task {
        if (!req.is_websocket()) {
            co_await res.status(426).header("upgrade", "websocket").send("expected websocket\n");
            co_return;
        }
        auto [ec, ws] = co_await simple_http::WebSocketUpgrade::accept(req, res);
        if (ec) co_return;
        for (;;) {
            auto [read_ec, message] = co_await ws->read();
            if (read_ec || !message) break;
            if (co_await ws->write_text(message->data)) break;
        }
    });
```

Upgrade is a `Response` capability, not a route type: an h1 upgrade has method
`Get`, an h2 RFC 8441 extended CONNECT has method `Connect`, and both set
`is_websocket()`. `WebSocketUpgrade::prepare` validates without writing the
wire; `PreparedUpgrade::accept_tunnel` returns a byte-transparent
`TunnelStream` for reverse proxies. `make_websocket_reverse_proxy(target)` is an ordinary
`Handler`; `WebSocketReverseProxyTarget::handshake_timeout` bounds the TLS
handshake, upgrade request/response and refusal body after TCP connect, and
`idle_timeout` is a tunnel-wide inactivity budget reset by traffic in either
direction.

Client side:

```cpp
auto [ec, ws] = co_await client.open_websocket("wss://example.com/chat");
if (!ec) {
    co_await ws->write_text("hi");
}
```

permessage-deflate is negotiated with
`WebSocketOptions{.deflate.enabled = true}` on the client, or
`H1Limits::websocket_compression` / `H2Limits::websocket_compression` on the server.

Local upgrades validate `Origin` against `Host` by default (gorilla semantics:
a missing `Origin` is allowed). Override `check_origin` in
`WebSocketUpgradeOptions`; use `make_websocket_reverse_proxy(target)` for a reverse-proxied
WebSocket. Like a normal Go HTTP handler, the upgrade runs the global and group
middleware chain first; a middleware can reject with a plain response before
the 101/200.

### Reverse proxy

`simple_http/proxy/http.h` provides a streaming HTTP reverse proxy and
unified Upgrade handler (HTTP/1.1 and HTTP/2 frontends, including WebSocket /
RFC 8441). Request and response bodies are forwarded incrementally with bounded
copy buffers and end-to-end backpressure:

```cpp
#include <simple_http/proxy/http.h>

simple_http::proxy::ProxyConfig cfg;
cfg.target.host = "backend.internal";
cfg.target.port = 8080;
cfg.max_response_body_bytes = 64 * 1024 * 1024; // 0 = unlimited

simple_http::proxy::HttpReverseProxy proxy{cfg};
server.router().route_regex(simple_http::Method::Get, "/api/.*", proxy.handler());
// or as a catch-all (local routes still take precedence):
// server.router().fallback(proxy.handler());
```

- `UpstreamTarget` controls the upstream scheme/host/port/`base_path`, TLS
  (optional mTLS), HTTP/1.1 or HTTP/2 (`HttpVersionPolicy`), custom `resolve`
  and `dial_context`, and per-stage timeouts (`connect_timeout`,
  `tls_handshake_timeout`, `response_header_timeout`, `body_idle_timeout`,
  `write_byte_timeout`, `total_timeout`).
- Streaming controls: `copy_buffer_bytes`, `max_request_body_bytes`,
  `max_response_body_bytes`, `flush_interval`, and upstream connection pooling
  (`PoolConfig`: idle/per-host limits, `enable_http2`, `max_inflight_exchanges`,
  `max_active_tunnels`).
- Forwarding and hooks: `ForwardedPolicy::{Rewrite, Append, Preserve}`,
  `preserve_host` / `host_header`, `rewrite_path`, `forward_trailers`,
  `forward_informational`, `rewrite_request`, `modify_response`,
  `modify_trailers`, `modify_response_chunk`, and `error_response`. Hop-by-hop
  fields, connection-nominated headers and client-supplied `X-Real-IP` are
  filtered.
- Upgrades: `UpgradePolicy::{Forward, Allowlist, Reject}`, `allowed_upgrades`,
  `UpgradeTransport::{Auto, Http1, Http2}`, `upgrade_guard`, and
  `upgrade_idle_timeout`. WebSocket upgrades from HTTP/1.1 or HTTP/2 extended
  CONNECT frontends are tunneled byte-transparently to HTTP/1.1 upstreams.
- Observability and retries: `ProxyObserver` lifecycle events, an injectable
  `ProxyTransportFactory` (`transport_factory`), and `RetryPolicy` for stale
  keep-alive connections and idempotent connect failures. Errors before the
  response head map to 502/504; failures after the head abort the downstream
  connection/stream. Call `proxy.shutdown()` when the server is stopping to
  close pooled upstream connections.

### Routing and middleware

The snippets below assume `using namespace simple_http;`.

```cpp
using Handler    = std::function<capy::task<void>(Request &, Response &)>;
using Next       = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

server.router()
    .use(middleware::access_log())
    .use(middleware::secure_headers())
    .get("/users/{id}", [](Request &req, Response &res) -> Task {
        co_await res.send("user " + std::string(req.path_param("id")));
    })
    .route(Method::Post, "/admin", {middleware::basic_auth("svc", "s3cret")},
           [](Request &, Response &res) -> Task {
               co_await res.send("ok");
           });
```

- `middleware::body_limit(n)` caps cumulative request-body reads per route
  (`n = 0` disables it and keeps the protocol-level `max_body_bytes`); body
  extractors map `message_size` to 413. It composes with request decompression
  (counts decoded bytes when decompression replaces the body reader).
- `{name}` matches one non-empty segment; a trailing `{*rest}` (or Go-style
  `{name...}`) captures the remainder (possibly empty); `{$}` anchors the end.
  A trailing slash in a pattern is an exact literal segment, not a subtree.
  GET also serves HEAD. A known path with the wrong method
  (including `OPTIONS`) answers 405 with `Allow`; `OPTIONS *` addresses the
  whole server with a 200 response.
- Routes live in a segment trie: literal segments beat `{param}` which beats
  `{*rest}`, independent of registration order. Malformed patterns and
  duplicate method+shape registrations throw `std::runtime_error` at startup,
  and registration is frozen once `Server::start()` runs. Unlike Go 1.22
  ServeMux, unclean paths are normalized internally (`//a` -> `/a`) and `..`
  traversal is rejected with 400 instead of a 301 redirect.
- Route-level middleware: `route(method, pattern, {middleware...}, handler)`.
  `group(prefix, middleware, registrar)` nests a prefix; `use()` inside the
  registrar is scoped to that group. `nest(prefix, router)` and `merge(router)`
  compose subrouters, `any(pattern, handler)` registers every standard method,
  and `add("PROPFIND", pattern, handler)` / `route("PROPFIND", ...)` /
  `route_regex("REPORT", ...)` accept custom method tokens.
  `name("user", Method::Get, "/users/{id}")` names a registered route,
  `url_for("user", {{"id", "7"}})` percent-encodes path parameters, and
  `routes()` returns a `RouteInfo` list for introspection. A `RouteGuard`
  (`route(method, pattern, guard, handler)` or `guard(method, pattern, guard)`)
  skips the route when it returns false (falling through to fallback/404, not
  405); a plain method mismatch still answers 405 + `Allow`.
- `static_files` may be mounted at multiple prefixes; the longest matching
  prefix wins. Symlinks are never followed, including links that point inside
  the root.
- Handlers registered through `get` / `post` / `put` / `del` / `patch` / `add` /
  `route` / `any` may be coroutines returning `capy::task<void>`,
  `capy::task<HttpError>`, or `capy::task<JsonResult<T>>`; the adapter renders
  errors and JSON automatically. Sync callables are rejected.
- Built-in middleware: `access_log`, `request_id`, `recovery`, `timeout`, `body_limit`,
  `basic_auth`, `real_ip`, `clean_path`, `strip_prefix`, `redirect_slashes`,
  `secure_headers`, `cors` (or `server.cors(cfg)`),
  `compression`, `request_decompression`, `rate_limit`, `session`, `cookie_session`, `csrf`,
  `key_auth`, `jwt`, `require_scope`, `require_role`, `oidc_login`, `require_oidc`.
- Authentication middleware matches the common Go framework shapes:
  `basic_auth` supports multiple users, `{SHA256}`/`{SHA512}` digests, an async
  validator, realm/charset, proxy mode and skip/error handlers; `key_auth`
  supports `header:/query:/cookie:/form:` lookup specs (with header prefixes),
  constant-time static keys or a validator, optional pass-through and RFC 6750
  challenges; `jwt` supports HS256/384/512, RS/PS256/384/512, ES256/384/512
  and EdDSA, `sign_jwt`/`JwtSigner`, multiple kid keys, `key_resolver`,
  `token_lookup` and lazy `jwks_url` refresh (TTL + unknown-kid refresh with a
  cooldown; `make_jwks_fetcher()`); `JwtVerifier::verify_async(context, ...)`
  and `async_fetch_jwks_json` must be awaited on `context`'s executor (model A);
  `cookie_session` encrypts the whole session
  with AES-256-GCM and supports key rotation; `csrf` accepts header, urlencoded
  form field and optional query tokens (form bodies are replayed);
  `auth/oauth2.h`/`auth/oidc.h`/`middleware/auth/oidc.h` provide PKCE authorization,
  token exchange/refresh, OIDC discovery, ID token verification, UserInfo and
  session-based login/callback/logout.
- Conditional responses are not a middleware: call
  `maybe_not_modified(req, res, etag, last_modified)` from the handler, which
  sends 304 and returns `true` when the handler should skip the body.
- `csrf` also performs gorilla-style Origin/Referer checks on unsafe methods
  (configure `trusted_origins`), reading the token from the header, a
  urlencoded form field (buffered and replayed to the handler) or an optional
  query parameter; `jwt` emits RFC 6750 challenges; `session`/`cookie_session`
  commit before the response head is sent.

### Extraction and validation

```cpp
struct UserParams { std::string id; };
struct CreateUser { std::string name; };

server.router().route(Method::Post, "/users/{id}",
    extract<Path<UserParams>, Valid<Json<CreateUser>>>(
        [](const UserParams &params, const CreateUser &in, Request &, Response &res)
            -> Task {
            co_await res.send(params.id + ":" + in.name);
        }));
```

Extracted values come before `Request &` / `Response &`, in template order;
the trailing `Request &` / `Response &` parameters are optional (a handler may
take `(values...)`, `(values..., Request &)`, or
`(values..., Request &, Response &)`).
Extracted values are forwarded as rvalues: take read-only values as
`const T&` (zero copy/move) and values you mutate or consume as `T` by value
(moved, no deep copy). Non-const `T&` is not supported; `Request&` /
`Response&` are always mutable references.
At most one body extractor (`Json` / `Form` / `TypedMultipart<...>` / `Text` /
`Bytes` / `Multipart` / `UploadFile<...>` / `StreamingMultipart` /
`StreamingMultipartLimits<...>` / `UploadFileTo<...>`) is allowed per
extraction.
Available extractors: `Path`, `Query`, `Json`, `Form`, `TypedMultipart<T>`,
`Text`, `Bytes`, `Multipart`, `UploadFile<"field">`, `StreamingMultipart`,
`StreamingMultipartLimits<MaxPartBytes, MaxParts>`, `UploadFileTo<"field">`,
`State`, `Header<T, "Name">`, `Cookie<T, "name">`, and `Valid<E>`. `Path` / `Query` /
`Json` / `Form` require glaze; `Text` reads the whole body and requires valid
UTF-8, while `Bytes` returns raw bytes without UTF-8 validation. Both consume
the body (at most one body extractor per extraction). `Multipart` parses a
buffered `multipart/form-data` body into `MultipartData` (`field`/`fields` for
text fields, `file`/`files` for file parts); `UploadFile<"field">` yields the
first matching `UploadedFile` (an alias of `MultipartPart`); both buffer the
whole body and are bounded by `parse_multipart`'s 16 MiB-per-part / 100 part
caps plus the protocol/route body limits (exceeding a parser cap is 413
`invalid_multipart`). `StreamingMultipart` is the
pull-style alternative for large uploads: it validates Content-Type/boundary,
then yields a `MultipartStream` consumed by value. `co_await stream.next_field()`
returns `Result<std::optional<MultipartField>>`; the field exposes
`name()`/`filename()`/`content_type()`/`is_file()` and reads its own body with
`co_await field.chunk()` (`Result<std::optional<std::string>>`, `nullopt` ends
the part), `co_await field.bytes()` or `co_await field.text()` (UTF-8 checked,
`illegal_byte_sequence` on failure). The next `next_field()` skips unread bytes
and invalidates the previous field handle. `StreamingMultipart` sets no extra
per-part/part-count cap by default (protocol `max_body_bytes` and `body_limit`
still bound the body); use `StreamingMultipartLimits<MaxPartBytes, MaxParts>`
for explicit caps (`0` disables one). `UploadFileTo<"field">` streams the first
matching file part directly to a `TempFile` (`http/temp_file.h`: `name()`,
`filename()`, `content_type()`, `path()`, `size()`, `write()`, `close()`,
`commit(destination)`; commit copies through a sibling temp file when the
destination is on another filesystem; auto-removed on destruction unless
committed), mapping temp I/O failures to 500 `temp_file_error`. `UploadFileTo`
also drains the rest of the multipart body, so malformed trailing parts or a
missing closing boundary still fail extraction with 400 `invalid_multipart`.
Streaming errors are
`invalid_argument` for malformed framing or stale field handles and
`message_size` for configured caps and body limits (`body_error_status`
maps them to 400/413). The multipart extractors work without glaze and reject
non-multipart
Content-Type with 415 `invalid_multipart`, malformed multipart bodies with 400
`invalid_multipart`, and missing files with 400 `missing_file`. In
`Path<T>` / `Query<T>` / `Form<T>` structs, `std::optional<U>` fields may be
absent (yielding `nullopt`); a present but unparsable value still fails
extraction, and an empty string is a present value.
Binding also supports repeated keys into `std::vector` / `std::deque` /
`std::list` / `std::set` / `std::unordered_set` (`?tag=a&tag=b`; absent
required containers stay empty, optional containers stay `nullopt`),
`name[key]=value` into `std::map` / `std::unordered_map` (recursively for
struct values), `name[field]=value` into nested reflected structs (including
`std::optional` nested structs), and indexed `name[0]=a&name[1]=b` for
sequences; a single JSON array/object value remains accepted for
containers/maps/structs.
`TypedMultipart<T>` is the typed multipart form extractor (the `T` equivalent
of `Form<T>` for `multipart/form-data`): text parts bind to `T` fields by field
name via glaze reflection using the same rules (scalars, `std::optional`,
repeated sequences, nested bracket structs/maps), and file parts bind to
`UploadedFile` / `std::optional<UploadedFile>` / sequence-of-`UploadedFile`
fields by field name. `Valid<TypedMultipart<T>>` composes validation. It
buffers the body (same 16 MiB-per-part / 100-part parser caps plus body
limits); Content-Type failures are 415, malformed/missing/unparsable fields or
missing required files are 400 `invalid_multipart`, and body limits or parser
caps are 413 `invalid_multipart`.
The name avoids the existing `MultipartForm` in-memory encoder class; use
`UploadFileTo` / `StreamingMultipart` for large files.

Validation is declarative. Annotate fields with `glz::schema` constraints in a
nested `glaze_json_schema` struct (or a `glz::json_schema<T>` specialization);
`Valid<E>` runs `validate<T>()` over those annotations and any `Rules<T>`
sidecar field/schema rules, returning 422 `validation_failed` with a JSON
`details` array of `{"path","code","message","params"}` objects. Request
bodies (`Json<T>`) enable glaze's `error_on_missing_keys`: a missing
non-nullable field (unless `glz::meta<T>::requires_key` says otherwise) is
rejected as 422 with a `required` error, while malformed JSON remains 400.
Field paths are dotted/indexed (`items[0].sku`, `meta[key]`); lengths count
Unicode code points, and strings must be valid UTF-8 (`invalid_utf8`). Regex
`pattern` uses RE2 (linear time); malformed patterns fail closed. `Rules<T>`
supplies `contains`, `does_not_contain`, `must_match`, `credit_card`,
`non_control_character`, `custom`, and `url` (absolute URL, RFC 3986); `format = uri`
stays RFC 3986. The glaze-free `validate_rules<T>()` in `validation.h` applies
sidecar rules only. Validation limits (max errors 100, depth 24, 10000
collection items) are configurable through `ValidationContext`.

### Typed handler results

Handlers can return errors instead of writing every error response by hand.
`HttpError` is shared with the extractors (`ExtractError` is an alias), so both
render the same `JsonError` envelope:

```cpp
router.get("/users/{id}",
    [&repo](Request &req, Response &) -> capy::task<JsonResult<User>> {
        auto user = co_await repo.find(req.path_param("id"));
        if (!user) co_return HttpError{404, "user_not_found", "no such user"};
        co_return *user; // glaze -> 200 application/json
    });
```

Route handlers are coroutine-only: `route`/`get`/`post`/... accept
`capy::task<void>` (write the response yourself), `capy::task<HttpError>` (the
standard `JsonError` envelope is rendered), and `capy::task<JsonResult<T>>`
(serialized with glaze, gated on `SIMPLE_HTTP_HAS_GLAZE`). `extract<...>(fn)`
accepts the same coroutine return shapes; synchronous handlers are rejected
there too. Once `res.started()` is true, a returned error can only close the
connection. Handlers receive `Response&`, so
they can set response headers with `res.header(...)` on both success and error;
error headers such as `WWW-Authenticate` or `Retry-After` are preserved and the
default renderer replaces `Content-Type` with `application/json`. `JsonResult`
serializes with `Content-Type: application/json` on success only when the
handler did not set one. `JsonResult<T>` lives in `json.h`.

### Request, response and body

```cpp
req.method(); req.method_token(); req.version(); req.target();
req.path(); req.query(); req.header("host"); req.headers(); req.trailers();
req.cookie("sid"); req.path_param("id"); req.peer_address();
req.used_zero_rtt(); req.cancel(); req.cancelled(); req.cancel_token(); req.deadline();

auto [ec, body]  = co_await req.body().read_all();   // Result<std::string>
auto [ec2, chunk] = co_await req.body().read();      // Result<ReadResult>
```

`req.cancel()` is idempotent and must be called on the request's executor; it
cancels the handler `CancelToken`, aborts the transport token and runs any
installed transport cancel handler inline.
To cancel from another thread, post the call to that executor first.

```cpp
res.status(200).content_type("text/plain");
co_await res.send("hello");    // one-shot
co_await res.begin();          // streaming
co_await res.write("chunk");
co_await res.finish("last");
res.header("x-trace", "1").trailer("grpc-status", "0");
res.status(302).header("location", "/new");
res.set_cookie(ResponseCookie{.name = "sid", .value = token, .path = "/",
                              .max_age = std::chrono::hours{24}, .secure = true,
                              .http_only = true, .same_site = SameSite::Lax});
res.clear_cookie("sid", "/");
```

`ResponseCookie` (`http/cookie.h`) serializes `Set-Cookie` with `Path`,
`Domain`, `Expires`, `Max-Age`, `HttpOnly`, `Secure`, `SameSite` and
`Partitioned`; `format_set_cookie` and `Response::set_cookie`/`clear_cookie`
validate names and attribute values and fail closed (`invalid_argument`, no
header added) instead of emitting an injectable field. `Request::cookie(name)`
still reads request cookies.

A response sends exactly one head; `status()` accepts 100..599. `send()` adds
`Date`, `Server` and `Content-Type` and strips hop-by-hop fields. Trailers need
streaming framing and are dropped for HTTP/1.0, which keeps Content-Length.

### SSE

Server:

```cpp
router.get("/events", [](Request &, Response &res) -> Task {
    if (auto ec = co_await async_sse_begin(res)) co_return;
    for (int i = 0; i < 10; ++i) {
        if (co_await async_sse_event(res, "tick")) break;
    }
    co_await async_sse_finish(res);
});
```

Client:

```cpp
auto [ec, sse] = co_await client.open_sse("https://example.com/events");
auto [read_ec, event] = co_await sse->read();
```

`open_stream` / `open_sse` default to HTTP/1.1. Set `StreamOptions::version` or
`SseOptions::version` to `HttpVersionPolicy::Http2` to stream over HTTP/2 (ALPN
h2 over TLS, prior knowledge on plaintext). h2 streams multiplex on the
persistent session shared with `send()` (per origin/proxy); with
`keep_alive=false` each stream uses a dedicated connection. A stream timeout or
reset only closes that stream; `read()` and `write()` may run concurrently on
the same stream (both on the client's context thread).
With `keep_alive=true`, h1 streaming also reuses idle stream connections after a
completed request and a fully consumed, self-delimited keep-alive response;
`keep_alive=false`, early destruction, a failed decode, an unterminated chunked
request (for example a final response to `Expect: 100-continue`),
`Connection: close` or close-delimited responses close the connection. The
stream and `send()` pools share `max_connections_per_host` and
`max_idle_connections`, idle stream connections expire after
`idle_connection_timeout`, and a retry keeps the original `request_timeout`
budget.

### HTTP/3

Build with `SIMPLE_HTTP_ENABLE_HTTP3` and ngtcp2/nghttp3 available:

```cpp
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
config.quic.enable = true;
config.quic.port = 7789;
config.quic.tls.certificate_chain_file = "cert.pem";
config.quic.tls.private_key_file = "key.pem";
#endif
```

Clients opt in explicitly with `HttpVersionPolicy::Http3`; 0-RTT is limited to
GET/HEAD via `client.get_zero_rtt(url)` / `head_zero_rtt(url)` or
`RequestBuilder::allow_zero_rtt()`:

```cpp
auto [ec, response] = co_await client.get_zero_rtt("https://example.com/").send();
if (is_client_error(ec, ClientErrc::zero_rtt_rejected)) {
    // The server refused the early data; the request is not retried.
}
```

`Request::used_zero_rtt()` is true only when the header section was delivered
before the handshake completed; data retransmitted at 1-RTT reports false.

### Observability hooks

The core library has a tiny, optional observer seam with no OpenTelemetry dependency or compile-time switch:

```cpp
struct MyObserver : simple_http::ServerObserver {
    bool on_server_start(simple_http::ServerExchangeInfo &) override { return true; }
    void on_server_finish(const simple_http::ServerExchangeInfo &,
                          const simple_http::ServerExchangeResult &) override {}
};

ServerConfig cfg;
cfg.observer = std::make_shared<MyObserver>();
// Per-listener override: listener.observer = ...
```

- `ServerConfig::observer` / `TcpListenerConfig::observer` / `Server::observer(...)`.
  Callbacks run on the connection executor; owner-thread rules apply.
- `ClientConfig::observer` reports buffered requests per redirect hop, internal retries,
  streaming `open_stream` / `open_sse`, and the WebSocket handshake. `RequestOptions`,
  `StreamOptions`, `SseOptions`, `WebSocketOptions` and `RequestBuilder::user_context(...)`
  carry an explicit `std::shared_ptr<void>` context; `Request::user_context()` is the server
  equivalent. `Request::matched_route()` exposes the normalized route template.
- `wants_body_events() == false` keeps body hooks dormant; byte counters are still recorded.
  Returning `false` from `on_server_start` / `on_exchange_start` skips instrumentation for
  that exchange. Observer callbacks are isolated from exceptions.
- Optional `OpenTelemetry` adapter (header-only, single-TU implementation):
  - `include/simple_http/otel/otel.h` is a thin options/factory header with no OTel includes;
    business code can include it freely.
  - Include `include/simple_http/otel/otel_impl.h` in exactly one application `.cpp`, and link
    the OpenTelemetry C++ SDK yourself. `otel_sdk.h` accepts an existing `TracerProvider`
    via `SdkHandles` (recommended when the application already owns an exporter/resource).
  - Built-in traces cover W3C TraceContext/Baggage propagation, route naming, filters,
    public-endpoint root+link, status/error mapping, body byte attributes and message events.
  - Metrics follow Go `otelhttp`: `http.server.request.duration` and
    `http.client.request.duration` by default, plus independently opt-in server request/response
    body sizes, client request body size, client active requests and `url.scheme` metric
    attributes. `apply_environment_opt_ins()` mirrors `OTEL_GO_X_HTTP_METRICS_OPTIN` /
    `OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN`. Supply a `MeterProvider` through `SdkHandles` to
    export metrics (the adapter configures the Go duration buckets for its own default SDK
    meter provider; external providers control their own views).
  - Client trace: `OTelOptions::client_trace(info, ClientTraceEvent)` reports connection
    phases (`get_conn`, `got_conn`, `put_idle_conn`, `dns_start/done`, `connect_start/done`,
    `tls_handshake_start/done`, `wrote_headers`, `wrote_request`, `got_first_response_byte`)
    on the client executor, mirroring Go `WithClientTrace`.
  - Logs bridge: `runtime->log_sink()` / `make_log_sink()` returns a `LogSink` backed by an
    OTel `LoggerProvider` (inject one through `SdkHandles::logger_provider`; the default provider
    uses a bounded `BatchLogRecordProcessor` that discards records). `attach_trace_log_fields(req)`
    adds `trace_id`/`span_id`/`trace_flags` to the request `LogFields` for `access_log` and
    `OtelLogSink` mapping; `trace_fields(req)` exposes the same values directly.
  - OTLP/HTTP export is opt-in via `SIMPLE_HTTP_OTEL_OTLP_HTTP=1` plus the OTel OTLP HTTP
    exporter libraries; otherwise pass providers through `otel_sdk.h`.
  - The core umbrella headers never include OTel and default builds do not depend on it.
    See the headers under `include/simple_http/otel/` for the adapter API.

## Protocol support

| Feature | Server | Client |
|---|---|---|
| HTTP/1.0 | yes | — (sends 1.1) |
| HTTP/1.1 | yes | yes |
| HTTP/2 over TLS (ALPN) | yes | yes |
| h2c prior knowledge | yes | yes |
| h2c Upgrade | yes | yes (`Http2Upgrade`) |
| HTTP/3 over QUIC | optional | optional (explicit policy) |
| HTTP/3 0-RTT | yes | yes (GET/HEAD) |
| WebSocket over HTTP/1.1 | yes | yes |
| WebSocket over HTTP/2 (RFC 8441) | yes | no |
| WebSocket over HTTP/3 | no | no |
| SSE | helper | `SseStream` |
| UNIX domain sockets | opt-in (`unix_listener.h`) | via `ClientConfig::dial_context` |
| HTTP/1.x Hijack (`hijack.h`) | yes (handler-scoped; h2/h3 unsupported) | — |
| HTTP/2 or HTTP/3 push | no | — |

## Building

### xmake (primary)

```sh
xmake f -m release
xmake build -j 12

xmake build test_unit
xmake run test_unit
```

Dependencies are resolved from the in-tree `xmake-repo` and pinned by
`xmake-requires.lock`. The `simple_http` target is a header-only static target:
it exposes `include/` and the dependency graph, with no sources.

Test targets are `set_default(false)`; a bare `xmake build` builds only the
library. Build `test_unit` (or run `test/run.sh`) to compile tests.

### CMake

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

`simple_http` is an `INTERFACE` target requiring C++23. Enable HTTP/3 with
`-DSIMPLE_HTTP_ENABLE_HTTP3=ON`; ngtcp2 and nghttp3 must then be discoverable.
Unix-domain socket listener support is a header include
(`<simple_http/server/unix_listener.h>`), with no extra dependency or build option.
Client-side Unix dialing uses `dial_context`.

## Testing

`test/run.sh` is the only entry point:

```sh
test/run.sh fast        # Catch2 unit suite (940 cases, 61,480 assertions)
test/run.sh standard    # unit + end-to-end + OpenAPI
test/run.sh full        # + differential, 0-RTT, concurrency, otel, conformance, stress
test/run.sh list
test/run.sh doctor
test/run.sh unit '[h2]'
```

| Suite | Covers |
|---|---|
| `unit` | Catch2 logic suite (940 cases, 61,480 assertions) |
| `e2e` | HTTP/1, h2, WebSocket, TLS, client, h3, proxy, static, helpers |
| `openapi` | OAS 3.1 document/route contract and Swagger UI |
| `client-diff` / `server-diff` | Differential tests against Go `net/http` and a Go reference server |
| `0rtt` | C++ ↔ quic-go 0-RTT cross-checks |
| `concurrency` | Multi-client/thread teardown harness |
| `otel` | Optional OpenTelemetry adapter tests (enabled with `--otel=y`) |
| `conformance` | h2spec / h1spec / h3spec / Autobahn |
| `stress` | h2load / k6 |

- **Differential:** the C++ client is compared with Go `net/http`, and the C++
  server with a Go reference server; 0-RTT is cross-tested against quic-go.
- **External:** h2spec, h1spec, h3spec, Autobahn, h2load and k6.
- **Sanitizers/coverage/fuzz:** `test/run.sh sanitize asan|tsan|ubsan`,
  `test/coverage.sh`, `test/fuzz/run.sh`.

See [test/README.md](test/README.md) for the suite matrix, ports and external
tools.

## Design notes

- **Concurrency model.** `ServerConfig::worker_threads` single-threaded
  `io_context`s share the listening port via `SO_REUSEPORT`. Each worker has
  its own blocking-I/O thread pool (`ServerConfig::thread_pool_size`, default
  1) for file reads and DNS resolution on POSIX. A connection, its engines,
  `Request`, `Response`, `Body` and `WebSocket` stay on one executor for their
  whole life. `Request::cancel()` may only be called on the request's executor.
- **Errors.** Asynchronous operations return `Result<T>` whose first element is
  `std::error_code`. Handler exceptions become 500 (or close the connection if
  the response has started); client failures are values.
- **Backpressure.** HTTP/1.1 request bodies are pull-based; HTTP/2 pauses only
  the affected stream; HTTP/3 uses unacknowledged bytes; every parser has
  explicit header/body/message limits.

## Status and limitations

Version `0.7.1`, pre-1.0: the API may still change. Known limitations include:

- HTTP/3 server lacks WebSocket, request trailers, `Expect: 100-continue` and
  push; the HTTP/3 client lacks proxies, request trailers and 1xx.
- 0-RTT has no replay protection; rejected early requests are not retried.
- No HTTP/2 or HTTP/3 server push. Unix-domain socket listeners are opt-in via `<simple_http/server/unix_listener.h>`; the client dials arbitrary streams via `dial_context` (TLS and proxies above it; HTTP/3 has its own QUIC dialer), and Windows AF_UNIX is not covered by CI.
- Hijack (`hijack.h`) is HTTP/1.x only and handler-scoped; the raw stream cannot outlive the handler (unlike Go's detached `net.Conn`). Deadlines apply to subsequent I/O rather than aborting an already-blocked operation; TLS shutdown is all-or-nothing.
- CookieJar does not ship a public-suffix list (an optional hook is provided).
- File helpers, uploads, multipart file parts and static-file serving use
  corosio's asynchronous file backend; startup-time CA/certificate reads stay
  synchronous.
- CMake configure is smoke-tested in CI; CMake build/install artifacts are not.

## Documentation

- [AGENTS.md](AGENTS.md) — contributor manual: concurrency model A, hard
  constraints, build/test entry points.
- [docs/agents/](docs/agents/) — architecture, API quick reference, protocol
  notes, and build/test details, loaded on demand.
- [test/README.md](test/README.md) — test suites, differential harness and
  external tools.

## License

MIT. See [LICENSE](LICENSE).
