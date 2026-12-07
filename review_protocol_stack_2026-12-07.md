# simple_http 协议栈审查问题清单（2026-12-07）

- **范围**：服务端 HTTP/1.x、HTTP/2、HTTP/3、WebSocket（h1 Upgrade + h2 extended CONNECT），客户端（h1/h2/h3、流式、WS 握手）。
- **方法**：5 个子系统并行只读静态审阅；全部 HIGH 与关键 MEDIUM 已逐条对照源码复核。未修改代码，未运行构建/测试。
- **排除项**：`AGENTS.md` §10 已登记的限制（h3 不支持 WS/请求 trailers/100-cookie/push、0-RTT 无重放保护、h2 GOAWAY 后不重放等）不计入缺陷；owner-thread、pull body、单 executor 等有意设计不作为问题。
- **结论**：未确认内存安全类 CRITICAL（越界/UAF/数据竞争）；HIGH 8 条、MEDIUM 39 条、LOW 4 条。

## 状态图例

| 状态 | 含义 |
|---|---|
| `未修复` | 初始状态，尚未处理 |
| `修复中` | 已开始处理，尚未验证 |
| `已修复` | 代码已修复并通过对应测试/验证 |
| `不修复` | 评估后决定保留，必须在“备注”写理由与 RFC/设计依据 |
| `误报` | 复核后确认不是问题，必须在“备注”写反证 |
| `已登记` | 属于已知限制或跨实现差异，已在文档/`known_diffs.json` 登记 |

## 使用说明

1. 修复一项后，把该行状态改为 `已修复`，并在“修复提交/验证”列填 commit、PR 或测试名。
2. 不要删除行；若判断为误报，改为 `误报` 并写反证，便于以后复核。
3. 每项修复应尽量配套回归测试（`test/unit/` 纯逻辑、`test/diff/` 跨实现、`test/e2e/` 运行级）。
4. 建议以本表为 checklist 分批修复，每批后运行 `test/run.sh fast`，涉及协议层再跑 `standard` 与 `server-diff`。

## 汇总

| 严重度 | 数量 | 已修复 | 部分修复 | 不修复 | 未修复 |
|---|---:|---:|---:|---:|---:|
| HIGH | 8 | 8 | 0 | 0 | 0 |
| MEDIUM | 39 | 33 | 1 | 4 | 1 |
| LOW | 4 | 4 | 0 | 0 | 0 |
| **合计** | **51** | **45** | **1** | **4** | **1** |

按子系统：

| 子系统 | HIGH | MEDIUM | LOW | 小计 |
|---|---:|---:|---:|---:|
| HTTP/1.x 服务端 | 2 | 8 | 0 | 10 |
| HTTP/2 服务端 | 3 | 7 | 0 | 10 |
| HTTP/3 服务端 | 0 | 6 | 0 | 6 |
| WebSocket | 1 | 7 | 0 | 8 |
| 客户端 | 2 | 10 | 2 | 14 |
| 共享层/压缩 | 0 | 1 | 2 | 3 |
| **合计** | **8** | **39** | **4** | **51** |

> 注：H-05 位于共享 `Response` 门面，影响 h1/h2/h3，按服务端共享缺陷计入 HTTP/1.x 行；M-107 同理。

---

## HIGH

