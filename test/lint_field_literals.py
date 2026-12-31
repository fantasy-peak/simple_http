#!/usr/bin/env python3
"""Reject HTTP field-name string literals outside core/http_field.h.

The `field::` constants are the single spelling of every wire field name. This
check keeps new protocol code from drifting back to ad-hoc literals.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ROOT / "include" / "simple_http"
FIELD_HEADER = INCLUDE / "core" / "http_field.h"

# Wire tables and the field header itself are allowed to spell the names.
EXCLUDE = {
    FIELD_HEADER,
    INCLUDE / "engine" / "h2" / "hpack_static_table.h",
    INCLUDE / "engine" / "h2" / "hpack_encoder.h",
}

# Names that share a spelling with an HTTP field but live in another namespace.
ALLOW = {
    ("http/validation.h", "range"),           # validation rule name
    ("http/validation_rules.h", "range"),     # validation rule name
    ("openapi/openapi_doc.h", "cookie"),      # OpenAPI parameter location
    ("client/cookie_jar.h", "expires"),       # cookie attribute
}


# `value_has_token(value, "token")` names a Connection token value, not a field
# name. Hide just the call so a field-name literal elsewhere on the same line
# is still caught.
VALUE_TOKEN_CALL = re.compile(r'value_has_token\([^()]*\)')


def field_names() -> dict[str, str]:
    text = FIELD_HEADER.read_text()
    return {m.group(2): m.group(1) for m in re.finditer(r'std::string_view\s+(\w+)\s*=\s*"([^"]+)"', text)}


def main() -> int:
    names = field_names()
    # `keep-alive` is also a Connection token value; it is intentionally not
    # rewritten outside http_field.h.
    names.pop("keep-alive", None)

    problems = []
    for path in sorted(INCLUDE.rglob("*.h")):
        if path in EXCLUDE:
            continue
        rel = path.relative_to(INCLUDE).as_posix()
        for lineno, line in enumerate(path.read_text().splitlines(), 1):
            stripped = line.lstrip()
            if stripped.startswith(("//", "*", "/*", "#")):
                continue
            scanned = VALUE_TOKEN_CALL.sub("", line)
            for wire, name in names.items():
                if f'"{wire}"' not in scanned or (rel, wire) in ALLOW:
                    continue
                problems.append((rel, lineno, name, wire, line.strip()))

    for rel, lineno, name, wire, line in problems:
        print(f'{rel}:{lineno}: use field::{name} instead of "{wire}"')
        print(f"    {line}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
