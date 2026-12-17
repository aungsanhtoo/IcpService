"""tools/icpgen.py: definition parsing and checks, output of the three generators, and the
generated Python module against the library (signatures, and calls to the C++ sample
server, which is built from the same definition file)."""

import importlib.util
import os
import subprocess
import sys
import tempfile
import textwrap
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "python"))

import icpgen  # noqa: E402

DEVICE = ROOT / "idl" / "device.toml"


def parse(text: str) -> icpgen.Service:
    return icpgen.parse(tomllib.loads(textwrap.dedent(text)), "test.toml")


MINIMAL = """
service = "Calc"
[methods.Add]
params = [["a", "i32"], ["b", "i32"]]
returns = "i32"
"""


class ParseTest(unittest.TestCase):
    def test_device_definition(self):
        s = icpgen.load(DEVICE)
        self.assertEqual((s.name, s.cpp_namespace, s.csharp_namespace), ("Device", "device", "IcpSamples.Device"))
        measure = s.methods[0]
        self.assertEqual([(p.name, p.direction, str(p.type)) for p in measure.params],
                         [("channel", "in", "i32"), ("gain", "inout", "f64"), ("unit", "out", "string")])
        self.assertEqual(str(measure.returns), "i32")
        self.assertEqual(str(s.methods[1].returns), "MoveResult")

    def test_defaults(self):
        s = parse(MINIMAL + '[methods.Reset]\n')
        self.assertEqual((s.cpp_namespace, s.csharp_namespace), ("calc", "Calc"))
        reset = s.methods[1]
        self.assertEqual((reset.version, reset.params, reset.returns), (1, [], icpgen.VOID))

    def test_nested_types(self):
        s = parse("""
            service = "Store"
            [structs.Item]
            fields = [["name", "string"], ["tags", "array<string>"]]
            [methods.Put]
            params = [["items", "array<map<string, array<Item>>>"], ["count", "out u64"]]
        """)
        self.assertEqual(str(s.methods[0].params[0].type), "array<map<string, array<Item>>>")

    def test_structs_are_ordered_by_use(self):
        s = parse("""
            service = "S"
            [structs.Outer]
            fields = [["inner", "Inner"], ["list", "array<Middle>"]]
            [structs.Middle]
            fields = [["inner", "Inner"]]
            [structs.Inner]
            fields = [["x", "i32"]]
            [methods.Get]
            returns = "Outer"
        """)
        self.assertEqual([st.name for st in s.structs], ["Inner", "Middle", "Outer"])

    def assert_error(self, text: str, fragment: str):
        with self.assertRaises(icpgen.DefinitionError) as ctx:
            parse(text)
        self.assertIn(fragment, str(ctx.exception))

    def test_errors(self):
        self.assert_error('[methods.A]\n', "'service = \"Name\"' is missing")
        self.assert_error('service = "S"\n', "no [methods.Name] defined")
        self.assert_error(MINIMAL.replace('"i32"]]', '"int"]]'), "unknown type 'int'")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["b", "ref i32"]'), "unknown type 'ref'")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["b", "array<i32"]'), "ends early")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["b", "map<f64, i32>"]'), "map keys must be")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["b", "i32 x"]'), "unexpected 'x'")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["a", "i32"]'), "parameter 'a' is used twice")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["class", "i32"]'), "C++ keyword")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["params", "i32"]'), "C# keyword")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["lambda", "i32"]'), "reserved in Python")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["self", "i32"]'), "reserved in Python")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["2b", "i32"]'), "not a valid name")
        self.assert_error(MINIMAL.replace('["b", "i32"]', '["b"]'), 'expected ["name", "type"]')
        self.assert_error(MINIMAL + "version = 0\n", "version must be")
        self.assert_error(MINIMAL + 'retruns = "i32"\n', "unknown key(s) retruns")
        self.assert_error(MINIMAL + '[structs.Add]\nfields = [["x", "i32"]]\n', "'Add' is used twice")
        self.assert_error(MINIMAL + '[structs.P]\nfields = [["x", "i32"], ["X", "i32"]]\n', "differ only in case")
        self.assert_error(MINIMAL + '[structs.P]\nfields = [["x", "out i32"]]\n', "struct fields have no direction")
        self.assert_error(MINIMAL + '[structs.P]\nfields = [["p", "P"]]\n', "structs contain each other: P -> P")
        self.assert_error(MINIMAL + '[structs.P]\nfields = []\n', "at least one field")
        self.assert_error(MINIMAL.replace('returns = "i32"', 'returns = "Missing"'), "unknown type 'Missing'")
        self.assert_error(MINIMAL + '[cpp]\nnamespace = "a::new"\n', "C++ keyword")


