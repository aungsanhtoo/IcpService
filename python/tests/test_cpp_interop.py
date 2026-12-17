"""Python client against the C++ sample server (samples/cpp/measure): the C++ server ↔
Python client pair of the language matrix. Skipped when the sample is not built next to
the library in ICPSERVICE_DLL."""

import os
import subprocess
import sys
import unittest
from pathlib import Path

import icpservice as icp
from icpservice import IcpError, RemoteError, Status

from .test_typed import Measure, MoveResult, MoveTo


@icp.interface
class CppDevice:
    """The typed methods of the C++ sample (idl/device.toml, written by hand here)."""

    def Measure(self, channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    def MoveTo(self, target: float, speed: float) -> MoveResult: ...


def _server_path():
    dll = os.environ.get("ICPSERVICE_DLL")
    if not dll:
        return None
    exe = Path(dll).with_name("measure_server.exe" if sys.platform == "win32" else "measure_server")
    return exe if exe.is_file() else None


@unittest.skipIf(_server_path() is None, "measure_server not built next to ICPSERVICE_DLL")
class CppInteropTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.process = subprocess.Popen([str(_server_path()), "tcp://127.0.0.1:0"], stdin=subprocess.PIPE,
                                       stdout=subprocess.PIPE, text=True)
        line = cls.process.stdout.readline()
        prefix = "listening on "
        if not line.startswith(prefix):
            cls.process.kill()
            raise RuntimeError(f"measure_server did not start: {line!r}")
        cls.endpoint = line[len(prefix):].strip()

    @classmethod
    def tearDownClass(cls):
        cls.process.stdin.close()   # end of input stops the server
        try:
            cls.process.wait(5)
        except subprocess.TimeoutExpired:
            cls.process.kill()
        cls.process.stdout.close()

    def test_typed_measure(self):
        self.assertEqual(Measure.call(self.endpoint, 1, 2.0), (200, 2.0, "mV"))
        self.assertEqual(Measure.call(self.endpoint, 3, 0.5), (300, 1.0, "mV"))   # C++ clamps to 1..8

    def test_cpp_exception(self):
        with self.assertRaises(RemoteError) as ctx:
            Measure.call(self.endpoint, 9, 2.0)
        self.assertIn("no channel 9", str(ctx.exception))

    def test_struct_result(self):
        self.assertEqual(MoveTo.call(self.endpoint, 12.5, 3.0), MoveResult(0, 12.5))
        self.assertEqual(MoveTo.call(self.endpoint, 12.5, 0.0), MoveResult(1, 0.0))

    def test_proxy(self):
        device = icp.proxy(CppDevice, self.endpoint)
        self.assertEqual(device.Measure(1, 9.0), (800, 8.0, "mV"))
        self.assertEqual(device.MoveTo(1.5, 1.0), MoveResult(0, 1.5))

    def test_plain_function(self):
        self.assertEqual(icp.call(self.endpoint, "Add", 2, 3), 5)

    def test_plain_function_argument_error_from_cpp(self):
        with self.assertRaises(RemoteError) as ctx:
            icp.call(self.endpoint, "Add", 2)
        self.assertIn("expects 2 argument(s)", str(ctx.exception))

    def test_wrong_signature(self):
        @icp.method("Measure")
        def Wrong(channel: int, gain: float) -> int: ...

        with self.assertRaises(IcpError) as ctx:
            Wrong.call(self.endpoint, 1, 2.0)
        self.assertEqual(ctx.exception.status, Status.PROTOCOL)


if __name__ == "__main__":
    unittest.main()