| ID | 子系统 | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|---|
| H-01 | HTTP/2 服务端 | `detail/h2_session.h:1110-1114`、`:152-158` | 空 DATA / 全 padding DATA 绕过流控，`pending` 无上限 | 持续发送 `length=0` 的 DATA；零字节不扣窗口，队列满后每帧向 `pending` 塞空串，内存线性增长至 `bad_alloc`/`terminate` | `data.empty()` 时只处理 END_STREAM，不入队；给 `pending` 加帧数/字节上限，超限 GOAWAY(ENHANCE_YOUR_CALM) | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-01" |
| H-02 | HTTP/2 服务端 | `detail/h2_session.h:380-391`、`:1632-1666`、`:442-449` | 写协程停滞后读循环/清理永不返回 | 对端不读导致 `h2_write_all` 阻塞；写错误路径未 set `m_out_drained`，读循环永停高水位等待；cleanup 等 writer 前不取消 socket → fd/协程/计数泄漏 | 写循环所有退出路径 set `m_out_drained`；cleanup 先给 writer 短暂 flush 窗口，超时后 cancel；高水位等待加超时或绑定 stop_token | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-02a/H-02b"；`server-diff h2raw` |
| H-03 | HTTP/2 服务端 | `detail/h2_session.h:720-746`（关键 `:730-733`） | 已 END_STREAM 的流再收 HEADERS 时跳过 HPACK 解码 | 非法尾段含 incremental indexing；对端动态表插入而本端未插入，连接级 HPACK 整体偏移，后续请求头被解错或 COMPRESSION_ERROR | 先 `m_decoder.decode()` 保持连接级 HPACK 同步，再 RST_STREAM(STREAM_CLOSED) | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-03" |
| H-04 | HTTP/1.x 服务端 | `detail/h1_session.h:373-383`、`:450-466`、`body.h:55-60` | chunked body 的 EOF/错误不粘滞 | 读到 EOF 后再次 `read()` 会重新进入 trailer 循环并等下一请求；pipeline 下吞请求，空闲下阻塞至 120s。违反 AGENTS §9 回归点 1 | `read()` 开头检查 `m_done` 与粘滞错误；所有失败路径经 `failed()` 固化 | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-04"；`server-diff body.read_twice`（对照 Go `net/http`） |
| H-05 | `Response` 共享门面 | `response.h:94-101`、`:138-140` | `status()` 锁存 `m_bad_status`，500 兜底失效 | handler 设置越界状态后返回/抛异常；兜底 `status(500); send()` 仍返回 `invalid_argument`，客户端收到空回复而不是 500；h1/h2/h3 全部受影响 | 保留“非法状态粘滞”语义；新增 `clear_bad_status()`，仅会话的 500 兜底调用后再写 500（h1/h2/h3） | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-05"；`test_sse_helpers` 保持通过 |
| H-06 | 客户端 h1 池 | `client.h:3732-3735`、`:3850-3857` | handoff 被覆盖，连接与 per-host 配额泄漏 | 同一 origin 两条连接在同轮调度先后 `release()`；第二个 handoff 覆盖第一个，前一条不 close、不减 `conns`；per-host 配额永久少 1 | handoff 已存在时不覆盖：放回 idle 或关闭并递减 `conns` | 已修复 | `test/e2e/client_pool_test.cpp` 场景 9（临时还原旧逻辑确认必失败） |
| H-07 | 客户端 h2 | `client.h:3212-3216`、`:2464`、`:2609-2614` | 请求已完整写出后被取消，不发 RST_STREAM | 默认 `idle_timeout=0` 下取消 GET；清理只删本地流，服务端流仍 open，反复超时耗尽对端并发流上限 | 只要 `headers_sent && !finished` 就发 RST_STREAM(CANCEL)；对照 Go `h2_bundle.go:8979-9014` | 已修复 | `test/unit/test_protocol_high_repros.cpp` "repro H-07"；`client-diff basic/policy` |
| H-08 | WebSocket / h1 | `websocket.h:119-128`、`detail/h1_session.h:934-937` | 升级后丢失 idle/读/写超时 | 101 后静默连接；`H1Limits::idle_timeout` 失效，fd/协程/解析缓冲永久占用；本地路径与 WS 代理路径行为不一致 | `WsOptions::idle_timeout` 驱动 WS 读写超时；h1 由 `H1Limits::idle_timeout` 注入，h2 由 `H2Limits::idle_timeout` 注入；普通 h1 响应写超时仍见 M-105 | 已修复 | `test/e2e/ws_test.cpp`（idle 后等待服务端关闭） |

---

