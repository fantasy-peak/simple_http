# AGENTS.md — simple_http

面向参与本工程的 AI / 协作者的工程说明。内容以当前源码、构建脚本和测试为准。
头文件注释与代码冲突时以代码为准，并顺手修正注释。

---

## 1. 工程真实形态

| 项 | 当前值 |
|---|---|
| 版本 | `0.9.1`（`include/simple_http/core/version.h`） |
| 形态 | 纯头文件；`include/` 下没有 `.cpp` |
| 入口头 | `#include <simple_http.h>` |
| 最低标准 | C++23 |
| 异步模型 | 原生协程：`capy::task<T>`，没有 completion token |
| I/O | Boost.Corosio reactor（`corosio::io_context` / `tcp_socket` / `openssl_stream`） |
| 错误模型 | `std::error_code`（`simple_http::Error`）；`Result<T...> = capy::results<T...>` |
| 依赖 | Boost.Corosio + Boost.Capy、OpenSSL、zlib、brotli；glaze（JSON/OpenAPI/JWT）；HTTP/3 需 ngtcp2 + nghttp3 |
| 许可 | MIT |

历史背景：本工程曾是 Asio + completion token 的 C++17 实现。迁移已完成，
旧头文件、旧单测和旧驱动都不在构建中；`test/unit.retired/` 仅供对照。
**不要**再引入 Asio、`asio::awaitable`、`SIMPLE_HTTP_USE_STANDALONE_ASIO` 或
token API。

### 1.1 异步 API 约定

- 每个异步操作返回 `capy::task<T>`，调用方用 `co_await`；没有回调/token 重载。
- 失败用 `std::error_code` 表达。多返回值使用 `Result<T>` / `Result<T, U>`，
  结构化绑定得到 `(ec, value...)`。
- 组合操作直接写协程；不要自定义线程池或手写 `io_context::run` 桥接。
- 库内部不以异常做控制流。handler 抛出 `std::exception` 时由分发层转成 500 /
  关闭连接；客户端失败不抛异常。
- 同步可失败 API 返回 `Error`；启动期配置错误（TLS 材料等）可能抛
  `std::runtime_error`。

### 1.2 协议矩阵

| 能力 | 服务端 | 客户端 |
|---|---|---|
| HTTP/1.0 | 支持 | —（客户端只发 1.1） |
| HTTP/1.1 | 支持 | 支持 |
| HTTP/2 over TLS | 支持（ALPN） | 支持（ALPN） |
| h2c Upgrade | 支持 | 支持（`HttpVersionPolicy::Http2Upgrade`，仅明文） |
| h2c prior knowledge | 支持 | 支持（明文 `HttpVersionPolicy::Http2`） |
| HTTP/3 over QUIC | 可选（`SIMPLE_HTTP_ENABLE_HTTP3`） | 可选，仅显式 `HttpVersionPolicy::Http3` |
| HTTP/3 0-RTT | 支持 | 支持（`get_0rtt` / `head_0rtt` / `allow_0rtt`，仅 GET/HEAD） |
| WebSocket over HTTP/1.1 | 支持 | 支持 |
| WebSocket over HTTP/2（RFC 8441） | 支持 | 未实现 |
| WebSocket over HTTP/3 | 未实现 | 未实现 |
| SSE | `sse_writer.h` helper | `SseStream` |
| UNIX domain socket | 未实现 | — |

### 1.3 当前不存在的能力

- 没有 `HttpClient` 类、`Client::async_*` 或任何 token API；客户端入口是
  `client.get(url).send()` / `client.post(...)` / `client.open_websocket(...)`。
- 没有 HTTP/2 / HTTP/3 server push。
- HTTP/3 没有 WebSocket、请求 trailers、`Expect: 100-continue`；
  客户端 h3 没有代理、请求 trailers、1xx。
- 客户端复用连接（`keep_alive`，默认开）：HTTP/1.1 每条连接由常驻
  reader/writer/timer 协程驱动（对标 Go `persistConn`），reader 始终停在
  socket 读上，空闲期对端关闭立即可见；请求以 job 交给 writer，完成事件会合。
  连接按 scheme/authority/proxy 分桶（默认每桶 2 条空闲、90s 超时、全局
  100 条 LRU），`Connection: close`、EOF 或非自描述 framing 时不再复用。
  传输错误仍保留一次安全重试（幂等，或 0 字节写出）。HTTP/2 每个 key 一个
  持久会话，一条连接并发多流（HPACK 解码表与流控都是连接级的），GOAWAY/EOF
  后新请求重建会话。h3 只缓存会话票据（按 origin、单次使用）。
- 服务端没有 UNIX-domain listener。

---

## 2. 目录结构

