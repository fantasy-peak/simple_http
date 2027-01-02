# 公共 API 速查

> 以 `include/` 下头文件源码为准。

## 4.1 Server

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
  `"@"`。无 TLS/TCP acceptor 的 worker 需要 keep-alive 等待，否则 `io_context::run`
  会立即返回；`unlink_on_stop` 只对已成功 bind 的文件系统路径生效（不删 abstract socket
  或预先存在的外部 socket）；实现留在 `unix_listener.h`，`server/server.h` 不包含
  corosio local-stream 头。客户端可用 `dial_context` 拨同一 socket。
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

## 4.2 Handler / Middleware / Router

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
- 路径语义与 Go 1.22 ServeMux 的已知差异：尾斜杠模式是精确字面量（不按子树匹配，
  不做 `/dir` → `/dir/` 重定向）；不干净路径在 dispatch 前内部归一化（`//a` → `/a`，
  Go 是 301），`..` 遍历返回 400；`{*rest}` / `{name...}` 可匹配空余量；`route_regex`
  使用 RE2 `FullMatch`（线性时间；非法或不支持的语法在注册时抛 `runtime_error`；不支持回溯引用/lookaround）。CORS 不覆盖 WebSocket 升级；Host 路由只作用于
  HTTP dispatch。
- 内置中间件（`simple_http::middleware`）：`access_log`、`request_id`、
  `recovery`、`timeout`、`body_limit`、`basic_auth`、`key_auth`、`real_ip`、`clean_path`、
  `strip_prefix`、`redirect_slashes`、`secure_headers`、`cors`
  （或 `server.cors(cfg)`）、`compression`、`request_decompression`、`rate_limit`、
  `session`、`cookie_session`、`csrf`、`etag`、`jwt`、`require_scope`、`require_role`，
  以及 glaze 门控、不在 `middleware/middleware.h` 聚合里的
  `oidc_login`、`require_oidc`（`middleware/auth/oidc.h`）。
- 中间件线程安全：`Middleware` 实例注册后由所有 worker 线程并发调用。无状态或只读
  配置的中间件天然安全；自定义中间件若持有可变状态（计数器、缓存、限流等）必须自行
  同步（mutex / atomic / `thread_local`），或委托给线程安全组件（`RateLimiter`、
  `MemorySessionStore`、线程安全的 `LogSink`）。`Request`/`Response`/`Next` 只在本次
  调用的连接 executor 上使用，不得跨线程或跨请求保存。
- `middleware::cors` 语义对齐 rs/cors：默认 `allow_methods={GET,POST,HEAD}`、
  `allow_headers={accept,content-type,x-requested-with}`；preflight 对 Origin、
  method、headers 全有或全无校验，回显请求的 method/headers；`allow_origin_fn`
  替代 `allow_origins`；`expose_headers` 规范化大小写；`max_age<0` 发 `0`；
  支持 `options_passthrough`/`options_success_status`/`allow_private_network`。
  唯一保留的偏差：空 allowlist 或含 `*` 的 allowlist 与 credentials 同时使用
  时一律 fail-closed（rs/cors 会发 `*` + credentials，浏览器不允许；镜像任意
  Origin 则会放开所有站点的凭据请求）。
- `middleware::csrf`：double-submit，另做 gorilla/csrf 式 Origin/Referer 校验
  （`trusted_origins`）；明文请求跳过 Referer 要求；非安全方法依次从
  header（`header_name`）、urlencoded 表单字段（`form_field`，默认 `_csrf`，
  对齐 Echo/Fiber；gorilla 默认字段名是 `gorilla.csrf.Token`，可配置；读取后
  回放 body，受 `max_form_bytes` 限制；表单读取失败直接拒绝，不走 query 回退）
  与可选 query 参数（`query_param`）取 token。
- `middleware::basic_auth`：保留 `basic_auth(user, password)`（realm
  `restricted`）；`basic_auth(BasicAuthConfig)` 支持 `users`（明文或
  `{SHA256}`/`{SHA512}` base64 摘要，常时间比较）、异步 `validator`、
  `realm`/`charset`、`proxy`（`Proxy-Authorization` + 407）、`skip`、
  `error_handler`（返回 true 表示已写响应）；成功后发布 `BasicAuthIdentity`，
  用 `basic_auth_user(req)` 读取。引擎在响应中保留 handler 设置的
  `Proxy-Authenticate`（RFC 407 需要），反向代理仍按 hop-by-hop 过滤。
