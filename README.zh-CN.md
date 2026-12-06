# simple_http

**一个纯头文件、面向 C++23 的 HTTP 服务器与客户端库，基于 Boost.Corosio。**

`simple_http` 在一个与 HTTP 版本无关的请求/响应模型之上，实现了 HTTP/1.0、
HTTP/1.1、HTTP/2（TLS、h2c Upgrade、h2c prior knowledge）、可选的基于 QUIC 的
HTTP/3，以及 WebSocket —— 服务器端与客户端都覆盖。

异步 API 是原生协程：每个操作返回 `capy::task<T>`，调用方用 `co_await` 消费。
没有 completion token、回调或 `asio::awaitable` 重载；失败用
`std::error_code` 表达，多返回值使用 `Result<T>` / `Result<T, U>`。库是纯头文件的：
`include/` 下没有任何 `.cpp` 文件。

- **版本：** 0.9.1
- **许可证：** MIT
- **最低标准：** C++23
- **伞形头：** `#include <simple_http.h>`
- **无 glaze 聚合头：** `#include <simple_http/basic.h>`
- **仅服务端聚合：** `#include <simple_http/server.h>`
- **仅客户端聚合：** `#include <simple_http/client.h>`
- **core + proto 聚合：** `#include <simple_http/proto.h>`

**编译开销：** `<simple_http.h>` 会一并拉入 JSON、OpenAPI、JWT（以及 glaze）。
不需要 typed JSON 时优先用 `<simple_http/basic.h>`：包含 server、client、路由与
中间件，不拉 glaze（解析开销约低 30%）。只需要一侧的翻译单元应包含
`simple_http/server.h` 或 `simple_http/client.h`。`config.h` 不再转出 corosio
伞形头，用到哪些类型就包含对应的 `boost/corosio/...` 头。

---

## 目录

