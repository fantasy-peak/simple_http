#!/usr/bin/env python3
"""Agent documentation gate.

Checks:
  * AGENTS.md stays a short working manual (line budget);
  * every relative Markdown link in AGENTS.md and docs/agents/*.md resolves;
  * docs/agents/ exists and is linked from AGENTS.md.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGENTS = ROOT / "AGENTS.md"
DOCS_DIR = ROOT / "docs" / "agents"
MAX_AGENTS_LINES = 200

LINK_RE = re.compile(r"\[[^\]]+\]\(([^)]+)\)")

def check_length(errors: list[str]) -> None:
    if not AGENTS.exists():
        errors.append("AGENTS.md is missing")
        return
    count = len(AGENTS.read_text(encoding="utf-8").splitlines())
    if count > MAX_AGENTS_LINES:
        errors.append(f"AGENTS.md has {count} lines (limit {MAX_AGENTS_LINES}); move details into docs/agents/")


def check_links(errors: list[str]) -> None:
    if not DOCS_DIR.is_dir():
        errors.append("docs/agents/ is missing")
        return
    if AGENTS.exists() and "docs/agents/" not in AGENTS.read_text(encoding="utf-8"):
        errors.append("AGENTS.md does not link docs/agents/")
    files = [AGENTS, *sorted(DOCS_DIR.glob("*.md"))]
    for path in files:
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if path != AGENTS and not text.strip():
            errors.append(f"{path.relative_to(ROOT)} is empty")
        # Skip fenced code blocks so C++ lambdas like [&ioc](...) are not links.
        prose = re.sub(r"```.*?```", "", text, flags=re.DOTALL)
        for match in LINK_RE.finditer(prose):
            target = match.group(1).strip()
            if not target or "://" in target or target.startswith("#"):
                continue
            target = target.split("#", 1)[0]
            if not (path.parent / target).resolve().exists():
                errors.append(f"{path.relative_to(ROOT)}: broken link {match.group(1)!r}")


def main() -> int:
    errors: list[str] = []
    check_length(errors)
    check_links(errors)
    if errors:
        for error in errors:
            print(f"lint_agents_docs: {error}", file=sys.stderr)
        return 1
    print("lint_agents_docs: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
