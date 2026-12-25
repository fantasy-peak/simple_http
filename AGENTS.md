# AGENTS.md — simple_http 工程说明

面向参与本工程的 AI / 协作者的工程说明。内容以当前源码、构建脚本和测试为准。
头文件注释、README 或本文与代码冲突时以代码为准，并顺手修正文档。

- 最后核对：2026-12-24
- 版本：`0.7.0`（`include/simple_http/core/version.h`）

---

## 1. 工程真实形态

| 项 | 当前值 |
|---|---|
| 版本 | `0.7.0` |
| 形态 | 纯头文件；`include/` 下没有 `.cpp` |
| 入口头 | `#include <simple_http.h>` |
| 最低标准 | C++23 |
| 异步模型 | 原生协程：`capy::task<T>`，没有 completion token |
| I/O | Boost.Corosio reactor（`corosio::io_context` / `tcp_socket` / `openssl_stream`） |
| 错误模型 | `std::error_code`（`simple_http::Error`）；`Result<T...> = capy::results<T...>` |
| 依赖 | Boost.Corosio + Boost.Capy、OpenSSL、zlib、brotli；glaze（JSON/OpenAPI/JWT）；HTTP/3 需 ngtcp2 + nghttp3 |
| 构建 | xmake（主构建，`simple_http` 为 static 目标）或 CMake（INTERFACE 目标） |
| 许可 | MIT |

历史背景：本工程曾是基于 Asio + completion token 的 C++17 实现。迁移已完成，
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
| h2c Upgrade | 支持 | 支持（`HttpVersionPolicy::Http2Upgrade`，仅明文，请求体需预先就绪） |
| h2c prior knowledge | 支持 | 支持（`HttpVersionPolicy::Http2`，明文） |
| HTTP/3 over QUIC | 可选（`SIMPLE_HTTP_ENABLE_HTTP3`，Linux） | 可选，显式 `HttpVersionPolicy::Http3` |
| HTTP/3 0-RTT | 支持 | 支持（`get_zero_rtt` / `head_zero_rtt` / `allow_zero_rtt`，仅 GET/HEAD） |
| WebSocket over HTTP/1.1 | 支持 | 支持 |
| WebSocket over HTTP/2（RFC 8441） | 支持 | 未实现 |
| WebSocket over HTTP/3 | 未实现 | 未实现 |
| SSE | `sse/writer.h` 服务端 helper | `SseStream`（h1/h2） |
| HTTP/1.1 连接复用 | 支持（keep-alive；HTTP/1.1 默认） | 支持（默认开，空闲连接池） |
| HTTP/2 持久多流会话 | 支持（单连接并发多流） | 支持（每 key 一个持久会话） |
| UNIX domain socket | 可选（显式包含 `unix_listener.h`；h1/h2c/WS/TLS） | 通过 `ClientConfig::dial_context` 自定义拨号（Go DialContext 风格） |
| HTTP/1.x Hijack | 支持（`http/hijack.h`，handler 作用域；h2/h3 不支持） | — |
| HTTP/2 / HTTP/3 server push | 未实现 | 不支持（客户端禁用 push） |
| HTTP/WebSocket 反向代理 | 支持（流式；HTTP 支持 h1/h2 前后端；WebSocket 前端 h1/h2 → 上游，统一 Upgrade） | — |

> `—` 表示该方向不适用；连接复用和多流是双向能力。

### 1.3 当前不存在的能力与易误判点

- 没有 `HttpClient` 类、`Client::async_*` 或 token API；客户端入口是
  `client.get(url).send()` / `client.post(...)` / `client.open_websocket(...)`。
- 没有 `router.ws` / `Server::ws_route` / `WsHandler`；WebSocket 升级是普通
  路由 + `WebSocketUpgrade`（`websocket/upgrade.h`）。HTTP/WebSocket 统一反代在
  `proxy/http.h`（`proxy::HttpReverseProxy` /
  `make_http_reverse_proxy(proxy::ProxyConfig)`，流式转发；HTTP 支持 h1/h2 前端与上游，
  WebSocket 统一反代前端支持 h1/h2、上游按 `UpgradeTransport` 配置）；
  WebSocket-only 入口 `make_websocket_reverse_proxy` 上游仅 HTTP/1.1，仍在，配置用
  `WebSocketReverseProxyTarget`，与 `ClientConfig::proxy`（客户端出站代理）无关。
- `Response` **没有** `redirect()`；重定向写成
  `res.status(302).header("location", "/new")`。
- `middleware::conditionals` **不是**中间件；条件请求由 handler 调用
  `maybe_not_modified(req, res, etag, last_modified)` 处理。
- `WebSocket` 没有 `enable_write_compression` / `set_compression_level`；
  压缩由 `WebSocketOptions::deflate` 与握手协商决定。
- 没有 HTTP/2 / HTTP/3 server push。
- HTTP/3 服务端没有 WebSocket、请求 trailers、`Expect: 100-continue`；
  客户端 h3 没有代理、请求 trailers、1xx。
- 客户端复用连接：HTTP/1.1 每条连接由常驻 reader/writer/timer 协程驱动
  （对标 Go `persistConn`），reader 始终停在 socket 读上。空闲连接按
  `(scheme, authority, proxy)` 分桶（默认每桶 2 条空闲、90s 超时、全局
  100 条 LRU），`Connection: close`、EOF 或非自描述 framing 时不再复用。
  传输错误保留一次安全重试（幂等，或 0 字节写出）。HTTP/2 每个 key 一个持久
  会话，一条连接并发多流；GOAWAY/EOF 后新请求重建会话。h3 只缓存会话票据
  （按 origin、单次使用）。
- UNIX domain socket 服务端监听默认不编入：显式包含 `simple_http/server/unix_listener.h` 才解析 corosio local-stream 头与实现（无宏）。客户端通过 `ClientConfig::dial_context` 返回任意 `ByteStream`（例如 `local_stream_socket`），不依赖该头。

---

## 2. 目录结构

```
include/
  simple_http.h                     伞形头
  simple_http/
    no_glaze.h                      无 glaze 聚合头（server + client + 路由/中间件）
    proto.h                         轻量 HTTP 模型/core 辅助聚合头（不含编码、WebSocket、glaze）
    http/                           版本无关 HTTP 模型与 Web 框架
                                      request.h response.h body.h router.h extract.h validation.h params.h
                                      app_state.h conditional.h error_body.h json.h
                                      multipart.h multipart_stream.h upload.h file_response.h hijack.h
    server/                         服务端门面与监听
                                      server.h unix_listener.h detail/observer_runtime.h
    client/                         Client API 与客户端传输
                                      client.h config.h stream.h errors.h byte_stream.h cookie_jar.h
                                      multipart_stream.h
                                      detail/{h1,h2_protocol,helpers,h2_session,h1_body_reader,h1_head_read,client_observation}.h
    proxy/                          流式 HTTP/WebSocket 反向代理
                                      config.h http.h websocket.h websocket_target.h websocket_tunnel.h proxy.h
    websocket/                      WebSocket 核心与升级协议
                                      websocket.h upgrade.h frame.h deflate.h
    sse/                            Server-Sent Events
                                      stream.h writer.h sse.h
    middleware/                     每个中间件一个头 + middleware.h 聚合头 + detail/
                                      access_log.h request_id.h session.h … detail/{chain,context,path,compressing_sink}.h
    encoding/                       HTTP 内容编码与协商
                                      accept_encoding.h compression.h content_encoding.h qvalue.h encoding.h
    openapi/                        OpenAPI 文档与 schema
                                      openapi.h openapi_doc.h
    otel/                           可选 OpenTelemetry 适配：otel.h 薄头、otel_sdk.h、
                                      otel_impl.h（单 TU 实现；仅此头包含 OTel SDK 头）
    engine/                         协议引擎
      h1/                           parser.h session.h chunked_line.h
      h2/                           frame.h hpack_decoder.h hpack_encoder.h hpack_huffman.h hpack_static_table.h session.h
      h3/                           engine.h client.h callbacks.h settings.h stream.h
    quic/                           ngtcp2/nghttp3、TLS、UDP 数据面（宏门控；udp.h 为平台门面，
                                      detail/udp_linux.h / udp_posix.h 为平台后端）
    core/                           协议无关基础设施（types/async_types/cancel/cancel_token/deadline/limits/http_*/url_*/ip/logging/observer.h 等）
    detail/                         跨协议内部 helper（async_queue/deadline/deadline_queue/stream_util/observer_runtime/
                                      linked_stop/stop_cancel/stream_cancel/run_with_cancel）
    proto/                          协议值类型（headers.h）
    jwks.h  jwks_fetch.h
test/
  support/ws_test_support.h         测试用 router.ws 兼容包装
  unit/                             Catch2 单测（983 个 TEST_CASE，62,506 条断言）
  unit.retired/                     旧 Asio 单测（不编译，见 unit/RETIRED.md）
  e2e/                              运行级 e2e（h1/h2/ws/tls/client/h3/proxy_matrix/proxy_stream/…）
  manual/                           手工联网冒烟（真实站点客户端测试，不在 CI）
  fixtures/conformance_server.cpp   外部合规/压力夹具
  diff/client/  diff/server/  diff/openapi/   差分与 OAS 契约
  external/conformance/  external/stress/      h2spec/h1spec/h3spec/Autobahn/h2load/k6
  sanitizer/  fuzz/  tls_certificates/
  run.py / run.sh / sanitize.py / coverage.sh
```

`build-*`、`.cache/`、`include.bak/`、`v2ray-cpp/`、`repro/`、`bench/`、`bin/`
不是公共接口，不要据此写文档或改代码。

### 2.1 编译开销

- 伞形头会拉入 glaze（JSON/OpenAPI/JWT）；不需要 typed JSON 时用 `no_glaze.h`，
  只用一个方向时用 `server/server.h` / `client/client.h`。
- `core/async_types.h` 只提供 capy/corosio 别名、`Task`、`Error`、`Result`、`ByteStream`，
  不转出 corosio 伞形头；用到 `corosio::*` 的头必须显式包含具体的
  `boost/corosio/...`。
- `client/client.h` 是客户端公共门面；配置/响应模型在 `client/config.h`，实现拆在
  `client/detail/{h1,h2_protocol,helpers,h2_session}.h`（各自显式包含所需依赖）。
  `client/config.h` 不拉引擎/编码/SSE/WebSocket；H1/H2 协议 detail 不拉 SSE/WebSocket，
  只有 `client/detail/helpers.h` 和公共门面聚合 SSE/WebSocket/编码辅助。公共头不再保留旧
  顶层路径兼容转发；新代码按领域目录 include。
- 中间件在 `middleware/` 下按依赖簇独立成头。`middleware/middleware.h` 聚合全部非 glaze
  中间件；glaze 门控的 JWT 单独放在 `middleware/jwt.h`，所以 `no_glaze.h` 包含
  `middleware/middleware.h` 也不会拉入 glaze。`server/server.h` 只为 `Server::cors()` 依赖
  `middleware/cors.h`，不再间接拉入 zlib/brotli 与其他中间件。
- `proto.h` 是轻量模型聚合头，不包含 `encoding/`、`websocket/` 或 `core/glaze_support.h`
  （代码分别依赖 zlib/brotli、OpenSSL/zlib 与 glaze）。内容编码/压缩聚合在
  `encoding/encoding.h`；需要 `SIMPLE_HTTP_HAS_GLAZE` 时显式包含
  `core/glaze_support.h`。
- `core/span.h` / `core/format.h` 探测 `__cpp_lib_span` / `__cpp_lib_format`：标准库提供
  时使用 `std::span` / `std::format`，缺失时使用库内 fallback；可用
  `SIMPLE_HTTP_HAS_STD_SPAN` / `SIMPLE_HTTP_HAS_STD_FORMAT` 设 0/1 强制选择
  （与 `SIMPLE_HTTP_HAS_GLAZE` 同约定）。
- 头文件依赖门禁：`python3 test/lint_headers.py` 检查缺失 include、循环依赖与分层边界；
  `python3 test/lint_headers.py --syntax` 基于 `compile_commands.json`（可用
  `xmake project -k compile_commands` 生成）逐个 `-fsyntax-only` 编译全部头并打印耗时，
  同时验证强制 fallback 的 C++20 探针与强制 std 的 C++23 探针；
  `--max-total-seconds` 可把并行总耗时作为基线门限。
- `JsonResult<T>` 在 `json.h`，受 `SIMPLE_HTTP_HAS_GLAZE` 门控；`no_glaze.h`
  不包含它，不会拉入 glaze。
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
  `simple_http::quic`。

### 3.2 并发模型 A（必须遵守）