## MEDIUM — HTTP/1.x 服务端

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-101 | `detail/h1_session.h` Host 校验 | `Host` 只校验数量，不校验值 | `Host: a b` / `a@b` 被放行，可致 host 混淆/路由绕过 | 按 Go `ValidHostHeader` 的字节集校验；实测 Go：空 Host 允许，SP/@ 返回 400 | 已修复 | `repro M-101`；server-diff `raw.host_space/host_at/host_empty` |
| M-102 | `detail/h1_session.h` body 读 | 响应已开始后 `Expect: 100-continue` 仍等 body | 不发 100 但继续等客户端永不会发的 body | 新增 `H1Limits::read_timeout`（默认 30s）整请求绝对截止，等待不再依赖 120s idle | 已修复 | `repro M-102`（临时回退确认失败） |
| M-103 | `detail/h1_session.h` H1BodyPump | 极小 chunk 触发多次 `erase(0,n)` | 1 字节 chunk 下平方级搬移，CPU DoS | 读游标 + 阈值压缩（≥64KiB 或一半缓冲），整请求结束再 `compact()` | 已修复 | 现有 h1 parser/e2e/chunked 用例 |
| M-104 | `detail/h1_session.h` read_head | idle timeout 每次读重置，非请求总时长 | Slowloris 每 119s 发 1 字节可长期占用 | 新增 `read_header_timeout`（默认 10s）绝对截止；body 由 `read_timeout` 约束 | 已修复 | `repro M-104`（临时回退确认失败） |
| M-105 | `detail/h1_session.h` H1Sink | 响应写路径无任何超时 | 客户端不读响应可永久占住 handler/连接 | 新增 `write_timeout`（默认 30s，单次写） | 已修复 | `repro M-105`（临时回退确认失败） |
| M-106 | `server.h` accept_loop | `max_connections` check-then-add | 多 worker 并发 accept 可瞬时超出上限至多 `worker_threads-1` | **不修复**：原子操作良好定义，无 UB/泄漏；仅瞬时超限。用户评估可接受，保留原逻辑 | 不修复 | 评审决策 |
| M-107 | `response.h` `send`/`send_head_only` | `send()` 允许 1xx 作为最终响应并附 body | 1xx 带 body 使 keep-alive 响应流错位 | `send()`/`send_head_only()` 与 `begin()` 一致拒绝 100..199 | 已修复 | `repro M-107`（临时回退确认失败） |
| M-108 | `engine/h1/h1_parser.h` | `"\n\r\n"` 的 `sep=4`，应为 3 | 当前被 `line_endings_are_consistent` 先行拒绝，不可达 | 改为 3 | 已修复 | 现有混合行尾回归用例 |

