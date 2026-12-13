"""Runs the Measure sample: starts measure_server on a free port, runs measure_client
against it, then stops the server. Used by ctest (sample.cpp.measure).

    python run_demo.py <measure_server.exe> <measure_client.exe> [endpoint]

The endpoint defaults to tcp://127.0.0.1:0 (a free port); pipe://Name works the same way.
"""
import subprocess
import sys


def main() -> int:
    server_exe, client_exe = sys.argv[1], sys.argv[2]
    endpoint = sys.argv[3] if len(sys.argv) > 3 else "tcp://127.0.0.1:0"
    server = subprocess.Popen([server_exe, endpoint], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True)
    try:
        line = server.stdout.readline().strip()   # "listening on tcp://127.0.0.1:<port>"
        print(f"server: {line}", flush=True)
        if not line.startswith("listening on "):
            print("server did not start", file=sys.stderr)
            return 1
        endpoint = line.removeprefix("listening on ")
        client = subprocess.run([client_exe, endpoint], timeout=60)
        return client.returncode
    finally:
        server.stdin.close()   # end of input stops the server
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()


if __name__ == "__main__":
    sys.exit(main())