```
include/
  simple_http.h                     伞形头
  simple_http/
    server.h                        服务端门面 + ServerConfig/监听
    client.h                        Client / RequestBuilder / ClientResponse
    basic.h                         无 glaze 聚合头（server + client + 路由/中间件）
    proto.h                         core + proto 聚合头
    body.h  request.h  response.h  websocket.h
    router.h  middleware.h  extract.h  validation.h
    client_errors.h  client_stream.h
    session.h  csrf.h  jwt.h  jwks.h  jwks_fetch.h
    rate_limit.h  file_response.h  upload.h
    multipart.h  multipart_stream.h  params.h  json.h  error_body.h
    openapi.h  openapi_doc.h  http_proxy.h  sse.h  sse_writer.h
    app_state.h  config.h
    client/                         multipart_stream（客户端流式上传）
    core/                           协议无关基础设施（limits/url_*/logging/压缩）
    detail/                         内部实现（会话、h3 客户端、sink、字节队列）
    proto/                          Headers、WebSocket 帧、deflate 等值类型
    engine/h1/  engine/h2/  engine/h3/   解析器与协议引擎
    quic/                           ngtcp2/nghttp3、TLS、UDP 数据面（udp.h，宏门控）
test/
  unit/                             Catch2 单测（449 个 TEST_CASE）
  unit.retired/                     旧 Asio 单测（不编译，见 unit/RETIRED.md）
  e2e/                              运行级 e2e（h1/h2/ws/tls/client/h3/…）
  fixtures/conformance_server.cpp   外部合规/压力夹具
  diff/client/  diff/server/  diff/openapi/   差分与 OAS 契约
  external/conformance/  external/stress/      h2spec/h1spec/h3spec/Autobahn/h2load/k6
  sanitizer/  fuzz/  tls_certificates/
  run.py / run.sh / sanitize.py / coverage.sh
```

`include.asio-bak/`（若存在）、`build-*`、`.cache/`、`v2ray-cpp/`、`bin/` 不是
公共接口，不要据此写文档或改代码。

### 2.1 编译开销

- 伞形头会拉入 glaze（JSON/OpenAPI/JWT）；不需要 typed JSON 时用 `basic.h`，
  只用一个方向时用 `server.h` / `client.h`。
- `config.h` 只提供 capy 别名与 `ByteStream`，不再转出 corosio 伞形头；用到
  `corosio::*` 的头必须显式包含具体的 `boost/corosio/...`。
- `detail/` 是内部实现，公共头可以包含，用户代码不应直接包含。

---

## 3. 架构与硬约束

### 3.1 分层

```
server.h / client.h / router / middleware / extract
        ↓ Request / Response / Body
proto（版本无关模型）
        ↓ ResponseSink
engine（h1 / h2 / h3）
        ↓ corosio 字节流（tcp_socket / openssl_stream / QUIC）
```

- 上层不得出现协议版本分支；版本差异放在 `engine/` 或具体的 `ResponseSink`。
- 服务端只通过 `ByteStream` 概念读写字节；客户端同理。
- handler、中间件、提取器对 HTTP 版本透明。
- 协议内部实现用 `simple_http::h1` / `h2` / `h3`，QUIC 传输用
  `simple_http::quic`；`detail/` 下的头仅供公共头包含，用户代码不应直接包含。

### 3.2 并发模型 A（必须遵守）

- `ServerConfig::worker_threads` 个单线程 `corosio::io_context`，每个 worker
  一个 acceptor，用 `SO_REUSEPORT` 共享端口；连接不会跨 worker 迁移。
- 连接上的引擎、sink、handler、`Body`、`Response`、`WebSocket` 全部只在
  该连接的 executor 上执行。
- handler 中的对象都是 **owner-thread only**：`Request`、`Body`、`Response`、
  `WebSocket`、中间件/提取/会话对象都不能跨线程调用（`Request::cancel()` 与
  `cancelled()` 例外，内部是原子/线程安全的）。
- 需要换线程时显式把工作投递到目标 executor（例如
  `capy::run_async(target.get_executor())(task())`），完成后再回到连接 executor；
  不要依赖库内 hop。
- `Client(io_context&, ClientConfig)` 绑定该 context：所有请求与后续
  `ClientStream` / WebSocket 操作都必须在这一线程上调用。
- 刻意的跨连接共享只有 handler 层：`RateLimiter` 的分桶锁、日志 sink 的原子
  替换、`Server` 的计数/lifecycle、`MemorySessionStore`/`CookieJar` 的内部锁。

### 3.3 反压与上限

- h1 请求体是 pull 模式：handler 不读，socket 就不读。
- h2 请求体按流停放：某条流队列满只暂停该流；`END_STREAM` 记
  `finish_pending`，排空后再结束 body。
- h2 响应输出有高/低水位与 compaction；h3 用未 ACK 的 `out_bytes` 反压。
- WebSocket 的入站数据在 h2 走按帧计数的有界 `ByteQueue`；h1 是 pull 读，
  handler 不读，socket 就不读。
- 所有入口都有上限：`H1Limits`/`H2Limits`/`EngineLimits` 的 header/body、
  SSE 行长、multipart part、WebSocket 消息大小。

### 3.4 生命周期与所有权

- 会话对象用 `shared_ptr` 持有；写循环/读循环与连接同生命周期。
- `Server` 拥有 worker context 与 acceptor；`stop()` 先等待
  `shutdown_grace` 内进入 handler 的请求，再关闭连接并停止 context。
- `Client` 不拥有 `io_context`，调用方保证它活过所有协程。
- 异步任务捕获 `shared_ptr` 或 `this` 时，必须保证对象活到任务结束；
  `Server`/`Client` 的拆解顺序由调用方保证。