## MEDIUM — HTTP/2 服务端

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-201 | `detail/h2_session.h:1060-1120` | 丢弃的 DATA 不归还连接级信用 | stream 不存在/reset/remote_end 分支直接 RST；对端连接发送窗口只减不增，约 64KiB 后整连接停滞（RFC 9113 §5.1/§6.9.1） | 所有 DATA 先统一扣连接窗口；丢弃路径立即发连接级 WINDOW_UPDATE；与 Go `processData` 一致 | 已修复 | `test/unit/test_protocol_medium_repros.cpp` "repro M-201"；`server-diff h2raw` |
| M-202 | `detail/h2_session.h:600-615`、`detail/async_queue.h:44-51` | RST 路径重复归还连接窗口 | `return_unread` 已清零并归还，`body->fail()` 后队列中字节被 pop 时 `on_consumed` 再次加窗口；反复上传+取消可把窗口推过 2^31-1 | 新增 `ByteQueue::clear()`，RST 归还信用后丢弃队列，禁止二次记账 | 已修复 | `repro M-202`（修复前 65536，修复后 32768） |
| M-203 | `detail/h2_session.h:278-315` | `m_waiting` 中被 reset 的流永不从 `m_streams` 移除 | rapid-reset 打满执行槽后，排队流触发流级错误；`reset_stream` 不 erase，晋升时 `continue` 丢弃 shared_ptr；累计耗尽流表后新 HEADERS 全 REFUSED_STREAM | `reset_stream` 发现流在 `m_waiting` 时立即归还 `recv_unconsumed`、清空队列并移除表项 | 已修复 | `repro M-203`（临时禁删表项确认必失败） |
| M-204 | `detail/h2_session.h` `H2Stream::end_remote()` | Content-Length 只在 DATA 带 END_STREAM 时校验 | `content-length: 100` 但 HEADERS 直接 END_STREAM 或短 body 后尾 HEADERS 结束被当成正常 EOF | 对齐 Go `endStream()`：handler 的 `Body::read` 返回 `protocol_error`，不发 RST（RFC §8.1.1 与 Go 存在差异，选择 Go 行为） | 已修复 | `repro M-204a/b`；h2raw 跨端 `h2.short_content_length` |
| M-205 | `detail/h2_session.h:1351-1362` | 完整响应后仍发 RST_STREAM(CANCEL) | RFC 9113 §8.1 允许客户端在 NO_ERROR 时丢弃完整响应；CANCEL 无此保护，激进客户端会把成功响应判失败 | `response.finished()`/`local_end` 为真时用 `H2_NO_ERROR`，未完成才用 CANCEL | 已修复 | `repro M-205`；h2raw 跨端 `h2.complete_response_no_error`（对齐 Go `h2_bundle.go:5366-5375`） |
| M-206 | `detail/h2_session.h` HEADERS/PRIORITY/WU 分支 | 流级错误被升级为 GOAWAY；WU=0 对 idle 流发 RST | d）无 END_STREAM 的 trailers 应为流错误；a/b/c 经 Go 源码核对属于 Go 的连接级行为或 WU=0 的流错误规则 | d）`reset_stream(PROTOCOL_ERROR)`；a/b/c 保持与 Go 一致并加跨端用例 | 部分修复 | d：`repro M-206d` + `h2.trailers_not_ended`；a：`h2.wu_zero_idle` 跨端；b/c：`M-206b/c` unit 用例与 Go 源码核对（Go 对齐，不修改） |
| M-207 | `detail/h2_session.h:1220-1232` | SETTINGS 初始窗口增量未检查逐流窗口上限 | 先 WU 到 2^31-1，再 SETTINGS 加 1 → 2^31 未报错；违反 RFC 9113 §6.9.2 的 MUST | 应用 delta 后逐流检查 > `h2_max_window`，超限 GOAWAY FLOW_CONTROL_ERROR | 已修复 | `repro M-207`；h2raw 跨端 `h2.settings_window_overflow`（对齐 Go `processSettingInitialWindowSize`） |

