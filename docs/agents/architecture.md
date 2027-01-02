# 架构与硬约束

> 相关：[构建与测试](development.md)、[公共 API](api.md)、[协议要点](protocols.md)。

## 异步 API 约定

- 每个异步操作返回 `capy::task<T>`，调用方用 `co_await`；没有回调/token 重载。
- 失败用 `std::error_code` 表达。多返回值使用 `Result<T>` / `Result<T, U>`，
  结构化绑定得到 `(ec, value...)`。
- 组合操作直接写协程；不要自定义线程池或手写 `io_context::run` 桥接。
- 库内部不以异常做控制流。handler 抛出 `std::exception` 时由分发层转成 500 /
  关闭连接；客户端失败不抛异常。
- 同步可失败 API 返回 `Error`；启动期配置错误（TLS 材料等）可能抛
  `std::runtime_error`。

## 目录结构

```
include/simple_http.h               伞形头（拉入 glaze）
include/simple_http/
  no_glaze.h  proto.h               轻量聚合头
  auth/{jwt,jwks,jwks_fetch,oauth2,oidc,auth}.h  auth/detail/
  http/  server/  client/  proxy/  websocket/  sse/  middleware/  middleware/auth/
  encoding/  openapi/  otel/  engine/{h1,h2,h3}/  quic/  core/  detail/  proto/
test/
  support/  unit/  e2e/  manual/  fixtures/  diff/{client,server,openapi}/
  external/{conformance,stress}/  sanitizer/  fuzz/  tls_certificates/
  run.py  run.sh  sanitize.py  coverage.sh
```

`build-*`、`.cache/`、`include.bak/`、`v2ray-cpp/`、`repro/`、`bench/`、`bin/`
不是公共接口，不要据此写文档或改代码。

### 编译开销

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
- `http/handler_types.h` 只提供 `Handler` / `Middleware` / `Next` / `RouteGuard` 别名；
  `http/handler.h` 在其上补 handler 结果适配器；`http/header_util.h` 放共享的 header 组合辅助。
  `http/json.h`、`http/extract.h`、`proxy/http.h` / `websocket.h` 与 `middleware/*` 通过
  这些轻量头获取 Handler / Middleware 等词汇，不包含完整的 `http/router.h`，避免重复解析
  Router 的 trie / regex / OpenAPI 实现。
  `core/observer.h` 包含 `proto/headers.h`，回调中可直接访问 `Headers`。
- 中间件在 `middleware/` 下按依赖簇独立成头，认证中间件位于 `middleware/auth/` 下。
  `middleware/middleware.h` 聚合全部非 glaze 中间件（含 `middleware/auth/basic_auth.h`、
  `middleware/auth/key_auth.h`、`session`、`cookie_session`、`csrf` 等）；glaze 门控的
  JWT/OIDC 中间件在 `middleware/auth/jwt.h`、`middleware/auth/oidc.h`，不在
  `middleware.h` 聚合中，所以 `no_glaze.h` 包含 `middleware/middleware.h` 也不会拉入
  glaze；`SIMPLE_HTTP_HAS_GLAZE=0` 下这些头仍可被包含。`server/server.h` 只为
  `Server::cors()` 依赖 `middleware/cors.h`，不间接拉入 zlib/brotli 与其他中间件。
- 认证分层：
  - `auth/` 是传输无关的协议原语层：`jwt.h`（`JwtConfig`/`JwtClaims`/`JwtVerifier`/
    `JwtSigner`/`sign_jwt`）、`jwks.h`、`jwks_fetch.h`、`oauth2.h`、`oidc.h`；
    `auth/auth.h` 是域聚合入口。`auth/` 不得依赖 `http/`、`middleware/`、`server/`、
    `engine/`；`JwksFetcher` 接收 `corosio::io_context&` 而不是 HTTP `Request&`。
  - `auth/detail/` 放协议内部实现（JSON opts、NumericDate、OpenSSL JWS 算法、
    payload 转换、RemoteJwks、OIDC wire 类型），只允许被 `auth/` 包含。
  - `middleware/auth/jwt.h` 只放 `JwtMiddlewareConfig`（`JwtConfig verification` 加
    `token_lookup`/`scheme`/`optional`/`skip`/`error_handler`）、`jwt()`、
    `require_scope`、`require_role` 与 `claims()/principal()`；
    `middleware/auth/oidc.h` 放 `oidc_login`/`require_oidc`。中间件通过
    `req.io_context()` 调用 `verify_async(context, ...)`；`verify_async` 必须在
    `context` 的 executor 上 await（模型 A），`RemoteJwks` 与
    `async_fetch_jwks_json` 不做跨 executor 投递。
  - 跨领域内部共享：`detail/form.h` 放 urlencoded 解析与 body 回放（CSRF 与认证中间件
    共用）；`detail/auth.h` 放 `AuthErrc`、lookup 语法、提取与统一拒绝响应，非 glaze。
- `proto.h` 是轻量模型聚合头，不包含 `encoding/`、`websocket/` 或 `core/glaze_support.h`
  （代码分别依赖 zlib/brotli、OpenSSL/zlib 与 glaze）。内容编码/压缩聚合在
  `encoding/encoding.h`；需要 `SIMPLE_HTTP_HAS_GLAZE` 时显式包含
  `core/glaze_support.h`。
