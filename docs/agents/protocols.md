# 协议实现要点

> 以 `include/simple_http/engine/` 与 `quic/` 源码为准。

## 协议矩阵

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


## 5.1 HTTP/1.x

- 手写解析器（`engine/h1/parser.h`）；严格拒绝 CL+TE、重复/非法
  Content-Length、HTTP/1.0 + TE、重复 chunked、混用 CRLF/LF；不支持的 coding
  → 501。
- 响应：一次性 Content-Length；HTTP/1.1 流式 chunked；HTTP/1.0 用
  close-delimited。HTTP/1.0 带 trailer 时保留 Content-Length 并丢弃 trailer
  （`ResponseSink::supports_trailers()`）；空 chunk 是 no-op。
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

## 5.2 HTTP/2

- 帧层与 HPACK 手写（`engine/h2/`），不依赖 nghttp2。
- 请求在 END_HEADERS 后 dispatch；每流一个协程。
- SETTINGS/PING/RST_STREAM/GOAWAY/WINDOW_UPDATE/CONTINUATION/padding；
  PRIORITY 只作建议（自依赖除外：按 §5.3.1 回 `RST_STREAM(PROTOCOL_ERROR)`，
  idle 流也回，与 Go `resetStream` 一致）；客户端 PUSH_PROMISE 是协议错误。
- 请求字段校验按 RFC 9113 §8.2/§8.3；`host` 与 `:authority` 冲突是流错误。
- 关闭流状态机按 RFC 9113 §5.1；split header block 仍喂 HPACK。
- 响应 trailers：trailing HEADERS + END_STREAM，在 body 排空后发送；早响应归还流控 credit。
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

## 5.3 HTTP/3

- 整体在 `SIMPLE_HTTP_ENABLE_HTTP3` 下；帧层/QPACK/请求校验由 nghttp3，
  QUIC 由 ngtcp2；本库只做适配层。
- 服务端每 stream 一个 handler；请求体队列满时停放该流；读取后回补流控。
- 服务端不支持 WebSocket、不向 handler 暴露请求 trailers、无 100-continue 与 push；
  响应 trailers 支持。客户端 h3 不支持代理、请求 trailers、1xx。
- 0-RTT：服务端默认接受；客户端显式 `get_zero_rtt`/`head_zero_rtt`/`allow_zero_rtt`，
  仅 GET/HEAD；被拒绝返回 `ClientErrc::zero_rtt_rejected`，不自动重试。0-RTT 无重放保护；
  服务端票据不跨进程重启。`Request::used_zero_rtt()` 基于 ngtcp2 的交付时标志：数据在
  握手完成后才交付（例如 0-RTT 首包丢失后以 1-RTT 重传）会报告 false。
- h3 畸形字段由 nghttp3 定夺，与 quic-go 的流级 reset 粒度不同；差异登记在
  `test/diff/known_diffs.json` 的 `h3raw.*`。
- 客户端在 nghttp3 创建前收到的流数据按 `kMaxPendingStreamBytes` 有界缓存，
  `ensure_h3` 后按序回放；exchange 已结束时直接归还 stream/connection
  flow-control credit，不静默丢窗口。
- 服务端在 header 段完成、派发 handler 前用 `!handshake_completed()` 标记
  `used_zero_rtt()`。
- QUIC 收发缓冲按 `max_udp_payload_size` 定尺寸；endpoint 必须路由客户端的初始 DCID；缺
  `quic_transport_parameters`（0x016d）按 RFC 9001 §8.2 关闭，缺
  `initial_source_connection_id`（0x08）同样拒绝。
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

## 5.4 WebSocket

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

## 5.5 TLS / ALPN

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

## 5.6 上限默认值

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
| `H2Limits::outbound_high_water` | 256 KiB（连接级待发队列高水位；0 回退默认值） |
| `H2Limits::outbound_low_water` | 64 KiB（低水位；限制为不超过有效高水位的一半） |
| `H2Limits::max_retained_write_buffer` | 64 KiB（writer 空缓冲保留容量上限，超出后释放） |
| `H2Limits::websocket_compression` | false |
| `H2Limits::websocket_max_message_bytes` | 16 MiB（0 使用默认值） |
| `H3Limits::read_timeout` | 30 s（每流 body；≤ 0 禁用） |
| `H3Limits::write_timeout` | 0（每流响应；≤ 0 禁用） |
| `H3Limits::write_byte_timeout` | 30 s（无 ACK 进展预算；≤ 0 禁用） |
| `H3Limits::max_header_bytes` | 64 KiB |
| `H3Limits::max_body_bytes` | 64 MiB |
| `H3Limits::max_concurrent_streams` | 200 |

- 超时默认值是本库的生产安全值，不是 Go 的默认值（Go 服务端默认全部为 0）。逐字段
  对齐 Go 时使用 `H1Limits::go_defaults()` / `H2Limits::go_defaults()`。Go 有两个固定
  行为：h2 `idle_timeout == 0` 继承 listener 的 H1 idle/read（`http2.ConfigureServer`，
  显式关闭用负值）；首个 SETTINGS 始终受固定的 2s 约束，`go_defaults()` 不会关闭它。
- h3 没有 Go `net/http` 的直接对应物；`H3Limits` 的 read/write 字段是 net/http
  per-stream 语义的映射，不是逐字段 parity。

---