## MEDIUM — HTTP/3 服务端

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-301 | `server.h` shutdown_quic | 关闭信号量初值为 1，`try_acquire_for` 立即返回 | `Server::stop()` 不等待 QUIC 端点关闭 | 初值改为 0 | 已修复 | h3 e2e |
| M-302 | `engine/h3/h3_engine.h`；`quic/connection.h` | `used_0rtt()` 依赖的 ngtcp2 标志是交付时语义 | 0-RTT 数据延迟到握手完成后交付 → 假阴性 | **不修复（文档化）**：ngtcp2 `ngtcp2_conn.c:7423/7786` 只按交付时 `!handshake_completed` 置位，无包来源 API；连接级保守标记会破坏现有 0-RTT 差分（握手后的普通请求必须为 false）。已在 AGENTS §10 记录近似语义 | 不修复 | ngtcp2 源码核对 |
| M-305 | `engine/h3/h3_engine.h` | `on_stop_sending`/`on_reset_stream` 不唤醒阻塞 handler | 引入优雅 GOAWAY 后 handler 可能停在 `Body::read` 或 `out_space.wait()` | 镜像 QUIC 对端路径：reset 关闭写半、`body->fail`、set `out_space`；stop_sending 设置 `out_aborted` 并唤醒 | 已修复 | h3 e2e / h3spec |
| M-306 | `engine/h3/h3_engine.h` | 未知流 DATA 早退不归还连接级额度 | 不变量被打破时永久消耗连接窗口 | 早退前 `extend_connection_offset(data.size())` | 已修复 | h3 e2e / h3spec |
| M-303 | `response.h` send/finish | HEAD/204/304 带 trailer 时 h3 sink 返回 `invalid_argument` | 响应已发出，但 handler 收到虚假错误 | `Response` 对 bodyless 响应丢弃 trailer，不向下传 | 已修复 | `repro M-303`（临时回退确认失败） |
| M-304 | `engine/h3/h3_engine.h` | `:method` 大小写处理不一致 | `:method: head` 得 `method==Unknown` 但 `is_head==true` | `is_head` 由 `method_from_string` 的结果决定 | 已修复 | h3 e2e |
| M-305 | `engine/h3/h3_engine.h:686-694` | `on_stop_sending`/`on_reset_stream` 不唤醒阻塞 handler | 当前基本不可达；引入优雅 GOAWAY 后 handler 会停在 `Body::read()` 或 `out_space.wait()` | 与 QUIC 对端路径一致：`body->fail`、置 `out_aborted`、set 事件、`drop_queued` | 未修复 | |
| M-306 | `engine/h3/h3_engine.h:616-619` | 未知流 DATA 早退不归还连接级额度 | 当前不可达；不变量被打破时永久消耗连接窗口，拖慢同连接其他流 | 早退分支归还连接级额度（与 reset 分支一致） | 未修复 | |

## MEDIUM — WebSocket

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-401 | `websocket.h` close/fail | 关闭握手未完成，`fail()` 注释与实现相反 | `close()` 发完 Close 即 `m_closed=true`，不等对端 Close | **不修复**：小 Go 程序实测 gorilla `Conn.Close()` 也只发 Close 后立即关 TCP（不回等对端）；与 Go 一致，仅修正注释 | 不修复 | gorilla 行为实测 |
| M-402 | `detail/h1_session.h` WS 请求 | h1 WS 请求未安装 cancel handler | `req.cancel()` 只置 stop_source，socket 读不被打断 | WS 请求安装 `set_cancel_handler`（`stream->cancel()`），与 h2 对齐 | 已修复 | `repro M-402`（临时回退确认未唤醒） |
| M-403 | `detail/h2_session.h`；`core/limits.h`；`proto/ws_frame.h` | h2 WS 不读 `WsOptions::max_message_bytes`；h1 的 0 不可用 | h2 WS 上限固定 16MiB 不可配；0 直接拒绝所有消息 | 给 `H2Limits` 加 `ws_max_message_bytes`；WebSocket 把 0 解释为默认 16MiB，parser 的 0 为不限；修注释 | 已修复 | `M-406/M-403` parser 单测 |
| M-404 | `router.h`；WS 握手 | 本地 WS 路由无子协议协商入口 | 标准 graphql-ws/stomp 客户端无法握手 | 需要新增 `Router::ws` 子协议选择与 `WebSocket::subprotocol()` API；属功能缺口，留待单独设计 | 未修复 | |
| M-405 | `router.h`、`middleware.h` | 文档宣称 `ws_origin`，全库无定义；默认 Origin fail-open | CSWSH 风险；按文档写 `middleware::ws_origin()` 编译失败 | 本地路由默认执行 gorilla 同源校验（无 Origin 放行）；新增 `middleware::ws_origin({...})` allowlist；代理路径不受影响 | 已修复 | `M-405` 单测；小 Go 程序实测 gorilla 默认策略 |
| M-406 | `proto/ws_frame.h` → `websocket.h` | 单帧超限回 1002，分片/解压超限回 1009 | 同一“消息过大”语义两种关闭码 | parser 新增 `Status::TooLarge`，统一映射 1009 | 已修复 | `M-406/M-403` parser 单测；`test_ws_codec` 更新 |
| M-407 | `detail/h2_session.h` extended CONNECT | RFC 8441 extended CONNECT 仍回 `Sec-WebSocket-Accept` | 非标准行为 | 移除该响应头；h1 升级仍正常返回并校验 | 已修复 | h2raw extended-connect 用例 |

