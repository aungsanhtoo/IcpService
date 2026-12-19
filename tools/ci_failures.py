"""Prints the output of each failed ctest test as a GitHub Actions error annotation.

    python tools/ci_failures.py <build directory>

Run by CI after a failed test step. Annotations can be read without signing in to GitHub
(the check run's annotations in the REST API), unlike the job log, so a failure on a CI
machine can be diagnosed from anywhere. Reads <build>/Testing/Temporary/LastTestsFailed.log
and LastTest.log; prints at most the last 60 lines of each failed test's output.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

MAX_LINES = 60
MAX_CHARS = 6000


def escape(text: str) -> str:
    """Workflow command escaping for an annotation message."""
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def outputs(log: str) -> dict[str, str]:
    """Test name -> its output, from LastTest.log."""
    result = {}
    blocks = re.split(r"^\d+/\d+ Testing: ", log, flags=re.M)[1:]
    for block in blocks:
        name = block.split("\n", 1)[0].strip()
        match = re.search(r"^Output:\n-+\n(.*?)^<end of output>", block, flags=re.M | re.S)
        result[name] = match.group(1) if match else block
    return result


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    temp = Path(sys.argv[1]) / "Testing" / "Temporary"
    failed_log = temp / "LastTestsFailed.log"
    if not failed_log.is_file():
        print("::warning title=ctest::no LastTestsFailed.log: the tests did not run to the end")
        return 0
    failed = [line.split(":", 1)[1].strip() for line in failed_log.read_text(errors="replace").splitlines()
              if ":" in line]
    log = (temp / "LastTest.log").read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")
    found = outputs(log)
    for name in failed:
        lines = found.get(name, "(no output in LastTest.log)").rstrip().splitlines()[-MAX_LINES:]
        text = "\n".join(lines)[-MAX_CHARS:]
        print(f"::error title=ctest {name} failed::{escape(text)}")
    print(f"{len(failed)} failed test(s): {', '.join(failed)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