- `middleware::key_auth`：`KeyAuthConfig::key_lookup` 使用 Echo 风格
  `<source>:<name>[:<prefix>]` 逗号列表（`header/query/cookie/form`；form
  缓冲并回放 body）；`keys` 常时间比较或异步 `validator(req, key, "source:name")`；
  `optional` 允许缺凭据匿名放行（无效 key 仍 401）；默认 challenge 按 lookup
  推导 `Bearer`/`ApiKey`，RFC 6750 `error="invalid_token"`；支持 `skip`、
  `error_handler`；成功发布 `ApiKeyIdentity{key, source, name}`，
  用 `api_key(req)` 读取。
- `middleware::jwt`：按 RFC 6750 发 challenge——缺凭据/错误 scheme 只发
  `Bearer`，无效 token 发 `error="invalid_token"`，权限不足 403 +
  `error="insufficient_scope"`。`middleware::jwt` 接收 `JwtMiddlewareConfig`
  （`verification = JwtConfig` 加 token 提取/`skip`/`error_handler`/`optional`），
  其中 `JwtConfig` 在 `auth/jwt.h` 只描述验签：全部常见 JWS 算法
  （HS256/384/512、RS256/384/512、PS256/384/512、ES256/384/512、EdDSA）、
  多 issuer/audience（含 `aud` 数组）、`keys`（kid）、`key_resolver`、
  `jwks_url` 惰性刷新（`jwks_ttl`、`jwks_refresh_interval` 冷却；`jwks_fetcher`
  可接 `make_jwks_fetcher(client_config)`，在执行器上创建临时 Client）。
  `verify_async(context, ...)` 与 `async_fetch_jwks_json` 必须在 `context` 的
  executor 上 await（模型 A，不做跨 executor 投递）。
  `JwtClaims` 额外携带 `audiences`、`jti` 与 `raw_payload_json`（自定义 claim
  自行解析）；`claims(req)`/`principal(req)` 由 `middleware/auth/jwt.h` 提供。
  签发用 `auth/jwt.h` 的 `sign_jwt()` / `JwtSigner` / `jwt_claims_to_json()`
  （同一算法集，HMAC secret 或 PEM 私钥）。
- `middleware::session`：在响应头发出前落库，客户端看到响应时即可读到会话；
  流式响应开始后再改会话只能尽力保存。`Session` 支持 `fresh()`、
  `destroy()`（提交时删除 store 条目并清 cookie）、`set_flash()` /
  `take_flash()`；`SessionConfig::domain` 写 Domain 属性。
- `middleware::cookie_session`：无状态加密会话（gorilla CookieStore 对齐），
  AES-256-GCM 封装 `SessionData` + 过期时间，第一把 `keys` 加密、全部 key
  尝试解密以支持轮换（key 必须 32 字节）；同一 `Session` API，
  `skip_empty` 跳过未触碰空会话。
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

## 4.3 提取与校验

```cpp
server.router().route(Method::Post, "/users/{id}",
    extract<Path<UserParams>, Valid<Json<CreateUser>>>(
        [](const UserParams &p, const CreateUser &in, Request &, Response &res)
            -> capy::task<> { ... }));
```

- 提取值按模板参数顺序排在 `Request &` / `Response &` 之前；末尾的 `Request &` /
  `Response &` 可省略（`(values...)`、`(values..., Request &)`、`(values..., Request &, Response &)`）。
- 参数约定：提取值以右值转发；只读值用 `const T&`（零拷贝/移动），需要修改或
  取得所有权用 `T` 按值（move，无深拷贝）；非 const `T&` 不支持，`Request&` /
  `Response&` 始终为可写引用。框架同时接受 `const T&` 与按值 `T` 两种写法。
- 同一次提取最多一个 body extractor（`Json` / `Form` / `TypedMultipart<...>` /
  `Text` / `Bytes` / `Multipart` / `UploadFile<...>` / `StreamingMultipart` /
  `StreamingMultipartLimits<...>` / `UploadFileTo<...>`）。
- 提取器：`Path` / `Query` / `Json` / `Form` / `TypedMultipart<T>` / `Text` /
  `Bytes` / `Multipart` / `UploadFile<"field">` / `StreamingMultipart` /
  `StreamingMultipartLimits<MaxPartBytes, MaxParts>` / `UploadFileTo<"field">` /
  `State` / `Header<T, "Name">` / `Cookie<T, "name">` / `Valid<E>`。
