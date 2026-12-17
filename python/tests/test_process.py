"""Once-per-process behaviour, each in a child interpreter: shutdown() and interpreter exit
while the library still has servers, connections and running handlers."""

import os
import subprocess
import sys
import textwrap
import unittest
from pathlib import Path

PACKAGE_ROOT = str(Path(__file__).resolve().parents[1])


def run_child(code: str, timeout: float = 60) -> subprocess.CompletedProcess:
    prelude = f"import sys; sys.path.insert(0, {PACKAGE_ROOT!r})\n"
    return subprocess.run([sys.executable, "-I", "-c", prelude + textwrap.dedent(code)],
                          capture_output=True, text=True, timeout=timeout, env=os.environ.copy())


class ProcessTest(unittest.TestCase):
    def assert_clean(self, result):
        self.assertEqual(result.returncode, 0, f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
        self.assertNotIn("Traceback", result.stderr)

    def test_shutdown_stops_one_line_calls(self):
        result = run_child("""
            import icpservice as icp
            icp.serve_raw("Echo", lambda req: req)
            icp.listen("tcp://127.0.0.1:0")
            ep = icp.listen_endpoint()
            assert icp.call_raw(ep, "Echo", b"x") == b"x"
            icp.shutdown()
            try:
                icp.call_raw(ep, "Echo", b"x")
            except icp.IcpError as ex:
                assert ex.status == icp.Status.STATE, ex.status
                print("STATE")
        """)
        self.assert_clean(result)
        self.assertIn("STATE", result.stdout)

    def test_exit_while_a_handler_runs(self):
        # The main thread ends while a handler sleeps and a client thread waits for it:
        # the exit handler stops the servers first, so no library thread calls into a
        # finalizing interpreter.
        result = run_child("""
            import threading, time
            import icpservice as icp
            started = threading.Event()
            def slow(req):
                started.set()
                time.sleep(0.5)
                return req
            server = icp.Server("tcp://127.0.0.1:0")
            server.register_raw("Slow", slow)
            server.start()
            icp.serve_raw("Echo", lambda req: req)
            icp.listen("tcp://127.0.0.1:0")
            def caller():
                try:
                    icp.call_raw(server.endpoint, "Slow", b"x")
                except icp.IcpError:
                    pass
            threading.Thread(target=caller, daemon=True).start()
            started.wait(5)
            print("EXITING")
        """)
        self.assert_clean(result)
        self.assertIn("EXITING", result.stdout)

    def test_exit_without_closing_anything(self):
        result = run_child("""
            import icpservice as icp
            servers = []
            for i in range(3):
                s = icp.Server("tcp://127.0.0.1:0")
                s.register_raw("Echo", lambda req: req)
                s.start()
                servers.append(s)
            clients = [icp.Client(s.endpoint) for s in servers]
            for c in clients:
                assert c.call_raw("Echo", b"x") == b"x"
            print("DONE")
        """)
        self.assert_clean(result)
        self.assertIn("DONE", result.stdout)


if __name__ == "__main__":
    unittest.main()
