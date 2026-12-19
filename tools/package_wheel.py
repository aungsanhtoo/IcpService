"""Builds the Python wheel of icpservice with the native library inside (Phase 4, task 3).

    python tools/package_wheel.py --library build/stage/bin/icpservice.dll --out build/packages
    python tools/package_wheel.py --library stage/lib/libicpservice.so --out packages

The wheel is written directly (a wheel is a ZIP with a .dist-info folder), from
python/pyproject.toml and the files of python/icpservice, so no build tools or network are
needed. Its tag follows the library: py3-none-win_amd64 for icpservice.dll,
py3-none-linux_x86_64 for libicpservice.so. The binding is pure Python (ctypes), so one
wheel per platform serves every Python version from 3.11 on.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import sys
import tomllib
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PYTHON_DIR = ROOT / "python"

# Library file name -> wheel platform tag.
PLATFORMS = {
    "icpservice.dll": "win_amd64",
    "libicpservice.so": "linux_x86_64",
}


def _record_entry(name: str, data: bytes) -> str:
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode("ascii")
    return f"{name},sha256={digest},{len(data)}"


def metadata(project: dict) -> str:
    lines = [
        "Metadata-Version: 2.1",
        f"Name: {project['name']}",
        f"Version: {project['version']}",
        f"Summary: {project.get('description', '')}",
    ]
    if "requires-python" in project:
        lines.append(f"Requires-Python: {project['requires-python']}")
    lines += [f"Requires-Dist: {dep}" for dep in project.get("dependencies", [])]
    return "\n".join(lines) + "\n"


def build(library: Path, out_dir: Path) -> Path:
    if library.name not in PLATFORMS:
        raise SystemExit(f"unknown library '{library.name}': expected one of {', '.join(PLATFORMS)}")
    if not library.is_file():
        raise SystemExit(f"library not found: {library}")
    project = tomllib.loads((PYTHON_DIR / "pyproject.toml").read_text(encoding="utf-8"))["project"]
    name, version = project["name"], project["version"]
    tag = f"py3-none-{PLATFORMS[library.name]}"
    dist_info = f"{name}-{version}.dist-info"

    files: list[tuple[str, bytes]] = []
    for path in sorted((PYTHON_DIR / name).glob("*.py")):
        files.append((f"{name}/{path.name}", path.read_bytes()))
    files.append((f"{name}/{library.name}", library.read_bytes()))
    files.append((f"{dist_info}/METADATA", metadata(project).encode("utf-8")))
    wheel = f"Wheel-Version: 1.0\nGenerator: icpservice package_wheel.py\nRoot-Is-Purelib: false\nTag: {tag}\n"
    files.append((f"{dist_info}/WHEEL", wheel.encode("utf-8")))
    record = [_record_entry(n, d) for n, d in files] + [f"{dist_info}/RECORD,,"]
    files.append((f"{dist_info}/RECORD", ("\n".join(record) + "\n").encode("utf-8")))

    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / f"{name}-{version}-{tag}.whl"
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as zf:
        for n, d in files:
            info = zipfile.ZipInfo(n, date_time=(2026, 1, 1, 0, 0, 0))   # reproducible
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            zf.writestr(info, d)
    return target


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--library", type=Path, required=True, help="icpservice.dll or libicpservice.so")
    parser.add_argument("--out", type=Path, required=True, help="folder for the .whl")
    args = parser.parse_args(argv)
    print(build(args.library, args.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