- `Text` 读取整个 body 并要求合法 UTF-8（非法返回 400 `invalid_utf8`）；
  `Bytes` 返回原始字节（可含 NUL/非法 UTF-8）；读取失败 400 `invalid_body`，
  超限 413。两者不依赖 glaze。
- `Multipart` 读取并缓冲整个 body，解析为 `MultipartData`（`field`/`fields` 取
  文本字段，`file`/`files` 取文件部分，`parts()` 返回 `MultipartPart` 列表）；
  `UploadFile<"field">` 返回首个匹配文件部分的 `UploadedFile`（`MultipartPart`
  别名）。两者不依赖 glaze；Content-Type 缺失或非 `multipart/form-data` 返回
  415 `invalid_multipart`，boundary 非法或 body 畸形返回 400 `invalid_multipart`，
  body 读取错误 400/413（`body_limit`/协议 `message_size` → 413），`UploadFile`
  找不到文件部分返回 400 `missing_file`。上限沿用 `parse_multipart` 的
  16 MiB/part、100 parts，超限返回 413 `invalid_multipart`；大文件用
  `StreamingMultipart` 或低层 helper。
- `StreamingMultipart` 是拉取式 multipart 提取器（对齐 axum `Multipart`/`Field`）：
  只校验 Content-Type/boundary，不读 body；handler 按值接收 `MultipartStream`，
  循环 `co_await stream.next_field()` → `Result<std::optional<MultipartField>>`
  （`name()`/`filename()`/`content_type()`/`is_file()`；`nullopt` 表示结束）。
  字段对象提供 `co_await field.chunk()` → `Result<std::optional<std::string>>`
  （`nullopt` 表示当前 part 结束）、`co_await field.bytes()`（读完当前 part）与
  `co_await field.text()`（校验 UTF-8，非法返回 `illegal_byte_sequence`）。
  再次 `next_field()` 自动跳过当前 part 未读完的字节并使旧字段句柄失效（之后
  `chunk()` 等返回 `invalid_argument`）。格式错误/截断返回 `invalid_argument`，
  per-part/part 数量/header 上限及 body 读取超限返回 `message_size`（用
  `body_error_status(ec)` 映射 400/413）。Content-Type 校验失败仍在进入 handler
  前返回 415/400 `invalid_multipart`。
- `StreamingMultipart` 默认 `max_part_bytes=0`、`max_parts=0`（不设额外上限，
  由协议 `max_body_bytes` / `body_limit` 约束）；`StreamingMultipartLimits<
  MaxPartBytes, MaxParts>` 可显式设置，`0` 关闭对应上限。
- `UploadFileTo<"field">` 走流式解析，把首个匹配文件 part 直接异步写入
  `TempFile`（`http/temp_file.h`），不把文件读入内存；匹配文件之后仍会排空并校验
  剩余 multipart body，畸形尾部或缺失结束 boundary 同样返回 400
  `invalid_multipart`。`TempFile` 提供
  `valid()`/`name()`/`filename()`/`content_type()`/`path()`/`size()`、
  协程 `write(string_view)`、`close()`、`commit(destination)`（关闭并移动到目标；
  跨文件系统时先复制到目标目录的临时兄弟文件再重命名；成功后析构不再删除；
  失败/未 commit 时析构自动删除临时文件）。缺失字段返回
  400 `missing_file`，multipart 错误同 StreamingMultipart，临时文件 I/O 失败
  返回 500 `temp_file_error`。
- `Path` / `Query` / `Json` / `Form` 需要 glaze（C++23）。`Path<T>` 的值来自
  路由捕获的原始路径段，不做百分号解码；需要解码时应用自行处理。
  `Path<T>` / `Query<T>` / `Form<T>` 的 `std::optional<U>` 字段可以缺省（缺省为
  `nullopt`，存在但为空串仍视为有值；存在但类型解析失败仍返回 400）。
- 参数绑定扩展（`params.h`）：重复键绑定序列容器（`std::vector`/`deque`/`list`/
  `set`/`unordered_set`；缺失时必需容器为空，`std::optional<C>` 为 `nullopt`）；
  `name[key]=v` 绑定 `std::map`/`std::unordered_map`（Mapped 可为 struct，递归
  `name[key][field]`）；`name[field]=v` 绑定嵌套反射 struct；`name[0]=v` 索引序列。
  存在无法解析的值仍返回 400；单个 JSON 数组/对象值（如 `ids=[1,2]`、
  `user={"name":"a"}`）保持兼容。