class GenerateTest(unittest.TestCase):
    def setUp(self):
        self.service = icpgen.load(DEVICE)

    def test_cpp(self):
        text = icpgen.generate_cpp(self.service)
        self.assertIn("inline const icp::Method<std::int32_t(std::int32_t, icp::InOut<double>, "
                      "icp::Out<std::string>)> Measure{", text)
        self.assertIn('ICP_STRUCT_NAME(device::MoveResult, "MoveResult");', text)
        self.assertIn("MSGPACK_DEFINE(code, position)", text)
        self.assertIn("class DeviceProxy {", text)
        self.assertIn("virtual std::int32_t Measure(std::int32_t channel, double& gain, std::string& unit) = 0;", text)

    def test_csharp(self):
        text = icpgen.generate_csharp(self.service)
        self.assertIn("public interface IDevice", text)
        self.assertIn('[IcpMethod("Measure", Version = 1)]', text)
        self.assertIn("int Measure(int channel, ref double gain, out string unit);", text)
        self.assertIn("[property: Key(1)] double Position);", text)

    def test_type_mapping(self):
        s = parse("""
            service = "T"
            [structs.P]
            fields = [["x", "i32"]]
            [methods.M]
            params = [["a", "array<P>"], ["b", "map<string, i64>"], ["c", "inout bytes"], ["d", "out u64"]]
            returns = "array<array<f64>>"
        """)
        cpp, cs, py = icpgen.generate_cpp(s), icpgen.generate_csharp(s), icpgen.generate_python(s)
        self.assertIn("std::vector<std::vector<double>>(std::vector<P>, std::map<std::string, std::int64_t>, "
                      "icp::InOut<icp::bytes>, icp::Out<std::uint64_t>)", cpp)
        self.assertIn("virtual std::vector<std::vector<double>> M(const std::vector<P>& a, "
                      "const std::map<std::string, std::int64_t>& b, icp::bytes& c, std::uint64_t& d) = 0;", cpp)
        self.assertIn("double[][] M(P[] a, Dictionary<string, long> b, ref byte[] c, out ulong d);", cs)
        self.assertIn("def M(self, a: list[P], b: dict[str, icp.i64], c: icp.InOut[bytes], d: icp.Out[icp.u64]) "
                      "-> list[list[float]]:", py)

    def test_output_is_deterministic(self):
        for generate in icpgen.GENERATORS.values():
            self.assertEqual(generate(self.service), generate(icpgen.load(DEVICE)))

    def test_command_line_and_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "device_icp.py"
            tool = [sys.executable, "-I", str(ROOT / "tools" / "icpgen.py"), str(DEVICE)]
            self.assertEqual(subprocess.run(tool + ["--python", str(out)]).returncode, 0)
            self.assertEqual(subprocess.run(tool + ["--python", str(out), "--check"]).returncode, 0)
            out.write_text(out.read_text() + "# edited\n")
            check = subprocess.run(tool + ["--python", str(out), "--check"], capture_output=True, text=True)
            self.assertEqual(check.returncode, 1)
            self.assertIn("out of date", check.stderr)
            bad = Path(tmp) / "bad.toml"
            bad.write_text('service = "S"\n[methods.A]\nreturns = "nope"\n')
            error = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "icpgen.py"), str(bad), "--cpp",
                                    str(Path(tmp) / "x.hpp")], capture_output=True, text=True)
            self.assertEqual(error.returncode, 2)
            self.assertIn("unknown type 'nope'", error.stderr)
            self.assertFalse((Path(tmp) / "x.hpp").exists())


@unittest.skipUnless(os.environ.get("ICPSERVICE_DLL"), "needs ICPSERVICE_DLL")
class GeneratedPythonTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        path = Path(cls.tmp.name) / "device_icp.py"
        path.write_text(icpgen.generate_python(icpgen.load(DEVICE)), encoding="utf-8")
        spec = importlib.util.spec_from_file_location("device_icp", path)
        cls.module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.module)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_signature_matches_the_golden_value(self):
        methods = self.module.Device.__icp_methods__
        self.assertEqual(methods["Measure"].signature, 0x32CA1932FCE7092F)   # C++, C# and Python by hand

    def test_generated_proxy_calls_the_generated_cpp_service(self):
        dll = Path(os.environ["ICPSERVICE_DLL"])
        exe = dll.with_name("measure_server.exe" if sys.platform == "win32" else "measure_server")
        if not exe.is_file():
            self.skipTest("measure_server not built")
        import icpservice as icp

        server = subprocess.Popen([str(exe), "tcp://127.0.0.1:0"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True)
        try:
            endpoint = server.stdout.readline().removeprefix("listening on ").strip()
            device = icp.proxy(self.module.Device, endpoint)
            self.assertEqual(device.Measure(2, 3.0), (600, 3.0, "mV"))
            self.assertEqual(device.MoveTo(2.5, 1.0), self.module.MoveResult(0, 2.5))
        finally:
            server.stdin.close()
            server.wait(10)
            server.stdout.close()

    def test_python_service_from_the_generated_interface(self):
        import icpservice as icp

        module = self.module

        class Impl(module.Device):
            def Measure(self, channel, gain):
                return 7, gain * 2, "V"

            def MoveTo(self, target, speed):
                return module.MoveResult(0, target)

        with icp.Server("tcp://127.0.0.1:0") as server:
            server.register(module.Device, Impl())
            server.start()
            device = icp.proxy(module.Device, server.endpoint)
            self.assertEqual(device.Measure(1, 1.5), (7, 3.0, "V"))


if __name__ == "__main__":
    unittest.main()
