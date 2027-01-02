# simple_http

[![CI](https://github.com/fantasy-peak/simple_http/actions/workflows/ci.yml/badge.svg)](https://github.com/fantasy-peak/simple_http/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

基于原生协程的 C++23 HTTP 服务端与客户端库：HTTP/1.1、HTTP/2、HTTP/3、
WebSocket、SSE、路由、中间件、OpenAPI 等。纯头文件，构建在
[Boost.Corosio](https://github.com/cppalliance/corosio) 与 `capy::task`
协程模型之上。

```cpp
router.get("/hello", [](Request &, Response &res) -> Task {
    res.content_type("text/plain");
    co_await res.send("hello\n");
});
```

头文件与编译开销：

- `#include <simple_http.h>`：完整 API（服务端、客户端、OpenAPI、JWT/OAuth2/OIDC）。
- `#include <simple_http/no_glaze.h>`：server + client + 路由/中间件，不拉 glaze。
- `#include <simple_http/auth/jwt.h>` / `<simple_http/auth/oauth2.h>` / `<simple_http/auth/oidc.h>`：
  JWT 签发/验签、OAuth2 与 OIDC 原语；`<simple_http/auth/auth.h>` 为聚合入口。
  对应中间件在 `<simple_http/middleware/auth/jwt.h>` / `<simple_http/middleware/auth/oidc.h>`
  （均依赖 glaze）。
- `#include <simple_http/server/server.h>` / `<simple_http/client/client.h>`：只用一侧时选其一。
- `#include <simple_http/proto.h>`：轻量的版本无关模型与 core 辅助类型
  （编码/压缩聚合在 `<simple_http/encoding/encoding.h>`）。
- `#include <simple_http/client/config.h>`：只引入客户端配置/响应类型，不拉完整客户端实现；
  各模块头文件均保持自包含。
- C++20 工具链缺少 `std::span` / `std::format` 时，`core/span.h` / `core/format.h`
  自动使用库内 fallback（可用 `SIMPLE_HTTP_HAS_STD_SPAN=0` /
  `SIMPLE_HTTP_HAS_STD_FORMAT=0` 强制选择 fallback）。

## 特性

- **原生协程**：每个异步操作都返回 `capy::task<T>`，没有 completion token
  或回调重载。
- **服务端**：HTTP/1.0 与 1.1、HTTP/2（TLS/ALPN）、h2c（prior knowledge 与
  Upgrade）、可选 HTTP/3 over QUIC、WebSocket（HTTP/1.1 与 RFC 8441 HTTP/2）、
  SSE、静态文件、流式 HTTP/WebSocket 反向代理与统一 Upgrade。
- **客户端**：HTTP/1.1 空闲连接池、HTTP/2 持久多流会话、可选 HTTP/3
  （GET/HEAD 0-RTT）、重定向、Cookie、状态码重试、自动 gzip/brotli 解压、
  HTTP 与 SOCKS5 代理。
- **Web 框架**：路径模板、中间件链、类型化提取器、校验器、会话（服务端 +
  加密 Cookie）、CSRF、Basic/API Key/JWT（签发、验签、JWKS 自动刷新）、
  OAuth2/OIDC 登录、限流、CORS、压缩。
- **OpenAPI**：按路由声明生成 OAS 3.1 文档（组件按 C++ 类型名命名，
  `required` 由 nullable 字段推导，schema 注解提供 format/边界/示例），
  可选 Swagger UI。
- **可预期的错误模型**：`std::error_code` + `Result<T...>`；库内部不以异常
  做控制流。
- **一个连接上下文一个线程**：请求路径无锁；对象仅限 owner 线程；
  连接不会在 worker 之间迁移。

## 环境要求

- 支持 C++23 的编译器（GCC 或 Clang）。
- 主要目标是 Linux/POSIX；HTTP/3 仅 Linux。
- [Boost.Corosio](https://github.com/cppalliance/corosio) 与 Boost.Capy
  （由本仓库的 xmake 包固定版本）。
- OpenSSL、zlib、Brotli。
- [RE2](https://github.com/google/re2)：线性时间的路由正则与校验 pattern。
- [glaze](https://github.com/stephenberry/glaze)：JSON、OpenAPI、JWT 与
  类型化参数。
- 可选：ngtcp2 + nghttp3（HTTP/3）。
- xmake；或 CMake ≥ 3.20（使用已安装的包）。

## 快速开始

### 服务端

```cpp
#include <simple_http.h>

int main() {
    simple_http::ServerConfig config;
    config.listen = simple_http::corosio::endpoint(
        simple_http::corosio::ipv4_address::any(), 7788);
    config.worker_threads = 4;
    config.io_backend = simple_http::IoBackend::Epoll; // 或 Uring
    config.thread_pool_size = 1;       // 每 worker 的阻塞文件/DNS 线程数
    config.h2c = true;                 // 明文连接接受 h2c
    config.shutdown_grace = std::chrono::milliseconds{5000};

    simple_http::Server server{config};

    server.router().get("/hello", [](simple_http::Request &, simple_http::Response &res)
                                     -> simple_http::Task {
        res.content_type("text/plain");
        co_await res.send("hello\n");
    });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "启动失败: %s\n", ec.message().c_str());
        return 1;
    }
    server.stop();   // 按 ServerConfig::shutdown_grace 优雅关闭，析构函数也会调用
    // server.shutdown(5s) 返回 Error（仍有请求则 timed_out）；server.close() 立即强制关闭
}
```

路由应在 `start()` 之前配置。`start()` 自己启动 worker 线程，没有
`run()`/`join()`。

#### 明文协议与多监听

```cpp
config.h2c = true;       // 嗅探 HTTP/2 preface，失败回退 HTTP/1.1
config.h2_only = false;  // true：该端口只接受 HTTP/2

config.listeners.push_back(simple_http::TcpListenerConfig{
    .name = "plain",
    .listen = simple_http::corosio::endpoint(
        simple_http::corosio::ipv4_address::any(), 8081),
    .plaintext = simple_http::PlaintextProtocols::Http1,
});
```

每个 listener 可带自己的 `H1Limits`、`H2Limits`、TLS、ALPN 与 socket 钩子。

UNIX domain socket 监听通过显式头文件启用；默认构建不会解析 local-stream 头与
实现：

```cpp
#include <simple_http/server/unix_listener.h>

simple_http::UnixListenerConfig local;
local.path = "/run/app/http.sock";   // Linux abstract socket：'@name' 或以 '\0' 开头
local.plaintext = simple_http::PlaintextProtocols::Both;
local.unlink_existing = true;        // bind 前清理陈旧 socket 文件
server.listen(local);
// 或 server.listen_unix("/run/app/http.sock", local);  // Gin RunUnix 风格
```

单个 acceptor 在 worker 0 上 accept，并把连接分散到所有 worker context
（AF_UNIX 不支持 `SO_REUSEPORT`）。`stop()` 默认删除 socket 文件
（`unlink_on_stop = true`）；abstract socket 不删除。本地 socket 支持
HTTP/1.1、h2c、WebSocket 与 TLS；不支持经它走代理或 HTTP/3。只通过
`listen`/`listen_unix` 配置 Unix listener 且没有显式 `TcpListenerConfig` 时，
不再合成 legacy TCP listener。

#### Hijack（HTTP/1.x）

`simple_http/http/hijack.h` 对齐 Go 的 `http.Hijacker`（仅 HTTP/1.x handler）：

```cpp
#include <simple_http/http/hijack.h>

server.route(Method::Get, "/raw", [](Request &req, Response &res) -> capy::task<> {
    auto [ec, raw] = co_await simple_http::hijack(req, res);
    if (ec) co_return; // HTTP/2/3: operation_not_supported；响应已开始: invalid_argument
    const std::string_view reply = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
    co_await raw->write_some(capy::const_buffer(reply.data(), reply.size()));
});
```

可在响应开始前或开始后调用：已开始的响应会先 flush 缓冲字节（含压缩 sink，
对应 Go 的 flush-then-hijack）。成功后不再自动写任何 HTTP 头，handler 接管原始流，
之后不得再使用 `res`；`req.body()` 失效，读取返回 `operation_not_permitted`。
请求头之后已经缓冲的字节（未读请求体或提前发送的数据）由 `read_some` 按序回放。
`HijackedStream` 还提供 `close()`、`shutdown(send, receive)` 与
`set_read_deadline` / `set_write_deadline` / `set_deadline`（约束后续 I/O）。
与 Go 的差异：流只在 handler 执行期间有效，handler 返回时连接按升级路径
half-close/drain 后关闭，不能把接管连接留到 handler 返回之后。HTTP/2 与
HTTP/3 不支持 Hijacker，返回 `operation_not_supported`。

#### 超时

服务端 deadline 遵循 Go `net/http` 的绝对时间语义：

```cpp
simple_http::H1Limits h1;
h1.idle_timeout = std::chrono::seconds{120};        // keep-alive 等 Peek(4)
h1.read_header_timeout = std::chrono::seconds{10};  // 仅请求头
h1.read_timeout = std::chrono::seconds{30};         // 整个请求（头 + body）
h1.write_timeout = std::chrono::milliseconds{0};    // 响应绝对 deadline（关闭）
h1.write_byte_timeout = std::chrono::seconds{30};   // 单次写无进展预算
// idle/header 为 0 时回退 read_timeout；负值禁用。

simple_http::H2Limits h2;
h2.read_timeout = std::chrono::seconds{30};         // 每流 body 读
h2.write_timeout = std::chrono::milliseconds{0};    // 每流响应，到点 reset
h2.write_byte_timeout = std::chrono::seconds{30};   // 连接 writer 进度
h2.idle_timeout = std::chrono::seconds{120};        // 仅无 open stream 时
```

`H1Limits::go_defaults()` / `H2Limits::go_defaults()` 对齐 `net/http` 的 0
默认值。有两个由 `net/http` 固定的行为：h2 `idle_timeout == 0` 会继承
listener 的 H1 idle/read timeout（显式关闭用负值），首个 SETTINGS 始终受
2s 约束。WebSocket 升级用 `H1Limits/H2Limits::websocket_handshake_timeout`：
正值给升级响应一个**新的**绝对 deadline；0/负值表示无 deadline（gorilla
默认；`net/http` 在 hijack 时清空 HTTP deadline）。帧阶段用
`websocket_read_timeout` / `websocket_write_timeout`。
`Response::set_read_deadline()` / `set_write_deadline()` 对应 Go 的
`ResponseController`；`std::nullopt` 清除 deadline。

#### TLS 与 HTTP/3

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

### 客户端

```cpp
#include <simple_http.h>

simple_http::Task fetch(simple_http::Client &client) {
    auto [ec, response] = co_await client.get("https://example.com/").send();
    if (ec) {
        std::fprintf(stderr, "请求失败: %s\n", ec.message().c_str());
        co_return;
    }
    std::printf("%d, %zu 字节\n", response.status, response.body.size());
}

int main() {
    simple_http::corosio::io_context context{1};
    simple_http::Client client{context};
    simple_http::capy::run_async(context.get_executor())(fetch(client));
    context.run();
}
```

`Client` 绑定一个 `io_context`；所有请求以及后续的流式/SSE/WebSocket 操作都
必须在该线程上调用。关闭池化连接/session 时，请在 context 仍在运行时调用
`client.shutdown()`；只关闭空闲连接用 `client.close_idle_connections()`。
`shutdown()` 不接管或强制取消调用方持有的活跃流，需自行 cancel/close/析构。
取消使用显式 `CancelToken` 与 `Deadline`：handler 内取 `req.cancel_token()` /
`req.deadline()`，通过 `RequestBuilder::cancel_token(token).deadline(deadline)` 或
`RequestOptions`/`StreamOptions`/`SseOptions`/`WebSocketOptions` 的
`cancel_token`/`deadline` 字段传给下游；token 会持续绑定返回的流对象。
外部取消返回 `operation_canceled`，deadline 到期返回 `timed_out`，被中止的
连接不复用。`ClientStream::cancel()` / `SseStream::cancel()` /
`WebSocket::cancel()` 可立即中止活跃流（`WebSocket::close()` 保持优雅关闭）；
反向代理（含 WebSocket 拨号/握手/隧道）会把下游 `req.cancel_token()`（HTTP 上游
同时传 `req.deadline()`）级联到上游请求和流；`middleware::timeout()` 安装子
`CancelToken` 与绝对 deadline，超时以 `RequestTimeout` 取消子 token；transport
token 独立，因此仍能正常写 504。

`ClientConfig::dial_context` 对应 Go `http.Transport.DialContext`：

```cpp
cfg.dial_context = [&ioc](std::string_view network, std::string_view address)
    -> capy::task<Result<ClientByteStream>> {
    // network 为 "tcp"；address 为 "host:port"（经代理时为代理地址）
    corosio::local_stream_socket socket(ioc);
    auto [ep_ec, ep] = corosio::make_local_endpoint("/run/app/http.sock");
    if (ep_ec) co_return Result<ClientByteStream>{ep_ec, ClientByteStream{}};
    auto [ec] = co_await socket.connect(ep);
    co_return Result<ClientByteStream>{
        ec, ec ? ClientByteStream{} : ClientByteStream{std::move(socket)}};
};
```

钩子返回原始字节流；TLS/ALPN、代理 CONNECT/SOCKS5、连接池和超时取消由客户端
在上层处理。设置后跳过默认 resolver/TCP（以及 `resolve`/TCP 选项）。HTTP/3
使用独立 QUIC 拨号，不经过该钩子。URL 仍提供 scheme/host/port 用于 TLS、SNI
与连接池 key。流式、SSE 与 WebSocket 共用该钩子。

响应头已解析、但 body 读取失败（超限、帧错误、提前 EOF、解压失败）时，
`send()` 同时返回 `ec` 和该响应：`status`/`headers` 有效，`body` 可能不完整，
与 Go 的 `resp` + `Body.Read` 错误组合一致。`status == 0` 表示响应头尚未到达；
重定向策略错误仍不返回响应。

重定向与 Go 一致：`Referer` 取自跳转前的 URL（HTTPS→HTTP 仅抑制自动推导值，
显式设置的值逐跳保留）；`Authorization`/`Cookie` 以初始请求主机为基准，在目标
主机相同或为其子域时保留，不比较 scheme 与端口。`RequestBuilder::max_redirects(0)`
可对单次请求禁用重定向，覆盖 `ClientConfig::max_redirects`（`async_fetch_jwks_json`
借此防止 HTTPS JWKS URL 被重定向到明文）。

客户端超时对齐 Go：`ClientConfig::request_timeout` 是
`http.Client.Timeout`（整个交换，含 body），`response_header_timeout` 是
`Transport.ResponseHeaderTimeout`（h1 与透明 h2 都生效，同时约束
`open_stream` / `open_sse` 的响应头；从请求体写完起算，不覆盖
`ExpectContinueTimeout` 的等待），`expect_continue_timeout` 是
`Transport.ExpectContinueTimeout`，`connect_timeout` /
`tls_handshake_timeout` / `idle_connection_timeout` 分别对应拨号、TLS 与
空闲连接池预算。持久 HTTP/2 会话另有 `read_idle_timeout` / `ping_timeout`
（PING 健康检查）与 `write_byte_timeout`（writer 进度）。流式用
`StreamOptions::request_timeout` / `SseOptions::request_timeout` 覆盖整个流；
单次覆盖仍可用 `RequestBuilder::timeout(head, idle)`。
`WebSocketOptions::handshake_timeout` 默认 45s，约束 upgrade 请求 + 101 响应；
帧阶段使用 `read_timeout` / `write_timeout`。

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

升级是 `Response` 的能力，不是路由类型：h1 升级的 method 是 `Get`，h2 RFC 8441
extended CONNECT 是 `Connect`，两者都置 `is_websocket()`。
`WebSocketUpgrade::prepare` 只校验、不写 wire；`PreparedUpgrade::accept_tunnel`
返回字节透明的 `TunnelStream` 供反代使用。`make_websocket_reverse_proxy(target)` 是普通 `Handler`；
`WebSocketReverseProxyTarget::handshake_timeout` 约束 TCP 连接后的 TLS 握手、
upgrade 请求与响应以及拒绝响应体读取，`idle_timeout` 是任一方向流量都会刷新的隧道级空闲预算。

客户端：

```cpp
auto [ec, ws] = co_await client.open_websocket("wss://example.com/chat");
if (!ec) {
    co_await ws->write_text("hi");
}
```

permessage-deflate：客户端用 `WebSocketOptions{.deflate.enabled = true}` 协商；
服务端用 `H1Limits::websocket_compression` / `H2Limits::websocket_compression` 开启。

本地 WS 升级默认校验 `Origin` 与 `Host` 同源（gorilla 语义：缺少 `Origin`
放行）。用 `WebSocketUpgradeOptions::check_origin` 覆盖；WebSocket 反向代理用
`make_websocket_reverse_proxy(target)`。和 Go 的普通 HTTP handler 一样，升级前会先运行 `use()` /
group 中间件；中间件可以用普通响应短路拒绝，未短路才写 101/200。

### 反向代理

`simple_http/proxy/http.h` 提供流式 HTTP 反向代理与统一 Upgrade 处理器
（HTTP/1.1 与 HTTP/2 前端，包括 WebSocket / RFC 8441）。请求体与响应体增量转发，
内存有界且具备端到端反压：

```cpp
#include <simple_http/proxy/http.h>

simple_http::proxy::ProxyConfig cfg;
cfg.target.host = "backend.internal";
cfg.target.port = 8080;
cfg.max_response_body_bytes = 64 * 1024 * 1024; // 0 表示不限

simple_http::proxy::HttpReverseProxy proxy{cfg};
server.router().route_regex(simple_http::Method::Get, "/api/.*", proxy.handler());
// 也可作为兜底（本地路由仍然优先）：
// server.router().fallback(proxy.handler());
```

- `UpstreamTarget` 控制上游 scheme/host/port/`base_path`、TLS（可选 mTLS）、
  HTTP/1.1 或 HTTP/2（`HttpVersionPolicy`）、自定义 `resolve` 与 `dial_context`，
  以及分阶段超时（`connect_timeout`、`tls_handshake_timeout`、
  `response_header_timeout`、`body_idle_timeout`、`write_byte_timeout`、`total_timeout`）。
- 流式参数：`copy_buffer_bytes`、`max_request_body_bytes`、`max_response_body_bytes`、
  `flush_interval`，以及上游连接池（`PoolConfig`：空闲/每主机上限、`enable_http2`、
  `max_inflight_exchanges`、`max_active_tunnels`）。
- 转发与钩子：`ForwardedPolicy::{Rewrite, Append, Preserve}`、`preserve_host` /
  `host_header`、`rewrite_path`、`forward_trailers`、`forward_informational`、
  `rewrite_request`、`modify_response`、`modify_trailers`、`modify_response_chunk`
  与 `error_response`。hop-by-hop 字段、Connection 指定的字段以及客户端传入的
  `X-Real-IP` 会被过滤。
- 升级：`UpgradePolicy::{Forward, Allowlist, Reject}`、`allowed_upgrades`、
  `UpgradeTransport::{Auto, Http1, Http2}`、`upgrade_guard` 与 `upgrade_idle_timeout`。
  来自 HTTP/1.1 或 HTTP/2 extended CONNECT 前端的 WebSocket 升级会以字节透明方式
  隧道到 HTTP/1.1 上游。
- 观测与重试：`ProxyObserver` 生命周期事件、可注入的 `ProxyTransportFactory`
  （`transport_factory`）以及用于陈旧 keep-alive 连接和幂等连接失败重试的
  `RetryPolicy`。响应头发出前的错误映射为 502/504；响应头发出后的失败会中止下游
  连接/流。服务端停止时调用 `proxy.shutdown()` 关闭池化上游连接。

### 路由与中间件

以下代码片段假设 `using namespace simple_http;`。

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

- `{name}` 匹配一个非空段；末尾 `{*rest}`（或 Go 风格 `{name...}`）捕获剩余路径
  （可为空）；`{$}` 作为路径尾锚。模式末尾斜杠是精确字面量段，不按子树匹配。
  GET 同时服务 HEAD。
  已知路径但方法不符（包括 `OPTIONS`）返回 405 + `Allow`；`OPTIONS *`
  作用于整个服务器并返回 200。
- 路由存储在段 trie 中：静态段优先于 `{param}`，`{param}` 优先于 `{*rest}`，
  与注册顺序无关。非法模式与重复的“方法+形状”注册会在启动期抛
  `std::runtime_error`；`Server::start()` 后注册被冻结。与 Go 1.22 ServeMux 不同，
  不干净路径在内部归一化（`//a` -> `/a`），`..` 等遍历返回 400 而非 301 重定向。
- 路由级中间件：`route(method, pattern, {middleware...}, handler)`。
  `middleware::body_limit(n)` 限制单请求 body 累计读取字节数（`n=0` 关闭并沿用协议层
  `max_body_bytes`）；`Body::read()`/`read_all()` 超限返回 `message_size`，body extractor
  统一映射为 413。与请求解压组合时统计解压后的读取字节。
  `group(prefix, middleware, registrar)` 嵌套前缀，registrar 内的 `use()`
  作用域限于该分组。`nest(prefix, router)` / `merge(router)` 组合子路由器（同时合并子路由器的
  OpenAPI 操作，`nest` 自动加前缀），
  `any(pattern, handler)` 注册所有标准方法，`add("PROPFIND", pattern, handler)`
  / `route("PROPFIND", ...)` / `route_regex("REPORT", ...)` 支持自定义方法 token。
  `name("user", Method::Get, "/users/{id}")` 命名已注册路由，
  `url_for("user", {{"id", "7"}})` 生成路径并做百分号编码，`routes()` 返回
  `RouteInfo` 列表用于自省。`RouteGuard`（`route(method, pattern, guard, handler)`
  或 `guard(method, pattern, guard)`）返回 false 时该路由视为未匹配（回落 fallback/404，
  不产生 405）；单纯方法不匹配仍是 405 + `Allow`。
- `static_files` 可挂载多个前缀，匹配最长前缀；符号链接（包括指向 root 内部的）
  一律不跟随。
- 通过 `get` / `post` / `put` / `del` / `patch` / `add` / `route` / `any` 注册的
  handler 必须返回协程：`capy::task<void>`、`capy::task<HttpError>` 或
  `capy::task<JsonResult<T>>`，适配器自动渲染错误与 JSON；同步 callable 不被接受。
- 内置中间件：`access_log`、`request_id`、`recovery`、`timeout`、`body_limit`、
  `basic_auth`、`real_ip`、`clean_path`、`strip_prefix`、`redirect_slashes`、
  `secure_headers`、`cors`（或 `server.cors(cfg)`）、
  `compression`、`request_decompression`、`rate_limit`、`session`、`cookie_session`、`csrf`、
  `key_auth`、`jwt`、`require_scope`、`require_role`、`oidc_login`、`require_oidc`。
- 认证中间件对齐 Go 框架常见形态：`basic_auth` 支持多用户、`{SHA256}`/`{SHA512}`
  摘要、异步 validator、realm/charset、proxy 模式与 skip/error_handler；
  `key_auth` 支持 `header:/query:/cookie:/form:` 查找规格（含 header 前缀）、静态
  key 常时间比较或 validator、optional 与 RFC 6750 challenge；`jwt` 支持
  HS256/384/512、RS/PS256/384/512、ES256/384/512、EdDSA、签发
  `sign_jwt`/`JwtSigner`、多 key/kid、`key_resolver`、`token_lookup` 与
  `jwks_url` 惰性刷新（TTL + 未知 kid + 冷却，`jwks_fetcher` 可用
  `make_jwks_fetcher()`）；`JwtVerifier::verify_async(context, ...)` 与
  `async_fetch_jwks_json` 必须在 `context` 的 executor 上 await（模型 A）；
  `cookie_session` 用 AES-256-GCM 加密整个会话并支持
  密钥轮换；`csrf` 支持 header、urlencoded 表单字段与可配置 query token；
  `auth/oauth2.h`/`auth/oidc.h`/`middleware/auth/oidc.h` 提供 PKCE 授权、token exchange/refresh、
  OIDC discovery、ID token 校验、UserInfo 与 session 登录/回调/登出流程。
- 条件请求不是中间件：handler 调用
  `maybe_not_modified(req, res, etag, last_modified)`，返回 true 时跳过 body。
- `csrf` 对非安全方法另做 gorilla 式 Origin/Referer 校验（`trusted_origins`），
  依次从 header、urlencoded 表单字段（缓冲并回放 body）和可选 query 参数找 token；
  `jwt` 按 RFC 6750 发 challenge；`session`/`cookie_session` 在响应头发出前持久化。

### 提取与校验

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

提取值按模板参数顺序排在 `Request &` / `Response &` 之前；末尾的
`Request &` / `Response &` 可省略（handler 可只接收 `(values...)`、
`(values..., Request &)` 或 `(values..., Request &, Response &)`）；同一次提取最多一个
body extractor（`Json` / `Form` / `TypedMultipart<...>` / `Text` / `Bytes` /
`Multipart` / `UploadFile<...>` / `StreamingMultipart` /
`StreamingMultipartLimits<...>` / `UploadFileTo<...>`）。
提取值以右值转发：只读请用 `const T&`（零拷贝/移动），需要修改或消费所有权请用
`T` 按值（由框架 move，无深拷贝）；非 const `T&` 不支持，`Request&` / `Response&`
永远是可写引用。可用提取器：`Path`、`Query`、`Json`、`Form`、`TypedMultipart<T>`、`Text`、`Bytes`、
`Multipart`、`UploadFile<"field">`、`StreamingMultipart`、
`StreamingMultipartLimits<MaxPartBytes, MaxParts>`、`UploadFileTo<"field">`、
`State`、`Header<T, "Name">`、`Cookie<T, "name">`、`Valid<E>`。
`Path` / `Query` / `Json` / `Form` 需要 glaze；`Text` 读取整个请求体并要求合法
UTF-8，`Bytes` 返回原始字节、不校验 UTF-8；两者都会消费 body（同一次提取最多一个
body extractor），读取失败 400 `invalid_body`，超限 413。`Multipart` 将缓冲的
`multipart/form-data` 请求体解析为 `MultipartData`（`field`/`fields` 取文本字段，
`file`/`files` 取文件部分）；`UploadFile<"field">` 返回首个匹配的 `UploadedFile`
（`MultipartPart` 的别名）。两者不依赖 glaze；Content-Type 非 multipart 返回
415 `invalid_multipart`，multipart 格式错误 400 `invalid_multipart`，缺文件 400
`missing_file`；受 `parse_multipart` 的 16 MiB/part、100 parts 上限及协议/路由 body
限制约束（超过解析器上限返回 413 `invalid_multipart`）。`StreamingMultipart` 是拉取式大文件替代：校验 Content-Type/boundary 后
返回 `MultipartStream`（handler 按值接收）；`co_await stream.next_field()`
（`Result<std::optional<MultipartField>>`）得到字段对象，提供
`name()`/`filename()`/`content_type()`/`is_file()`，并用
`co_await field.chunk()`（`Result<std::optional<std::string>>`，`nullopt` 表示当前
part 结束）、`co_await field.bytes()` 或 `co_await field.text()`（校验 UTF-8，失败
返回 `illegal_byte_sequence`）读取自身数据。再次 `next_field()` 会跳过未读完的
当前 part 并使旧字段句柄失效。`StreamingMultipart` 默认不设额外的 part 大小/
数量上限（协议 `max_body_bytes` 与 `body_limit` 仍约束总 body）；需要显式上限时用
`StreamingMultipartLimits<MaxPartBytes, MaxParts>`（`0` 表示关闭该项）。
`UploadFileTo<"field">` 把首个匹配文件 part 直接流式写入 `TempFile`
（`http/temp_file.h`：`name()`/`filename()`/`content_type()`/`path()`/`size()`/
`write()`/`close()`/`commit(destination)`；目标在另一文件系统上时 commit 先复制到
目标目录的临时兄弟文件再重命名；未 commit 时析构自动删除），临时文件
I/O 失败映射为 500 `temp_file_error`。`UploadFileTo` 还会排空并校验剩余 multipart
body，因此匹配文件之后的畸形 part 或缺失结束 boundary 仍以 400 `invalid_multipart`
失败。格式错误/失效句柄返回 `invalid_argument`，
上限及 body 限制返回 `message_size`（可用 `body_error_status` 映射为 400/413）。
`Path<T>` / `Query<T>` / `Form<T>` 结构体中的 `std::optional<U>` 字段可以缺省（得到
`nullopt`）；存在但类型解析失败仍失败提取，空串视为存在的值。参数绑定还支持：
重复键绑定到 `std::vector` / `std::deque` / `std::list` / `std::set` /
`std::unordered_set`（`?tag=a&tag=b`；缺失时必需容器为空，`std::optional` 容器为
`nullopt`）；`name[key]=value` 绑定 `std::map` / `std::unordered_map`（支持 struct
值递归）；`name[field]=value` 绑定嵌套反射 struct（含 `std::optional` 嵌套）；
`name[0]=a&name[1]=b` 索引序列；容器/映射/struct 也保留单个 JSON 数组/对象值的
兼容写法。
`TypedMultipart<T>` 是 `multipart/form-data` 版的 `Form<T>`：按 part 的字段名用
glaze 反射绑定到 `T` 的文本字段（标量、`std::optional`、重复键序列、嵌套
struct/map 规则同上），文件 part 绑定到 `UploadedFile` /
`std::optional<UploadedFile>` / `UploadedFile` 序列字段；可套
`Valid<TypedMultipart<T>>`。它缓冲整个 body（沿用 `parse_multipart` 的
16 MiB/part、100 parts 上限及协议/路由 body 限制）；Content-Type 错误 415，
格式错误/缺字段/字段解析失败/缺必需文件均为 400 `invalid_multipart`，body
超限或超过解析器上限为 413 `invalid_multipart`。命名为 `TypedMultipart` 以避开已有的内存编码器类 `MultipartForm`；
大文件用 `UploadFileTo` / `StreamingMultipart`。

校验是声明式的：在嵌套的 `glaze_json_schema` 结构体（或 `glz::json_schema<T>`
特化）中用 `glz::schema` 标注字段约束；`Valid<E>` 调用 `validate<T>()` 执行这些
注解与 `Rules<T>` 附带的字段/结构规则，失败返回 422 `validation_failed`，`details`
为 `{"path","code","message","params"}` 的 JSON 数组。请求体（`Json<T>`）启用 glaze
的 `error_on_missing_keys`：缺失非可空字段（除非 `glz::meta<T>::requires_key`
另行指定）返回 422 及 `required` 错误，语法/类型错误仍为 400。字段路径采用点号/
下标形式（`items[0].sku`、`meta[key]`）；长度按 Unicode 码点计数，字符串必须是合法
UTF-8（错误码 `invalid_utf8`）。正则 `pattern` 使用 RE2（线性时间），非法 pattern
按失败关闭处理。`Rules<T>` 提供 `contains`、`does_not_contain`、`must_match`、
`credit_card`、`non_control_character`、`custom` 与 `url`（绝对 URL，RFC 3986）；
`format = uri` 仍按 RFC 3986。无 glaze 构建可用 `validation.h` 中的
`validate_rules<T>()` 仅执行 sidecar 规则。上限（100 条错误、深度 24、集合元素
10000）可通过 `ValidationContext` 配置。

### Typed handler 结果

handler 可以不手写每个错误响应，而是直接返回错误值。`HttpError` 与提取器
共用（`ExtractError` 是它的别名），因此两条路径渲染同一个 `JsonError` 包装：

```cpp
router.get("/users/{id}",
    [&repo](Request &req, Response &) -> capy::task<JsonResult<User>> {
        auto user = co_await repo.find(req.path_param("id"));
        if (!user) co_return HttpError{404, "user_not_found", "no such user"};
        co_return *user; // glaze 序列化为 200 application/json
    });
```

路由 handler 只接受协程：`route`/`get`/`post`/... 可接收 `capy::task<void>`
（自行写响应）、`capy::task<HttpError>`（渲染标准 `JsonError` 包装）与
`capy::task<JsonResult<T>>`（glaze 序列化，受 `SIMPLE_HTTP_HAS_GLAZE` 门控）。
`extract<...>(fn)` 接受同样的协程返回形态，同步 handler 同样不被接受。一旦
`res.started()` 为真，返回错误只能关闭连接。handler 收到 `Response&`，成功与错误路径都可用 `res.header(...)` 设置
响应头；错误路径保留 `WWW-Authenticate`、`Retry-After` 等头，默认渲染器用
`application/json` 替换 `Content-Type`（不追加重复字段）。`JsonResult` 在成功路径
只在 handler 未设置 `Content-Type` 时补 `application/json`。`JsonResult<T>` 位于
`json.h`。

### 请求、响应与 body

```cpp
req.method(); req.method_token(); req.version(); req.target();
req.path(); req.query(); req.header("host"); req.headers(); req.trailers();
req.cookie("sid"); req.path_param("id"); req.peer_address();
req.used_zero_rtt(); req.cancel(); req.cancelled(); req.cancel_token(); req.deadline();

auto [ec, body]   = co_await req.body().read_all();  // Result<std::string>
auto [ec2, chunk] = co_await req.body().read();     // Result<ReadResult>
```

`req.cancel()` 是幂等的，只能在请求所属 executor 上调用；它会取消 handler
`CancelToken`、中止 transport token，并内联执行已安装的 transport cancel handler。需要从其他线程取消时，先把调用
投递到该 executor。

```cpp
res.status(200).content_type("text/plain");
co_await res.send("hello");    // 一次性
co_await res.begin();          // 流式
co_await res.write("chunk");
co_await res.finish("last");
res.header("x-trace", "1").trailer("grpc-status", "0");
res.status(302).header("location", "/new");
res.set_cookie(ResponseCookie{.name = "sid", .value = token, .path = "/",
                              .max_age = std::chrono::hours{24}, .secure = true,
                              .http_only = true, .same_site = SameSite::Lax});
res.clear_cookie("sid", "/");
```

`ResponseCookie`（`http/cookie.h`）按 `Path`、`Domain`、`Expires`、`Max-Age`、
`HttpOnly`、`Secure`、`SameSite`、`Partitioned` 序列化 `Set-Cookie`；
`format_set_cookie` 与 `Response::set_cookie`/`clear_cookie` 校验名称与属性值，
非法时按失败关闭处理（返回 `invalid_argument` 且不添加响应头）。`Request::cookie(name)`
仍负责读取请求 Cookie。

一个响应只能发一次头；`status()` 只接受 100..599。`send()` 自动补
`Date`、`Server`、`Content-Type` 并剥离 hop-by-hop 字段。trailer 需要流式
framing；HTTP/1.0 会丢弃 trailer 并保留 Content-Length。

### SSE

服务端：

```cpp
router.get("/events", [](Request &, Response &res) -> Task {
    if (auto ec = co_await async_sse_begin(res)) co_return;
    for (int i = 0; i < 10; ++i) {
        if (co_await async_sse_event(res, "tick")) break;
    }
    co_await async_sse_finish(res);
});
```

客户端：

```cpp
auto [ec, sse] = co_await client.open_sse("https://example.com/events");
auto [read_ec, event] = co_await sse->read();
```

`open_stream` / `open_sse` 默认 HTTP/1.1；把 `StreamOptions::version` 或
`SseOptions::version` 设为 `HttpVersionPolicy::Http2` 即可走 HTTP/2（TLS 用
ALPN h2，明文用 prior knowledge）。h2 流式默认复用按 origin/代理分桶的持久
多流会话（与 `send()` 共用连接；`keep_alive=false` 时每流专用连接），单流超时
或 reset 只重置该流；流内读写在客户端 context 线程上可并发。
h1 流式在 `keep_alive=true` 时复用空闲流式连接（请求须完整 `finish`、响应正常
读到 EOF 且解码成功、自定界且 keep-alive；`keep_alive=false`、提前销毁、解码
失败、未终止的 chunked 请求如 `Expect: 100-continue` 提前收到最终响应或
`Connection: close` 会关闭连接）。流式池与 `send()` 池共享
`max_connections_per_host` / `max_idle_connections` 上限，空闲连接受
`idle_connection_timeout` 清理；重试共享原 `request_timeout` 预算。

### HTTP/3

以 `SIMPLE_HTTP_ENABLE_HTTP3` 构建，并确保 ngtcp2/nghttp3 可用：

```cpp
#if defined(SIMPLE_HTTP_ENABLE_HTTP3)
config.quic.enable = true;
config.quic.port = 7789;
config.quic.tls.certificate_chain_file = "cert.pem";
config.quic.tls.private_key_file = "key.pem";
#endif
```

客户端需显式选择 `HttpVersionPolicy::Http3`；0-RTT 仅支持 GET/HEAD，使用
`client.get_zero_rtt(url)` / `head_zero_rtt(url)` 或
`RequestBuilder::allow_zero_rtt()`：

```cpp
auto [ec, response] = co_await client.get_zero_rtt("https://example.com/").send();
if (is_client_error(ec, ClientErrc::zero_rtt_rejected)) {
    // 服务端拒绝了早期数据；请求不会自动重试。
}
```

`Request::used_zero_rtt()` 仅在 header 段于握手完成前交付时为 true；以 1-RTT
重传的数据会报告 false。

### 可观测性钩子

核心库提供极薄、可选的观测缝，不引入 OpenTelemetry 依赖或编译宏：

```cpp
struct MyObserver : simple_http::ServerObserver {
    bool on_server_start(simple_http::ServerExchangeInfo &) override { return true; }
    void on_server_finish(const simple_http::ServerExchangeInfo &,
                          const simple_http::ServerExchangeResult &) override {}
};

ServerConfig cfg;
cfg.observer = std::make_shared<MyObserver>();
// 也可按 listener 覆盖：listener.observer = ...
```

- 服务端：`ServerConfig::observer`、`TcpListenerConfig::observer`、`Server::observer(...)`；
  回调在连接所属 executor 上执行，遵循 owner-thread 约束。
- 客户端：`ClientConfig::observer` 按 redirect hop 报告缓冲请求，覆盖内部重试、
  `open_stream` / `open_sse` 流式交换与 WebSocket 握手。
- 显式上下文：`Request::user_context()`，以及 `RequestOptions` / `StreamOptions` /
  `SseOptions` / `WebSocketOptions` 的 `user_context` 字段和
  `RequestBuilder::user_context(...)`；`Request::matched_route()` 给出命中路由模板。
- `wants_body_events() == false` 时不触发 body 事件回调（字节计数仍记录）。
  `on_server_start` / `on_exchange_start` 返回 `false` 可跳过该次交换。
  观察者回调抛出的异常会被隔离。
- 可选 `OpenTelemetry` 适配器（纯头文件、单 TU 实现）：
  - `include/simple_http/otel/otel.h` 是薄的选项/工厂头，不包含任何 OTel 头；业务代码可直接
    include。
  - 在应用的某一个 `.cpp` 中 include `include/simple_http/otel/otel_impl.h`，并由应用自行
    链接 OpenTelemetry C++ SDK；`otel_sdk.h` 可通过 `SdkHandles` 接收已有 `TracerProvider`
    （推荐，便于复用应用自己的 exporter/resource）。
  - 已提供 traces：W3C TraceContext/Baggage 传播、路由命名、filter、公网入口 root+link、
    状态码/错误映射、body 字节属性与消息事件。
  - 已提供对齐 Go `otelhttp` 的 metrics：默认 `http.server.request.duration` /
    `http.client.request.duration`；可独立 opt-in 的 server request/response body size、
    client request body size、`http.client.active_requests` 与 `url.scheme` 指标属性；
    `apply_environment_opt_ins()` 对应 `OTEL_GO_X_HTTP_METRICS_OPTIN` /
    `OTEL_GO_X_HTTP_METRIC_ATTRIBUTES_OPTIN`。通过 `SdkHandles` 注入 `MeterProvider` 导出；
    默认 SDK meter provider 会配置 Go duration buckets，外部 provider 自行控制 views。
  - ClientTrace：`OTelOptions::client_trace(info, ClientTraceEvent)` 在客户端 executor 上报告
    连接阶段（`get_conn`、`got_conn`、`put_idle_conn`、`dns_start/done`、`connect_start/done`、
    `tls_handshake_start/done`、`wrote_headers`、`wrote_request`、`got_first_response_byte`），
    对应 Go `WithClientTrace`；按 HTTP exchange/stream 的语义边界触发一次（H2/H3 同样），不做逐帧事件。
  - Logs 桥接：`runtime->log_sink()` / `make_log_sink()` 返回基于 OTel `LoggerProvider` 的
    `LogSink`（通过 `SdkHandles::logger_provider` 注入外部 provider；默认 provider 使用有界
    `BatchLogRecordProcessor` 并丢弃记录）。在 `access_log` 之前的中间件调用
    `attach_trace_log_fields(req)` 会把 `trace_id`/`span_id`/`trace_flags` 写入请求
    `LogFields`，供 `access_log` 与 `OtelLogSink` 关联；`trace_fields(req)` 可直接读取这些值。
  - OTLP/HTTP 导出是显式可选项：定义 `SIMPLE_HTTP_OTEL_OTLP_HTTP=1` 并链接 OTel OTLP HTTP
    导出器库；否则通过 `otel_sdk.h` 注入 provider。
  - 核心伞形头不包含任何 OTel 头，默认构建不依赖 OTel；详见 `include/simple_http/otel/` 下的适配器头文件。

## 协议支持

| 能力 | 服务端 | 客户端 |
|---|---|---|
| HTTP/1.0 | 支持 | —（只发 1.1） |
| HTTP/1.1 | 支持 | 支持 |
| HTTP/2 over TLS（ALPN） | 支持 | 支持 |
| h2c prior knowledge | 支持 | 支持 |
| h2c Upgrade | 支持 | 支持（`Http2Upgrade`） |
| HTTP/3 over QUIC | 可选 | 可选（显式策略） |
| HTTP/3 0-RTT | 支持 | 支持（GET/HEAD） |
| WebSocket over HTTP/1.1 | 支持 | 支持 |
| WebSocket over HTTP/2（RFC 8441） | 支持 | 未实现 |
| WebSocket over HTTP/3 | 未实现 | 未实现 |
| SSE | helper | `SseStream` |
| UNIX domain socket | 可选（`unix_listener.h`） | 通过 `ClientConfig::dial_context` |
| HTTP/1.x Hijack（`hijack.h`） | 支持（handler 作用域；h2/h3 不支持） | — |
| HTTP/2 / HTTP/3 server push | 未实现 | — |

## 构建

### xmake（主构建）

```sh
xmake f -m release
xmake build -j 12

xmake build test_unit
xmake run test_unit
```

依赖来自仓库内的 `xmake-repo`，版本由 `xmake-requires.lock` 固定。
`simple_http` 是纯头文件的 static 目标：只导出 `include/` 与依赖图，没有
源文件。

测试目标都是 `set_default(false)`；裸 `xmake build` 只构建库。要编译测试，
构建 `test_unit`（或运行 `test/run.sh`）。

### CMake

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

`simple_http` 是要求 C++23 的 `INTERFACE` 目标。HTTP/3 需要
`-DSIMPLE_HTTP_ENABLE_HTTP3=ON`，并提供 ngtcp2/nghttp3。UNIX domain socket
服务端监听通过显式包含 `<simple_http/server/unix_listener.h>` 启用（无需额外依赖或构建
选项）；客户端经 `dial_context` 拨号。

## 测试

唯一入口是 `test/run.sh`：

```sh
test/run.sh fast        # Catch2 单测（940 个用例，61,480 条断言）
test/run.sh standard    # unit + 端到端 + OpenAPI
test/run.sh full        # + 差分、0-RTT、并发、OTel、合规、压力
test/run.sh list
test/run.sh doctor
test/run.sh unit '[h2]'
```

| 套件 | 内容 |
|---|---|
| `unit` | Catch2 纯逻辑测试（940 个用例，61,480 条断言） |
| `e2e` | HTTP/1、h2、WebSocket、TLS、client、h3、proxy、static、helpers |
| `openapi` | OAS 3.1 文档/路由契约与 Swagger UI |
| `client-diff` / `server-diff` | 与 Go `net/http` 及 Go 参考服务端的差分 |
| `0rtt` | C++ ↔ quic-go 0-RTT 交叉验证 |
| `concurrency` | 多客户端/多线程拆卸 harness |
| `otel` | 可选 OpenTelemetry 适配器测试（通过 `--otel=y` 启用） |
| `conformance` | h2spec / h1spec / h3spec / Autobahn |
| `stress` | h2load / k6 |

- **差分测试**：C++ 客户端与 Go `net/http` 对比；C++ 服务端与 Go 参考服务端
  对比；0-RTT 与 quic-go 双向交叉验证。
- **外部套件**：h2spec、h1spec、h3spec、Autobahn、h2load、k6。
- **Sanitizer/覆盖率/fuzz**：`test/run.sh sanitize asan|tsan|ubsan`、
  `test/coverage.sh`、`test/fuzz/run.sh`。

套件矩阵、端口契约与外部工具准备见 [test/README.md](test/README.md)。

## 设计要点

- **并发模型**：`ServerConfig::worker_threads` 个单线程 `io_context` 通过
  `SO_REUSEPORT` 共享监听端口。每个 worker 有自己的阻塞 I/O 线程池
  （`ServerConfig::thread_pool_size`，默认 1），用于 POSIX 文件读取与 DNS
  解析。连接及其引擎、`Request`、`Response`、`Body`、`WebSocket` 整个生命
  周期都在同一个 executor 上。`Request::cancel()` 也只能在请求所属 executor
  上调用。
- **错误处理**：异步操作返回 `Result<T>`，首元素是 `std::error_code`。
  handler 抛异常时转为 500（响应已开始则关闭连接）；客户端失败以值返回。
- **反压**：HTTP/1.1 请求体按需拉取；HTTP/2 只暂停受影响的那条流；
  HTTP/3 以未确认字节数反压；每个解析器都有明确的 header/body/message 上限。

## 状态与限制

版本 `0.7.1`，尚未到 1.0：API 仍可能调整。已知限制包括：

- HTTP/3 服务端不支持 WebSocket、请求 trailers、`Expect: 100-continue` 与
  push；HTTP/3 客户端不支持代理、请求 trailers 与 1xx。
- 0-RTT 无重放保护；被拒绝的早期请求不会自动重试。
- 没有 HTTP/2 / HTTP/3 server push。UNIX domain socket 服务端监听通过 `<simple_http/server/unix_listener.h>` 可选启用；客户端通过 `dial_context` 拨任意流（TLS 与代理在其上层，HTTP/3 使用独立 QUIC 拨号），Windows AF_UNIX 未纳入 CI。
- Hijack（`hijack.h`）仅支持 HTTP/1.x 且是 handler 作用域：原始流不能越过 handler 返回（不同于 Go 可脱离 handler 的 `net.Conn`）。deadline 约束后续 I/O，不中止已阻塞操作；TLS shutdown 仅支持双向。
- `CookieJar` 不内置公共后缀列表（提供可选钩子）。
- 文件 helper、上传、multipart 文件部分与静态文件服务通过 corosio 异步文件
  后端读写；启动期 CA/证书读取仍为同步 I/O。
- CI 对 CMake 只做 configure smoke，不验证构建/安装产物。

## 文档

- [AGENTS.md](AGENTS.md)：协作者工作手册——并发模型 A、硬约束、构建/测试入口。
- [docs/agents/](docs/agents/)：架构、API 速查、协议要点与构建/测试细节，按需查阅。
- [test/README.md](test/README.md)：测试套件、差分框架与外部工具。

## 许可

MIT，见 [LICENSE](LICENSE)。
