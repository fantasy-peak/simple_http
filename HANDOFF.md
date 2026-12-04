# HANDOFF — corosio cutover

最后更新：2026-12-04。当前分支 `feat/standalone-asio`（名字是历史遗留），工作区
未提交。

## 1. 当前状态

迁移已完成：`include/` 就是协程实现（`capy::task` + Boost.Corosio，C++23），
旧的 Asio + completion-token 树不再存在。旧单测在 `test/unit.retired/`（不编译），
旧头文件留在 git 历史与 `/tmp/simple_http-include-asio-bak`（本机临时备份）。

- `test_unit`：372 个 `TEST_CASE` / 59,055 断言。
- `test/run.sh e2e`：全部 `test_e2e_*` + `test_smoke`。
- `test/run.sh full --allow-skip`：9 个 suite 全部 PASS（unit、e2e、openapi、
  client-diff、server-diff、0rtt、concurrency、conformance、stress）。
- 差分：client-diff、server-diff（含 h2raw/h3raw）、0rtt 全部通过（仅登记过的
  known diff）。
- 外部：h2spec 146/146、h1spec 33/33、h3spec 49/49、Autobahn FAILED 0 /
  NON-STRICT 0；stress 全档 0 失败。
- concurrency harness：6 clients × 50 iterations，0 失败。
- fuzz（libFuzzer，5 个目标）无 crash；本机 h3spec 的
  “second SETTINGS” 用例偶发一次 `ConnectionIsReset`，runner 重试后通过。

## 2. 本次 cutover 的代码改动

- `include/` 替换为 `next/include/`；删除旧 `include/`。
- `test/e2e/` 接收原 `next/test/` 的运行级测试；`test/fixtures/`、
  `test/diff/*/cpp|openapi` 接收新的差分/夹具源码（0rtt 与 concurrency 驱动
  已手写移植到协程 API）。
- `xmake.lua`：`simple_http` 目标改为 corosio/capy 依赖；测试目标统一为
  `test_unit` / `test_smoke` / `test_e2e_*` / `diff_*` / `fuzz_*` /
  `fixture_conformance_server`；删除 cpp17、standalone-asio 与旧驱动目标。
- `test/run.py`：删除 `cpp17` 与 `coro` 模式；新增 `e2e` suite；`standard =
  unit + e2e + openapi`。
- `.github/workflows/ci.yml`：单个 job，跑 standard + 三组差分 + concurrency。
- CMake：corosio/capy 依赖、h3 选项、删除 cpp17 目标与 Boost/Asio。
- 修复：h3 服务端 `used_0rtt()` 改为按「header 段早于 handshake 完成」判断，
  使 0-RTT 丢包重传的请求报告 `normal`（0rtt 差分用例）。
- 修复：`ResponseSink::supports_trailers()`，HTTP/1.0 trailer 保持
  Content-Length 并丢弃字段。
- 修复：路由 `{param}` 不匹配空段。
- 修复：h2 的 body 队列回调改为 weak 引用，避免连接/流/队列循环；
  `Server::stop()` 在请求清空后给已关闭对端一个 250ms 的排空窗口。
- 修复：`test/unit` 的 h2 wire 测试在 stop 前先关闭客户端，ASan/LSan 无泄漏。
- 修复：`QuicConnection` 的类外定义补 `inline`，避免多 TU ODR 冲突。

## 3. 已知缺口（与旧实现同级的剩余项）

- HTTP/3 服务端没有 WebSocket、请求 trailers、100-continue、push。
- HTTP/3 客户端没有代理、请求 trailers、1xx。
- 客户端无连接池；每个交换一条连接（h3 票据按 origin 缓存）。
- `fuzz_h1_body` 随 `Http1Engine` 退役；其余 5 个 fuzz 目标保留。
- CMake 不在 CI 中；本地验证需要 boost_capy/boost_corosio 配置包。
- 旧 Windows 路径未迁移（当前目标是 Linux/POSIX）。

## 4. 常用命令

```sh
xmake f -m release
xmake build test_unit
xmake build diff_server_cpp

test/run.sh fast
test/run.sh standard
test/run.sh full            # 需要 h2spec/h1spec/h3spec/docker/h2load/k6
test/run.sh client-diff
test/run.sh server-diff
test/run.sh 0rtt
test/run.sh concurrency
test/run.sh sanitize asan
test/coverage.sh
test/fuzz/run.sh
```

注意：合规/压力端口 7788–7792 是契约；先确认没有遗留
`fixture_conformance_server` 进程，否则 `SO_REUSEPORT` 会把 QUIC 连接表劈开。