- `ServerConfig::worker_threads` 个单线程 `corosio::io_context`，每个 worker
  一个 acceptor，用 `SO_REUSEPORT` 共享端口；连接不会跨 worker 迁移。
- 连接上的引擎、sink、handler、`Body`、`Response`、`WebSocket` 全部只在
  该连接的 executor 上执行。
- handler 中的对象都是 **owner-thread only**：`Request`、`Body`、`Response`、
  `WebSocket`、中间件/提取/会话对象都不能跨线程调用；`Request::cancel()` 同样
  只能在请求所属 executor 上调用。
- 需要换线程时显式把工作投递到目标 executor（例如
  `capy::run_async(target.get_executor())(task())`），完成后再回到连接 executor；
  不要依赖库内 hop。
- `Client(io_context&, ClientConfig)` 绑定该 context：所有请求与后续
  `ClientStream` / `SseStream` / WebSocket 操作都必须在这一线程上调用。
- `Client::shutdown()` 关闭池化连接和持久会话；调用时 io_context 应仍在运行，
  以便常驻协程退出。`Client` 不拥有 `io_context`。
- 刻意的跨连接共享只有 handler 层：`RateLimiter` 的分桶锁、日志 sink 的原子
  替换、`Server` 的计数/lifecycle、`MemorySessionStore`/`CookieJar` 的内部锁。

### 3.3 反压与上限

- h1 请求体是 pull 模式：handler 不读，socket 就不读。
- h2 请求体按流停放：某条流队列满只暂停该流；`END_STREAM` 记
  `finish_pending`，排空后再结束 body。
- h2 响应输出有本地出站高/低水位预算（生产者在高水位等待）、writer
  `write_byte_timeout` 与 compaction；h3 用未 ACK 的 `out_bytes` 反压。
- WebSocket 的入站数据在 h2 走按帧计数的有界 `ByteQueue`；h1 是 pull 读。
- 所有入口都有上限：`H1Limits`/`H2Limits`/`H3Limits` 的 header/body、
  SSE 行长、multipart part、WebSocket 消息大小。

### 3.4 生命周期与所有权

- 会话对象用 `shared_ptr` 持有；写循环/读循环与连接同生命周期。
- `Server` 拥有 worker context 与 acceptor；`stop()` 先等待
  `shutdown_grace` 内进入 handler 的请求，再关闭连接并停止 context。
- `Server` 成员声明顺序是契约：`m_workers`（io_context）最后析构，`m_router`、
  `m_listeners`、`m_runtime` 在 context 销毁期间仍存活（`server/server.h` 尾部注释）。
- 异步任务捕获 `shared_ptr` 或 `this` 时，必须保证对象活到任务结束；
  `Server`/`Client` 的拆解顺序由调用方保证。不要在 handler 线程上销毁
  `Server`。
- `capy::task` 的 lambda 协程闭包不能短于协程；需要跨挂起时用具名协程或持有
  闭包对象。
- `capy::any_stream` 按值构造会接管底层流；按指针构造只是引用，被指向的流
  必须活得更久（`WebSocket`、`ClientStream`、`SseStream` 都按值接管）。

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
cfg.io_backend = IoBackend::Epoll; // 或 IoBackend::Uring
cfg.thread_pool_size = 1;          // 每 worker 的阻塞 I/O 线程池（文件/DNS）
cfg.h2c = true;                    // 嗅探 h2 preface（明文）
cfg.h2_only = false;               // true: 纯 h2 端口
cfg.max_connections = 0;           // 0 = 不限
cfg.shutdown_grace = std::chrono::milliseconds{5000};
cfg.tls = TlsConfig{...};          // 可选
cfg.listeners.push_back(TcpListenerConfig{...});  // 多监听

Server server{cfg};
server.router().get("/hello", handler);
server.router().use(middleware);
if (auto ec = server.start()) { /* ... */ }
if (auto ec = server.shutdown(std::chrono::milliseconds{5000})) { /* timed_out */ }
server.close();  // immediate force close; also called by destructor/stop fallback
```

- `Server::start()` 自己启动 worker 线程；没有 `run()`/`join()`。
- 关闭语义：`shutdown(grace)` 对齐 Go `Server.Shutdown(ctx)`——停止 accept、等待在途
  请求，超时返回 `timed_out`；`close()` 对齐 `Server.Close()` 立即停止；`stop()` 仍按
  `ServerConfig::shutdown_grace` 调用优雅关闭并忽略返回值。handler 线程内同步调用会
  延后执行并返回 `operation_not_permitted`。
- 观测：`port()`、`quic_port()`、`active_connections()`、`active_requests()`。
- 可选交换观测：`cfg.observer` / `TcpListenerConfig::observer` / `server.observer(...)`
  （`std::shared_ptr<ServerObserver>`，无 OTel 依赖）；listener 非空时覆盖 `cfg.observer`，
  为空回退全局；QUIC 使用 `cfg.observer`。回调在连接 executor 上执行，异常被隔离；
  `on_server_start` 返回 false 跳过该交换。`h1/h2/h3` 会话在构造 `Request` 后把有效
  observer 写入 request state。
- 多监听用 `cfg.listeners` 或 `server.listen(TcpListenerConfig{...})`；每个
  listener 可带自己的 `H1Limits`/`H2Limits`/TLS/ALPN/`socket_setup`/
  `listener_setup`。
- UNIX domain socket（显式包含 `<simple_http/server/unix_listener.h>`，无宏；不包含该头
  时不解析 `local_stream_*` 头与相关代码）：

```cpp
#include <simple_http/server/unix_listener.h>

UnixListenerConfig unix;
unix.name = "local";
unix.path = "/run/app/http.sock";   // Linux abstract: '@name' 或以 '\0' 开头
unix.plaintext = PlaintextProtocols::Both;
unix.unlink_existing = true;        // 启动时清理陈旧 socket 文件
unix.unlink_on_stop = true;         // 停止时删除（默认 true）
server.listen(unix);
// 或 server.listen_unix("/run/app/http.sock", unix);  // Gin RunUnix 风格
```

  单个 acceptor 在 worker 0 上 accept，按 round-robin 把连接交给各 worker
  context（跨 context `release()`/`assign()`）；`worker_threads > 1` 时连接仍
  分散到所有 worker。`Server` 内的扩展槽只保存 `detail::ServerListenerExtension`
  虚接口；具体实现全在 `unix_listener.h`。只通过 `listen`/`listen_unix` 配置了
  Unix listener 且未配置显式 `TcpListenerConfig` 时不再合成 legacy TCP listener；
  支持 h1/h2c/WS 与可选 TLS；未命名客户端对端在 `Request::peer_address()` 中为
  `"@"`。客户端可用 `dial_context` 拨同一 socket。
- `PlaintextProtocols::{Http1, Http2, Both, Http1WithH2cUpgrade}` 选择明文策略。
- `cfg.io_backend` 选择 worker 的 corosio 后端：`IoBackend::Epoll`（默认）或
  `IoBackend::Uring`。可用性直接使用 corosio 的 `BOOST_COROSIO_HAS_EPOLL` /
  `BOOST_COROSIO_HAS_URING`；未编入时 `start()` 返回
  `operation_not_supported`，运行时初始化失败则返回 `io_context` 的错误。
- HTTP/3：`cfg.quic.enable = true; cfg.quic.port = p; cfg.quic.tls = ...;`
  （仅 `SIMPLE_HTTP_ENABLE_HTTP3`，Linux）。
- 路由配置应在 `start()` 前完成；`start()` 会冻结路由，之后注册/修改路由抛 `std::runtime_error`。
- `ServerConfig::max_connections` 对显式 `TcpListenerConfig` / `UnixListenerConfig` 也生效
  （listener 自有非 0 上限时取两者较小值）。accept 瞬时错误（EMFILE/ECONNABORTED 等）
  退避重试而非退出循环；`socket_setup` 异常被隔离且回滚连接计数；`start()` 失败路径
  会清理 QUIC、workers 与 listener extensions。

### 4.2 Handler / Middleware / Router

```cpp
using Handler    = std::function<capy::task<void>(Request &, Response &)>;
using Next       = std::function<capy::task<void>()>;
using Middleware = std::function<capy::task<void>(Request &, Response &, Next)>;

router.get("/x", [](Request &req, Response &res) -> capy::task<> {
    res.status(200).content_type("text/plain");
    co_await res.send("ok");
});
router.use(middleware::access_log());
router.route(Method::Post, "/items", {middleware::jwt(cfg)}, handler);
router.route({Method::Get, Method::Connect}, "/chat", ws_handler);
```

- `route(method, pattern, handler[, doc])`、`route(method, pattern, {mw...}, handler)`、
  `route({methods...}, pattern, handler)`；
  `route_regex(method|{methods...}, pattern, [{mw...},] handler)`。正则路由在
  trie 匹配之后、静态文件/fallback 之前按注册顺序匹配；非法正则在注册期抛
  `std::runtime_error`。
- 路由存储为段 trie（`literal > {param} > {*rest}`，与注册顺序无关）。模式语法在
  注册期校验（`{}`、部分段通配、非末尾 `{*rest}`、重复参数名、空段抛
  `std::runtime_error`）；重复的“方法+形状”注册同样抛错（Go 1.22 ServeMux 语义）。
- 其他路由入口：`route_regex` / `static_files` / `fallback` / `host` / `group` / `use` /
  `nest(prefix, router)` / `merge(router)` / `any(pattern, handler)` / `add(method_token, ...)`。
  `nest`/`merge` 把子路由器的路由、全局中间件、正则、静态挂载、OpenAPI 操作与
  fallback 展平导入；`nest` 的 fallback 只在其前缀下生效，OpenAPI path 自动加前缀，
  导入后 handler 仍看到完整请求路径。
  `any` 注册全部标准方法；`add`/`route` 接受自定义 HTTP method token（如 `PROPFIND`），
  `route_regex` 也支持自定义 method token。已注册路由可用 `name(name, method, pattern)` 命名，并通过
  `url_for(name, params)` 生成经路径百分号编码的路径
  （`{"*rest"}` 允许保留 `/`）；`routes()` 返回 `RouteInfo{pattern, method, method_token, name, guarded}`
  自省列表。`RouteGuard = std::function<bool(const Request&)>` 可经
  `route(method, pattern, guard, handler[, doc])` 或 `guard(method, pattern, guard)` 挂到路由：
  guard 返回 false 时该路由视为未匹配（跳过 405 判定，回落 regex/静态/fallback/404）；
  方法本身不匹配仍是 405 + `Allow`。
  反向代理是普通 `Handler`（通过 `HttpReverseProxy::handler()` 注册到 route/group/fallback）。
- `get`/`post`/`put`/`del`/`patch`/`add`/`route`/`any` 接受自动包装的协程 handler：
  返回 `capy::task<void>` / `capy::task<HttpError>` / `capy::task<JsonResult<T>>`；
  同步 callable 被拒绝（`is_adapted_callable` 要求 `capy::task`）。
- `use()` 按注册顺序嵌套；在 `group()` 的 registrar 内调用 `use()` 只作用于该分组后续
  注册的路由（gin `Group.Use` 语义）；`Next` 调用剩余链。
- `{name}` 匹配非空段，末尾 `{*rest}`（或 Go 风格 `{name...}`）捕获剩余路径（可为空），
  `{$}` 为尾锚；模式末尾斜杠是精确字面量段（非子树）。GET 隐含 HEAD；
  方法不符（含 `OPTIONS`）返回 405 + `Allow`（与 net/http 一致，不自动
  应答 OPTIONS）；`OPTIONS *` 作用于整个服务器，在路由和中间件之前直接返回 200。
- host 路由匹配按具体度优先（精确 host 优先于 `*.domain` 通配，长通配优先），
  不依赖注册顺序。静态文件 SPA 回退对尾斜杠目录请求有效；POSIX 上用逐段
  `O_NOFOLLOW` 打开防止符号链接 TOCTOU（指向 root 内部的符号链接同样拒绝）；静态
  miss 会清理 `matched_route` 并在失败时恢复响应头/状态。
- 内置中间件（`simple_http::middleware`）：`access_log`、`request_id`、
  `recovery`、`timeout`、`basic_auth`、`real_ip`、`clean_path`、
  `strip_prefix`、`redirect_slashes`、`secure_headers`、`cors`
  （或 `server.cors(cfg)`）、`compression`、`request_decompression`、`rate_limit`、
  `session`、`csrf`、`etag`、`jwt`、`require_scope`、`require_role`。
- `middleware::cors` 语义对齐 rs/cors：默认 `allow_methods={GET,POST,HEAD}`、
  `allow_headers={accept,content-type,x-requested-with}`；preflight 对 Origin、
  method、headers 全有或全无校验，回显请求的 method/headers；`allow_origin_fn`
  替代 `allow_origins`；`expose_headers` 规范化大小写；`max_age<0` 发 `0`；
  支持 `options_passthrough`/`options_success_status`/`allow_private_network`。
  唯一保留的偏差：空 allowlist 或含 `*` 的 allowlist 与 credentials 同时使用
  时一律 fail-closed（rs/cors 会发 `*` + credentials，浏览器不允许；镜像任意
  Origin 则会放开所有站点的凭据请求）。
- `middleware::csrf`：double-submit，另做 gorilla/csrf 式 Origin/Referer 校验
  （`trusted_origins`）；明文请求跳过 Referer 要求；仍只读 header、不读表单。
- `middleware::jwt`：按 RFC 6750 发 challenge——缺凭据/错误 scheme 只发
  `Bearer`，无效 token 发 `error="invalid_token"`，权限不足 403 +
  `error="insufficient_scope"`。
- `middleware::session`：在响应头发出前落库，客户端看到响应时即可读到会话；
  流式响应开始后再改会话只能尽力保存。
- WS 升级是普通路由 + `WebSocketUpgrade`：h1 方法为 `Get`，h2 extended
  CONNECT 为 `Connect`，两者都置 `req.is_websocket()`。路由应显式注册
  `{Method::Get, Method::Connect}`；普通 GET 由 handler 自行回 426。
- WS 升级和普通路由一样先运行 `use()` / group 中间件；中间件可以用普通
  `Response` 短路拒绝（401/403/429），未短路才写 101/200。需要区分升级请求时
  用 `req.is_websocket()`（h1/h2 通用）。
- 成功升级的 101 / h2 200 头由引擎生成；中间件在成功路径上设置的普通响应头
  不会合并进去（与 gorilla Upgrader 一致）。
- Origin 校验用 `WebSocketUpgradeOptions::check_origin`（默认 gorilla 同源，
  无 Origin 放行）；没有 `middleware::ws_origin`。
- 条件响应：handler 调用 `maybe_not_modified(req, res, etag, last_modified)`
  并在返回 true 时跳过 body。
- HTTP/1.x Hijack（对齐 Go `http.Hijacker` 的接管语义，API 为 `http/hijack.h` 的
  `hijack(req, res)` / `Hijacker::hijack`，返回 `HijackedStream`）：

```cpp
auto [ec, raw] = co_await simple_http::hijack(req, res);
if (ec) co_return;
co_await raw->write_some(capy::const_buffer(bytes.data(), bytes.size()));
```

  可在响应开始前或开始后调用：已开始的响应会先 flush（含压缩 sink 已缓冲
  字节，对应 Go 的 flush-then-hijack），随后 `res.started()/finished()/upgraded()`
  为 true，后续 `res.send()` / `res.write()` 返回错误；不自动写任何 HTTP 响应头。
  成功后 `req.body()` 失效，`read()`/`read_all()` 返回 `operation_not_permitted`。
  `HijackedStream` 复用 `TunnelStream` 的 `read_some`/`write_some` 并回放请求头后
  已缓冲的输入字节（可包含请求体或客户端提前发送的数据），另提供
  `close()`、`shutdown(send, receive)`、`set_read_deadline`/`set_write_deadline`/
  `set_deadline`（`Deadline` 为 `std::optional<steady_clock::time_point>`；约束后续
  I/O，不中断已阻塞的操作；TLS 流的 shutdown 仅支持 `send && receive`）。
  HTTP/2（包括 h2c）无 Hijacker，返回 `operation_not_supported`；h3 同样。
  与 Go 的差异：连接归 handler 所有，必须在 handler 返回前使用；handler 返回后
  引擎按升级路径 half-close/drain 并关闭连接，不能把 stream 留到 handler 返回之后。

### 4.3 提取与校验

```cpp
server.router().route(Method::Post, "/users/{id}",
    extract<Path<UserParams>, Valid<Json<CreateUser>>>(
        [](const UserParams &p, CreateUser in, Request &, Response &res)
            -> capy::task<> { ... }));