- `core/span.h` / `core/format.h` 探测 `__cpp_lib_span` / `__cpp_lib_format`：标准库提供
  时使用 `std::span` / `std::format`，缺失时使用库内 fallback；可用
  `SIMPLE_HTTP_HAS_STD_SPAN` / `SIMPLE_HTTP_HAS_STD_FORMAT` 设 0/1 强制选择
  （与 `SIMPLE_HTTP_HAS_GLAZE` 同约定）。`format` 仅把输出等价的标量/字符串交给
  `std::format`，流式类型、浮点与宽松占位符语义保持不变。
- 头文件依赖门禁：`python3 test/lint_headers.py` 检查缺失 include、循环依赖与分层边界；
  `python3 test/lint_headers.py --syntax` 基于 `compile_commands.json`（可用
  `xmake project -k compile_commands` 生成）逐个 `-fsyntax-only` 编译全部头并打印耗时，
  同时验证强制 fallback 的 C++20 探针与强制 std 的 C++23 探针；
  `--max-total-seconds` 可把并行总耗时作为基线门限。
- `JsonResult<T>` 在 `json.h`，受 `SIMPLE_HTTP_HAS_GLAZE` 门控；`no_glaze.h`
  不包含它，不会拉入 glaze。
- `detail/` 是内部实现，公共头可以包含，用户代码不应直接包含。

---

## 分层、并发与生命周期

### 分层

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

### 并发模型 A（必须遵守）

- `ServerConfig::worker_threads` 个单线程 `corosio::io_context`，每个 worker
  一个 acceptor，用 `SO_REUSEPORT` 共享端口；连接不会跨 worker 迁移。
- 连接上的引擎、sink、handler、`Body`、`Response`、`WebSocket` 全部只在
  该连接的 executor 上执行。
- 每次请求相关的对象都是 **owner-thread only**：`Request`、`Body`、`Response`、
  `WebSocket`、中间件提取值与会话对象都不能跨线程调用；`Request::cancel()` 同样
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
- 中间件实例（`Middleware`）是跨连接共享的：它在 `start()` 前注册，被所有 worker
  线程的请求并发调用，因此注册后必须视为不可变；任何共享可变状态都须自行同步。
  内置中间件遵守该约定（`TokenBucket`/`RateLimiter` 用 mutex、`MemorySessionStore`
  用 mutex、`request_id` 用 `thread_local` 随机源、日志 sink 原子替换且
  `FileSinkBase` 带锁）；自定义中间件的可变状态以及注入的 `LogSink` / `SessionStore`
  同样必须线程安全。每次调用传入的 `Request` / `Response` / `Next` 仍遵守
  owner-thread only，不得存入中间件成员或交给其他线程。

### 反压与上限

- `Body` 的结束/失败不可丢；队列满时不得丢 `finish`/错误。
- h1 请求体是 pull 模式：handler 不读，socket 就不读。
- h2 请求体按流停放：某条流队列满只暂停该流；`END_STREAM` 记
  `finish_pending`，排空后再结束 body。
- h2 响应输出有本地出站高/低水位预算（生产者在高水位等待）、writer
  `write_byte_timeout` 与 compaction；h3 用未 ACK 的 `out_bytes` 反压。
- WebSocket 的入站数据在 h2 走按帧计数的有界 `ByteQueue`；h1 是 pull 读。
- 所有入口都有上限：`H1Limits`/`H2Limits`/`H3Limits` 的 header/body、
  SSE 行长、multipart part、WebSocket 消息大小。
- 超时是协作式的：模型 A 单线程 executor 上，一个不 `co_await` 的 CPU-bound handler 会
  推迟 `detail::DeadlineQueue`（`detail/deadline_queue.h`）的定时回调；h1 的写 deadline
  仍在写入口检查，不依赖定时器。

### 生命周期与所有权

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

### 错误处理

- 同步可失败 API 返回 `Error`；异步失败通过 `Result<T>` 的 `ec`。
- 协议错误按版本返回 400 / RST_STREAM / GOAWAY / h3 reset；过大请求头 431、
  过大请求体 413。
- handler 抛异常：未开始响应 → 500；已开始 → 关闭连接。
- 客户端失败从不抛异常；连接/超时错误用 `std::errc` 或
  `ClientErrc`（`is_client_error(ec, ...)`）。

### 日志

- `LogSink`（`enabled` + `log`）、`LogRecord`（level/category/source/message/attrs）。
- `set_log_sink` 原子替换；`make_stdout_sink` / `make_stderr_sink`。
- 编译开关：`SIMPLE_HTTP_ENABLE_LOG`（默认 1）、`SIMPLE_HTTP_LOG_ACTIVE_LEVEL`。
- `middleware::access_log()` 输出结构化字段。

## 代码风格

- `.clang-format`：LLVM + `IndentWidth: 4`、`ColumnLimit: 120`。
- `./format.sh` 格式化 `include/` 与 `test/`；`./format.sh --check` 检查。
- 遵循 C++ Core Guidelines：RAII、Rule of Zero/Five、`const` 默认、
  `nullptr`、无裸 `new`/`delete`、可失败操作返回 `Error`/`Result`、
  不用异常做控制流、模板加 concepts。
- 新代码沿用现有命名与注释密度；协议行为写清「为什么」。
- 注释要精简

---
