"""Keeps the user guide's code in step with example programs that run as tests (Phase 4, task 4).

The guide (docs/**/*.md) shows code only from example programs under docs/examples, which
ctest builds and runs. In the markdown, a marker line names the code a block must show:

    <!-- example: docs/examples/python/events.py#subscribe -->
    ```python
    ...
    ```

'#subscribe' is a region of the file, the lines between a line containing [example:subscribe]
and the next line containing [/example] (in a comment of any language), shown dedented.
Without '#region', the whole file is shown, minus lines holding region markers.

    python tools/doc_examples.py --check   # exit 1 if a block differs from its file (ctest)
    python tools/doc_examples.py --write   # copy the files' code into the blocks

--check also requires that every function ICP_API declares in native/include/icpservice.h has a
section "### <name>" in docs/reference/c-api.md.
"""

from __future__ import annotations

import argparse
import difflib
import re
import sys
import textwrap
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCS = ROOT / "docs"
HEADER = ROOT / "native" / "include" / "icpservice.h"
REFERENCE = DOCS / "reference" / "c-api.md"

MARKER = re.compile(r"^<!-- example: (?P<path>[^#\s]+)(?:#(?P<region>[\w-]+))? -->\s*$")
FENCE = re.compile(r"^```")
REGION_LINE = re.compile(r"\[/?example(?::[\w-]+)?\]")


def snippet(path: Path, region: str | None) -> str:
    """The code a block shows: a region of the file, or the whole file without markers."""
    lines = path.read_text(encoding="utf-8").splitlines()
    if region is None:
        kept = [line for line in lines if not REGION_LINE.search(line)]
    else:
        start = next((i for i, line in enumerate(lines) if f"[example:{region}]" in line), None)
        if start is None:
            raise ValueError(f"{path.relative_to(ROOT)}: no region [example:{region}]")
        end = next((i for i in range(start + 1, len(lines)) if "[/example]" in lines[i]), None)
        if end is None:
            raise ValueError(f"{path.relative_to(ROOT)}: region '{region}' has no [/example]")
        kept = [line for line in lines[start + 1:end] if not REGION_LINE.search(line)]
    while kept and not kept[0].strip():
        kept.pop(0)
    while kept and not kept[-1].strip():
        kept.pop()
    return textwrap.dedent("\n".join(kept))


def process(md: Path, write: bool) -> list[str]:
    """Checks (or rewrites) the example blocks of one markdown file; returns the problems."""
    problems: list[str] = []
    lines = md.read_text(encoding="utf-8").splitlines()
    out: list[str] = []
    i = 0
    while i < len(lines):
        line = lines[i]
        out.append(line)
        match = MARKER.match(line)
        i += 1
        if not match:
            continue
        where = f"{md.relative_to(ROOT)}:{i}"
        if i >= len(lines) or not FENCE.match(lines[i]):
            problems.append(f"{where}: an example marker must be followed by a ``` block")
            continue
        out.append(lines[i])   # the opening fence, with its language
        end = next((j for j in range(i + 1, len(lines)) if FENCE.match(lines[j])), None)
        if end is None:
            problems.append(f"{where}: the block is not closed")
            break
        shown = "\n".join(lines[i + 1:end])
        source = ROOT / match["path"]
        try:
            code = snippet(source, match["region"])
        except (OSError, ValueError) as e:
            problems.append(f"{where}: {e}")
            code = shown
        if shown != code:
            if write:
                print(f"updated {where}")
            else:
                diff = "\n".join(difflib.unified_diff(shown.splitlines(), code.splitlines(), "guide", match["path"],
                                                      lineterm=""))
                problems.append(f"{where}: the block differs from {match['path']}"
                                f"{'#' + match['region'] if match['region'] else ''}:\n{diff}")
        out.extend(code.splitlines() if write else lines[i + 1:end])
        out.append(lines[end])
        i = end + 1
    if write:
        md.write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
    return problems


def api_problems() -> list[str]:
    header = HEADER.read_text(encoding="utf-8")
    functions = re.findall(r"^ICP_API\b[^;]*?\b(icp_\w+)\s*\(", header, re.MULTILINE | re.DOTALL)
    if not REFERENCE.is_file():
        return [f"{REFERENCE.relative_to(ROOT)} is missing"]
    reference = REFERENCE.read_text(encoding="utf-8")
    documented = set(re.findall(r"^### (icp_\w+)\s*$", reference, re.MULTILINE))
    problems = [f"{REFERENCE.relative_to(ROOT)}: no section '### {f}'" for f in functions if f not in documented]
    problems += [f"{REFERENCE.relative_to(ROOT)}: '### {f}' is not in icpservice.h"
                 for f in sorted(documented - set(functions))]
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="fail if a block differs from its example")
    mode.add_argument("--write", action="store_true", help="copy the examples' code into the guide")
    args = parser.parse_args(argv)
    problems: list[str] = []
    pages = sorted(DOCS.rglob("*.md"))
    for md in pages:
        problems += process(md, args.write)
    if args.check:
        problems += api_problems()
    for p in problems:
        print(p, file=sys.stderr)
    if not problems:
        print(f"{len(pages)} pages checked" if args.check else "done")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
