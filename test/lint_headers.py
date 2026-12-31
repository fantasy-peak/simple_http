#!/usr/bin/env python3
"""Header hygiene gate for include/simple_http.

Static checks (always run):
  * every quoted simple_http/... include resolves;
  * no include cycles;
  * layer boundaries (core/proto/encoding/quic stay foundational, public
    model headers do not pull server/client/proxy/engine, client detail
    headers stay lightweight);
  * lightweight handler consumers (http/json.h, http/extract.h, proxy/*,
    middleware/*) do not pull http/router.h directly or transitively;
  * proto.h stays free of encoding/compression and WebSocket headers.

With --syntax, also compile every header separately with -fsyntax-only using
the flags from compile_commands.json (or --compile-commands PATH). This is the
slow self-contained-header check; the static gate is what CI runs by default.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "include" / "simple_http"
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"simple_http/([^"]+)"', re.MULTILINE)


def group(rel: str) -> str:
    parts = rel.split("/")
    if len(parts) == 1:
        return "root"
    if parts[0] == "engine" and len(parts) >= 3:
        return f"engine/{parts[1]}"
    return parts[0]


def load_graph() -> tuple[dict[str, list[str]], list[str]]:
    headers = sorted(str(p.relative_to(PKG)) for p in PKG.rglob("*.h"))
    known = set(headers)
    graph: dict[str, list[str]] = {}
    errors: list[str] = []
    for rel in headers:
        includes = INCLUDE_RE.findall((PKG / rel).read_text(errors="ignore"))
        graph[rel] = []
        for target in includes:
            if target not in known:
                errors.append(f"{rel}: missing include simple_http/{target}")
            else:
                graph[rel].append(target)
    return graph, errors


def find_cycles(graph: dict[str, list[str]]) -> list[list[str]]:
    state: dict[str, int] = {}
    stack: list[str] = []
    cycles: list[list[str]] = []

    def visit(node: str) -> None:
        state[node] = 1
        stack.append(node)
        for nxt in graph.get(node, []):
            if state.get(nxt, 0) == 1:
                cycles.append(stack[stack.index(nxt) :] + [nxt])
            elif state.get(nxt, 0) == 0:
                visit(nxt)
        stack.pop()
        state[node] = 2

    for node in graph:
        if state.get(node, 0) == 0:
            visit(node)
    return cycles


def closure(start: str, graph: dict[str, list[str]]) -> set[str]:
    seen: set[str] = set()
    pending = [start]
    while pending:
        node = pending.pop()
        if node in seen:
            continue
        seen.add(node)
        pending.extend(graph.get(node, []))
    return seen


def check_boundaries(graph: dict[str, list[str]]) -> list[str]:
    errors: list[str] = []

    exact_groups = {
        "core": {"core", "proto"},
        "proto": {"proto", "core"},
        "encoding": {"encoding", "core"},
        "quic": {"quic", "core"},
    }
    for rel, targets in graph.items():
        src_group = group(rel)
        target_groups = {group(t) for t in targets}
        if src_group in exact_groups:
            extra = target_groups - exact_groups[src_group]
            if extra:
                errors.append(f"{rel}: forbidden include layer(s) {sorted(extra)}")
        if src_group == "http":
            forbidden = target_groups & {"client", "server", "proxy", "engine", "middleware"}
            if forbidden:
                errors.append(f"{rel}: http model must not include {sorted(forbidden)}")
        if src_group == "client":
            forbidden = target_groups & {"server", "proxy", "middleware"}
            if forbidden:
                errors.append(f"{rel}: client must not include {sorted(forbidden)}")
        if src_group == "auth":
            # Protocol primitives are transport-independent: no HTTP model,
            # middleware, server or engine headers.
            forbidden = target_groups & {"http", "server", "proxy", "middleware", "engine", "openapi", "otel"}
            if forbidden:
                errors.append(f"{rel}: auth must not include {sorted(forbidden)}")
        for target in targets:
            if target.startswith("auth/detail/") and not rel.startswith("auth/"):
                errors.append(f"{rel}: auth/detail headers are internal to auth/ (included {target})")

    # proto.h is a lightweight model aggregate: no codecs/WebSocket/OpenSSL
    # frames through the transitive closure.
    proto_closure = closure("proto.h", graph)
    for dep in sorted(proto_closure):
        if dep.startswith(("encoding/", "websocket/")):
            errors.append(f"proto.h: transitive dependency on heavy header {dep}")
        if dep.startswith(("client/", "server/", "proxy/", "engine/", "middleware/")):
            errors.append(f"proto.h: model header must not depend on {dep}")

    # Client detail headers stay narrow: H1/H2 protocol pieces must not pull
    # SSE/WebSocket facades, and the shared helpers chunk is only included by
    # the full facade.
    narrow_rules = {
        "client/detail/h1.h": ("sse/", "websocket/", "engine/h2/", "client/detail/helpers.h"),
        "client/detail/h2_protocol.h": ("sse/", "websocket/", "client/detail/helpers.h"),
        "client/detail/h2_session.h": ("sse/", "websocket/", "client/detail/helpers.h"),
        "client/config.h": ("engine/", "encoding/", "http/", "sse/", "websocket/"),
    }
    for header, forbidden_prefixes in narrow_rules.items():
        for dep in sorted(closure(header, graph)):
            if any(dep.startswith(prefix) for prefix in forbidden_prefixes):
                errors.append(f"{header}: transitive dependency on {dep}")

    # Lightweight handler consumers must not pull the full Router (regex,
    # OpenAPI document model, filesystem) back in through the include graph.
    for rel in sorted(graph):
        is_lightweight_consumer = (
            rel in {"http/json.h", "http/extract.h"}
            or rel.startswith("proxy/")
            or rel.startswith("middleware/")
        )
        if is_lightweight_consumer and "http/router.h" in closure(rel, graph):
            errors.append(f"{rel}: lightweight header must not include http/router.h")

    # QUIC/H3 public headers must not carry OS socket headers or Linux-only
    # branches; those belong in quic/detail/udp_*.h and udp_address.h.
    os_header_re = re.compile(
        r'#\s*include\s*<(?:sys/(?:socket|uio)\.h|netinet/|linux/udp\.h|winsock2\.h|ws2tcpip\.h)'
    )
    for rel in graph:
        if not (rel.startswith("quic/") or rel.startswith("engine/h3/")):
            continue
        if rel.startswith("quic/detail/udp_"):
            continue
        text = (PKG / rel).read_text(errors="ignore")
        if os_header_re.search(text):
            errors.append(f"{rel}: OS socket header outside quic/detail/udp_*")
        if "__linux__" in text:
            errors.append(f"{rel}: Linux-only branch outside quic/detail/udp_*")

    return errors


def check_root_headers(graph: dict[str, list[str]]) -> list[str]:
    # Public headers live in domain directories; only the umbrella and the two
    # deliberate root/detail-free aggregates stay at the package root.
    allowed = {"simple_http.h", "no_glaze.h", "proto.h"}
    errors: list[str] = []
    for rel in graph:
        if "/" not in rel and rel not in allowed:
            errors.append(f"{rel}: public headers must live in a domain directory (auth/, http/, ...)")
    return errors


def static_check() -> int:
    graph, errors = load_graph()
    errors.extend(find_cycles(graph))
    errors.extend(check_boundaries(graph))
    errors.extend(check_root_headers(graph))
    if errors:
        for err in errors:
            print(f"header lint: {err}", file=sys.stderr)
        print(f"header lint: FAILED ({len(errors)} error(s))", file=sys.stderr)
        return 1
    print(f"header lint: OK ({len(graph)} headers)")
    return 0


def compile_flags(compile_commands: Path) -> list[str]:
    entries = json.loads(compile_commands.read_text())
    if not entries:
        raise RuntimeError(f"{compile_commands}: no entries")
    entry = next((e for e in entries if "test/unit/" in e["file"]), entries[0])
    raw = entry.get("arguments")
    if raw is None:
        raw = entry["command"].split()
    flags: list[str] = []
    skip_next = False
    for i, arg in enumerate(raw):
        if i == 0:
            continue
        if skip_next:
            skip_next = False
            continue
        if arg == "-c":
            continue
        if arg == "-o":
            skip_next = True
            continue
        if arg.endswith((".cpp", ".cc", ".cxx")):
            continue
        flags.append(arg)

    # xmake package hashes can drift between checkouts; recover a valid
    # ngtcp2/nghttp3 include directory if the recorded one vanished.
    fixed: list[str] = []
    i = 0
    while i < len(flags):
        arg = flags[i]
        if arg == "-I" and i + 1 < len(flags):
            path = Path(flags[i + 1])
            if not path.is_dir():
                candidates = sorted(path.parent.parent.glob("*/include"))
                replacement = next((p for p in candidates if p.is_dir()), None)
                path = replacement or path
            fixed.extend(["-I", str(path)])
            i += 2
            continue
        fixed.append(arg)
        i += 1
    return fixed


def syntax_check(compile_commands: Path, jobs: int, include_otel: bool, max_total_seconds: float | None) -> int:
    flags = compile_flags(compile_commands)
    compiler = shutil.which(os.environ.get("CXX", "")) or "/usr/lib/llvm-24/bin/clang++"
    if not Path(compiler).exists():
        compiler = shutil.which("clang++") or shutil.which("g++") or compiler
    headers = sorted(str(p.relative_to(PKG)) for p in PKG.rglob("*.h"))
    if not include_otel:
        headers = [h for h in headers if h not in {"otel/otel_sdk.h", "otel/otel_impl.h"}]

    def run(rel: str) -> tuple[str, int, str, float]:
        with tempfile.NamedTemporaryFile("w", suffix=".cpp", delete=False) as f:
            f.write(f'#include "simple_http/{rel}"\n')
            name = f.name
        started = time.monotonic()
        try:
            proc = subprocess.run(
                [compiler, "-fsyntax-only", "-x", "c++", *flags, name],
                capture_output=True,
                text=True,
                timeout=120,
            )
            return rel, proc.returncode, proc.stderr, time.monotonic() - started
        except Exception as exc:  # noqa: BLE001 - report probe failures uniformly
            return rel, 1, str(exc), time.monotonic() - started
        finally:
            try:
                os.unlink(name)
            except OSError:
                pass

    failures: list[tuple[str, str]] = []
    timings: list[tuple[float, str]] = []
    started = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        for rel, rc, err, elapsed in pool.map(run, headers):
            timings.append((elapsed, rel))
            if rc:
                failures.append((rel, err))
    total = time.monotonic() - started
    if failures:
        for rel, err in failures:
            print(f"header syntax FAIL {rel}:", file=sys.stderr)
            print("\n".join(err.splitlines()[:12]), file=sys.stderr)
        print(f"header syntax: FAILED ({len(failures)}/{len(headers)})", file=sys.stderr)
        return 1
    # Feature-detection fallback paths must compile on C++20 too: force both
    # std::span and std::format off, then force both on in C++23.
    fallback_source = (
        '#include <simple_http/core/span.h>\n'
        '#include <simple_http/core/format.h>\n'
        '#include <string>\n'
        'int main() { int v[2] = {1, 2}; simple_http::span<const int> s{v}; '
        'return static_cast<int>(simple_http::format("{}", s.size()).size()); }\n'
    )
    base_flags = [f for f in flags if not f.startswith("-std=")]
    for std, defs in (
        ("c++20", ["-DSIMPLE_HTTP_HAS_STD_SPAN=0", "-DSIMPLE_HTTP_HAS_STD_FORMAT=0"]),
        ("c++23", ["-DSIMPLE_HTTP_HAS_STD_SPAN=1", "-DSIMPLE_HTTP_HAS_STD_FORMAT=1"]),
    ):
        with tempfile.NamedTemporaryFile("w", suffix=".cpp", delete=False) as f:
            f.write(fallback_source)
            name = f.name
        try:
            proc = subprocess.run(
                [compiler, "-fsyntax-only", "-x", "c++", f"-std={std}", *defs, *base_flags, name],
                capture_output=True,
                text=True,
                timeout=120,
            )
            if proc.returncode != 0:
                print(f"header fallback FAIL ({std}, {defs})", file=sys.stderr)
                print("\n".join(proc.stderr.splitlines()[:12]), file=sys.stderr)
                return 1
        finally:
            try:
                os.unlink(name)
            except OSError:
                pass
        print(f"header fallback: OK ({std}, {defs[0].split('=')[1]} std span/format)")

    slowest = ", ".join(f"{rel} ({sec:.2f}s)" for sec, rel in sorted(timings, reverse=True)[:5])
    print(f"header syntax: OK ({len(headers)} headers, {total:.1f}s total; slowest: {slowest})")
    if max_total_seconds is not None and total > max_total_seconds:
        print(f"header syntax: baseline exceeded ({total:.1f}s > {max_total_seconds:.1f}s)", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--syntax", action="store_true", help="also compile every header standalone")
    parser.add_argument(
        "--compile-commands",
        type=Path,
        default=ROOT / "compile_commands.json",
        help="compile_commands.json used by --syntax",
    )
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--include-otel", action="store_true", help="include OTel SDK headers in --syntax")
    parser.add_argument(
        "--max-total-seconds",
        type=float,
        default=None,
        help="fail --syntax when the parallel total exceeds this baseline",
    )
    args = parser.parse_args()

    rc = static_check()
    if rc == 0 and args.syntax:
        if not args.compile_commands.exists():
            print(f"header syntax: {args.compile_commands} not found (run: xmake project -k compile_commands)", file=sys.stderr)
            return 1
        rc = syntax_check(args.compile_commands, args.jobs, args.include_otel, args.max_total_seconds)
    return rc


if __name__ == "__main__":
    sys.exit(main())
