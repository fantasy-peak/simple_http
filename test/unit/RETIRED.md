# Retired unit cases

`test_unit` compiles `test/unit` against `include/` (the coroutine tree). Cases whose tested type no longer exists are listed here with the
reason; they are kept in `test/unit.retired/` and are not built. Adapted
files preserve the original assertions; where a helper changed shape, the
mapping is noted next to the file.

Current suite: 372 TEST_CASEs / 59,055 assertions.

## Retired by file

| File | Cases | Reason |
|---|---:|---|
| test_client_units.cpp | 31 | Tests `Http1ClientSession`/`MultiplexedSession` internals (Asio tokens). Replacement is the coroutine `Client`, covered by `test_e2e_client` and `test/diff/client`. |
| test_h1_body.cpp | 16 | Tests the Asio `Http1Engine` body state machine. Behavior is covered by `test_e2e_h1`, `test/unit/test_trailers.cpp` and the server-diff `raw`/`body` groups. |
| test_h1_ws_serialization.cpp | 2 | Tests `SerializedWriter` interleaving; the coroutine h1 path serializes writes through one writer coroutine (`test_e2e_h1`, `test_e2e_ws`). |
| test_h2_engine.cpp | 34 | Tests the removed Asio h2 state machine. Replacement is `H2Connection`; covered by `test_e2e_h2`, `test/unit/test_trailers.cpp` and h2spec. |
| test_review_regressions.cpp | 48 | Mostly asserts removed engine internals (channels, Asio cancellation slots, h2/h3 state machines). Each behavior that still exists is covered by the adapted file for its module. |
| test_serialized_writer.cpp | 8 | `SerializedWriter` does not exist; the new sinks serialize writes with a single writer coroutine. |
| test_server_cancellation_verify.cpp | 12 | Asio per-operation cancellation; the new API uses `Request::cancel()` / `std::stop_token`, covered by `test/unit/test_cancellation.cpp`. |
| test_server_h3.cpp | 1 | Old h3 session snapshot; the SETTINGS/ticket behavior is ported to `test/unit/test_h3_settings.cpp`. |
| test_server_lifecycle.cpp | 5 | Old `net::Server`/`IoCtxPool` lifecycle; the coroutine `Server` has no pool and a different lifecycle (`test_e2e_h1`, `test_e2e_listeners`). |
| test_support.h | — | Harness for the retired Asio tests. |
| cpp17_smoke.cpp | — | C++17 compile/run smoke; the library now requires C++23. |
| fuzz_h1_body.cpp | — | Fuzzed the removed `Http1Engine` chunked body state machine; the coroutine body path is covered by h1 e2e and the fuzz targets that remain. |

## Adapted files

| New file | Ported from |
|---|---|
| test_cancellation.cpp | test_cancellation.cpp (stop-token model) |
| test_compressing_writer.cpp | test_compressing_writer.cpp (`CompressingSink`) |
| test_cors.cpp | test_cors.cpp |
| test_framework.cpp | test_framework.cpp |
| test_jwt_middleware.cpp | JWT half of test_framework.cpp |
| test_middleware.cpp | test_middleware.cpp + middleware half of test_forms.cpp |
| test_middleware_extras.cpp | new coverage: recovery/timeout/compress/decompress/conditionals |
| test_multipart_stream.cpp | test_forms.cpp + test_multipart_stream.cpp |
| test_openapi.cpp | test_openapi.cpp |
| test_proxy_units.cpp | test_proxy_units.cpp (router stages only; client proxy URL/env helpers retired) |
| test_rate_limit.cpp / test_rate_limit_middleware.cpp | test_rate_limit.cpp |
| test_request_decoding.cpp | test_request_decoding.cpp (middleware decoding) |
| test_router.cpp | test_router.cpp + host/wildcard cases from test_framework.cpp |
| test_session_csrf.cpp | session/CSRF half of test_framework.cpp |
| test_sse_helpers.cpp | SSE half of test_forms.cpp |
| test_static_files.cpp | test_static_files.cpp (prefix mount instead of `StaticTable`) |
| test_tools.cpp | test_tools.cpp |
| test_trailers.cpp | new wire-level and facade coverage |
| test_ws_codec.cpp | test_ws_codec.cpp (frame codec) |

Retired individual cases are noted in the header comment of the adapted file
(e.g. `test_core.cpp` drops the `IoCtxPool` case, `test_h1_parser.cpp` drops
the two old ws-proxy helper cases, `test_tools.cpp` drops the Asio
"completion is submitted, not inline" case).
