# AGENTS.md — simple_http 工程说明

面向参与本工程的 AI / 协作者的工作手册。细节按需查阅 `docs/agents/`（见文末文档地图）。
内容以源码、构建脚本和测试为准；头文件注释、README 或本文与代码冲突时以代码为准并顺手修正文档。

版本：`0.7.0`（`include/simple_http/core/version.h`）。

## 0. 硬约束（必读）

### 并发模型 A（最重要，库与调用者都必须遵守）

- `ServerConfig::worker_threads` 个单线程 `corosio::io_context`，每 worker 一个 acceptor
  （`SO_REUSEPORT` 共享端口）；连接不跨 worker 迁移。
- 一个连接上的全部请求态对象——引擎、sink、handler、`Request`、`Body`、`Response`、
  `WebSocket`、中间件提取值与会话对象——都是 **owner-thread only**，只在该连接的 executor
  线程上执行；调用者不得跨线程调用它们，包括 `Request::cancel()`、`Request::abort()`。
- 需要换线程时，调用者必须显式把工作投递到目标 executor
  （如 `capy::run_async(target.get_executor())(task())`），完成后再回到连接 executor；
  不得依赖库内隐式 hop。
- 库内部不得引入自定义线程池，也不得手写 `io_context::run` 桥接。刻意的跨连接共享仅限
  handler 层（`RateLimiter` 分桶锁、日志 sink 原子替换、`Server` 计数/lifecycle、
  `MemorySessionStore`/`CookieJar` 内部锁）。
- 中间件（`Middleware` 实例）注册后被所有 worker 线程上的请求**并发调用**，不是
  per-connection 对象：注册后须视为不可变；无状态或只读配置天然安全，任何共享可变状态
  （计数器、缓存、token bucket、store）必须自行同步（mutex / atomic / `thread_local`，
  或复用已有线程安全组件）。每次调用收到的 `Request` / `Response` / `Next` 仍只属于当前
  连接 executor，不得保存进中间件成员或跨线程使用；自定义 `LogSink`、`SessionStore`
  等注入接口同样必须线程安全。
- `Client(io_context&, ClientConfig)` 绑定该 context：所有请求及后续 `ClientStream` /
  `SseStream` / `WebSocket` 操作都必须在这一线程上调用；`Client` 不拥有 context，
  池与会话不做线程同步。
- 生命周期：异步任务捕获 `shared_ptr` 或 `this` 时必须保证对象活到任务结束；不要在 handler
  线程上销毁 `Server`；`Server` 成员声明顺序是契约（`m_workers` 最后析构）。
  细节见 [architecture.md](docs/agents/architecture.md)。

### 其他不可违反项

- 异步 API 只有 `capy::task<T>` + `co_await`，没有 completion token 或回调重载；
  不要引入其他 I/O 框架或回调式 API。
- 失败用 `std::error_code`（`Error` / `Result<T...>`）；库内不以异常做控制流；
  客户端失败不抛异常。
- 纯头文件（`include/` 下无 `.cpp`），最低 C++23；入口 `#include <simple_http.h>`
  （不需要 glaze 用 `no_glaze.h`；只用单方向用 `server/server.h` / `client/client.h`）。
- 不在 `core/http_field.h` 之外引入 HTTP 字段名字面量（`python3 test/lint_field_literals.py`）。
- 头文件包含、分层边界与轻量头约束受 `python3 test/lint_headers.py` 门禁约束。
- 路由配置在 `Server::start()` 前完成；`start()` 会冻结路由与 `app_state`，之后修改抛异常。
- 文档门禁：`python3 test/lint_agents_docs.py` 检查 AGENTS.md 长度与文档链接。
  不要把易腐统计数字（测试计数、核对日期）写进文档。

### 易误判点（不存在的 API）

- 没有 `HttpClient` 类、`Client::async_*` 或 token API；客户端入口是
  `client.get(url).send()` / `client.post(...)` / `client.open_stream(...)` /
  `client.open_sse(...)` / `client.open_websocket(...)`。
