# 构建、测试与门禁

> 以源码、构建脚本、`test/run.sh` 与 `.github/workflows/ci.yml` 为准。
> 相关：[架构与硬约束](architecture.md)、[公共 API](api.md)、[协议要点](protocols.md)。

## 构建

### xmake（主构建）

```sh
xmake f -m release
xmake build -j 12
```

- `set_languages("c++23")`；依赖来自本地 `xmake-repo` 与 `xmake-requires.lock`
  （corosio/capy 固定 commit）。
- `simple_http` 是 `static` 目标，仅提供 `include/` 与依赖；没有源文件。
- 裸 `xmake build` 只构建库，不构建测试。测试目标都是 `set_default(false)`；
  `set_rundir(".")`，TLS 路径相对仓库根。
- 单测直接跑：`xmake build test_unit && xmake run test_unit`。其他单 TU 目标
  （`fixture_conformance_server`、`diff_server_cpp`、`diff_openapi_server` 等）按需构建。
- OTel 适配测试默认不启用：`xmake f --otel=y && xmake build test_otel`；
  `test/run.sh otel`（full tier）会自动启用并拉取 `opentelemetry-cpp`。
- `SIMPLE_HTTP_ENABLE_HTTP3` 只加在需要它的目标（`test_unit`、e2e h3_*、
  `fixture_conformance_server`、`diff_server_cpp`、`diff_client_h3`、`diff_0rtt_*`）。
- Unix listener 无编译宏：`test_e2e_unix_socket` 与 `test_unit`（其中的显式包含用例）
  解析 `simple_http/server/unix_listener.h`；裸库构建和其他不需要该能力的目标不会解析。

### CMake

```cmake
find_package(simple_http CONFIG REQUIRED)
target_link_libraries(app PRIVATE simple_http::simple_http)
```

- `simple_http` 是 `INTERFACE` 目标，`cxx_std_23`。
- 依赖：`boost_capy` / `boost_corosio`（导出 `Boost::corosio_openssl` 等）、
  OpenSSL、Threads、ZLIB、Brotli、glaze、RE2（含 abseil 传递依赖）。
- `SIMPLE_HTTP_ENABLE_HTTP3=ON` 时额外找 ngtcp2/nghttp3 并定义宏。
- CI 做 CMake configure smoke（HTTP/3 选项默认关闭），不构建安装产物；改动 CMake 时要本地验证。

## 编译宏

| 宏 | 默认 | 作用 |
|---|---|---|
| `SIMPLE_HTTP_ENABLE_HTTP3` | 未定义 | 编入 HTTP/3、QUIC 监听与 h3 客户端 |
| `SIMPLE_HTTP_ENABLE_LOG` | 1 | 日志总开关 |
| `SIMPLE_HTTP_LOG_ACTIVE_LEVEL` | 0 | 编译期最低日志级别 |
| `SIMPLE_HTTP_HAS_GLAZE` | 自动检测 | JSON/OpenAPI/JWT/typed params |
| `SIMPLE_HTTP_HAS_STD_SPAN` | 自动检测（C++20 `__cpp_lib_span`） | `std::span` 或库内 fallback；可设 0/1 覆盖 |
| `SIMPLE_HTTP_HAS_STD_FORMAT` | 自动检测（C++20 `__cpp_lib_format`） | `std::format` 或库内 fallback；可设 0/1 覆盖 |

## 测试入口

`test/run.sh` 是唯一入口：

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
| `unit` | fast | Catch2 单测（`test/unit/`） |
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
  `--parallel` 默认 3；构建阶段默认同时编译 5 个单 TU 目标（`--build-parallel`）。
- `conformance` 与 `stress` 共用 7788–7792，固定串行 lane。
- `full` 缺外部工具 → 退出码 3；`--allow-skip` 放宽（`--strict-deps` 可强制）。
- 报告在 `.cache/test-run/<timestamp>-<pid>/`；不产出聚合 JSON。

## 差分测试

```sh
test/.venv/bin/python test/diff/client/run.py --groups basic,body,policy,ws,h3
test/.venv/bin/python test/diff/server/run.py --groups routing,body,semantics,middleware,framework,static,ws,raw,h2raw,h3raw
test/.venv/bin/python test/diff/openapi/run.py
```

- **client-diff**（`test/diff/client/`）：C++ 与 Go 客户端打同一个 Go 参考
  服务端，差异只能来自客户端。组：`basic`、`body`、`policy`、`ws`、`h3`。
- **server-diff**（`test/diff/server/`）：Go 探针分别打 C++ 与 Go 参考服务端。
  组：`routing`、`body`、`semantics`、`middleware`、`framework`、`auth`、`static`、
  `ws`、`raw`、`h2raw`、`h3raw`。`auth` 组覆盖 BasicAuth（明文/SHA256/SHA512/
  proxy 407）、KeyAuth（header/query/cookie/bearer/optional）、JWT（query/cookie
  查找、HS512、kid 多 key）与加密 Cookie session 往返；Go 参考端用
  `net/http` + `gorilla/sessions` + `golang-jwt/jwt`。h3raw 用 aioquic 发畸形 h3 字段。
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

## 外部一致性与压力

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

## Sanitizer / Coverage / Fuzz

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
  `fuzz_multipart`、`fuzz_router`。
- fuzz 目标必须确定性、无 I/O/网络。

## CI 与门禁

`.github/workflows/ci.yml`：`xmake f -y -m release`，然后：
- `test/run.sh --suites unit,e2e --jobs "$XMAKE_JOBS" --parallel 1`；
- `test/run.sh openapi`；
- 核心差分子集：客户端 `basic,body,policy,ws`，服务端
  `routing,body,semantics,middleware,auth,ws`；
- CMake configure smoke（用 xmake 包目录拼 `CMAKE_PREFIX_PATH`，仅 configure）；
- `test/fuzz/run.sh`（默认 20k 次/目标的 ASan/UBSan 确定性变异 smoke）；
- `python3 test/lint_field_literals.py` 禁止在 `core/http_field.h` 之外重新引入
  HTTP 字段名字面量；
- `python3 test/lint_headers.py` 检查 include 图、分层边界和轻量头约束；
- `./format.sh --check`（venv 中固定 `clang-format==23.1.8`）；
- `python3 test/lint_agents_docs.py` 检查 AGENTS.md 长度与文档链接。

`0rtt` / 完整 `client-diff` / `server-diff` / `concurrency` 和外部
conformance/stress 仍需手工运行。单独的 `sanitizer` job 仅在
`workflow_dispatch` 与每周 `schedule` 上运行 `test/run.sh sanitize asan unit`
（不在 PR CI 中）。Windows AF_UNIX 未在 CI 覆盖。

本地门禁与工具命令：

```sh
./format.sh                    # 格式化 include/ 与 test/
./format.sh --check
python3 test/lint_field_literals.py
python3 test/lint_headers.py
python3 test/lint_headers.py --syntax   # 基于 compile_commands.json 逐个头自包含编译
python3 test/lint_agents_docs.py
```