- [为什么选择 simple_http](#为什么选择-simple_http)
- [协议支持](#协议支持)
- [依赖与构建](#依赖与构建)
- [服务端快速开始](#服务端快速开始)
- [客户端快速开始](#客户端快速开始)
- [路由与中间件](#路由与中间件)
- [提取与校验](#提取与校验)
- [请求、响应与 body](#请求响应与-body)
- [WebSocket](#websocket)
- [HTTP/3 与 0-RTT](#http3-与-0-rtt)
- [测试](#测试)
- [已知限制](#已知限制)

---

## 为什么选择 simple_http

- **两端同一套模型。** 服务端请求与客户端请求使用同一个 `Request` 类型；响应
  使用同一个 `Response` 门面。handler 不需要按 HTTP 版本分支。
- **原生协程。** 从 handler、中间件到 WebSocket 与流式 body，全部是
  `capy::task<T>`。服务器拥有 reactor 与 worker 线程，应用代码只需 `co_await`。
- **有界与反压。** 请求头/体上限、HTTP/2 每流流控、响应输出水位线都是设计的
  一部分。
- **单线程连接亲和。** 每个 worker 拥有一个单线程 `corosio::io_context` 与一个
  acceptor（`SO_REUSEPORT` 共享监听端口）；连接在该线程上被接受并服务。引擎、
  sink 与 handler 都在这一线程运行，因此协议路径不需要 mutex。`Request`、
  `Body`、`Response`、`WebSocket` 以及中间件/提取辅助对象只能在连接 executor
  上使用；`Client` 同样绑定到构造时传入的 `io_context`。
- **不用异常做控制流。** 可失败操作返回 `Error` 或 `Result`；客户端失败不抛出。
- **可插拔边界。** DNS 解析、日志、TLS context、会话存储与路由查找都可注入。

## 协议支持

### 服务端

| 能力 | 状态 |
|---|---|
| HTTP/1.0、HTTP/1.1 | 支持 |
| HTTP/2 over TLS（ALPN） | 支持 |
| h2c Upgrade（HTTP/1.1 `Upgrade: h2c`） | 支持 |
| h2c prior knowledge | 支持 |
| HTTP/3 over QUIC | 可选（`SIMPLE_HTTP_ENABLE_HTTP3`） |
| HTTP/3 0-RTT | 支持 |
| WebSocket over HTTP/1.1 | 支持 |
| WebSocket over HTTP/2（RFC 8441） | 支持 |
| WebSocket over HTTP/3 | 不支持 |
| SSE | 支持（`sse_writer.h`） |
| UNIX-domain 监听 | 不支持 |

### 客户端

| 能力 | 状态 |
|---|---|
| HTTP/1.1 | 支持 |
| HTTP/2（ALPN 或 prior knowledge） | 支持 |
| h2c Upgrade | 支持（`HttpVersionPolicy::Http2Upgrade`，仅明文） |
| HTTP/3 | 可选，需显式 `HttpVersionPolicy::Http3` |
| HTTP/3 0-RTT | 支持（`get_0rtt` / `head_0rtt` / `allow_0rtt`，仅 GET/HEAD） |
| WebSocket（ws/wss） | 支持 |
| SSE | 支持（`Client::open_sse`） |
| 流式上传/下载 | 支持 |
| Cookie、重定向、状态码重试、gzip/br | 支持 |
| 出站代理（HTTP CONNECT、SOCKS5） | 支持 |
| 连接池 | HTTP/1.1 按 host 复用空闲连接；h2 每 host 一个持久多流会话；h3 缓存票据 |

## 依赖与构建

- C++23 编译器。
- CMake 或 xmake。
- Boost.Corosio + Boost.Capy（`xmake-repo` 中固定 commit，由 xmake 从源码构建）。
- OpenSSL、zlib、brotli。
- glaze（JSON、OpenAPI、typed 提取、JWT）。
- 可选 HTTP/3：ngtcp2（需 `ENABLE_OPENSSL=ON`）与 nghttp3。

xmake 是主构建：

```sh
xmake f -m release
xmake build -j 12

xmake build test_unit
xmake build fixture_conformance_server
xmake build diff_server_cpp
```

CMake 包模式：

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

CMake 目标需要 `boost_capy` / `boost_corosio` 配置包，以及 OpenSSL、ZLIB、
Brotli、glaze。加 `-DSIMPLE_HTTP_ENABLE_HTTP3=ON` 会引入 ngtcp2/nghttp3 并编译
QUIC 监听。

## 服务端快速开始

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
    // 服务器在自己的 worker 线程上运行。
    server.stop();
    return 0;
}
```

### 明文协议与多监听

```cpp
http::ServerConfig config;
config.listen = corosio::endpoint(corosio::ipv4_address::any(), 8080);
config.h2c = true;      // 嗅探 HTTP/2 preface，否则回退 HTTP/1.1
config.h2_only = false; // true：该端口拒绝非 HTTP/2

config.listeners.push_back(http::TcpListenerConfig{
    .name = "plain",
    .listen = corosio::endpoint(corosio::ipv4_address::any(), 8081),
    .plaintext = http::PlaintextProtocols::Http1,
});
```

### TLS 与 HTTP/3

```cpp
config.tls = http::TlsConfig{
    .certificate_chain_file = "server_cert.pem",
    .private_key_file = "server_key.pem",
    .handshake_timeout = std::chrono::seconds{10}, // <= 0 禁用
};

// HTTP/3（需要 SIMPLE_HTTP_ENABLE_HTTP3）：
config.quic.enable = true;
config.quic.port = 8443;
config.quic.tls.cert_chain_file = "server_cert.pem";
config.quic.tls.private_key_file = "server_key.pem";
```

## 客户端快速开始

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

`Client` 必须比操作活得更久，并绑定到 `context`。客户端默认跟随重定向（最多
10 次）、应用 Cookie、按配置重试 429/503，并自动解压 gzip/br。

## 路由与中间件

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

- `{name}` 匹配一个非空段；末尾 `{*rest}` 捕获剩余路径。GET 同时响应 HEAD。
  已知路径但方法不符时返回 405 + `Allow`，`OPTIONS` 自动 204。
- 内置中间件：`access_log`、`request_id`、`recovery`、`timeout`、`basic_auth`、
  `real_ip`、`clean_path`、`strip_prefix`、`redirect_slashes`、
  `secure_headers`、CORS、`compress`、`decompress_request`、`conditionals`、
  `rate_limit`、`session`、`csrf`、`jwt`、`require_scope`、`require_role`、
  `ws_origin`。
- `route(method, pattern, {middleware...}, handler)` 只包该路由；
  `group(prefix, middleware, registrar)` 嵌套前缀。

## 提取与校验

```cpp
struct UserParams { std::string id; };
struct CreateUser { std::string name; };

server.router().route(http::Method::Post, "/users/{id}",
    http::extract<http::Path<UserParams>, http::Valid<http::Json<CreateUser>>>(
        [](const UserParams &params, CreateUser in, http::Request &, http::Response &res) -> capy::task<> {
            co_await res.send(params.id + ":" + in.name);
        }));
```

提取值按模板参数顺序排在 `Request &` / `Response &` 之前。同一次提取最多一个
body extractor（`Json` / `Form`）。`Path` / `Query` / `Json` / `Form` 需要
glaze。`Validator<T>` 提供 `static ValidationResult validate(const T &)`；
`ValidationResult` 有 `.errors`、`has_value()` 与 `operator bool`。

## 请求、响应与 body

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
co_await res.send("hello");    // 一次性
co_await res.begin();          // 流式
co_await res.write("chunk");
co_await res.finish("last");
res.header("x-trace", "1").trailer("grpc-status", "0");
```

一个响应只发送一个头；`status()` 只接受 100..599。`send()` 自动补 `Date`、
`Server`、`Content-Type`，并剥离 hop-by-hop 字段。trailer 需要流式 framing；
HTTP/1.0 会保留 Content-Length 并丢弃 trailer。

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

// 客户端
auto [ws_ec, ws] = co_await client.open_websocket("ws://127.0.0.1:8080/chat");
```

`read()` 自动重组分片、Ping→Pong、增量 UTF-8 校验并处理关闭握手。服务端支持
HTTP/1.1 Upgrade 与 HTTP/2 extended CONNECT（RFC 8441）；permessage-deflate
需显式开启。

## HTTP/3 与 0-RTT

用 `SIMPLE_HTTP_ENABLE_HTTP3` 构建。服务端设置 `config.quic.enable = true`。
客户端必须按请求显式选择：

```cpp
http::ClientConfig config;
config.default_version = http::HttpVersionPolicy::Http3;

auto [ec, response] = co_await client.get_0rtt("https://example.com/").send();
if (http::is_client_error(ec, http::ClientErrc::zero_rtt_rejected)) {
    // 早期请求被拒绝；不会自动重试。
}
```

0-RTT 仅限 GET/HEAD。服务端的 `Request::used_0rtt()` 只在 header 段先于
handshake 完成时为 true；在 1-RTT 重传的请求报 false。

## 测试

`test/run.sh` 是唯一入口：

```sh
test/run.sh fast        # unit
test/run.sh standard    # unit + e2e + openapi
test/run.sh full        # + client/server/0-RTT diff + conformance + stress
test/run.sh list
test/run.sh doctor
```

| suite | 内容 |
|---|---|
| `unit` | Catch2 单测（412 个用例） |
| `e2e` | HTTP/1、h2、WebSocket、TLS、客户端、h3、代理、静态、helper |
| `openapi` | OAS 3.1 文档与路由契约、Swagger UI |
| `client-diff` / `server-diff` | 与 Go `net/http` 的差分测试 |
| `0rtt` | C++ ↔ quic-go 双向 0-RTT 交叉验证 |
| `concurrency` | 多客户端/多线程 teardown harness |
| `conformance` | h2spec / h1spec / h3spec / Autobahn |
| `stress` | h2load / k6 |

另有：`test/run.sh sanitize asan|tsan|ubsan`、`test/coverage.sh`、
`test/fuzz/run.sh`。

## 已知限制

- HTTP/3 服务端没有 WebSocket、请求 trailers、`Expect: 100-continue` 或
  server push；h3 客户端没有代理、请求 trailers、1xx。
- 0-RTT 无重放保护；被拒绝的早期请求不会自动重试。票据缓存属于单个
  `Client`，不跨进程共享。
- HTTP/3 的畸形字段由 nghttp3 定夺，与 quic-go 的错误粒度不同；差异记录在
  `test/diff/known_diffs.json`。
- 客户端复用空闲 HTTP/1.1 连接（默认每 host 2 条、90s 空闲超时），并为每个
  host 维持一个持久的多流 HTTP/2 会话；h3 会话票据按 origin 缓存。设置
  `keep_alive = false` 可退回每个交换新建连接。
- h2c Upgrade 需显式选择，仅限明文，且请求体必须在发请求前完整就绪。
- `NO_PROXY` 不支持 CIDR/通配；`CookieJar` 不内置 PSL。
- CORS 不覆盖 WebSocket 升级（用 `ws_origin`）；Host 路由只作用于 HTTP
  dispatch。
- JWT 只验证 HS256/RS256/ES256；`aud` 是单字符串；无自动 JWKS 刷新。
- 请求解压默认关闭，只支持单个 gzip/br coding；客户端自动解压默认只 gzip。
- `async_send_file`、`async_read_body_to_file` 与 streaming multipart 文件读取
  使用同步 I/O。
- 反向代理是缓冲式（响应上限 64 MiB）。
- 不支持 UNIX-domain 服务端监听。

## 许可证

MIT。