- 没有 `router.ws` / `Server::ws_route` / `WsHandler`：WebSocket 是普通路由 +
  `WebSocketUpgrade`（`websocket/upgrade.h`）；没有 HTTP/2 / HTTP/3 server push。
- `Response` 没有 `redirect()`；`middleware::conditionals` 不是中间件（用
  `maybe_not_modified(...)`）；`WebSocket` 没有 `enable_write_compression` /
  `set_compression_level`（压缩由 `WebSocketOptions::deflate` 与握手协商决定）。
- HTTP/3 服务端没有 WebSocket、不向 handler 暴露请求 trailers、无 `Expect: 100-continue`；
  客户端 h3 没有代理、请求 trailers、1xx。

## 1. 工程形态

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

能力概览：服务端/客户端支持 HTTP/1.0–1.1、HTTP/2（TLS ALPN 与 h2c），HTTP/3 为可选构建；
WebSocket（服务端 h1/h2、客户端 h1）、SSE、流式 HTTP/WebSocket 反向代理、Hijack（h1）。
完整协议矩阵与协议细节见 [protocols.md](docs/agents/protocols.md)。

## 2. 构建与测试

```sh
# 构建（xmake 为主；裸 xmake build 只构建库，测试目标是 set_default(false)）
xmake f -m release
xmake build -j 12

# 测试唯一入口（fast=unit；standard=unit+e2e+openapi；full=全部）
test/run.sh fast
test/run.sh standard
test/run.sh full
test/run.sh unit '[h2]'        # 过滤单个 suite

# 单测直接跑
xmake build test_unit && xmake run test_unit

# 门禁与格式
python3 test/lint_headers.py
python3 test/lint_field_literals.py
python3 test/lint_agents_docs.py
./format.sh --check
```

改什么跑什么：

- 改协议层/传输层：`conformance` 与 `stress`；涉及 h2/h3/WS 再补 `unit`、`server-diff`。
- 改客户端：`client-diff`（h3 组需 `diff_client_h3` 构建成功）。
- 改 handler/路由：`unit`、`server-diff`、`e2e`。
- 更多套件、差分、sanitizer、fuzz、CI 细节见 [development.md](docs/agents/development.md)。

## 3. 修改约定

- 加新 API/行为：同步更新 `README.md`、`README.zh-CN.md` 与相关 `docs/agents/` 文档；
  在 `test/unit/` 加纯逻辑覆盖，跨实现行为加到 `test/diff/`。
- 新异步操作必须是 `capy::task`；不要在库内部引入其他 I/O 框架、completion token 或线程池。
- 新差异必须登记 `test/diff/known_diffs.json` 并写 RFC 依据。
- 头文件注释与代码不一致时以代码为准并修正。
- 代码风格：`.clang-format`（LLVM，`IndentWidth: 4`，`ColumnLimit: 120`），`./format.sh`；
  遵循 C++ Core Guidelines（RAII、Rule of Zero/Five、`const` 默认、`nullptr`、无裸
  `new`/`delete`、可失败操作返回 `Error`/`Result`、不用异常做控制流、模板加 concepts）；
  新代码沿用现有命名与注释密度，协议行为写清「为什么」，注释精简。
- 文档维护：`AGENTS.md` 只保留每次必读的约束与入口（200 行以内）；细节写进 `docs/agents/`。

## 4. 文档地图（按需加载）

| 文档 | 内容 |
|---|---|
| [docs/agents/architecture.md](docs/agents/architecture.md) | 异步 API 约定、目录结构、编译开销、分层、并发模型 A、反压、生命周期、错误、日志、代码风格细节 |
| [docs/agents/api.md](docs/agents/api.md) | Server / Router / 提取校验 / Request-Response / WebSocket / Client / Observer / OTel / OpenAPI 公共 API 速查 |
| [docs/agents/protocols.md](docs/agents/protocols.md) | 协议矩阵与 h1/h2/h3/WS/TLS 实现要点、各协议默认上限表 |
| [docs/agents/development.md](docs/agents/development.md) | xmake / CMake 构建、编译宏、测试入口、差分/外部一致性/压力/sanitizer/fuzz、CI 与门禁 |
