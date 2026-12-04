# Corosio migration

Status: **complete** (2026-12-04).

The Asio implementation and its completion-token API have been replaced by a
coroutine-native tree: `capy::task` on the Boost.Corosio reactor, C++23,
`std::error_code`, header-only. `include/` is now the coroutine implementation;
there is no second copy. The old tree is available at the `bb58a05` commit and
earlier in git history, and its unit cases are preserved (not built) in
`test/unit.retired/`.

## What replaced what

| Asio | corosio / capy |
|---|---|
| `io_context`, `any_io_executor` | `corosio::io_context`, executor |
| `async_*` + completion token | `co_await capy::task<T>` |
| `any_completion_handler` | virtual `capy::task<...>` / coroutine interfaces |
| `cancellation_signal/slot` | `std::stop_token` (per request/operation) |
| `experimental::channel` | protocol-specific bounded queue / pull provider |
| `steady_timer` | `corosio::delay` |
| `tcp::socket` / `ssl::stream` | `corosio::tcp_socket` / `corosio::openssl_stream` |
| `Http1Engine` | `h1_session.h` + `engine/h1/h1_parser.h` |
| `H2Engine` | `h2_session.h` + `engine/h2/` |
| `H3Engine` | `engine/h3/` + `quic/` (ngtcp2 + nghttp3) |

## API changes

- Coroutine-only. `Client::get(url).send()` returns `capy::task<Result<ClientResponse>>`;
  there are no `async_*` methods or token overloads.
- `Client` is constructed with `corosio::io_context &` (not an executor) and is
  bound to that context.
- Server handlers are `capy::task<void>(Request &, Response &)`; middleware is
  `capy::task<void>(Request &, Response &, Next)`; WebSocket handlers receive
  `WebSocket &`.
- `ResponseWriter` became `Response`; async methods lost their token parameter
  (`async_send` → `send`, `async_begin` → `begin`, ...).
- `ClientResponse.body` is the buffered body; `text()`/`bytes()` are gone.
- `simple_http::result<T>` became `capy::results<T...>` (`Result<T...>`).
- Error codes are always `std::error_code`; `client_errc` became `ClientErrc`
  with `is_client_error(ec, err)`.
- C++17 and standalone Asio are no longer supported.

## Verification (2026-12-04)

- `test/run.sh standard`: unit (372 cases / 59,055 assertions), e2e, OpenAPI;
  verified with both the clang and the default gcc toolchain.
- `test/run.sh client-diff`: basic/body/policy/ws/h3 — 0 failed (registered
  known diffs only).
- `test/run.sh server-diff`: routing/body/semantics/middleware/framework/
  static/ws/raw/h2raw/h3raw — 0 failed (registered known diffs only).
- `test/run.sh 0rtt`: all C++/quic-go combinations, including dropped early
  data and ticket rejection.
- `test/run.sh concurrency`: 6 clients × 50 iterations, 0 failures.
- `test/run.sh full --allow-skip`: all nine suites pass (unit, e2e, openapi,
  client-diff, server-diff, 0rtt, concurrency, conformance, stress).
- h2spec 146/146, h1spec 33/33, h3spec 49/49, Autobahn FAILED 0 /
  NON-STRICT 0; stress has 0 failures in every profile.
- h3spec's "second SETTINGS frame" example occasionally fails once on WSL2
  (`ConnectionIsReset` instead of a QUIC exception); the conformance runner
  already retries it, and a rerun passes 49/49. It is a timing sensitivity in
  h3spec/QUIC teardown, not a systematic server change.
- `test/fuzz/run.sh --libfuzzer --time 15`: all five targets completed without
  a crash.
- ASan+LSan+UBSan on `test_unit` with clang-24: 372 cases pass, no leaks and no
  UB. GCC 16 reports false LSan leaks for `capy::task` frames, so the ASan
  build must use clang in this environment.

## Layout after the move

- `include/simple_http/` — the implementation, grouped as before
  (`core/`, `proto/`, `engine/`, `client/`, `quic/`, plus the flat facade
  headers).
- `test/unit/` — Catch2 suite compiling `include/`; `test/unit.retired/` holds
  the old Asio cases.
- `test/e2e/` — end-to-end slices (formerly `next/test/`), driven by
  `test/run.sh e2e`.
- `test/fixtures/`, `test/diff/`, `test/external/`, `test/sanitizer/`,
  `test/fuzz/` — unchanged entry points.
- `xmake-repo/packages/c/{capy,corosio}` — pinned upstream recipes.

## Remaining gaps

- HTTP/3 server: no WebSocket, no request trailers surfaced to handlers, no
  `Expect: 100-continue`, no push.
- HTTP/3 client: no proxies, no request trailers, no 1xx.
- 0-RTT has no replay protection; rejected early requests are not retried.
- Client keeps no connection pool by design.
- CMake is not part of CI; its HTTP/3 option is opt-in.
- `fuzz_h1_body` was retired with `Http1Engine`; the other five fuzz targets
  remain.
- `Server::stop()` waits for handlers and for peers that have already closed,
  but does not force-close live keep-alive connections; their suspended
  coroutine frames are released at process exit (LSan indirect leak). Closing
  the peer or letting the idle timeout fire avoids it.
- The h2 stream queue callbacks hold weak references so a connection torn down
  with open streams is not kept alive by its own streams.