```

- 提取值按模板参数顺序排在 `Request &` / `Response &` 之前；末尾的 `Request &` /
  `Response &` 可省略（`(values...)`、`(values..., Request &)`、`(values..., Request &, Response &)`）。
- 同一次提取最多一个 body extractor（`Json` / `Form`）。
- 提取器：`Path` / `Query` / `Json` / `Form` / `State` / `Header<T, "Name">` /
  `Cookie<T, "name">` / `Valid<E>`。
- `Path` / `Query` / `Json` / `Form` 需要 glaze（C++23）。`Path<T>` 的值来自
  路由捕获的原始路径段，不做百分号解码；需要解码时应用自行处理。
- `Validator<T>` 提供 `static ValidationResult validate(const T&)`；
  `ValidationResult` 有 `.errors`、`has_value()`、`operator bool`。
- `req.set_request_state<T>(...)` / `get_request_state<T>()` / `app_state<T>()`；state 用
  `shared_ptr`，按类型键 last-set-wins。

### 4.4 Request / Body / Response

```cpp
req.method(); method_token(); version(); target(); path(); query();
req.header("host"); headers(); trailers(); cookie("sid"); peer_address();
req.path_param("id"); path_params(); body(); io_context();
req.cancel_token(); req.cancel(); req.cancel(reason); req.abort(); req.cancelled();
req.cancel_reason(); req.deadline(); req.is_websocket(); used_zero_rtt(); app_state<T>();
req.matched_route(); user_context(); set_user_context(...)
req.set_target(...); req.set_path(...); req.set_peer(...);
```

- `Body::read()` → `Result<ReadResult>`；`read_all()` → `Result<std::string>`。
  `ReadResult{data, eof}` 区分 EOF 与空 chunk。
- `CancelToken`（`core/cancel_token.h`）是 Rust 风格显式取消令牌：`root()`、`clone()`、
  `child()`、`valid()`/`cancelled()`、`cause()`、`stop_token()`、`cancel(reason)`、
  `drop_guard(reason)`；父子取消传播、复制共享状态、首个非 `None` cause 胜出。
  它不包含 values、deadline、timer、transport 或 owner executor。deadline 是独立值
  （`Deadline`，`core/deadline.h`），由 timeout middleware 或客户端操作作用域执行。
  单线程 executor 是库前提：**调用方保证所有 send/receive/cancel 都在对象所属 executor 上执行**；
  不内置线程池、定时线程或跨线程直接 cancel。
- 取消分两层：
  - handler token：`req.cancel_token()` / `req.cancelled()` / `req.cancel_reason()` /
    `req.deadline()`，供 handler、中间件、outbound client 与代理使用；
  - transport token：`req.transport_stop_token()` / `transport_cancelled()` /
    `transport_cancel_reason()`，供 H1/H2/H3 sink 与 body pump 观察连接级中止。
  `Request::cancel(reason)` / `abort()` 同时中止 transport、取消 root/当前 handler token 并内联执行
  会话的 transport cancel action（幂等、首个原因保留，只能在请求所属 executor 上调用）；
  `finish_handler_context()` 只以 `HandlerDone` 取消 handler token，不中止 transport，也不把
  正常 exchange 记为取消。中间件可用 `set_cancel_token()` / `set_deadline()` 为内层链安装
  子 token/deadline，并在返回时恢复原值。
- 框架触发：handler 返回后会话调用 `finish_handler_context()`（后台任务看到 `HandlerDone`，
  观察者 result.cancelled 仍为 false）；H2 peer RST 为 `PeerReset`、会话 teardown 按 stop 状态
  为 `ServerShutdown`/`ClientDisconnected`；H3 peer reset/connection close 会取消 active Request
  （server stop 时区分 `ServerShutdown`）；handler 主动 `cancel()/abort()` 为 `HandlerAbort`。
  H1 在 handler 返回后先解除 body pump 与 transport token 的绑定，再做 drain；H1 server stop
  token 映射到 `Request::cancel(ServerShutdown)`，H1 请求体读/响应写遇到 peer 断开错误映射为
  `ClientDisconnected`。
- `middleware::timeout()` 用 `req.cancel_token().child()` 为内层链创建子 token，并设置
  `deadline = min(现有 deadline, now + budget)`；用 `corosio::timeout` 等待并退出挂起链，
  到期以 `RequestTimeout` 取消子 token（transport token 不变），未开始响应写 504、已开始响应
  `close_after()`；RAII 在返回时恢复原 token/deadline，timer 随 timeout wrapper 清理。

```cpp
res.status(200).content_type("text/plain");
co_await res.send("hello");          // 一次性
co_await res.begin();                // 流式
co_await res.write("chunk");
co_await res.finish("last");
res.header("x", "y"); res.trailer("grpc-status", "0");
res.replace_header("etag", "\"v1\"");
res.status(302).header("location", "/new");
```

- 一个响应只能发一次头；`status()` 只接受 100..599。
- `send()` 自动补 Date/Server/Content-Type，并剥离 hop-by-hop。
- trailer 需要流式 framing；HTTP/1.0 不支持时保持 Content-Length 并丢弃。
- HEAD 用 `send_head_only(content_length)`；普通 `send()` 也会按 HEAD 语义
  省略 body。
- `res.set_read_deadline(...)` / `res.set_write_deadline(...)` /
  `res.set_deadline(...)` 对应 Go `ResponseController`；参数是
  `simple_http::Deadline`（`std::optional<steady_clock::time_point>`），
  `std::nullopt` 清除。h1/h2/h3 sink 都实现；h1 的 timer 路径按读/写方向通过
  `H1Timer` 的 stop source 取消已 parked 的操作，无 timer fallback 才在对应方向 parked 时
  调用 transport `cancel()`。
- SSE 服务端 helper：`sse/writer.h` 的 `async_sse_begin` / `async_sse_event` /
  `async_sse_comment` / `async_sse_finish`。

### 4.5 WebSocket

```cpp
server.router().route({Method::Get, Method::Connect}, "/chat",
    [](Request &req, Response &res) -> capy::task<> {
        if (!req.is_websocket()) {
            co_await res.status(426).header("upgrade", "websocket").send("expected websocket\n");
            co_return;
        }
        auto [ec, ws] = co_await WebSocketUpgrade::accept(req, res);
        if (ec) co_return;
        for (;;) {
            auto [read_ec, msg] = co_await ws->read();
            if (read_ec || !msg) break;
            if (co_await ws->write_text(msg->data)) break;
        }
    });
```

- `read()` → `Result<std::optional<WebSocketMessage>>`；自动重组分片、Ping→Pong、
  文本增量 UTF-8 校验、Close 处理。同一 `WebSocket` 上并发 `read()` 不受支持。
- `write_text` / `write_binary` 按值收 payload；`write_binary_view` 借用 payload
  （调用方保证活到 task 完成），服务端无 mask/无压缩时用 header+payload 的
  scatter-gather 写，不拷贝 payload；`close(code, reason)` 发送 Close 帧优雅关闭，
  `abort()` 立即取消底层 transport（不发 Close 帧、唤醒阻塞读写、后续读返回
  `operation_canceled`、幂等）。
- `WebSocketOptions::read_timeout` / `write_timeout`（默认均为 30s，<= 0 禁用）
  分别独立约束读/写，两者不回退。服务端分别从
  `H1Limits/H2Limits::websocket_read_timeout` / `websocket_write_timeout`
  注入；HTTP 的绝对 deadline 不会跨过升级泄漏到 WS。`read(timeout)`、
  `write_text/write_binary/write_binary_view(..., timeout)` 可在单次调用覆盖
  （<= 0 为该次禁用）；无参版本使用 options 默认。
- 握手超时独立于帧超时。客户端 `WebSocketOptions::handshake_timeout`
  默认 45s（对齐 gorilla `DefaultDialer`），覆盖写 upgrade 请求 + 读 101，
  不含 dial/TLS；服务端用 `H1Limits/H2Limits::websocket_handshake_timeout`：
  正值给升级响应一个**新的**绝对写 deadline（对齐 gorilla
  `Upgrader.HandshakeTimeout`），0/负值表示无 deadline（net/http `Hijack`
  会清空 HTTP deadline，gorilla 默认 0 不设 deadline）。101/200 写不受请求
  `write_timeout` / `write_byte_timeout` 约束。升级成功后清除 HTTP deadline，
  帧阶段只使用 `websocket_*_timeout`。
- `WebSocketUpgrade::prepare` 只校验不写 wire（key/version/Origin/`:protocol`）；
  `PreparedUpgrade::accept` 写 101/200 **写成功后**才 `mark_upgraded()` 并返回
  `WebSocket`，`accept_tunnel` 返回字节透明的 `TunnelStream`。反代用
  `make_websocket_reverse_proxy(target)`（返回普通 `Handler`）。反代到 h1 上游时即使前端是
  h2 extended CONNECT 也统一发送 `GET` 升级；`handshake_timeout <= 0` 真正禁用握手预算，
  `connect_timeout` 只约束 TCP 拨号（不再作为响应读取 idle）；上游 `X-Real-IP` 被过滤。
- 服务端支持 h1 Upgrade 与 h2 extended CONNECT；h3 不支持。
- permessage-deflate 由 `H1Limits::websocket_compression` / `H2Limits::websocket_compression`
  开启；客户端用 `open_websocket(url, WebSocketOptions{.deflate.enabled = true})` 协商。
  与 gorilla 一致：offer 同时带 `server_no_context_takeover` 和
  `client_no_context_takeover`；服务端回了 permessage-deflate 但缺少任一参数
  则握手失败，未回该扩展则按未压缩继续。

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
WebSocketOptions ws_options;
ws_options.deflate.enabled = true;
auto [z_ec, zws] = co_await client.open_websocket("wss://host/chat", ws_options);
auto [sse_ec, sse] = co_await client.open_sse(url);
auto [st_ec, stream] = co_await client.open_stream(url, StreamOptions{});
```