- `TypedMultipart<T>`（glaze 门控）：`multipart/form-data` 版的 `Form<T>`。文本
  part 按字段名通过 glaze 反射绑定到 `T`（标量、`std::optional`、重复键序列、
  嵌套 `[field]`/map 规则同参数绑定）；文件 part 按字段名绑定到
  `UploadedFile` / `std::optional<UploadedFile>` / `UploadedFile` 序列字段
  （序列缺省为空，optional 缺省为 `nullopt`）。可套
  `Valid<TypedMultipart<T>>`。缓冲整块 body，限制沿用 `parse_multipart` 的
  16 MiB/part、100 parts 及协议/路由 body 限制；Content-Type 错 415，格式错误、
  缺必需字段/文件或字段解析失败 400 `invalid_multipart`，body 超限或超过解析器
  上限 413 `invalid_multipart`。
  命名避开已有的 `MultipartForm` 编码器类；大文件用 `UploadFileTo` /
  `StreamingMultipart`。
- 校验（`http/validation.h` + `http/validation_rules.h`）：字段用 `glz::schema`
  注解（嵌套 `glaze_json_schema` 或 `glz::json_schema<T>`），`Valid<E>` 调
  `validate<T>()`（glaze 注解 + `Rules<T>`）；无 glaze 可用 `validate_rules<T>()`
  （`Rules<T>` 的 `url` 等 sidecar 规则同样可用）。
  `ValidationResult` 有 `.errors`、`.truncated`、`.ok()`/`has_value()`/`operator bool`、
  `add(path, code, message, params)`、`merge`；`FieldError{path, code, message, params}`。
  `Rules<T>` 提供 `fields`（`rule(&T::field, "name", contains(...), ...)`，支持
  `.code()`/`.message()` 覆盖）与 `schema(value, ctx, out)` 回调。
- `Json<T>` 启用 `error_on_missing_keys`，缺失必填字段 422 `validation_failed`
  （`Details` 中 `required`）；语法/类型错误 400 `invalid_json`。
- `ValidationContext{request, max_errors=100, max_depth=24, max_items=10000}`；
  错误 JSON 形如 `{"path","code","message","params"}`，超出错误上限追加
  `too_many_errors` 标记。错误码稳定：`required`、`length`、`range`、`pattern`、
  `email`、`url`、`ip`、`uuid`、`one_of`、`const`、`min_items`、`max_items`、
  `min_properties`、`max_properties`、`unique_items`、`must_match`、`contains`、
  `does_not_contain`、`credit_card`、`non_control_character`、`invalid_utf8`、
  `format`、`custom` 等。
- `format = uri` / `uri_reference` 按 RFC 3986；`url` 规则按绝对 URL（RFC 3986
  要求 scheme；http/https/ws/wss/ftp/ftps 要求 `//host[:port]` 且 host/port 合法）。
  pattern/regex 使用 RE2；`format = regex` 值长度上限 4096。
- `detail::parse_url` 与客户端重定向解析保持严格 RFC 3986 语义（仅
  http/https/ws/wss、拒绝 userinfo/原始空格/控制字符/反斜杠、保留 authority 与
  path/query 拼写）；percent 编码、表单/query 解码与服务端请求路径规范化使用原有实现。
- `req.set_request_state<T>(...)` / `get_request_state<T>()` / `app_state<T>()`；state 用
  `shared_ptr`，按类型键 last-set-wins。

## 4.4 Request / Body / Response

```cpp
req.method(); method_token(); version(); target(); path(); query();
req.header("host"); headers(); trailers(); cookie("sid"); peer_address();
req.path_param("id"); path_params(); body(); io_context();
req.cancel_token(); req.cancel(); req.cancel(reason); req.abort(); req.cancelled();
req.cancel_reason(); req.deadline(); req.is_websocket(); used_zero_rtt(); app_state<T>();
req.matched_route(); user_context(); set_user_context(...)
req.set_target(...); req.set_path(...); req.set_peer(...);
req.set_body_limit(n); req.body_limit();
```