## MEDIUM — 客户端

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-501 | `client.h` redirect 处理 | 跨 origin 重定向不剥离用户自定义 Host | 新 origin 请求仍带旧 Host（h3 直接写 `:authority`），可能命中错误 vhost 或被拒 | 对齐 Go：Location 为绝对 URL 时 `headers.erase("host")`（相对 Location 保留） | 已修复 | client-diff `policy.redirect_cross_origin_custom_host` |
| M-502 | `client.h:4160-4178` | `cookies=true` 时显式 Cookie 头被静默丢弃 | `.header("cookie", ...)` 永远不会发出，手工 Cookie 认证失效；Go 是追加 | 保存调用方 Cookie；每跳与 CookieJar 以 `"; "` 合并，跨 origin 丢弃 | 已修复 | client-diff `policy.cookie_manual_header` |
| M-503 | `client.h` `kInitialPeerMaxConcurrent` | 收到 SETTINGS 前按“无限并发流”开流 | 新建 h2 会话后突发 >100 并发可能超对端上限，触发 REFUSED_STREAM/GOAWAY | 初始值改为 100，收到 SETTINGS 后调整（对齐 Go `http2initialMaxConcurrentStreams`） | 已修复 | `repro M-503`（临时回退确认 150 vs 100） |
| M-504 | `detail/h3_client.h` | h3 响应不校验 Content-Length | 服务端少发字节后 FIN 被当成功 | **不修复**：quic-go `http3/body.go:44-69` 只检测超出声明长度，不检测截断；本客户端与 Go 一致。RFC 9110 §8.6 更严格，属已知差异 | 不修复 | quic-go 源码核对 |
| M-505 | `client_stream.h` `await_continue` | `await_continue` 把非 100 的 1xx 当最终响应 | 服务端先发 103/102 时返回 expectation_failed 且 `m_head_read=true`；后续真正最终响应被当 body 读取 | 循环跳过除 100 外的 1xx，遇最终响应才返回 expectation_failed | 已修复 | `repro M-505`（临时回退确认失败） |
| M-506 | `client.h` h2 解码器；`detail/h3_client.h` | `max_header_bytes=0` 在 h2/h3 表示上限 0，h1 表示不限 | 同一配置 h1 正常、h2/h3 全部失败 | h2 解码器与 h3 字段预算/`max_field_section_size` 均把 0 解释为不限 | 已修复 | `repro M-506`（临时回退确认失败） |
| M-507 | `client.h` `send_data` | h2 body idle 超时包住了等写锁阶段 | 多流并发上传时，某帧等锁超过 idle 会 `close()` 整条会话 | 锁获取移到 timeout 外；只有实际帧写超时才关闭 | 已修复 | `repro M-507`（耗尽窗口 + 持锁流 + 后续等锁，临时回退确认失败） |
| M-508 | `client.h` redirect 方法 | 301/302 只把 POST 改 GET | PUT/PATCH/DELETE 连 body 原样重放，可能造成目标端意外写入 | 对齐 Go：301/302/303 下非 GET/HEAD 一律改 GET，清 body 并删除 Content-Type/Length/Encoding/Language/Location | 已修复 | client-diff `policy.redirect_302_put` |
| M-509 | `detail/h3_client.h` `on_header` | h3 用 `add_lower` 存入线缆原始大小写头名 | `Headers::get` 假定存储名已小写；大写响应头查不到 | 拒绝非 token 或非小写字段名（RFC 9114 §4.2，对齐 quic-go `validateHeaderFieldNameAndValue`） | 已修复 | `M-509` 谓词单测 |
| M-510 | `client.h` `websocket_handshake` | WS 101 不校验 `Upgrade`/`Connection` | 101 + 正确 accept key 但非 WS 升级会被当 WS 连接解析；RFC 6455 §4.1 要求失败 | 按 token 校验 `Connection: upgrade` 与 `Upgrade: websocket` | 已修复 | client-diff `ws.bad_upgrade`（临时回退确认失败） |