- `ClientConfig`：`verify_peer`、`ca_file`、`certificate_chain_file`、
  `private_key_file`、`max_redirects`、`enable_http2`、`default_version`、
  `auto_decompress`、`accept_encodings`、`cookies`、`retry_statuses`、
  `max_retries`、`retry_non_idempotent`、`retry_initial_backoff`、
  `request_timeout`、`response_header_timeout`、`expect_continue_timeout`、
  `read_idle_timeout`、`ping_timeout`、`write_byte_timeout`、
  `connect_timeout`、`tls_handshake_timeout`、
  `max_header_bytes`、`max_body_bytes`、`tcp_no_delay`、`tcp_keep_alive`、
  `keep_alive`、`max_idle_connections_per_host`、`max_idle_connections`、
  `max_connections_per_host`、`idle_connection_timeout`、`proxy`、`no_proxy`、
  `resolve`、`dial_context`、`quic_max_udp_payload_size`、`h3_enable_zero_rtt`、`observer`。
- 拨号钩子 `ClientConfig::dial_context`（对齐 Go `Transport.DialContext`）：
  `ClientByteStream` 是 `std::variant<monostate, corosio::tcp_socket, corosio::openssl_stream, capy::any_stream>`，
  客户端内部（池、流式、SSE）统一持有它，默认 TCP / TLS 路径保留具体类型的 `cancel()`；
  用户自定义流通过 `capy::any_stream` 分支传入（无法暴露 cancel）。
  `(network, address) -> task<Result<ClientByteStream>>`。network 为
  `"tcp"`，address 为 `"host:port"`（IPv6 带方括号；经代理时为代理地址）。
  返回原始双向流，TLS/ALPN、代理 CONNECT/SOCKS5、连接池与超时取消都在其上层；
  返回 `nullptr` 视为 `connection_reset`。设置后跳过 `resolve`/TCP 选项；为空时
  走默认 resolver + TCP。HTTP/3 使用独立 QUIC 拨号，不经过该钩子。

```cpp
cfg.dial_context = [&ioc](std::string_view, std::string_view)
    -> capy::task<Result<ClientByteStream>> {
    // 忽略 network/address，拨固定 Unix socket（'@' 抽象名由调用方转换）
    auto [ep_ec, endpoint] = corosio::make_local_endpoint("/run/app/http.sock");
    if (ep_ec) co_return Result<ClientByteStream>{ep_ec, ClientByteStream{}};
    corosio::local_stream_socket socket(ioc);
    auto [connect_ec] = co_await socket.connect(endpoint);
    if (connect_ec) co_return Result<ClientByteStream>{connect_ec, ClientByteStream{}};
    co_return Result<ClientByteStream>{Error{}, ClientByteStream{std::move(socket)}};
};
```
- 流式入口校验 `StreamOptions::method_token`（合法 token）与 `host_header`
  （合法 authority）；`method_token` 决定 framing 语义（如 HEAD），H2 使用其作为
  `:authority` 覆盖；`open_stream`/`open_sse` 的 `request_timeout` 从拨号/会话获取起算
  （覆盖 DNS/TCP/TLS、h2 会话获取与 ALPN 回退）。`RequestBuilder::timeout(0)` 可显式
  禁用配置的 `response_header_timeout`。
- 自动解压只在 `Content-Encoding` 恰为一个字段且为 gzip/br 时进行；重复/链式编码保持
  原样且不删除头。普通 h1 流式把 101 视为协议错误，不把升级连接回收进池。
- H2 客户端只接受不超过 16 KiB 的帧（公告默认 `SETTINGS_MAX_FRAME_SIZE`），缓冲与
  流式路径都跟踪接收窗口；1xx 回调在 HEADERS 发送前挂接；跨 CONTINUATION 保留首帧
  END_STREAM；一次性上传也受 `write_byte_timeout`/idle 预算约束，body 阶段失败仍返回
  已解析的响应头。
- 空闲连接按 `(scheme, authority, proxy)` 分桶，LIFO 取用、独占；超过
  `max_connections_per_host` 时 FIFO 等待。HTTP/2 每个 key 一个持久会话，
  请求在会话上并发开流。`Client` 绑定单个 executor，池与会话不做线程同步。
- `RequestBuilder`：`header`、`content_type`、`basic_auth`、`bearer_auth`、
  `body`、`max_body_bytes`、`max_redirects`、`timeout`、`version`、`allow_zero_rtt`、
  `user_context`、`cancel_token(CancelToken)`、`deadline(Deadline)`、`send`。
- `send()` 返回 `Result<ClientResponse>`；自动跟随重定向、Cookie、状态码重试、
  自动解压（默认只 gzip）。没有 `.json(...)`。响应头已解析、body 读取失败时
  `ec` 与 `ClientResponse` 同时返回（`status`/`headers` 有效，`body` 可能不完整，
  与 Go 的 `resp` + `Body.Read` 错误一致）；`status == 0` 表示头未到达。
- `ClientResponse`：`status`、`version`、`headers`、`body`、`uncompressed`、
  `used_zero_rtt`、`ok()`、`header()`。
- 流式入口：`open_stream` → `ClientStream`（`write` / `finish` /
  `finish_trailers` / `read_head` / `read` / `read_all` / `trailers`）；
  `open_sse` → `SseStream`（`read` → `SseEvent`）；`open_websocket`。
- `open_stream` / `open_sse` 支持 HTTP/1.1 与 HTTP/2：`StreamOptions::version` /
  `SseOptions::version`（`Http11` / `Http2` / `Auto`）。`Auto` 在 TLS 用 ALPN
  （h2 失败回退 h1），明文在 `enable_http2` 时用 h2 prior knowledge。h2 流式
  默认复用按 `(scheme, authority, proxy)` 分桶的持久多流会话（与 `send()` 共用
  连接；`keep_alive=false` 时退回每流专用连接），请求体按 DATA 帧流控发送，响应
  head/DATA/trailers 增量读取；`Http3` / `Http2Upgrade` 对流式返回
  `operation_not_supported`。h2 流式的解压与上限语义和 h1 一致：
  `ClientConfig::max_body_bytes` 不是流生命周期的累计上限，
  `StreamOptions::max_body_bytes` 只约束解码后的 body，SSE 不设累计上限。
  `response_header_timeout` 是响应头预算，h1 与 h2 流式都生效（对齐
  `http.Transport.ResponseHeaderTimeout`）；`ClientConfig::request_timeout`
  也作为响应头预算的一部分，两者取较小的正值。响应头预算从请求体写完起算，
  不覆盖 `expect_continue_timeout` 的等待；连接与 TLS 仍由
  `connect_timeout` / `tls_handshake_timeout` 约束。需要覆盖整个流（含 body）
  时用 `StreamOptions::request_timeout` / `SseOptions::request_timeout`（0 关闭）。
  h2 流式与 Go 的 `http2` client 同构：所有流共享会话的后台读泵和写锁，
  `read()` 与 `write()` 可在同一流上并发（仍在同一 context 线程）；响应 DATA
  进入按流计数的队列，流级 WINDOW_UPDATE 在调用方消费时回补，连接级窗口随到达
  回补，因此单流缓冲受流控窗口约束（默认 64 KiB）且慢流不阻塞兄弟流；没有额外
  的缓冲上限或 `message_size`。单流超时/RST 只重置该流并释放并发槽，不关闭共享
  会话；流级畸形响应（非法头/状态/trailers/Content-Length/流控越界）只对该流
  发 `RST_STREAM` 并结束该流，HPACK 解码失败、帧层错误、SETTINGS/PING 违规等
  连接级错误才关闭会话。`keep_alive=false` 的 `H2StreamTransport` 只是专用连接
  薄包装，与共享多流复用同一 `H2SessionStreamTransport` 状态机。RST_STREAM 的
  `REFUSED_STREAM`/`CANCEL`/`ENHANCE_YOUR_CALM` 分别映射为
  `connection_refused`/`operation_canceled`/`resource_unavailable_try_again`。
  h1 流式在 `keep_alive=true` 时也复用空闲连接：按 `(scheme, authority, proxy)`
  独立分桶（池中是 ClientStream/SseStream 直接持有的原始 socket，与 `send()` 的
  `H1ClientConnection` 池分开）。两个池共享 `max_connections_per_host` 与
  `max_idle_connections` 计数和全局 LRU 淘汰；只有请求完整结束（chunked 终止块
  已写出）、响应流正常消费到 EOF 且解码成功、响应 framing 自定界且 keep-alive
  时才回收；未 `finish`、expect-continue 提前最终响应、解码失败、提前销毁流、
  `Connection: close`、close-delimited 响应或 `keep_alive=false` 都关闭连接。
  空闲连接受 `idle_connection_timeout` 定时清理；复用的空闲连接握手失败时幂等
  GET/HEAD 与 SSE 重试一次新拨号，重试共享原 `request_timeout` 预算。ALPN 选择
  h1 的 `Auto` 回退连接也进入同一池。SSE 读取失败后再次 `read()` 返回同一错误。
- `open_stream` 在自动注入 `Accept-Encoding` 时会增量解压 gzip/br 并从响应头
  剥离 `content-encoding`/`content-length`；调用方自己设置 `Accept-Encoding`
  时按原始字节返回。
- 取消：客户端公开模型是显式 `CancelToken` + `Deadline`。`RequestBuilder::cancel_token(token)`
  / `.deadline(deadline)` 与 `RequestOptions` / `StreamOptions` / `SseOptions` /
  `WebSocketOptions` 的 `cancel_token` / `deadline` 字段提供取消与绝对 deadline；内部由等待
  协程 token 与 option token 经 `LinkedStopSource` 合并，`detail/run_with_cancel.h` 统一包装
  `send` / `open_*`。外部取消返回 `std::errc::operation_canceled`，deadline 到期返回
  `std::errc::timed_out`（不是 `RequestTimeout`）；被中止的连接不复用。流 options 的
  `deadline` 早于配置的 `request_timeout`/`response_header_timeout` 时作为本次操作预算，并
  继续约束返回的流对象（H1/H2 流式、SSE、WebSocket 帧读写）。流对象统一用
  `detail::StreamCancelBinding` 把 `CancelToken` 绑定到 cancel 回调（投递回所属 io_context），
  公开接口为 `ClientStream::cancel()`、`SseStream::cancel()`、`WebSocket::cancel()`；
  `WebSocket::close()` 保持优雅关闭。handler 内发起下游调用时把 `req.cancel_token()` 与
  `req.deadline()` 传给 options 即可级联服务端请求；析构只做 RAII 清理，不承诺任意协程 drop
  即取消安全。`Client::close_idle_connections()` 对齐 Go `Transport.CloseIdleConnections`，
  只关闭空闲 H1/流式连接与空闲 H2 session；`Client::shutdown()` 关闭池化连接/持久 session
  并唤醒等待者（不接管用户持有的活跃 H1/流对象，需调用方自行 cancel/close/析构）。
- 重定向：`Referer` 按 net/http `refererForURL`（显式值逐跳保留，https→http 只抑制
  自动推导值）；
  `Authorization`/`Cookie`/`Proxy-Authorization` 按 Go 的 host/子域规则转发
  （忽略 scheme 与端口）；301/302/303 的非 GET/HEAD 转 GET 并清除 body 头。
- 代理：`ProxyConfig{kind=Http|Socks5,...}` + `no_proxy`（CIDR、IP、
  `*.domain`/`.domain`、`host:port`）。明文 HTTP（含 SSE/stream）经 HTTP 代理
  走 absolute-form；TLS、h2、WS 走 CONNECT。