- `capy::task` 的 lambda 协程捕获是 `this` 指针语义：临时 lambda 的闭包不能
  短于协程；需要捕获时用具名协程或持有闭包对象。

### 3.5 错误处理

- 同步可失败 API 返回 `Error`；异步失败通过 `Result<T>` 的 `ec`。
- 协议错误按版本返回 400 / RST_STREAM / GOAWAY / h3 reset；过大请求头 431、
  过大请求体 413。
- handler 抛异常：未开始响应 → 500；已开始 → 关闭连接。
- 客户端失败从不抛异常；连接/超时错误用 `std::errc` 或
  `ClientErrc`（`is_client_error(ec, ...)`）。

### 3.6 日志

- `LogSink`（`enabled` + `log`）、`LogRecord`（level/category/source/message/attrs）。
- `set_log_sink` 原子替换；`make_stdout_sink` / `make_stderr_sink`。
- 编译开关：`SIMPLE_HTTP_ENABLE_LOG`（默认 1）、`SIMPLE_HTTP_LOG_ACTIVE_LEVEL`。
- `middleware::access_log()` 输出结构化字段。

---

## 4. 公共 API 速查

### 4.1 Server

```cpp
ServerConfig cfg;
cfg.listen = corosio::endpoint(corosio::ipv4_address::any(), 7788);
cfg.worker_threads = 4;
cfg.h2c = true;                    // 嗅探 h2 preface
cfg.h2_only = false;               // true: 纯 h2 端口
cfg.max_connections = 0;           // 0 = 不限
cfg.shutdown_grace = std::chrono::milliseconds{5000};
cfg.tls = TlsConfig{...};          // 可选
cfg.listeners.push_back(TcpListenerConfig{...});  // 多监听

Server server{cfg};
server.router().get("/hello", handler);
server.router().use(middleware);
if (auto ec = server.start()) { /* ... */ }
server.stop();
```

- `Server::start()` 自己启动 worker 线程；没有 `run()`/`join()`。
- 观测：`port()`、`quic_port()`、`active_connections()`、`active_requests()`。
- 多监听用 `cfg.listeners` 或 `server.listen(TcpListenerConfig{...})`；每个
  listener 可带自己的 `H1Limits`/`H2Limits`/TLS/ALPN/`socket_setup`/
  `listener_setup`。
- `PlaintextProtocols::{Http1, Http2, Both, Http1WithH2cUpgrade}` 选择明文策略。
- HTTP/3：`cfg.quic.enable = true; cfg.quic.port = p; cfg.quic.tls = ...;`
  （仅 `SIMPLE_HTTP_ENABLE_HTTP3`）。

### 4.2 Handler / Middleware / Router

```cpp
using Handler    = std::function<capy::task<void>(Request &, Response &)>;
using WsHandler  = std::function<capy::task<void>(Request &, WebSocket &)>;
using Next       = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

router.get("/x", [](Request &req, Response &res) -> capy::task<> {
    res.status(200).content_type("text/plain");
    co_await res.send("ok");
});
router.use(middleware::access_log());
router.route(Method::Post, "/items", {middleware::jwt(cfg)}, handler);
router.ws("/chat", [](Request &, WebSocket &ws) -> capy::task<> { ... });
```

- `route(method, pattern, handler[, doc])`、`route(method, pattern, {mw...}, handler)`、
  `route({methods...}, pattern, handler)`。
- `use()` 按注册顺序嵌套；`Next` 调用剩余链。
- `{name}` 匹配非空段，末尾 `{*rest}` 捕获剩余路径；GET 隐含 HEAD；
  方法不符返回 405 + `Allow`，`OPTIONS` 自动 204。
- 内置中间件（`simple_http::middleware`）：`access_log`、`request_id`、
  `recovery`、`timeout`、`basic_auth`、`real_ip`、`clean_path`、
  `strip_prefix`、`redirect_slashes`、`secure_headers`、`cors`
  （`make_cors_middleware` 或 `server.cors(cfg)`）、`compress`、
  `decompress_request`、`conditionals`、`rate_limit`、`session`、`csrf`、
  `jwt`、`require_scope`、`require_role`、`ws_origin`。

### 4.3 提取与校验

```cpp
server.router().route(Method::Post, "/users/{id}",
    extract<Path<UserParams>, Valid<Json<CreateUser>>>(
        [](const UserParams &p, CreateUser in, Request &, Response &res)
            -> capy::task<> { ... }));
```

- 提取值按模板参数顺序排在 `Request &` / `Response &` 之前。
- 同一次提取最多一个 body extractor（`Json` / `Form`）。
- `Path` / `Query` / `Json` / `Form` 需要 glaze（C++23）。
- `Validator<T>` 提供 `static ValidationResult validate(const T&)`；
  `ValidationResult` 有 `.errors`、`has_value()`、`operator bool`。
- `req.set_state<T>(...)` / `get_state<T>()` / `app_state<T>()`；state 用
  `shared_ptr`，按类型键 last-set-wins。

### 4.4 Request / Body / Response

```cpp
req.method(); method_token(); version(); target(); path(); query();
req.header("host"); headers(); trailers(); cookie("sid"); peer();
req.param("id"); params(); body(); context(); stop_token();
req.cancel(); req.cancelled(); used_0rtt(); app_state<T>();
```