> `middleware::body_limit(n)` 是 `req.set_body_limit(n)` 的薄封装；
> `Body::set_read_limit()` 也可直接用于测试或自定义读取路径。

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
- `middleware::body_limit(n)` 为当前路由安装单请求 body 读取上限（`n=0` 关闭，
  继续使用协议层 `max_body_bytes`）：设置 `Request::set_body_limit(n)`，`Body::read()` /
  `read_all()` 累计读取超限返回 `message_size`，`Json`/`Form`/`Text`/`Bytes`/
  `Multipart`/`UploadFile`/`StreamingMultipart`/`UploadFileTo` 统一映射为 413；中间件返回时恢复调用前的 limit。它统计的是
  handler 实际读到的字节，若 `request_decompression` 在 chain 中先替换 body reader，
  则计入解压后大小。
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
res.set_cookie(ResponseCookie{.name = "sid", .value = token, .path = "/",
                              .max_age = std::chrono::hours{24}, .secure = true,
                              .http_only = true, .same_site = SameSite::Lax});
res.clear_cookie("sid", "/");
```

- 一个响应只能发一次头；`status()` 只接受 100..599；bodyless 仅 HEAD/204/304。
- `ResponseCookie`（`http/cookie.h`）：`name`/`value`/`path`/`domain`/`max_age`/
  `expires_unix`/`secure`/`http_only`/`same_site`（`SameSite::Unset/Lax/Strict/None`）/
  `partitioned`。`format_set_cookie(cookie)` 返回 `optional<string>` 字段值（顺序：
  Path、Domain、Expires、Max-Age、HttpOnly、Secure、SameSite、Partitioned）；
  `Response::set_cookie(cookie)` 追加 `Set-Cookie`，非法 name/value/属性返回
  `invalid_argument` 且不添加头（失败关闭）；`Response::clear_cookie(name, path, domain)`
  生成空值、`Max-Age=0`、epoch `Expires` 的删除 Cookie。`max_age < 0` 同样立即删除；
  `max_age > 0` 生成 `Expires=now+max_age` 与 `Max-Age`；`expires_unix` 显式指定
  `Expires`（Unix 秒）。`Request::cookie(name)` 仍读取请求 Cookie。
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
  `async_sse_comment` / `async_sse_finish`。SSE 行边界等于上限时 CR/LF 跨块不误报，
  最终 chunk 解析成功后才结束 observation。

## 4.5 WebSocket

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

## 4.6 Client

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
- 服务端请求解压默认关闭（需显式挂 `middleware::request_decompression`），且只支持单个
  gzip/br coding；客户端自动解压默认只 gzip。
- H2 客户端只接受不超过 16 KiB 的帧（公告默认 `SETTINGS_MAX_FRAME_SIZE`），缓冲与
  流式路径都跟踪接收窗口；1xx 回调在 HEADERS 发送前挂接；跨 CONTINUATION 保留首帧
  END_STREAM；一次性上传也受 `write_byte_timeout`/idle 预算约束，body 阶段失败仍返回
  已解析的响应头。
- 空闲连接按 `(scheme, authority, proxy)` 分桶，LIFO 取用、独占；超过
  `max_connections_per_host` 时 FIFO 等待。HTTP/2 每个 key 一个持久会话，
  请求在会话上并发开流。`Client` 绑定单个 executor，池与会话不做线程同步。
- 客户端请求头在序列化处统一校验。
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
  并唤醒等待者（调用时 io_context 应仍在运行；不接管用户持有的活跃 H1/流对象，需调用方
  自行 cancel/close/析构）。
- 重定向：`Referer` 按 net/http `refererForURL`（显式值逐跳保留，https→http 只抑制
  自动推导值）；
  `Authorization`/`Cookie`/`Proxy-Authorization` 按 Go 的 host/子域规则转发
  （忽略 scheme 与端口）；301/302/303 的非 GET/HEAD 转 GET 并清除 body 头。
  默认跟随 10 次；h2 会话在 GOAWAY 后不自动重放已发出的请求；只有状态码重试，没有
  自定义重试谓词。
- 代理：`ProxyConfig{kind=Http|Socks5,...}` + `no_proxy`（CIDR、IP、
  `*.domain`/`.domain`、`host:port`）。明文 HTTP（含 SSE/stream）经 HTTP 代理
  走 absolute-form；TLS、h2、WS 走 CONNECT。
- `CookieJar` 不内置 PSL（可注入 `PublicSuffixFn`），拒绝单标签 Domain 与 IP 字面量。
- h1 池化连接：请求体写失败时给常驻 reader 100ms 让已到达的响应（如早拒
  413）先完成，再报 `broken_pipe`（对齐 Go `persistConn` 的 response/write 竞争）。

## 4.6.1 观测接口（core/observer.h）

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

## 4.6.2 OpenTelemetry 适配（include/simple_http/otel/）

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
- 测试：`test/otel/test_otel.cpp`（含内存 trace/metric/log exporter 注入 provider、
  Go buckets/opt-in metrics/labeler/env/filters、trace fields 关联；
  `xmake f --otel=y` 后 `xmake build test_otel`，或 `test/run.sh otel`）。默认 `xmake build`
  与 `unit` 不拉 OTel。
- 可选 WebSocket connection span 未实现（默认关闭与 Go otelhttp 对齐）；metrics 的流式/缓冲
  精确 duration 截止点与 Go RoundTrip 返回有轻微时序差异；ClientTrace 按 Go 语义阶段而非
  逐帧触发（h2/h3 不产生帧级事件）。

## 4.6.3 OAuth2 / OIDC（glaze 门控）

```cpp
// OAuth2 primitives (auth/oauth2.h): PKCE authorization request + token grants.
auto [ec, req] = oauth2_authorization_request(oauth_cfg, /*use_pkce=*/true, /*include_nonce=*/true);
auto [tok_ec, token] = co_await oauth2_exchange_code(client, oauth_cfg, code, req.code_verifier);
auto [ref_ec, refreshed] = co_await oauth2_refresh_token(client, oauth_cfg, token.refresh_token);
auto [cc_ec, svc_token] = co_await oauth2_client_credentials(client, oauth_cfg);
auto [p_ec, parsed] = parse_oauth2_token_response(status, body, now); // pure parser