- `Client::shutdown()` 关闭池化连接与 h2 会话；调用时 context 应仍在运行。
- h1 池化连接：请求体写失败时给常驻 reader 100ms 让已到达的响应（如早拒
  413）先完成，再报 `broken_pipe`（对齐 Go `persistConn` 的 response/write 竞争）。

### 4.6.1 观测接口（core/observer.h）

```cpp
struct ServerObserver {
    virtual bool wants_body_events() const noexcept;
    virtual bool on_server_start(ServerExchangeInfo &);          // false = 跳过
    virtual void on_server_finish(const ServerExchangeInfo &, const ServerExchangeResult &);
    virtual void on_request_body_read(const ServerExchangeInfo &, std::size_t);
    virtual void on_response_write(const ServerExchangeInfo &, std::size_t);
};
struct ClientObserver {
    virtual bool wants_body_events() const noexcept;
    virtual bool on_exchange_start(ClientExchangeInfo &);        // 可改 request_headers；false = 跳过
    virtual void on_response_head(const ClientExchangeInfo &, int status, const Headers &);
    virtual void on_exchange_finish(const ClientExchangeInfo &, const ClientExchangeResult &);
    virtual void on_request_body_write(const ClientExchangeInfo &, std::size_t);
    virtual void on_response_body_read(const ClientExchangeInfo &, std::size_t);
};
```

- `ServerExchangeInfo`：method/token/version/scheme/authority/path/query/target/
  peer/request_headers/route_pattern/user_context/started；finish 结果含 status、
  started/upgraded/cancelled/cancel_reason、body bytes、read/write error、route_pattern。
  `cancel_reason` 为 `core/cancel.h` 的 `CancelReason`；`HandlerDone` 属于正常作用域结束，
  `cancelled` 为 false。
- `ClientExchangeInfo`：method/token/scheme/authority/path_query/version/via_proxy/
  reused_connection/redirect_hop/retry_attempt/request_headers（start 时可注入）/
  user_context；结果含 status/version/error/headers_received/response_eof/cancelled/upgraded/
  body bytes、finished。
- `ClientConfig::observer` 接入：缓冲 `send()` 每个 redirect hop 一次 exchange
  （completion 后 finish；状态重试属同一 hop，`retry_attempt` 更新）；`open_stream` /
  `open_sse` 在握手前 start，`ClientStream`/`SseStream` 在响应 EOF 或错误时 finish，
  析构时未收尾则补一次；`open_websocket` 握手成功以 101、`upgraded=true` finish。
- 缓冲路径的 body 事件（`wants_body_events()==true`）以整块请求/响应体各一次触发；
  流式路径按 `write` / `read` 的 chunk 触发。回调必须快速、不阻塞、不挂起，在连接/客户端
  executor 线程执行；抛异常会被核心捕获。
- 服务端 `on_server_start` 在 router dispatch 前、路径归一化前触发，畸形请求在解析阶段
  拒绝时不触发；`finish` 在 router dispatch 正常返回或 session fallback 500 后执行一次。
- 不引入 OTel 宏；OpenTelemetry 适配层 API 见 `include/simple_http/otel/` 下的头文件。

### 4.6.2 OpenTelemetry 适配（include/simple_http/otel/）

- 纯头文件发布：不增加编译库目标；业务代码包含 `simple_http/otel/otel.h`（无 OTel 头），
  **一个**应用 `.cpp` 包含 `simple_http/otel/otel_impl.h`（唯一解析 OTel SDK 头的 TU）。
- `otel_sdk.h` 的 `SdkHandles` 可注入已有 `std::shared_ptr<opentelemetry::trace::TracerProvider>`；
  不注入时默认 SDK provider 使用丢弃 exporter（仍生成有效 W3C trace context），
  `OTelOptions::otlp_endpoint` 需要显式定义 `SIMPLE_HTTP_OTEL_OTLP_HTTP=1` 并链接 OTel
  OTLP HTTP/curl/protobuf 相关库，避免默认把 curl/OpenSSL 版本绑定进库。
- 对齐 Go 选项：`server_filter` / `client_filter`、`public_endpoint_fn`（新 root + link）、
  `server_span_name` / `client_span_name`（server 在 start 与 finish 路由确定后两阶段）、
  `server_attributes` / `client_attributes`、`message_events`（事件名 `read`/`write`）、
  `server_name` 与 metrics 字段均已实现。
- 传播：默认 W3C TraceContext + Baggage；`on_exchange_start` 注入/替换配置字段；
  server context 通过 `info.user_context` 同步到 `Request::user_context()`，业务把它显式传给
  client options 即可形成 parent-child。
- 属性：method 标准化/`http.request.method_original`、server `url.path/query/scheme/server.*/
  client.address/network.*/user_agent.original/http.route/http.response.status_code/body sizes`、
  client `url.full`（脱敏敏感 query）、`error.type`；server 5xx/invalid Error、4xx Unset；
  client >=400/error/cancel Error。http 协议省略 `network.protocol.name`（对齐 Go semconv）；
  server.port 按 Go `requiredHTTPPort` 省略默认端口；method 标准化按 Go（已知方法大小写归一 +
  original）。
- Metrics：`OTelOptions` 支持 `server_name`、`server_metric_attributes` /
  `client_metric_attributes`（Go Labeler）、`enable_server_request_body_size_metrics` /
  `enable_server_response_body_size_metrics`、`enable_client_active_requests`、
  `enable_client_request_body_size_metrics`、`record_url_scheme`；
  `apply_environment_opt_ins()` 对应两个 Go X_* env。默认 duration histograms 使用 Go
  buckets（ViewRegistry 配置于默认 SDK meter provider）；外部 `SdkHandles::meter_provider`
  由调用方控制 views。记录名称/单位/属性对齐 Go：server duration/body sizes、client
  duration/request body size/active_requests（start +1，response head/finish -1）；
  server 指标 `server.address/port` 只来自 `server_name`；client 指标 server.port 默认端口
  按有效 authority 推断；client duration 的 `error.type` 状态码优先再 error/cancel。
- ClientTrace：`ClientObserver` 增加连接阶段回调（`on_get_conn` / `on_got_conn(reused)` /
  `on_put_idle_conn` / `on_dns_start/done` / `on_connect_start/done` / `on_tls_handshake_start/done` /
  `on_wrote_headers` / `on_wrote_request` / `on_got_first_response_byte`）；`OTelOptions::client_trace`
  以 `ClientTraceEvent{phase, reused, error}` 回调暴露，phase 名为 Go httptrace 风格 snake_case。
  H1 常驻连接读写循环覆盖 wrote_headers/wrote_request/first-byte，dial/TLS 覆盖 DNS/connect/TLS；
  h1 流式/SSE/WebSocket 握手接入了主要阶段；h2 在 send_header_block 成功后触发 wrote_headers，
  body END_STREAM/trailers/失败触发 wrote_request，首个响应 HEADERS/DATA 帧触发 first-byte；
  h3 在 submit_request 成功触发 wrote_headers，body reader EOF/提交失败触发 wrote_request，
  首个响应 header 回调触发 first-byte，QUIC 建立/握手触发连接/TLS 阶段；均按 Go httptrace
  语义边界每流触发一次，不做逐帧事件。
- Logs：`runtime->log_sink()` / `make_log_sink()` 返回 `OtelLogSink`；severity 映射
  Trace/Debug/Info/Warn/Error/Critical → TRACE/DEBUG/INFO/WARN/ERROR/FATAL；`log.category`、
  `code.file.path/function.name/line/column`（`log_include_source` 可控）、`LogRecord::attrs`
  保持 bool/int64/uint64/double/string；`trace_id`/`span_id`/`trace_flags` 属性同时填充 LogRecord
  的 trace 字段。默认 provider 用有界 `BatchLogRecordProcessor` + 丢弃 exporter（非阻塞），
  导出通过 `SdkHandles::logger_provider` 注入。`attach_trace_log_fields(req)` 写入请求
  `LogFields`（应在 access_log 前的中间件调用），`trace_fields(req)` 只读取本地创建的 server span
  （`enable_trace=false` 时返回 nullopt）；`Request::user_context()` 单独承载传播上下文。
- 测试：`test/otel/test_otel.cpp`（12 cases / 421 assertions，含内存 trace/metric/log exporter
  注入 provider、Go buckets/opt-in metrics/labeler/env/filters、trace fields 关联；
  `xmake f --otel=y` 后 `xmake build test_otel`，或 `test/run.sh otel`）。默认 `xmake build`
  与 `unit` 不拉 OTel。
- 可选 WebSocket connection span 未实现（默认关闭与 Go otelhttp 对齐）；metrics 的流式/缓冲
  精确 duration 截止点与 Go RoundTrip 返回有轻微时序差异；ClientTrace 按 Go 语义阶段而非
  逐帧触发（h2/h3 不产生帧级事件）。

### 4.7 OpenAPI / 数据 / 其他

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
- 对象 schema 的 `required` 按 glaze 规则生成：非 nullable 字段必需（与
  `error_on_missing_keys` 一致），`glz::meta<T>::requires_key` 可覆盖，`glz::meta<T>::required`
  中的 nullable 字段也会被标记必需；对象 schema 输出 `additionalProperties:false`；
  组件按 `glz::name_v<T>` 写入 `components.schemas`，`path<T>()` 强制 `required: true`。
- 一个 descriptor 挂多个**不同**的可渲染 method 时 operationId 自动加 `_<method>` 后缀
  （`Get`/`Get0RTT` 视为同一个 `get`，不加后缀）；跨 path 对 operationId 做文档级去重
  （冲突时追加 `_2`、`_3`…）；`Method::Connect`（WebSocket 升级）不是合法的 OAS path-item
  key，不写入文档，仅 Connect 的 path 不输出。catch-all `{*rest}` 在文档中规范化为 `{rest}`；
  JSON 输出会替换非法 UTF-8 并拒绝输出非有限的 `inf`/`nan`。
- JSON 辅助：`json.h` 的 `async_read_json_body` / `async_write_json`；错误体：
  `error_body.h` 的 `JsonError` / `ProblemDetails`；`HttpError` 是 handler 与
  提取器共享的错误类型（`ExtractError` 为其别名），`render_http_error` 输出标准
  错误体。`JsonError::details` 按 JSON 字符串转义；已序列化的数组/对象放
  `details_json`，原样输出（校验错误用它）。
- typed handler：路由注册可直接接收返回 `capy::task<HttpError>` /
  `capy::task<JsonResult<T>>` 的协程 handler（自动渲染错误 / JSON；`JsonResult`
  在 `json.h`，受 glaze 门控）；`make_typed_handler` / `make_json_handler` 已移除，
  `typed_handler.h` / `json_handler.h` 已删除。响应已开始（`res.started()`）时返回
  错误只关闭连接。handler 收到 `Response&`，可调用 `res.header(...)` 设置响应头；
  `JsonResult` 只在 handler 未设置 `Content-Type` 时补 `application/json`。
  `extract<...>` 的 handler 同样接受 `capy::task<HttpError>` /
  `capy::task<JsonResult<T>>` 返回值。
- multipart：
  - 服务端整块：`parse_multipart(...)` 解析（`multipart.h`）；`MultipartForm` 是内存编码器；
  - 服务端增量：`MultipartStreamParser` / `read_multipart_stream`；
  - 客户端流式上传：`client/multipart_stream.h` 的 `MultipartStreamWriter`。
- 上传：`upload.h` 的 `async_read_body_to_file`（corosio 异步文件写入）。
- 静态文件：`router.static_files(prefix, root, max_bytes)` 可挂载多个前缀（最长前缀优先）；
  路径解析通过 `openat(O_NOFOLLOW)` 一次完成并复用已打开的 fd；按块异步流式发送；支持
  `index.html` SPA 回退与 `.br` / `.gz` 预压缩兄弟文件。静态挂载也参与 405
  判定：非 GET/HEAD 命中挂载前缀时返回 405 + `Allow: GET, HEAD`（与 net/http
  的方法模式一致），GET/HEAD 仍落到静态阶段。