- `Body::read()` → `Result<ReadResult>`；`read_all()` → `Result<std::string>`。
  `ReadResult{data, eof}` 区分 EOF 与空 chunk。
- 取消：`Request::cancel()` 是幂等的；`stop_token()` 用于绑定内层操作。

```cpp
res.status(200).content_type("text/plain");
co_await res.send("hello");          // 一次性
co_await res.begin();                // 流式
co_await res.write("chunk");
co_await res.finish("last");
res.header("x", "y"); res.trailer("grpc-status", "0");
res.redirect(302, "/new");
```

- 一个响应只能发一次头；`status()` 只接受 100..599。
- `send()` 自动补 Date/Server/Content-Type，并剥离 hop-by-hop。
- trailer 需要流式 framing；HTTP/1.0 不支持时保持 Content-Length 并丢弃。
- SSE helper：`sse_writer.h` 的 `begin_sse` / `sse_event` 等。

### 4.5 WebSocket

```cpp
server.router().ws("/chat", [](Request &, WebSocket &ws) -> capy::task<> {
    for (;;) {
        auto [ec, msg] = co_await ws.read();
        if (ec || !msg) break;
        if (co_await ws.write_text(msg->data)) break;
    }
});
```

- `read()` → `Result<std::optional<WsMessage>>`；自动重组分片、Ping→Pong、
  文本增量 UTF-8 校验、Close 处理。
- `write_text` / `write_binary` 按值收 payload；`close(code, reason)`。
- 服务端支持 h1 Upgrade 与 h2 extended CONNECT；h3 不支持。
- 本地升级默认执行 gorilla 同源 Origin 校验（无 Origin 放行）；可用
  `router.ws(path, handler, middleware::ws_origin({...}))` 覆盖。WS 反向代理
  不应用该默认，仍使用 `HttpProxyTarget::guard`。
- permessage-deflate 由 `H1Limits::ws_compression` / `H2Limits::ws_compression`
  开启；客户端用 `open_websocket(url, WsOptions{.deflate.enabled = true})` 协商。
  与 gorilla 一致：offer 同时带 `server_no_context_takeover` 和
  `client_no_context_takeover`，响应缺任一参数则握手失败；服务端未回该扩展时
  按未压缩继续。

### 4.6 Client

```cpp
corosio::io_context ioc{1};
ClientConfig cfg;
cfg.default_version = HttpVersionPolicy::Http11;
Client client{ioc, cfg};

auto [ec, r] = co_await client.get(url).send();
auto [ec2, r2] = co_await client.post(url).content_type("application/json")
                                     .body(json).bearer_auth(token).send();
auto [ws_ec, ws] = co_await client.open_websocket("wss://host/chat");
WsOptions ws_options;
ws_options.deflate.enabled = true;
auto [z_ec, zws] = co_await client.open_websocket("wss://host/chat", ws_options);
auto [sse_ec, sse] = co_await client.open_sse(url);
```

- `ClientConfig`：`verify_peer`、`ca_file`、`cert_chain_file`、
  `private_key_file`、`max_redirects`、`http2`、`default_version`、
  `auto_decompress`、`accept_encodings`、`cookies`、`retry_statuses`、
  `max_retries`、`retry_non_idempotent`、`request_timeout`、`connect_timeout`、`tls_handshake_timeout`、
  `max_header_bytes`、`max_body_bytes`、
  `tcp_no_delay`、`tcp_keep_alive`、`keep_alive`、
  `max_idle_connections_per_host`、`max_idle_connections`、
  `max_connections_per_host`、`idle_connection_timeout`、`proxy`、`no_proxy`、
  `resolve`、`h3_enable_0rtt`。
- 连接复用（对标 Go `net/http` / hyper）：HTTP/1.1 连接由 reader/writer/timer
  三个常驻协程驱动。reader 始终停在 socket 读上，空闲期 FIN 立即可见；
  writer 构帧并在 job 完成事件上等待；读只在关闭或空闲超时时取消，之后连接
  不再复用，因此不存在"取消读后继续使用 TLS 流"的路径。空闲连接按
  `(scheme, authority, proxy)` 分桶，LIFO 取用、独占；超过
  `max_connections_per_host` 时 FIFO 等待。空闲总量受 `max_idle_connections`
  约束（默认 100，全局 LRU 淘汰），idle timer 主动回收过期连接。HTTP/2 每个
  key 一个持久会话，请求在会话上并发开流；读循环统一分发帧、共享 HPACK
  解码表并按连接/流归还窗口，写帧由 `capy::async_mutex` 串行化。h2 响应按 Go
  语义校验 `Content-Length`（非法/重复视为不存在）；取消与提前响应分别由
  会话级任务写 `RST_STREAM(CANCEL)`/`RST_STREAM(NO_ERROR)`。`Client` 绑定
  单个 executor，池与会话不做线程同步；`Client::shutdown()` 关闭池化连接
  和持久会话，调用时 io_context 应仍在运行以便常驻协程退出。流式接口、SSE、
  WebSocket 仍用独立长连接。
