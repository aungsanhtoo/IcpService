"""Prints the output of each failed ctest test as a GitHub Actions error annotation.

    python tools/ci_failures.py <build directory> [configure log]

Run by CI after a failed test step. Annotations can be read without signing in to GitHub
(the check run's annotations in the REST API), unlike the job log, so a failure on a CI
machine can be diagnosed from anywhere. Reads <build>/Testing/Temporary/LastTestsFailed.log
and LastTest.log. GitHub keeps about 4 KB of an annotation, so each failed test's output is
cut to the part that explains the failure (from the first failure marker of GoogleTest,
xUnit or unittest on; else the last lines) and sent in up to 5 annotations of 3500 characters.

When the tests did not run (the configure or build step failed), it reports the end of the
configure log given (the step's output, saved with tee) and of vcpkg's install log instead.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

MAX_LINES = 80
CHUNK = 3500
MAX_CHUNKS = 5
# First line of a failure report: unittest, GoogleTest, xUnit, Python tracebacks.
MARKER = re.compile(r"^(={20,}|(FAIL|ERROR): |\[  FAILED  \]|.*\[FAIL\]|.*: Failure$|Traceback )", re.M)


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


def report_tail(title: str, path: Path) -> None:
    """The end of a log as annotations: from its first error line, else its last lines."""
    if not path.is_file():
        return
    text = path.read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n").rstrip()
    error = re.search(r"^.*(CMake Error|error:|Error:|FAILED).*$", text, re.M | re.I)
    text = text[error.start():] if error else text
    text = "\n".join(text.splitlines()[-MAX_LINES:])
    chunks = [text[i:i + CHUNK] for i in range(0, len(text), CHUNK)][:MAX_CHUNKS]
    for number, chunk in enumerate(chunks, 1):
        part = f" ({number}/{len(chunks)})" if len(chunks) > 1 else ""
        print(f"::error title={title}{part}::{escape(chunk)}")


def main() -> int:
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    build = Path(sys.argv[1])
    temp = build / "Testing" / "Temporary"
    failed_log = temp / "LastTestsFailed.log"
    if not failed_log.is_file():
        print("::warning title=ctest::no LastTestsFailed.log: the tests did not run to the end")
        if len(sys.argv) == 3:
            report_tail("configure", Path(sys.argv[2]))
        report_tail("vcpkg install", build / "vcpkg-manifest-install.log")
        return 0
    failed = [line.split(":", 1)[1].strip() for line in failed_log.read_text(errors="replace").splitlines()
              if ":" in line]
    log = (temp / "LastTest.log").read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")
    found = outputs(log)
    for name in failed:
        output = found.get(name, "(no output in LastTest.log)").rstrip()
        marker = MARKER.search(output)
        if marker:
            text = output[marker.start():]
        else:
            text = "\n".join(output.splitlines()[-MAX_LINES:])
        chunks = [text[i:i + CHUNK] for i in range(0, len(text), CHUNK)][:MAX_CHUNKS]
        for number, chunk in enumerate(chunks, 1):
            part = f" ({number}/{len(chunks)})" if len(chunks) > 1 else ""
            print(f"::error title=ctest {name} failed{part}::{escape(chunk)}")
    print(f"{len(failed)} failed test(s): {', '.join(failed)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
