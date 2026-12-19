"""Package check: a server, a call and an event through the installed wheel."""

import sys
import threading

import icpservice as icp


def main() -> int:
    got = threading.Event()
    with icp.Server("tcp://127.0.0.1:0") as server:
        server.register("Add", lambda a, b: a + b)
        server.start()
        with icp.Client(server.endpoint) as client:
            if client.call("Add", 2, 3) != 5:
                print("package check: wrong sum")
                return 1
            with client.subscribe("temp", lambda t: t == 21.5 and got.set()):
                server.publish("temp", 21.5)
                if not got.wait(5):
                    print("package check: no event")
                    return 1
    print(f"package check: ok ({icp.version()}, {icp.library_path()})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