// OIDC (auth/oidc.h): discovery, verification, userinfo.
auto [d_ec, discovery] = co_await async_discover_oidc(client, issuer);
OidcVerifier verifier = OidcVerifier::from_discovery(discovery, client_id, make_jwks_fetcher(cc));
auto [v_ec, idc] = co_await verifier.verify_async(*req.io_context(), id_token, expected_nonce);
auto [u_ec, ui] = co_await async_fetch_oidc_userinfo(client, discovery, token.access_token);

// Session-backed login middleware (middleware/auth/oidc.h).
router.use(middleware::session(store, cfg));  // or cookie_session
router.use(middleware::oidc_login(OidcLoginConfig{.discovery = discovery, ...}));
router.route(Method::Get, "/private", {middleware::require_oidc()}, handler);
```

- `oauth2_authorization_request` 生成随机 `state`/`nonce`/PKCE verifier 与
  `code_challenge_method=S256`，校验
  `client_id`/`authorization_endpoint`/`redirect_uri` 非空。
- `OAuth2Config`：`client_id`、`client_secret`、`authorization_endpoint`、
  `token_endpoint`、`redirect_uri`、`scopes`、
  `client_auth`（`Basic` 默认 / `Post`）。授权/令牌端点要求 HTTPS 或
  loopback 明文；`Basic` 模式按 RFC 6749 §2.3.1 先 form-urlencode 再 Base64
  （与 Go `x/oauth2` 一致）；token 请求不跟随重定向、限制响应体 1 MiB
  （head/idle timeout 10s/30s）。`parse_oauth2_token_response` 忽略未知字段，
  优先识别 OAuth `error` JSON（含 HTTP 400 `invalid_grant`），区分 4xx
  `http_client_error` / 5xx `http_error` 与非空 `access_token`，并饱和计算
  `expires_at_unix`；`OAuth2Token::is_expired()`。
- `async_discover_oidc` 请求 `<issuer>/.well-known/openid-configuration`
  （仅 HTTPS 或 loopback 明文）、要求返回 issuer 与请求 issuer 完全一致，且
  discovery 返回的 issuer/授权/令牌/JWKS/userinfo 端点均为 HTTPS 或 loopback；
  `parse_oidc_discovery` 为纯解析入口。
- `OidcVerifier` 强制绑定构造时的 `issuer` / `client_id`（覆盖并清空
  `JwtConfig` 中冲突或额外的 issuer/audience 列表；空值或冲突抛
  `std::invalid_argument`），复用 `JwtVerifier`（exp/aud，JWKS 可远程刷新），
  要求 `sub` 非空、校验 `nonce`（期望 nonce 非空时恒定时间比较）与 `azp`
  （多 audience 时必须存在且等于 client_id；单 audience 时若存在也必须匹配），
  从 payload 提取 `name/email/preferred_username/picture/email_verified`。
  `async_fetch_oidc_userinfo` 带 Bearer token，可选校验 `sub` 等于期望 subject。
- `oidc_login` 拦截 `login_path`（写 `oidc_state`/`oidc_nonce`/`oidc_verifier`/
  `oidc_return_to` 到 session 后 302）、`callback_path`（校验 state，
  换 token、校验 ID token nonce，写 session 身份并 303 跳回仅限本地相对路径的
  return_to；错误 400/401/502）与 `logout_path`（`session->destroy()` 后 303）；
  其余请求把 session 身份发布为 `OidcIdentity`（`oidc_identity(req)`）。
  `store_tokens` 默认 false；`client_config` 用于 token exchange 与 JWKS
  拉取的临时 Client（userinfo 由调用方自己的 `Client` 调用）。回调登录成功会
  `regenerate_id()` 轮换会话 ID（防会话固定）。需要先挂 session/cookie_session；callback 需要
  `req.io_context()`。
- `require_oidc`：无身份时 302 到 `login_path?return_to=<target>`，或
  `json_response=true` 时 401 JSON。

## 4.7 OpenAPI / 数据 / 其他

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
  `extract<...>` 的 handler 同样只接受协程：`capy::task<void>` /
  `capy::task<HttpError>` / `capy::task<JsonResult<T>>`；Router 自身的
  `get`/`post` 等与 `extract<...>` 都拒绝同步 callable。
- multipart：
  - 高层提取器：`extract<Multipart>` → `MultipartData`（`field`/`fields`/`file`/`files`）；
    `extract<UploadFile<"field">>` → `UploadedFile`（`MultipartPart` 别名）；
    `extract<StreamingMultipart>` → `MultipartStream`（拉取式 `next_field`，字段上
    `chunk`/`bytes`/`text`）；`StreamingMultipartLimits<MaxPartBytes, MaxParts>` 可设上限；
    `extract<UploadFileTo<"field">>` → `TempFile`（流式落临时文件 + `commit()`）；
    `extract<TypedMultipart<T>>` → 结构体（文本字段 glaze 绑定 + `UploadedFile` 文件字段）；
  - 服务端整块：`parse_multipart(...)` 解析（`multipart.h`；可选 `std::error_code*`
    区分 `invalid_argument` 畸形与 `message_size` 超限）；`MultipartForm` 是内存编码器；
  - 服务端增量：`MultipartStreamParser` / `read_multipart_stream`；
  - 客户端流式上传：`client/multipart_stream.h` 的 `MultipartStreamWriter`。
  - 参数拒绝 CR/LF/NUL；拒绝重复的 `Content-Disposition`；`filename` 取 basename。
- 上传：`upload.h` 的 `async_read_body_to_file`（corosio 异步文件写入）。
- 文件 I/O：文件 helper、上传和 streaming multipart 通过 `corosio::stream_file` 异步读写
  （POSIX 后端在 corosio 线程池执行 `preadv`/`pwritev`）；启动期 CA/证书读取仍是同步文件 I/O。
- 静态文件：`router.static_files(prefix, root, max_bytes)` 可挂载多个前缀（最长前缀优先）；
  路径解析通过 `openat(O_NOFOLLOW)` 一次完成并复用已打开的 fd（`openat`/`fstat` 仍同步
  运行在 event loop 线程上，慢盘/NFS 可能阻塞同一 worker 的连接）；所有符号链接一律拒绝；
  按块异步流式发送；支持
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
- 会话/安全：`MemorySessionStore` + `middleware::session`；
  `middleware::cookie_session`；`middleware::csrf`；`auth/jwt.h` / `auth/jwks.h` /
  `auth/jwks_fetch.h`（全部常见 JWS 算法、签发/验签、kid 多 key、JWKS 含
  RSA/EC P-256/384/521/OKP Ed25519/Ed448/oct 与 `use`/`key_ops` 过滤，
  `JwtConfig::jwks_url` 自动刷新；`auth/jwks_fetch.h` 提供
  `make_jwks_fetcher()`）；`auth/oauth2.h` / `auth/oidc.h` /
  `middleware/auth/oidc.h`（见 4.6.3）；`TokenBucket` / `RateLimiter` +
  `middleware::rate_limit`。
- 应用状态：`server.state<T>(shared_ptr<T>)` 与 `req.app_state<T>()`；
  `start()` 后冻结，运行期替换被忽略。

---