- 反代（`proxy/http.h` + `proxy/config.h`）：`proxy::ProxyConfig` 驱动流式
  `HttpReverseProxy`（`make_http_reverse_proxy(cfg).handler()` 或直接构造）：
  - 下游 `req.cancel_token()` + `req.deadline()` 自动传给上游 `StreamOptions` / H2 upgrade 流，
    下游断开、handler abort 或 timeout 级联取消上游请求与流；WebSocket 反向代理的拨号/握手在
    linked token 下执行，splice 阶段通过关闭 frontend tunnel 结束双向转发；H1/H2/H3 服务端的
    transport 取消原因同步写入观察者结果。
  - 请求/响应增量转发，`copy_buffer_bytes` 有界内存与端到端反压；
    `max_request_body_bytes` / `max_response_body_bytes` 默认 0（不限），`flush_interval`
    可周期性 flush；响应头发出前错误映射 502/504，发出后 abort 下游。
  - `UpstreamTarget`：scheme/host/port/`base_path`、TLS/mTLS、`HttpVersionPolicy`（h1/h2）、
    `resolve`/`dial_context`、各阶段超时；`PoolConfig` 控制上游连接池/并发与 h2；
    `RetryPolicy` 处理陈旧 keep-alive 与幂等连接失败重试。
  - `ForwardedPolicy::{Rewrite,Append,Preserve}`、`preserve_host`/`host_header`、
    `rewrite_path`、trailer/informational 转发、`rewrite_request`/`modify_response`/
    `modify_trailers`/`modify_response_chunk`/`error_response`；移除 hop-by-hop、
    Connection 指定字段及客户端 `X-Real-IP`；`base_path` 保留原始编码路径；
    `modify_response_chunk` 存在时不沿用上游 Content-Length。
  - 统一 Upgrade：`UpgradePolicy::{Forward,Allowlist,Reject}`、`allowed_upgrades`、
    `UpgradeTransport::{Auto,Http1,Http2}`、`upgrade_guard`、`upgrade_idle_timeout`；
    h1/h2 前端（含 RFC 8441 WebSocket）转发到 h1/h2 上游。`ProxyObserver` 提供生命周期事件，
    `transport_factory` 可注入自定义 `ProxyTransport`；`shutdown()` 与在途 transport 共享所有权。
  - WebSocket-only helper：`make_websocket_reverse_proxy(WebSocketReverseProxyTarget{...})`，
    走字节透明 tunnel，带 `guard`、`rewrite_path`、`preserve_host`、
    `preserve_inbound_forwarding`；`handshake_timeout` 约束拨号后的 TLS 握手、
    upgrade 写、响应头和拒绝响应体读取，`idle_timeout` 是隧道双向活动刷新预算。
- 会话/安全：`MemorySessionStore` + `middleware::session`；`middleware::csrf`；
  `jwt` / `jwks` / `jwks_fetch`（HS256/RS256/ES256，JWKS 可选）；
  `TokenBucket` / `RateLimiter` + `middleware::rate_limit`。
- 应用状态：`server.state<T>(shared_ptr<T>)` 与 `req.app_state<T>()`；
  `start()` 后冻结，运行期替换被忽略。

---

## 5. 协议实现要点

### 5.1 HTTP/1.x

- 手写解析器（`engine/h1/parser.h`）；严格拒绝 CL+TE、重复/非法
  Content-Length、HTTP/1.0 + TE、重复 chunked、混用 CRLF/LF；不支持的 coding
  → 501。
- 响应：一次性 Content-Length；HTTP/1.1 流式 chunked；HTTP/1.0 用
  close-delimited。HTTP/1.0 带 trailer 时保留 Content-Length 并丢弃 trailer。
- `Expect: 100-continue` 惰性发、最多一次。
- handler 返回后 drain 未读 body 以复用连接，上限 256 KiB（与 Go 一致）。
  一次性响应在写头前 drain 未读的 chunked body；超过上限时响应头直接带
  `Connection: close`。流式响应仍在 handler 返回后决定。
- 响应已发出但请求体未读完（早拒 413/400/431、handler 未读 body）时按 Go
  `body.Close`/`closeWriteAndWait` 处理：声明剩余 ≤ `drain_limit_bytes` 先 drain；
  否则 `shutdown_send` half-close 后等待 `rst_avoidance_delay`（默认 500ms）
  再 close，避免 RST 丢弃响应。body 已读完的 `Connection: close` 不等待。
- h1 的响应字节与 WebSocket 101 共用一个写协程串行化。
- 请求/响应头严格性：请求行前多余裸 CR、响应状态行中的裸 CR/控制字节、混用 CRLF/LF
  均拒绝；状态行只接受合法 reason-phrase 字节。
- 流式响应固定长度会被校验：`write_body`/`finish_body` 统计实际字节，短写/超写报错并
  禁止 keep-alive 复用；一次性响应仍走单次 head+body。
- 未读 chunked 请求体在响应头发送前的 pre-drain 中检测到 `max_body_bytes` 超限时回 413；
  若读取先超过 `drain_limit_bytes`（默认 256 KiB）则走 `Connection: close` 路径（可能保留
  handler 响应并关闭连接）。`H1TunnelStream`/deadline fallback 仅按方向取消已 parked 的操作。
- H2c Upgrade 回放请求还校验 TE（仅允许 `trailers`）；WebSocket/101 头写入成功后才标记
  upgraded。
- 响应头序列化会丢弃非法 name/value 与 hop-by-hop 字段。
- 超时按 Go 的绝对 deadline 语义：新连接先受 `read_header_timeout`；keep-alive
  先用 `idle_timeout` 等 `Peek(4)`，4 字节到达后再起算 `read_header_timeout`。
  `read_timeout` 从请求开始（keep-alive 时为首字节到达）覆盖头+body；
  `write_timeout` 从头读完起算，不是每次写重置。`write_byte_timeout` 是 handler
  响应写的独立进度预算（Go 的 h1 没有对应字段，属本库扩展）；错误响应与
  100-continue 只用绝对的 `write_timeout`（与 net/http 一致）。`idle_timeout` /
  `read_header_timeout` 为 0 时分别回退 `read_timeout`（与 Go 一致），负值禁用。
- 升级为 WebSocket 后 HTTP deadline 清除：101 写只受
  `websocket_handshake_timeout`（>0）约束，帧阶段使用
  `websocket_read_timeout` / `websocket_write_timeout`。
- 升级连接在 handler 返回后半关闭发送方向并 drain 对端在途字节（预算
  `rst_avoidance_delay`），避免立即 close 触发 RST 丢弃已写的帧或 Close。

### 5.2 HTTP/2

- 帧层与 HPACK 手写（`engine/h2/`），不依赖 nghttp2。
- 请求在 END_HEADERS 后 dispatch；每流一个协程。
- SETTINGS/PING/RST_STREAM/GOAWAY/WINDOW_UPDATE/CONTINUATION/padding；
  PRIORITY 只作建议（自依赖除外：按 §5.3.1 回 `RST_STREAM(PROTOCOL_ERROR)`，
  idle 流也回，与 Go `resetStream` 一致）；客户端 PUSH_PROMISE 是协议错误。
- 请求字段校验按 RFC 9113 §8.2/§8.3；`host` 与 `:authority` 冲突是流错误。
- 响应 trailers：trailing HEADERS + END_STREAM。
- 超过 `H2Limits::max_body_bytes`：声明 Content-Length 超限在 header 阶段回
  413 + END_STREAM，随后 `RST_STREAM(NO_ERROR)`；未声明且响应头未发送时对超限
  DATA 同样处理；否则 `RST(ENHANCE_YOUR_CALM)`。该拒绝发生在 routing/middleware 之前。
- Rapid Reset：并发 handler 上限 + 排队上限，溢出 GOAWAY(ENHANCE_YOUR_CALM)。
- 收到对端 GOAWAY 时只停止新流，drain `last-stream-id` 以内的在途流后再关闭。
- RFC 8441 extended CONNECT 默认开启；不做 server push。升级握手失败是流错误
  （RFC 9113 §5.4.2）：只对该流发 `RST_STREAM`，不关闭连接、不清空其他流的
  排队输出；若对端完全不读，由连接级 `write_byte_timeout` 收尾。
- PING 等同步控制帧直接在 read loop 内联处理，并每 256 帧 yield 一次，避免
  可读突发形成无界同步协程链。
- 超时按 Go 的 per-stream 语义：`read_timeout` 从流创建起算，到点只让 body
  读返回 `timed_out`，handler 继续运行；`write_timeout` 从流创建起算，到点
  只对该流发 `RST_STREAM(INTERNAL_ERROR)`，后续写优先返回 `timed_out`。`idle_timeout` 只在没有 open
  stream 时计时，PING 不算活动，0 回退 H1 的 idle/read；最后一条流关闭时由
  每连接的 `DeadlineQueue` 启动一次性定时器，稳态读不轮询。连接 writer 使用
  `write_byte_timeout`（每次写出字节重新计时）。首个 SETTINGS 受
  `first_settings_timeout`（默认 2s，net/http 固定值）约束；h2c upgrade 已经
  打开 stream 1 时同样生效，直到收到首帧（必须是 SETTINGS）。
- 防护与清理：CONTINUATION 帧数有界（空帧 flood 触发 `GOAWAY(ENHANCE_YOUR_CALM)`）；
  收到对端 GOAWAY 后拒绝新流；连接 teardown 取消所有活跃 `Request` 并唤醒等待；
  对端 RST/本地 cancel 清理 `pending` 与 body 缓冲并返回连接级 credit；writer 错误
  唤醒 `m_send_ready`；流 reset 唤醒 `wait_out_drained`；`H2Sink::abort()` 对已重置/
  结束的流不再重复发 RST_STREAM；h2 客户端把首帧 END_STREAM 跨 CONTINUATION 保留。

### 5.3 HTTP/3

- 整体在 `SIMPLE_HTTP_ENABLE_HTTP3` 下；帧层/QPACK/请求校验由 nghttp3，
  QUIC 由 ngtcp2；本库只做适配层。
- 服务端每 stream 一个 handler；请求体队列满时停放该流；读取后回补流控。
- 服务端不支持 WebSocket、请求 trailers、100-continue、push；响应 trailers 支持。
- 0-RTT：服务端默认接受；客户端显式 `get_zero_rtt`/`head_zero_rtt`/`allow_zero_rtt`，
  仅 GET/HEAD；被拒绝返回 `ClientErrc::zero_rtt_rejected`，不自动重试。
- 客户端在 nghttp3 创建前收到的流数据按 `kMaxPendingStreamBytes` 有界缓存，
  `ensure_h3` 后按序回放；exchange 已结束时直接归还 stream/connection
  flow-control credit，不静默丢窗口。
- 服务端在 header 段完成、派发 handler 前用 `!handshake_completed()` 标记
  `used_zero_rtt()`。
- QUIC 收发缓冲按 `max_udp_payload_size` 定尺寸；缺
  `quic_transport_parameters` 按 RFC 9001 §8.2 关闭。
- UDP 数据面由 `quic/udp.h`（`QuicUdp` 门面，负责 corosio `udp_socket` 的
  open/bind/wait、能力探测、EAGAIN 重试与 GSO 失败拆包）和 `quic/detail/udp_*.h`
  后端组成：Linux 后端用 `sendmmsg` + `UDP_SEGMENT`、`recvmmsg`（可选 `UDP_GRO`）；
  POSIX 回退逐包 `sendmsg`/`recvmsg`。Connection 依据平台上报的
  `max_gso_segments` 动态决定聚合包数（上限 `kPreferredPacketsPerFlush = 8`），
  协议头不得直接包含 OS socket 头或 `__linux__` 分支（`test/lint_headers.py` 检查）。
- 0-RTT 在 nghttp3 就绪前有 64 KiB 待处理缓冲；已知会误杀 64–256 KiB 的
  合法 0-RTT 上传。
- 响应中的 `te`（及连接特定字段）由 h3 客户端拒绝；请求 trailer 中的禁止字段由
  h3 服务端校验；`exchange()` 在移动 client config 前复制 trace 回调。

### 5.4 WebSocket

- 帧编解码手写（`websocket/frame.h`），transport 无关。
- h2 入站 DATA 经按帧计数的有界 `ByteQueue`；Close 顺序、UTF-8 校验、
  mask key CSPRNG、64 位长度最高位为 0、部分帧 payload 只交付一次。
- 压缩帧在解压前不做 UTF-8 增量校验；空消息不压缩。
- 客户端帧必须 masked；服务端帧不 masked。mask key 来自 `RAND_bytes`。
- 升级前运行 `use()` / group 中间件；中间件可用普通响应短路，未短路才切换协议。
- 本地升级默认同源 Origin 校验（`WebSocketUpgradeOptions::check_origin`）；
  WS 反代使用 `WebSocketReverseProxyTarget::guard`。
- 反代升级前端 h2 extended CONNECT / h1 时，向 h1 上游统一写 `GET`；拒绝响应体与
  头部解析期间不使用 `connect_timeout` 作为读 idle；`handshake_timeout <= 0` 表示无
  握手预算。

### 5.5 TLS / ALPN