- `RequestBuilder`：`header`、`content_type`、`basic_auth`、`bearer_auth`、
  `body`、`max_body_bytes`、`timeout`、`version`、`allow_0rtt`、`send`。
- `send()` 返回 `Result<ClientResponse>`；自动跟随重定向、Cookie、状态码重试、
  自动解压（默认只 gzip）。
- 没有 `.json(...)`；流式入口是 `Client::open_stream`/`ClientStream`，
  SSE 是 `open_sse`，WebSocket 是 `open_websocket`。`open_stream` 在自动注入
  `Accept-Encoding` 时会增量解压 gzip/br 并从响应头剥离
  `content-encoding`/`content-length`（与 Go Transport 一致）；调用方自己设置
  `Accept-Encoding` 时按原始字节返回。
- 取消：请求绑定调用方的 `std::stop_token`；被中止的连接不复用。

### 4.7 OpenAPI / 数据

```cpp
server.router().route(Method::Get, "/pets/{id}", handler,
    openapi::doc().path_params<PetParams>().response<Pet>(200)
        .summary("get a pet").operation_id("getPet"));
server.openapi().title("petshop").version("1.0.0");
server.serve_openapi("/openapi.json");
server.serve_swagger_ui("/swagger", "/openapi.json");
```

- 只有带 `openapi::doc()` 的路由进入文档；`{name}` 必须与 `path_params<T>`
  的字段名一致；regex 路由不能附带 descriptor。
- JSON 辅助：`json.h` 的 `read_json` / `write_json`；错误体：
  `error_body.h` 的 `JsonError` / `ProblemDetails`。
- multipart：`multipart.h`（整块）与 `multipart_stream.h`（增量）。

---

## 5. 协议实现要点

### 5.1 HTTP/1.x

- 手写解析器（`engine/h1/h1_parser.h`）；严格拒绝 CL+TE、重复/非法
  Content-Length、HTTP/1.0 + TE、重复 chunked；不支持的 coding → 501。
- 响应：一次性 Content-Length；HTTP/1.1 流式 chunked；HTTP/1.0 用
  close-delimited。HTTP/1.0 带 trailer 时保留 Content-Length 并丢弃 trailer。
- `Expect: 100-continue` 惰性发、最多一次。
- handler 返回后 drain 未读 body 以复用连接，上限 256 KiB（与 Go 一致）。
- h1 的响应字节与 WebSocket 101 共用一个写协程串行化。

### 5.2 HTTP/2

- 帧层与 HPACK 手写（`engine/h2/`），不依赖 nghttp2。
- 请求在 END_HEADERS 后 dispatch；每流一个协程。
- SETTINGS/PING/RST_STREAM/GOAWAY/WINDOW_UPDATE/CONTINUATION/padding；
  PRIORITY 只作建议；客户端 PUSH_PROMISE 是协议错误。
- 请求字段校验按 RFC 9113 §8.2/§8.3；`host` 与 `:authority` 冲突是流错误。
- 响应 trailers：trailing HEADERS + END_STREAM。
- Rapid Reset：并发 handler 上限 + 排队上限，溢出 GOAWAY(ENHANCE_YOUR_CALM)。
- RFC 8441 extended CONNECT 默认开启；不做 server push。
- PING 等同步控制帧直接在 read loop 内联处理，并每 256 帧 yield 一次，避免
  可读突发形成无界同步协程链（GCC 下曾导致栈耗尽）。

### 5.3 HTTP/3

- 整体在 `SIMPLE_HTTP_ENABLE_HTTP3` 下；帧层/QPACK/请求校验由 nghttp3，
  QUIC 由 ngtcp2；本库只做适配层。
- 服务端每 stream 一个 handler；请求体队列满时停放该流；读取后回补流控。
- 服务端不支持 WebSocket、请求 trailers、100-continue、push；响应 trailers 支持。
- 0-RTT：服务端默认接受；客户端显式 `get_0rtt`/`head_0rtt`/`allow_0rtt`，
  仅 GET/HEAD；被拒绝返回 `ClientErrc::zero_rtt_rejected`，不自动重试。
- 服务端在 header 段完成、派发 handler 前用 `!handshake_completed()` 标记
  `used_0rtt()`。
- QUIC 收发缓冲按 `max_udp_payload_size` 定尺寸；缺
  `quic_transport_parameters` 按 RFC 9001 §8.2 关闭。

### 5.4 WebSocket

- 帧编解码手写（`proto/ws_frame.h`），transport 无关。
- h2 入站 DATA 经按帧计数的有界 `ByteQueue`；Close 顺序、UTF-8 校验、
  mask key CSPRNG、64 位长度最高位为 0、部分帧 payload 只交付一次。
- 压缩帧在解压前不做 UTF-8 增量校验；空消息不压缩。

### 5.5 TLS / ALPN

- 服务端 TLS 默认最低 1.2（`TlsConfig::min_version`）；1.0/1.1 不允许。
- 服务端握手默认 10s 超时（`TlsConfig::handshake_timeout`，≤ 0 禁用）。
- TCP TLS ALPN 由 `TlsConfig::h2` 决定：开启时 `h2` + `http/1.1`，
  默认只有 `http/1.1`；QUIC 固定 `h3`。
