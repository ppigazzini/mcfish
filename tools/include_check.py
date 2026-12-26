#!/usr/bin/env python3
"""Hold the includes of src/ to the zone rule, and refuse a circle.

The linker proves the zone rule for calls. A type, an inline function or a constant
crosses a zone through a header and leaves no undefined symbol, so the two link gates
stay green over it. This reads the include lines instead.

Two rules, and neither has a baseline:

  - a file includes its own zone and the zones below it: shell over platform over
    engine;
  - no component includes itself through others. A component is a `.h` with its `.c`:
    headers that form no circle still hide one when each `.c` includes the other's
    header.

An include inside an #if counts as taken, so the verdict is the same at every tier.

Exit codes: 0 clean, 1 findings, 2 the check could not run.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
BELOW = {"engine": 0, "platform": 1, "shell": 2}
# Far under the tree's size. Losing the tree trips it; adding a file never does.
FLOOR = 80
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')


def component(path):
    return path.relative_to(SRC).with_suffix("").as_posix()


def read_includes(files):
    """Return every quoted include as (file, line number, target)."""
    found = []
    for f in files:
        for n, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            m = INCLUDE.match(line)
            if m is None:
                continue
            # The compiler looks beside the file first, then under -Isrc.
            for base in (f.parent, SRC):
                target = (base / m[1]).resolve()
                if target in files:
                    found.append((f, n, target))
                    break
    return found


def reach(graph, start):
    seen, todo = set(), [start]
    while todo:
        for n in graph.get(todo.pop(), ()):
            if n not in seen:
                seen.add(n)
                todo.append(n)
    return seen


def main():
    files = {p.resolve() for ext in ("*.c", "*.h") for p in SRC.rglob(ext)}
    if len(files) < FLOOR:
        print(f"include-check: only {len(files)} files under src/ (floor {FLOOR})")
        return 2
    includes = read_includes(files)

    findings = 0
    graph = {}
    for f, n, target in includes:
        here, there = f.relative_to(SRC).parts[0], target.relative_to(SRC).parts[0]
        if here not in BELOW or there not in BELOW:
            print(f"  NO ZONE  {f.relative_to(ROOT)}:{n} or its target is outside the zones")
            findings += 1
        elif BELOW[there] > BELOW[here]:
            print(
                f"  ZONE     {f.relative_to(ROOT)}:{n}: {here}/ includes {target.relative_to(SRC)}"
            )
            findings += 1
        if component(f) != component(target):
            graph.setdefault(component(f), set()).add(component(target))

    reached = {c: reach(graph, c) for c in graph}
    for f, n, target in includes:
        a, b = component(f), component(target)
        if a != b and a in reached.get(b, ()):
            print(f"  CIRCLE   {f.relative_to(ROOT)}:{n}: {b} includes {a} back")
            findings += 1

    if findings:
        print(f"include-check: {findings} finding(s)")
        return 1
    print(f"include-check: {len(includes)} includes, no zone crossed, no circle")
    return 0


if __name__ == "__main__":
    sys.exit(main())