- 服务端 TLS 默认最低 1.2（`TlsConfig::min_version`）；1.0/1.1 不允许。
- 服务端握手超时：`TlsConfig::handshake_timeout` 为 0 时按 Go 取
  `H1Limits` 中 `read_header_timeout` / `read_timeout` / `write_timeout`
  的最小正值；显式正值覆盖，负值禁用。
- TCP TLS ALPN 由 `TlsConfig::alpn_http2` 决定：开启时 `h2` + `http/1.1`，
  默认只有 `http/1.1`；QUIC 固定 `h3`。
- mTLS：`TlsConfig::mutual` + `ca_file`。
- 启用 QUIC 时，Server 把实际绑定端口渲染成 Alt-Svc，并写入所有 TCP
  listener 的 h1/h2 响应头。
- OpenSSL 进程级初始化只做一次。

### 5.6 上限默认值

| 项 | 默认 |
|---|---|
| `H1Limits::idle_timeout` | 120 s（keep-alive 等首 4 字节；0 回退 `read_timeout`，负值禁用） |
| `H1Limits::read_header_timeout` | 10 s（0 回退 `read_timeout`，负值禁用） |
| `H1Limits::read_timeout` | 30 s（请求开始起算的绝对 deadline；≤ 0 禁用） |
| `H1Limits::write_timeout` | 0（从头读完起算的绝对 deadline；≤ 0 禁用） |
| `H1Limits::write_byte_timeout` | 30 s（单次写无进展预算；≤ 0 禁用） |
| `H1Limits::websocket_read_timeout` | 30 s（升级后；≤ 0 禁用） |
| `H1Limits::websocket_write_timeout` | 30 s（升级后；≤ 0 禁用） |
| `H1Limits::websocket_handshake_timeout` | 0（无 deadline；正值给 101 写一个新的绝对 deadline；负值禁用） |
| `H1Limits::max_header_bytes` | 64 KiB（431；与 Go `net/http` 一致，额外容忍 4096 字节 bufio 余量） |
| `H1Limits::max_body_bytes` | 64 MiB（413）；0 = 不限 |
| `H1Limits::drain_limit_bytes` | 256 KiB |
| `H1Limits::rst_avoidance_delay` | 500 ms（未读 body 时 half-close 后的等待） |
| `H1Limits::websocket_max_message_bytes` | 16 MiB |
| `H2Limits::idle_timeout` | 120 s（仅无 open stream 时；PING 不算活动；0 回退 H1 idle/read，负值禁用） |
| `H2Limits::read_timeout` | 30 s（每流从创建起算；到点 body 读 `timed_out`；≤ 0 禁用） |
| `H2Limits::write_timeout` | 0（每流从创建起算；到点 `RST_STREAM(INTERNAL_ERROR)`；≤ 0 禁用） |
| `H2Limits::write_byte_timeout` | 30 s（连接 writer 进度预算；≤ 0 禁用） |
| `H2Limits::first_settings_timeout` | 2 s |
| `H2Limits::websocket_read_timeout` | 30 s |
| `H2Limits::websocket_write_timeout` | 30 s |
| `H2Limits::websocket_handshake_timeout` | 0（无 deadline；正值给升级响应一个新的绝对 deadline；负值禁用） |
| `H2Limits::max_concurrent_streams` | 200 |
| `H2Limits::max_frame_size` | 16384 |
| `H2Limits::max_decoder_header_table_size` | 4096（对外宣告的 `SETTINGS_HEADER_TABLE_SIZE`；0 回退 RFC 默认值） |
| `H2Limits::initial_window` | 1 MiB（单流接收窗口；RFC 默认 65535） |
| `H2Limits::initial_connection_window` | 1 MiB（连接级接收窗口，建连时用 WINDOW_UPDATE 扩大；下限 65535） |
| `H2Limits::max_header_list_size` | 64 KiB |
| `H2Limits::max_body_bytes` | 64 MiB |
| `H2Limits::body_queue_frames` | 16 |
| `H2Limits::websocket_compression` | false |
| `H2Limits::websocket_max_message_bytes` | 16 MiB（0 使用默认值） |
| `H3Limits::read_timeout` | 30 s（每流 body；≤ 0 禁用） |
| `H3Limits::write_timeout` | 0（每流响应；≤ 0 禁用） |
| `H3Limits::write_byte_timeout` | 30 s（无 ACK 进展预算；≤ 0 禁用） |
| `H3Limits::max_header_bytes` | 64 KiB |
| `H3Limits::max_body_bytes` | 64 MiB |
| `H3Limits::max_concurrent_streams` | 200 |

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

- `set_languages("c++23")`；依赖来自本地 `xmake-repo` 与 `xmake-requires.lock`
  （corosio/capy 固定 commit）。
- `simple_http` 是 `static` 目标，仅提供 `include/` 与依赖；没有源文件。
- 测试目标都是 `set_default(false)`；`set_rundir(".")`，TLS 路径相对仓库根。
- 裸 `xmake build` 只构建库，不构建测试。
- OTel 适配测试默认不启用：`xmake f --otel=y && xmake build test_otel`；
  `test/run.sh otel`（full tier）会自动启用并拉取 `opentelemetry-cpp`。
- `SIMPLE_HTTP_ENABLE_HTTP3` 只加在需要它的目标（`test_unit`、e2e h3_*、
  `fixture_conformance_server`、`diff_server_cpp`、`diff_client_h3`、
  `diff_0rtt_*`）。
- Unix listener 无编译宏：`test_e2e_unix_socket` 与 `test_unit`（其中的显式包含用例）解析
  `simple_http/server/unix_listener.h`；裸库构建和其他不需要该能力的目标不会解析。

### 6.2 CMake

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

- `simple_http` 是 `INTERFACE` 目标，`cxx_std_23`。
- 依赖：`boost_capy` / `boost_corosio`（导出 `Boost::corosio_openssl` 等）、
  OpenSSL、Threads、ZLIB、Brotli、glaze。
- `SIMPLE_HTTP_ENABLE_HTTP3=ON` 时额外找 ngtcp2/nghttp3 并定义宏。
- CI 做 CMake configure smoke（HTTP/3 选项默认关闭），不构建安装产物；改动 CMake 时要本地验证。

### 6.3 编译宏

| 宏 | 默认 | 作用 |
|---|---|---|
| `SIMPLE_HTTP_ENABLE_HTTP3` | 未定义 | 编入 HTTP/3、QUIC 监听与 h3 客户端 |
| `SIMPLE_HTTP_ENABLE_LOG` | 1 | 日志总开关 |
| `SIMPLE_HTTP_LOG_ACTIVE_LEVEL` | 0 | 编译期最低日志级别 |
| `SIMPLE_HTTP_HAS_GLAZE` | 自动检测 | JSON/OpenAPI/JWT/typed params |
| `SIMPLE_HTTP_HAS_STD_SPAN` | 自动检测（C++20 `__cpp_lib_span`） | `std::span` 或库内 fallback；可设 0/1 覆盖 |
| `SIMPLE_HTTP_HAS_STD_FORMAT` | 自动检测（C++20 `__cpp_lib_format`） | `std::format` 或库内 fallback；可设 0/1 覆盖 |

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
| `unit` | fast | Catch2 单测（983 个 `TEST_CASE`，62,506 条断言） |
| `e2e` | standard | `test/e2e/run.sh` 跑全部 `test_e2e_*` 与 `test_smoke` |
| `openapi` | standard | OAS 3.1 元模式 + 文档/路由契约 + Swagger UI |
| `client-diff` | full | C++ client ↔ Go `net/http` client |
| `server-diff` | full | Go 探针 → C++ server ↔ Go server；含 h2raw/h3raw |
| `0rtt` | full | C++/quic-go 双向 0-RTT 交叉验证 |
| `concurrency` | full | 多客户端/多线程/teardown harness |
| `otel` | full | 可选 OpenTelemetry 适配器测试（`test_otel`；启用 `--otel=y` 并拉取 OTel C++） |
| `conformance` | full | h2spec / h1spec / h3spec / Autobahn |
| `stress` | full | h2load / k6 |

`fast = unit`；`standard = fast + e2e + openapi`；`full = 全部`。

运行器行为：

- 默认位置参数是 `fast`；`--suites a,b` 直接指定；`--jobs` 默认 12；
  `--parallel` 默认 3；构建阶段默认同时编译 5 个单 TU 目标
  （`--build-parallel`）。
- `conformance` 与 `stress` 共用 7788–7792，固定串行 lane。
- `full` 缺外部工具 → 退出码 3；`--allow-skip` 放宽（`--strict-deps` 可强制）。
- 报告在 `.cache/test-run/<timestamp>-<pid>/`；不产出聚合 JSON。

### 7.2 差分测试

- **client-diff**（`test/diff/client/`）：C++ 与 Go 客户端打同一个 Go 参考
  服务端，差异只能来自客户端。组：`basic`、`body`、`policy`、`ws`、`h3`。
- **server-diff**（`test/diff/server/`）：Go 探针分别打 C++ 与 Go 参考服务端。
  组：`routing`、`body`、`semantics`、`middleware`、`framework`、`static`、
  `ws`、`raw`、`h2raw`、`h3raw`。h3raw 用 aioquic 发畸形 h3 字段。
  Go 参考端直接用 `net/http.ServeMux` 的方法+通配符模式与 `http.FileServer`，
  不手写路由/405/Allow；中间件用 `rs/cors`、`unrolled/secure`、
  `gorilla/sessions`、`gorilla/csrf`、`golang-jwt/jwt`、`x/time/rate`。
  路由的 405/Allow 与 net/http 一致；错误体正文不逐字节比较，只比较状态与标准头。
- **0rtt**（`test/diff/0rtt/`）：C++/quic-go 双向互打，覆盖双方开关 0-RTT、
  拒绝与丢包回退。
- 未登记的差异失败；合法差异登记在 `test/diff/known_diffs.json` 并写 RFC 依据。
- 客户端差异默认比较 `version` 与 `framing`；错误按稳定 slug。
- 准入：新增/修改 Go 参考实现也能表达的**外部可观测**行为（状态码、framing、
  路由/中间件、WS 握手、客户端请求语义）至少加一个 diff case；纯内部重构、
  性能、生命周期/并发用 unit/e2e/sanitizer，不为每个改动机械加 diff。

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

端口是脚本契约：7788–7792 不要改；先确认没有遗留
`fixture_conformance_server` 进程，否则 `SO_REUSEPORT` 会把 QUIC 连接表劈开。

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
- ASan/LSan 优先 clang（本机 `/usr/lib/llvm-24`）：GCC 对部分 `capy::task`
  协程帧可能报 LSan 假阳性。手工验证：
  `xmake f -c -o build-asan-clang -m debug --toolchain=llvm --sdk=/usr/lib/llvm-24 --cxxflags="-fsanitize=address,undefined -g -O1" --ldflags="-fsanitize=address,undefined" -y`。
- fuzz 目标：`fuzz_h1`、`fuzz_h2`、`fuzz_ws`、`fuzz_ws_deflate`、
  `fuzz_multipart`、`fuzz_router`（`fuzz_h1_body` 随旧 `Http1Engine` 退役）。
- fuzz 目标必须确定性、无 I/O/网络。

### 7.5 CI

`.github/workflows/ci.yml`：`xmake f -y -m release`，然后：
- `test/run.sh --suites unit,e2e --jobs "$XMAKE_JOBS" --parallel 1`；
- `test/run.sh openapi`；
- 核心差分子集：客户端 `basic,body,policy,ws`，服务端
  `routing,body,semantics,middleware,ws`；
- CMake configure smoke（用 xmake 包目录拼 `CMAKE_PREFIX_PATH`，仅 configure）；
- `test/fuzz/run.sh`（默认 20k 次/目标的 ASan/UBSan 确定性变异 smoke）；
- `python3 test/lint_field_literals.py` 禁止在 `core/http_field.h` 之外重新引入
  HTTP 字段名字面量；
- `python3 test/lint_headers.py` 检查 include 图、分层边界和轻量头约束；
- `./format.sh --check`（venv 中固定 `clang-format==23.1.8`）。

`0rtt` / 完整 `client-diff` / `server-diff` / `concurrency` 和外部
conformance/stress 仍需手工运行。单独的 `sanitizer` job 仅在
`workflow_dispatch` 与每周 `schedule` 上运行 `test/run.sh sanitize asan unit`
（不在 PR CI 中）。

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
- 注释要精简

---

## 9. 需要保持的回归点

以下行为有专门测试；改动相关代码时必须保持。