- mTLS：`TlsConfig::mutual` + `ca_file`。
- 启用 QUIC 时，Server 把实际绑定端口渲染成 Alt-Svc，并写入所有 TCP
  listener 的 h1/h2 响应头；`H1Limits::alt_svc` / `H2Limits::alt_svc`
  非空即通告。
- OpenSSL 进程级初始化只做一次（`quic/tls.h` / 客户端 TLS 配置路径）。

### 5.6 上限默认值

| 项 | 默认 |
|---|---|
| `H1Limits::idle_timeout` | 120 s（≤ 0 禁用） |
| `H1Limits::read_header_timeout` | 10 s（单个请求头绝对截止，≤ 0 禁用） |
| `H1Limits::read_timeout` | 30 s（单个请求含 body 的绝对截止，≤ 0 禁用） |
| `H1Limits::write_timeout` | 30 s（单次响应写；≤ 0 禁用） |
| `H1Limits::max_header_bytes` | 64 KiB（431） |
| `H1Limits::max_body_bytes` | 64 MiB（413）；0 = 不限 |
| `H1Limits::drain_limit_bytes` | 256 KiB |
| `H1Limits::ws_max_message_bytes` | 16 MiB |
| `H2Limits::max_concurrent_streams` | 200 |
| `H2Limits::max_frame_size` | 16384 |
| `H2Limits::initial_window` | 65535 |
| `H2Limits::max_header_list_size` | 64 KiB |
| `H2Limits::max_body_bytes` | 64 MiB |
| `H2Limits::ws_compression` | false |
| `H2Limits::ws_max_message_bytes` | 16 MiB（0 使用默认值） |

---

## 6. 构建与运行

### 6.1 xmake（主构建）

```sh
xmake f -m release
xmake build -j 12

xmake build test_unit
xmake build fixture_conformance_server
xmake build diff_server_cpp
xmake build diff_openapi_server
xmake run test_unit
```

- `set_languages("c++23")`；依赖来自 `xmake-repo`（capy/corosio 固定 commit）。
- `SIMPLE_HTTP_ENABLE_HTTP3` 只加在需要它的目标（`test_unit`、e2e h3、
  `fixture_conformance_server`、`diff_server_cpp`、`diff_client_h3`、
  `diff_0rtt_*`）。
- 测试目标都是 `set_default(false)`；`set_rundir(".")`，TLS 路径相对仓库根。
- 裸 `xmake build` 只构建库，不构建测试。

### 6.2 CMake

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

- `simple_http` 是 `INTERFACE` 目标，`cxx_std_23`。
- 依赖：`boost_capy` / `boost_corosio`（导出 `Boost::capy` /
  `Boost::corosio_openssl`）、OpenSSL、Threads、ZLIB、Brotli、glaze。
- `SIMPLE_HTTP_ENABLE_HTTP3=ON` 时额外找 ngtcp2/nghttp3 并定义宏。
- CI 不构建 CMake；改动 CMake 时要本地验证或明确标注未验证。

### 6.3 编译宏

| 宏 | 默认 | 作用 |
|---|---|---|
| `SIMPLE_HTTP_ENABLE_HTTP3` | 未定义 | 编入 HTTP/3、QUIC 监听与 h3 客户端 |
| `SIMPLE_HTTP_ENABLE_LOG` | 1 | 日志总开关 |
| `SIMPLE_HTTP_LOG_ACTIVE_LEVEL` | 0 | 编译期最低日志级别 |
| `SIMPLE_HTTP_HAS_GLAZE` | 自动检测 | JSON/OpenAPI/JWT/typed params |

不再有 `SIMPLE_HTTP_USE_STANDALONE_ASIO`、`SIMPLE_HTTP_USE_BOOST_REGEX`、
`SIMPLE_HTTP_HAS_CO_AWAIT`。

---

## 7. 测试与验证

### 7.1 唯一入口

```sh
test/run.sh fast        # unit
test/run.sh standard    # unit + e2e + openapi
test/run.sh full        # 全部 suite（缺外部工具 → 退出码 3）
test/run.sh list
test/run.sh doctor
test/run.sh <suite>
test/run.sh unit '[h2]'
```

| suite | tier | 内容 |
|---|---|---|
| `unit` | fast | Catch2 单测（449 个 `TEST_CASE`，59,355 断言） |
| `e2e` | standard | `test/e2e/run.sh` 跑全部 `test_e2e_*` 与 `test_smoke` |
| `openapi` | standard | OAS 3.1 元模式 + 文档/路由契约 + Swagger UI |
| `client-diff` | full | C++ client ↔ Go `net/http` client |
| `server-diff` | full | Go 探针 → C++ server ↔ Go server；含 h2raw/h3raw |
| `0rtt` | full | C++/quic-go 双向 0-RTT 交叉验证 |
| `concurrency` | full | 多客户端/多线程/teardown harness |
| `conformance` | full | h2spec / h1spec / h3spec / Autobahn |
| `stress` | full | h2load / k6 |

`fast = unit`；`standard = fast + e2e + openapi`；`full = 全部`。

运行器行为：

- 默认位置参数是 `fast`；`--suites a,b` 直接指定；`--jobs` 默认 12；
  `--parallel` 默认 3。
