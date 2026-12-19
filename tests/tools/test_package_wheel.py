"""tools/package_wheel.py (Phase 4, task 3): names, tags, contents and RECORD of the wheel."""

from __future__ import annotations

import base64
import hashlib
import sys
import tempfile
import tomllib
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import package_wheel  # noqa: E402


class PackageWheelTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        project = tomllib.loads((ROOT / "python" / "pyproject.toml").read_text(encoding="utf-8"))["project"]
        self.name, self.version = project["name"], project["version"]

    def tearDown(self):
        self.tmp.cleanup()

    def build(self, lib_name: str) -> Path:
        lib = self.dir / lib_name
        lib.write_bytes(b"not really a library")
        return package_wheel.build(lib, self.dir / "out")

    def test_tags_follow_the_library(self):
        self.assertEqual(self.build("icpservice.dll").name, f"{self.name}-{self.version}-py3-none-win_amd64.whl")
        self.assertEqual(self.build("libicpservice.so").name,
                         f"{self.name}-{self.version}-py3-none-linux_x86_64.whl")

    def test_contents_and_record(self):
        wheel = self.build("icpservice.dll")
        dist_info = f"{self.name}-{self.version}.dist-info"
        with zipfile.ZipFile(wheel) as zf:
            names = set(zf.namelist())
            for module in (ROOT / "python" / "icpservice").glob("*.py"):
                self.assertIn(f"icpservice/{module.name}", names)
            self.assertIn("icpservice/icpservice.dll", names)
            self.assertFalse(any("__pycache__" in n for n in names))
            self.assertIn("Tag: py3-none-win_amd64", zf.read(f"{dist_info}/WHEEL").decode())
            meta = zf.read(f"{dist_info}/METADATA").decode()
            self.assertIn(f"Version: {self.version}", meta)
            self.assertIn("Requires-Dist: msgpack", meta)
            # Every file is in RECORD with its hash and size (pip checks them).
            for line in zf.read(f"{dist_info}/RECORD").decode().splitlines():
                path, digest, size = line.split(",")
                if path.endswith("RECORD"):
                    continue
                data = zf.read(path)
                expected = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
                self.assertEqual(digest, f"sha256={expected}", path)
                self.assertEqual(int(size), len(data), path)
                names.discard(path)
            self.assertEqual(names, {f"{dist_info}/RECORD"})

    def test_unknown_library_is_refused(self):
        with self.assertRaises(SystemExit):
            self.build("icpservice.dylib")


if __name__ == "__main__":
    unittest.main()