## MEDIUM — 共享层 / 压缩

| ID | 位置 | 问题 | 触发 / 影响 | 建议修复 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|---|
| M-601 | `detail/compressing_sink.h`；`core/compression.h` | 全局 `compress()` 下 `async_send_file()` 全量缓冲 | 已知长度大响应进入 `Buffering`，整个文件读入内存 | 新增 `CompressionConfig::max_buffer_bytes`（默认 1 MiB）；超过则流式压缩，`compress_streamed=false` 时直通 | 已修复 | `repro M-601`（临时回退确认 inner 未开始） |

---

## LOW / 文档一致性

| ID | 位置 | 问题 | 建议 | 状态 | 修复提交/验证 |
|---|---|---|---|---|---|
| L-001 | `client.h` Auto 注释 | `HttpVersionPolicy::Auto` 注释与代码/AGENTS 冲突 | 按代码修正注释 | 已修复 | 注释 |
| L-002 | `client.h` proxy 注释 | `ClientConfig::proxy` 注释称不解析通配符/CIDR，实际已实现 | 按代码修正注释 | 已修复 | 注释 |
| L-003 | `proto/ws_frame.h:49` | `ws_fill_mask_key` 上方首句误写为 `ws_accept_key` | 修正注释 | 已修复 | 注释 |
| L-004 | `proto/ws_frame.h` max 注释 | 注释引用不存在的 `H2Limits::ws_max_message_bytes` | 字段已随 M-403 加入；注释补充 0 语义 | 已修复 | 注释 |

---

## 审查中确认“无问题”的关键面（防止重复误报）

- **h1 framing/走私**：CL+TE、重复 CL、非法/溢出 CL、chunk-size 溢出、chunk 扩展、空 chunk、trailer 禁用字段、obs-fold、裸 CR/CTL、字段名与冒号间空白、混合 CRLF/LF 均正确拒绝。
- **h1 解析器内存安全**：`string_view` 及时拷贝，长度均做 uint64 溢出检查，头部总量受限；未发现越界/坏分配。
- **h1 协程生命周期**：Body/continue_handler/body_keep_alive 捕获的 `pump`、`stream`、`response` 生存期覆盖 `co_await`；取消动作经连接 executor 编组，未发现数据竞争/UAF。
- **h1 反压与回归点 5/6**：pull 模式成立；`body_allows_keep_alive` 在发头前预判；未完成流式响应 `close_after`；`Content-Length:0` 当无体；决定 close 后不复用。
- **h2 帧/HPACK 内存安全**：24 位长度、31 位 stream id、padding 边界、HPACK 整数/表大小/Huffman 尾部校验均正确；超长列表仍继续解码保持表同步。
- **h2 主路径**：`finish_pending`/`drain_pending` 语义、尾部 HEADERS 在 body 排空后发送、早响应归还 credit、handler 异常捕获正确。
- **h3 传输层**：客户端初始 DCID 路由、CID 生命周期、缺 transport parameters 的默认值（0x016d/0x08）、请求体队列满停放、单向流 blocked/unblock、反压书签均正确。
- **WS 帧编解码**：64 位长度最高位、最短长度、mask 方向、RSV、控制帧、分片状态机、Close 校验、partial payload 只交付一次、mask key CSPRNG、deflate 握手/RSV1/空消息/解压 budget 均正确。
- **客户端**：h1 池 LIFO/独占/过期回收、h1 分帧、h2 HPACK 全量解码、h2 CL 校验、h3 票据单次使用、`async_event::set()` 仅 post 等关键前提已核实；未发现 UAF/越界/未初始化读取。