- `conformance` 与 `stress` 共用 7788–7792，固定串行 lane。
- `full` 缺外部工具 → 退出码 3；`--allow-skip` 放宽。
- 报告在 `.cache/test-run/<timestamp>-<pid>/`；不产出聚合 JSON。

### 7.2 差分测试

- **client-diff**（`test/diff/client/`）：C++ 与 Go 客户端打同一个 Go 参考
  服务端，差异只能来自客户端。组：`basic`、`body`、`policy`、`ws`、`h3`。
- **server-diff**（`test/diff/server/`）：Go 探针分别打 C++ 与 Go 参考服务端。
  组：`routing`、`body`、`semantics`、`middleware`、`framework`、`static`、
  `ws`、`raw`、`h2raw`、`h3raw`。h3raw 用 aioquic 发畸形 h3 字段。
- **0rtt**（`test/diff/0rtt/`）：C++/quic-go 双向互打，覆盖双方开关 0-RTT、
  拒绝与丢包回退。
- 未登记的差异失败；合法差异登记在 `test/diff/known_diffs.json` 并写 RFC 依据。
- 客户端差异默认比较 `version` 与 `framing`；错误按稳定 slug。

### 7.3 外部一致性与压力

夹具 `test/fixtures/conformance_server.cpp` 监听：

- `7788`：嗅探 h1+h2c，WebSocket `/echo`、`/echo1k`，启用 permessage-deflate；
- `7790`：纯 h2c；`7791`：纯 h1；`7792`：TCP + UDP HTTP/3。

```sh
test/external/conformance/run.sh
test/external/conformance/run.sh h2spec
test/external/stress/run.sh cpp h3 --no-conformance
test/external/stress/run.sh both
```

门线：h2spec `failed == 0` 且 `passed >= 146`；h1spec 33/33；h3spec 49/49；
Autobahn `FAILED == 0 && NON-STRICT == 0`；压力档位 0 failed/0 errored。

### 7.4 Sanitizer / Coverage / Fuzz

```sh
test/run.sh sanitize asan [suite...]
test/run.sh sanitize tsan
test/run.sh sanitize ubsan unit
test/coverage.sh
test/fuzz/run.sh
test/fuzz/run.sh --libfuzzer --time 60
```

- sanitizer 默认 suites：asan `unit openapi client-diff server-diff 0rtt
  concurrency`；tsan `unit concurrency server-diff`；ubsan `unit client-diff
  server-diff 0rtt`。
- ASan/LSan 优先 clang（本机 `/usr/lib/llvm-24`）：GCC 16 对部分 `capy::task`
  协程帧仍可能报 LSan 假阳性；`test/sanitize.py` 默认沿用当前 toolchain。
  手工验证：
  `xmake f -c -o build-asan-clang -m debug --toolchain=llvm --sdk=/usr/lib/llvm-24 --cxxflags="-fsanitize=address,undefined -g -O1" --ldflags="-fsanitize=address,undefined" -y`。
- fuzz 目标：`fuzz_h1`、`fuzz_h2`、`fuzz_ws`、`fuzz_ws_deflate`、
  `fuzz_multipart`（`fuzz_h1_body` 随旧 `Http1Engine` 退役）。
- fuzz 目标必须确定性、无 I/O/网络。

### 7.5 CI

`.github/workflows/ci.yml`：`xmake f -y -m release`，然后
`standard`、`client-diff`、`server-diff`、`0rtt`、`concurrency`。
CI 不跑 conformance/stress、sanitizer、coverage、fuzz、format check、
clang-tidy、CMake 构建。

---

## 8. 修改指南

- 改协议层/传输层：跑 `conformance` 与 `stress`；涉及 h2/h3/WS 再补
  `unit`、`server-diff`。
- 改客户端：跑 `client-diff`；h3 组需要 `diff_client_h3` 构建成功。
- 改 handler/路由：跑 `unit`、`server-diff`、`e2e`。
- 加新 API/行为：同步更新 `README.md`、`README.zh-CN.md` 与本文件；在
  `test/unit/` 加纯逻辑覆盖，跨实现行为加到 `test/diff/`。
- 新异步操作必须是 `capy::task`；不要在库内部引入 Asio/token/线程池。
- 新差异必须登记 `test/diff/known_diffs.json` 并写 RFC 依据。
- 头文件注释与代码不一致时以代码为准并修正。

### 代码风格

- `.clang-format`：LLVM + `IndentWidth: 4`、`ColumnLimit: 120`。
- `./format.sh` 格式化 `include/` 与 `test/`；`./format.sh --check` 检查。
- 遵循 C++ Core Guidelines：RAII、Rule of Zero/Five、`const` 默认、
  `nullptr`、无裸 `new`/`delete`、可失败操作返回 `Error`/`Result`、
  不用异常做控制流、模板加 concepts。
- 新代码沿用现有命名与注释密度；协议行为写清「为什么」。

---

## 9. 需要保持的回归点

以下行为有专门测试；改动相关代码时必须保持。

