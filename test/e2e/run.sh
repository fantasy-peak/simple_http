#!/usr/bin/env bash
# Runs every end-to-end slice against the built binaries.
#
# The unified runner builds the targets and exports SIMPLE_HTTP_TEST_BIN_DIR.
# Each binary owns its ports (ephemeral loopback), so they run serially in one
# lane; a failure is reported but the remaining slices still run.

set -uo pipefail

bindir="${SIMPLE_HTTP_TEST_BIN_DIR:-$PWD/build/linux/x86_64/release}"

targets=(
    test_smoke
    test_e2e_h1 test_e2e_tls test_e2e_middleware test_e2e_session
    test_e2e_ws test_e2e_h2 test_e2e_static test_e2e_client
    test_e2e_extract test_e2e_jwt test_e2e_auth test_e2e_quic_udp test_e2e_access_log
    test_e2e_h3_tls test_e2e_h3_quic test_e2e_h3_server test_e2e_h3_client
    test_e2e_ws_client test_e2e_sse_client test_e2e_client_stream
    test_e2e_proxy test_e2e_ws_proxy test_e2e_listeners test_e2e_helpers
    test_e2e_ws_deflate test_e2e_jwks_fetch test_e2e_unix_socket
    test_e2e_hijack
)

python_bin="$PWD/test/.venv/bin/python"
[ -x "$python_bin" ] || python_bin="$(command -v python3 || true)"
have_aioquic=0
if [ -n "$python_bin" ] && "$python_bin" -c 'import aioquic' >/dev/null 2>&1; then
    have_aioquic=1
fi

failed=0
for target in "${targets[@]}"; do
    if [ "$target" = "test_e2e_h3_server" ] && [ "$have_aioquic" = 0 ]; then
        printf 'SKIP %s (aioquic not installed)\n' "$target"
        continue
    fi
    printf '== %s\n' "$target"
    if ! "$bindir/$target"; then
        printf 'FAIL %s\n' "$target" >&2
        failed=1
    fi
done
exit "$failed"