1. `Body` 的结束/失败不可丢；队列满时不得丢 `finish`/错误。
2. h2 某条流暂停时只暂停该流，`END_STREAM` 记 `finish_pending`。
3. h2 关闭流按 RFC 9113 §5.1 处理；split header block 仍喂 HPACK；
   PRIORITY 自依赖（含 idle 流）回 `RST_STREAM(PROTOCOL_ERROR)`（h2spec 5.3.1/2）。
4. h2 响应 trailers 在 body 排空后发送；早响应归还流控 credit。
5. h1 framing 严格（CL/TE/重复 CL/HTTP/1.0）；空 chunk 是 no-op；
   未完成的流式响应不复用连接。
6. h1 handler 不读 body 时 drain 上限 256 KiB；决定 close 时不得复用，
   且一次性响应的头必须带 `Connection: close`。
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
15. `Server` 成员析构顺序：io_context 先于 router/listeners/runtime 销毁。
16. 客户端 `ClientByteStream` 按值持有具体 flow（`tcp_socket` / `openssl_stream` / `any_stream`）；
    默认路径必须保留具体类型以维持 TLS `cancel()`，自定义 `any_stream` 按值接管，不得越过被指向对象。
17. 超时是 Go 的绝对 deadline 语义：h1 keep-alive 先 `idle_timeout` 等 4 字节，
    再 `read_header_timeout`；`read_timeout` 从请求开始覆盖头+body；
    `write_timeout` 从头读完起算。h2 每流 read/write deadline 互不影响其他流；
    h2 idle 只在无流时计时且 PING 不算活动。`write_byte_timeout` 是独立的
    进度预算，不能退化为绝对 deadline。
18. UNIX listener 必须保持单 acceptor（AF_UNIX 无 SO_REUSEPORT）：worker 0 接受后
    将 native handle 转移给目标 worker；不能用 `reuse_port` 多次绑定同一路径。
    无 TLS/TCP acceptor 的 worker 需要 keep-alive 等待，否则 `io_context::run`
    会立即返回。`unlink_on_stop` 只对已成功 bind 的文件系统路径生效，不删除
    abstract socket 或预先存在的非本 listener socket。实现必须留在
    `server/unix_listener.h`，`server/server.h` 不包含 corosio local-stream 头。
19. Hijack 只支持 HTTP/1.x；响应已开始时先 flush 再接管（Go flush-then-hijack），
    成功后 mark_upgraded、使请求体失效并让 handler 直接写原始字节，引擎不得再补发
    响应头；请求头后缓冲的输入必须通过 HijackedStream 回放。HTTP/2/3 返回
    `operation_not_supported`。
20. `ClientConfig::dial_context` 对齐 Go `Transport.DialContext`：每次新连接收到
    `("tcp", "host:port")`（经代理时是代理地址，IPv6 方括号化）；返回流后 TLS/ALPN、
    CONNECT/SOCKS5、连接池与超时取消都在上层。设置钩子时不得再走 resolver/TCP
    选项；`nullptr` 流视为失败，HTTP/3 不经过该钩子。
21. 流式反代：请求/响应增量转发并受配置上限/反压约束；`base_path` 不二次解码上游 target；
    `modify_response_chunk` 存在时不得沿用上游 Content-Length；客户端 `X-Real-IP` 被过滤；
    `HttpReverseProxy::shutdown()` 不销毁在途 transport（共享所有权）；升级前端 h2 CONNECT
    到 h1 上游必须发出 `GET`。
22. 客户端流式：`method_token`/`host_header` 入口校验；`method_token` 决定 HEAD/framing；
    `request_timeout` 覆盖拨号、h2 会话获取与 ALPN 回退；重复/多层 `Content-Encoding` 不
    部分解码；普通流式拒绝 101 且不回收连接；H2 接收帧上限 16 KiB、跨 CONTINUATION 保留
    END_STREAM、body 阶段失败保留已解析响应头。
23. 输入与输出边界：H1 请求/响应行拒绝裸 CR/控制字节；chunked 在 pre-drain 检测到
    max_body_bytes 超限（且未先超过 drain_limit_bytes）回 413；
    流式响应 Content-Length 短写/超写报错并关闭；multipart 拒绝重复 Content-Disposition
    并对 filename 取 basename；SSE 行边界等于上限时 CR/LF 跨块不误报，最终 chunk 解析成功后
    才结束 observation；OpenAPI JSON 输出合法 UTF-8/有限数字，catch-all `{*rest}` 映射为
    `{rest}`，operationId 文档级唯一，schema 含 `additionalProperties:false`。
24. 服务器可靠性：accept 瞬时错误退避重试；`start()` 失败回滚 QUIC/workers/extensions 并
    捕获所有异常；显式 listener 继承全局；`max_connections`；静态打开逐段 `O_NOFOLLOW`；
    host 路由具体度优先。

25. `core/span.h` / `core/format.h` 探测 `std::span` / `std::format`：标准库缺失时走 fallback，
    `SIMPLE_HTTP_HAS_STD_SPAN` / `SIMPLE_HTTP_HAS_STD_FORMAT` 可强制 0/1；`format` 仅把输出
    等价的标量/字符串交给 `std::format`，流式类型、浮点与宽松占位符语义保持不变。

26. 取消语义：`CancelToken` 仅含取消状态/cause/父子传播/`stop_token` 互操作，不含 values、
    deadline、timer 或 transport；`Request::cancel/abort` 幂等且首个 `CancelReason` 保留；
    handler token（`req.cancel_token/cancelled/cancel_reason/deadline`）与 transport token
    （`transport_stop_token`，sink/body pump 使用）分离；`finish_handler_context()` 以
    `HandlerDone` 取消背景任务但不把正常 exchange 记为 cancelled；H2/H3 peer reset、连接
    teardown 与服务关闭使用对应 `CancelReason`（H1 server stop 映射 `ServerShutdown`，H3
    server stop 区分 `ServerShutdown`；body timeout 映射 `WriteTimeout`）；
    `RequestBuilder::cancel_token/deadline` 与等待协程 token 经 `LinkedStopSource` 合并，
    流 options 的 `cancel_token` 绑定 open + 生命周期，`deadline` 作为绝对预算覆盖 open +
    流生命周期（到期 `timed_out`，外部取消 `operation_canceled`）；反代下游 token/deadline
    级联上游（含 WebSocket 拨号/握手/splice）；`ClientStream/SseStream/WebSocket::cancel()`
    唤醒阻塞 I/O、幂等且不复用连接；`Server::shutdown`/`close` 与
    `Client::close_idle_connections` 保持各自边界；`middleware::timeout()` 设置子 token +
    deadline 并以 `RequestTimeout` 取消 handler token（transport 不受影响，可正常写 504），
    返回时恢复原 token/deadline。
---

## 10. 已知限制与风险

- HTTP/3 服务端不支持 WebSocket、请求 trailers、100-continue、push；
  客户端 h3 不支持代理、请求 trailers、1xx。
- 0-RTT 无重放保护；被拒绝的早期请求不自动重试；服务端票据不跨进程重启。
- `Request::used_zero_rtt()` 基于 ngtcp2 的交付时标志：数据在握手完成后才交付
  （例如 0-RTT 首包丢失后以 1-RTT 重传）会报告 false。
- HTTP/3 的畸形字段由 nghttp3 定夺，与 quic-go 的流级 reset 粒度不同；
  `known_diffs.json` 的 `h3raw.*` 登记了这些差异。
- 客户端 h2c Upgrade 需显式 `HttpVersionPolicy::Http2Upgrade`，仅明文，
  且请求体必须在发请求前就绪。
- 重定向默认跟随 10 次；客户端 h1 有闲置连接池、h2 有持久多流会话；h2 会话
  在 GOAWAY 后不自动重放已发出的请求；只有状态码重试，没有自定义重试谓词。
- `NO_PROXY` 支持 CIDR、`*.domain`/`.domain` 后缀和 `host:port`；`CookieJar`
  不内置 PSL（可注入 `PublicSuffixFn`）。
- 明文 HTTP（含 SSE/stream）经 HTTP 代理走 absolute-form；TLS、h2、WS 走
  CONNECT。
- CORS 不覆盖 WebSocket 升级；Host 路由只作用于 HTTP dispatch。
- 客户端 `open_stream` / `open_sse` 支持 h1/h2；h2 流式默认复用持久多流会话
  （与 `send()` 共用连接，`keep_alive=false` 时每流专用连接）；h3 流式未实现，
  `Http2Upgrade` 不适用于流式；客户端 WebSocket 仅 h1（RFC 8441 客户端未实现）。
- JWT 只验证 HS256/RS256/ES256，`aud` 单字符串，无自动 JWKS 刷新。
- 请求解压默认关闭；只支持单个 gzip/br coding。客户端自动解压默认只 gzip。
- 文件 helper、上传和 streaming multipart 通过 `corosio::stream_file` 异步读写
  （POSIX 后端在 corosio 线程池执行 `preadv`/`pwritev`）；静态文件路由按块流式
  发送，不再整文件读入。启动期 CA/证书读取仍是同步文件 I/O。
- 反向代理为流式（`copy_buffer_bytes` 有界内存，`max_request_body_bytes`/`max_response_body_bytes` 默认 0 不限，需按部署配置）；WebSocket-only 入口仍用 `WebSocketReverseProxyTarget`。
- UNIX-domain socket 服务端通过显式包含 `unix_listener.h` 可选启用：仅覆盖 h1/h2c/WS/TLS（不支持 HTTP/3）；客户端通过 `dial_context` 返回本地流，TLS/代理在钩子之上工作，HTTP/3 使用独立 QUIC 拨号；Windows AF_UNIX 未在 CI 覆盖。
- `Server::shutdown(grace)` / `stop()` 会等待 grace 内已进入 handler 的请求，然后取消仍
  存活的 keep-alive 会话并返回 `timed_out`（`stop()` 忽略返回值）；`close()` 立即强制关闭。
  超过 grace 的 handler 仍可能被 `context.stop()` 强制停止；worker 线程内同步调用会延后并
  返回 `operation_not_permitted`。不要在 worker 线程上销毁 `Server`。
- 启动后修改路由/中间件不受支持：`Server::start()` 冻结路由，之后注册/修改抛 `std::runtime_error`。
- 路径语义与 Go 1.22 ServeMux 的已知差异：尾斜杠模式是精确字面量（不按子树匹配，
  不做 `/dir` → `/dir/` 重定向）；不干净路径内部归一化（`//a` → `/a`）而 Go 是 301，
  `..` 遍历返回 400。`{*rest}`/`{name...}` 可匹配空余量。`route_regex` 仍使用
  `std::regex`（非线性时间引擎）。
- 静态文件 `openat`/`fstat` 路径解析仍同步运行在 event loop 线程上（仅减少系统调用），
  慢盘/NFS 仍可能阻塞同一 worker 的连接；所有符号链接一律拒绝。
- HTTP/1.x Hijack 为 handler 作用域：接管后的原始流不能越过 handler 返回后继续使用（h2/h3 不支持）。
- CMake 仅在 CI 做 configure smoke（不构建/安装产物）；h3 需要显式 `SIMPLE_HTTP_ENABLE_HTTP3=ON`。
- 超时默认值是本库的生产安全值，不是 Go 的默认值（Go 服务端默认全部为 0）。
  需要逐字段对齐 Go 时使用 `H1Limits::go_defaults()` / `H2Limits::go_defaults()`。
  注意 Go 的两个固定行为：h2 `idle_timeout == 0` 会继承 listener 的 H1
  idle/read（`http2.ConfigureServer`，显式关闭用负值）；首个 SETTINGS 始终受
  net/http 固定的 2s 约束，`go_defaults()` 不会关闭它。
- h3 没有 Go `net/http` 的直接对应物，`H3Limits` 的 read/write 字段是
  net/http per-stream 语义的映射，不是逐字段 parity。
- 客户端 `response_header_timeout` 作用于 h1 与 h2（Go 的透明 h2 transport
  通过 `http.Transport.ResponseHeaderTimeout` 生效），并约束流式
  `open_stream` / `open_sse` 的响应头；它从请求体写完起算，不覆盖
  `expect_continue_timeout` 的等待。流式整请求 timeout 用
  `StreamOptions::request_timeout` / `SseOptions::request_timeout`：h1 在每次
  I/O 上执行，h2 transport 用后台 timer 关闭，h3 流式未实现。
- 超时是协作式的：Model A 单线程 executor 上，一个不 `co_await` 的
  CPU-bound handler 会推迟 `DeadlineQueue` 的定时回调；h1 的写 deadline 仍在
  写入口检查，不依赖定时器。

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

# 字段字面量门禁
python3 test/lint_field_literals.py

# 头文件边界门禁；--syntax 逐个自包含编译并打印耗时
python3 test/lint_headers.py
python3 test/lint_headers.py --syntax
```