1. `Body` 的结束/失败不可丢；队列满时不得丢 `finish`/错误。
2. h2 某条流暂停时只暂停该流，`END_STREAM` 记 `finish_pending`。
3. h2 关闭流按 RFC 9113 §5.1 处理；split header block 仍喂 HPACK。
4. h2 响应 trailers 在 body 排空后发送；早响应归还流控 credit。
5. h1 framing 严格（CL/TE/重复 CL/HTTP/1.0）；空 chunk 是 no-op；
   未完成的流式响应不复用连接。
6. h1 handler 不读 body 时 drain 上限 256 KiB；决定 close 时不得复用。
7. WebSocket：h2 入站 DATA 的有界队列、Close 顺序、64 位长度最高位、
   部分帧只交付一次、压缩帧解压前不做 UTF-8 校验、空消息不压缩、
   mask key 来自 CSPRNG。
8. 一个响应只发一个头；`status()` 只接受 100..599；bodyless 仅 HEAD/204/304。
9. HTTP/1.0 带 trailer 时保持 Content-Length 并丢弃 trailer
   （`ResponseSink::supports_trailers()`）。
10. QUIC endpoint 必须路由客户端的初始 DCID；缺
    `quic_transport_parameters` 用 0x016d，缺 `initial_source_connection_id`
    用 0x08。
11. h3 请求体通道满必须停放，不能 reset；单向流阻塞要通知 nghttp3。
12. `CookieJar` 拒绝单标签 Domain 与 IP 字面量；CORS 空 allowlist +
    credentials fail-closed；multipart 参数拒绝 CR/LF/NUL。
13. 客户端请求头在序列化处统一校验；h1 响应头同样严格。
14. `{param}` 不匹配空段；GET 隐含 HEAD；405/OPTIONS 的 `Allow` 规则。

---

## 10. 已知限制

- HTTP/3 服务端不支持 WebSocket、请求 trailers、100-continue、push；
  客户端 h3 不支持代理、请求 trailers、1xx。
- 0-RTT 无重放保护；被拒绝的早期请求不自动重试；服务端票据不跨进程重启。
- `Request::used_0rtt()` 基于 ngtcp2 的交付时标志：数据在握手完成后才交付
  （例如 0-RTT 首包丢失后以 1-RTT 重传）会报告 false；true 始终表示“早期交付”。
- HTTP/3 的畸形字段由 nghttp3 定夺，与 quic-go 的流级 reset 粒度不同；
  `known_diffs.json` 的 `h3raw.*` 登记了这些差异。
- 客户端 h2c Upgrade 需显式 `HttpVersionPolicy::Http2Upgrade`，仅明文，
  且请求体必须在发请求前就绪。
- 重定向默认跟随 10 次；客户端 h1 有闲置连接池、h2 有持久多流会话；h2 会话
  在 GOAWAY 后不自动重放已发出的请求；`RetryPolicy::condition` /
  `require_replayable` 未实现（只有状态码重试）。
- `NO_PROXY` 支持 CIDR、`*.domain`/`.domain` 后缀和 `host:port`（对齐 Go
  `httpproxy`）；`CookieJar` 不内置 PSL。明文 HTTP（含 SSE/stream）经 HTTP 代理走
  absolute-form；TLS、h2、WS 走 CONNECT。
- CORS 不覆盖 WebSocket 升级；Host 路由只作用于 HTTP dispatch。
- JWT 只验证 HS256/RS256/ES256，`aud` 单字符串，无自动 JWKS 刷新。
- 请求解压默认关闭；只支持单个 gzip/br coding。客户端自动解压默认只 gzip。
- `async_send_file` / `async_read_body_to_file` / streaming multipart 文件读取
  是同步 I/O。
- 反代是缓冲式（响应 cap 64 MiB）。
- 不支持 UNIX-domain 服务端监听。
- `Server::stop()` 会等待 `shutdown_grace` 内已进入 handler 的请求，然后用共享
  stop token 取消仍存活的 keep-alive 会话并等待其协程退出；超过 grace 的 handler
  仍可能被 `context.stop()` 强制停止。
- CMake 未纳入 CI；h3 需要显式 `SIMPLE_HTTP_ENABLE_HTTP3=ON`。

---

## 11. 常用命令速查

```sh
# 构建
xmake f -m release
xmake build -j 12
xmake build test_unit
xmake build fixture_conformance_server
xmake build diff_server_cpp
xmake build diff_openapi_server

# 自测
test/run.sh fast
test/run.sh standard
test/run.sh full
test/run.sh list
test/run.sh doctor
test/run.sh unit '[h2]'
test/run.sh e2e
test/run.sh openapi
test/run.sh client-diff
test/run.sh server-diff
test/run.sh 0rtt
test/run.sh concurrency
test/run.sh conformance
test/run.sh stress

# 直接跑差分
test/.venv/bin/python test/diff/client/run.py --groups basic,body,policy,ws,h3
test/.venv/bin/python test/diff/server/run.py --groups routing,body,semantics,middleware,framework,static,ws,raw,h2raw,h3raw
test/.venv/bin/python test/diff/openapi/run.py

# Sanitizer / coverage / fuzz / 外部
test/run.sh sanitize asan
test/run.sh sanitize tsan
test/coverage.sh
test/fuzz/run.sh
test/external/conformance/run.sh
test/external/stress/run.sh both

# 格式
./format.sh
./format.sh --check
```