---

## 更新记录

| 日期 | 变更 |
|---|---|
| 2026-12-07 | 初版：合并 5 个子系统审阅结果，完成 HIGH/关键 MEDIUM 源码复核 |
| 2026-12-07 | 修复 H-01…H-08：每条先写复现测试确认失败，修复后通过；新增 `test/unit/test_protocol_high_repros.cpp`、`test/e2e/client_pool_test.cpp` 场景 9、`test/e2e/ws_test.cpp` idle 关闭、`server-diff body.read_twice`。验证：unit 476 用例全过、e2e h1/h2/client/ws/ws_client/client_pool 全过、server-diff body/raw/ws/h2raw 与 client-diff basic/body/policy/ws 全过 |
| 2026-12-07 | 修复 M-201/M-202/M-203（h2 流控与流表）：新增 `test/unit/test_protocol_medium_repros.cpp`；M-203 通过临时禁用表项删除确认必失败。验证：unit 479 用例 / 59,429 断言全过、e2e h2 通过、server-diff h2raw 24 passed |
| 2026-12-07 | 处理 M-204…M-207：M-204/M-205/M-207 与 M-206d 修复；M-206a/b/c 经 RFC 与 Go 源码核对后判定为 Go 一致行为，不修改。h2raw 新增 5 个 C++/Go 跨端用例。验证：unit 487 用例 / 59,444 断言全过；server-diff 全集 0 failed；h2spec 146/146 |
| 2026-12-07 | 客户端 Go 对齐批（M-501/502/505/508/510）：新增 3 个 policy 差分用例、`ws.bad_upgrade` 原始 101 夹具与用例、`repro M-505` 单测。验证：unit 488 用例 / 59,447 断言全过；client-diff basic/body/policy/ws/h3 全部 0 failed |
| 2026-12-07 | 客户端语义批（M-503/506/507/509）：h2 初始并发 100、`max_header_bytes=0` 统一为不限、h2 等锁不计入 body idle、h3 拒绝大写字段名。M-504 经 quic-go 源码核对判定不修（Go h3 只查超出，不查截断）。验证：unit 全过；client-diff 全组 0 failed |
| 2026-12-07 | 服务端 h1 批（M-101/102/103/104/105/107）：Host 字节集校验、1xx 拒绝、chunked 读游标、三个 Go 风格超时（read_header_timeout 10s / read_timeout 30s / write_timeout 30s）。验证：unit 497 用例 / 59,464 断言全过；server-diff raw 15 passed（含 3 个 Host 用例）+ body/ws 0 failed；h1spec 33/33；e2e h1 通过 |
| 2026-12-07 | WebSocket 批（M-402/403/405/406/407）：h1 WS cancel、H2Limits ws_max_message_bytes、默认同源 Origin + `middleware::ws_origin`、TooLarge/1009、h2 extended CONNECT 去 accept。M-401 经 gorilla 实测判定不修。验证：unit 500 用例 / 59,474 断言全过；server-diff ws 6 / h2raw 29 全过；e2e ws/ws_client 通过；Autobahn FAILED 0 / NON-STRICT 0 |
| 2026-12-07 | 收尾批（M-601/108/301/303/304）：压缩大响应缓冲上限、h1 parser sep、h3 关闭信号量、bodyless trailer、h3 :method 大小写；LOW 注释 4 项。M-106 经评审保留原 check-then-add（仅瞬时超限、无 UB）。验证：unit 503 用例 / 59,485 断言全过；e2e middleware/static/h1/h3 通过 |
| 2026-12-07 | h3 收尾（M-305/306）：nghttp3 stop/reset 回调唤醒 handler、未知流 DATA 归还连接额度。M-302 经 ngtcp2 源码核对判定仅能文档化（交付时标志，无包来源 API；连接级方案会破坏 0-RTT Go 差分）。验证：unit、h3 e2e、h3spec |
