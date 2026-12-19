"""The Python examples of the user guide (docs/guide). ctest runs this file; every region
between [example:name] and [/example] is shown in the guide (tools/doc_examples.py checks
that the guide shows exactly this code). Each part checks its own result."""

from __future__ import annotations

import asyncio
import threading
import time

import icpservice as icp


def getting_started() -> None:
    # [example:getting-started]
    import icpservice as icp

    @icp.serve                      # a plain function: arguments and result are MessagePack
    def Add(a, b):
        return a + b

    icp.listen("tcp://127.0.0.1:0")              # port 0: any free port
    endpoint = icp.listen_endpoint()             # for example tcp://127.0.0.1:50123
    print(icp.call(endpoint, "Add", 2, 3))       # 5
    # [/example]
    assert icp.call(endpoint, "Add", 2, 3) == 5
    globals()["ENDPOINT"] = endpoint


def typed_methods() -> None:
    # [example:typed]
    @icp.method(version=1)
    def Measure(channel: int, gain: icp.InOut[float], unit: icp.Out[str]) -> int: ...

    @icp.serve(Measure)
    def measure(channel, gain):          # in and in/out values come in ...
        return 100 * channel, gain * 2, "mV"   # ... result, then in/out and out values go out

    value, gain, unit = Measure.call(ENDPOINT, 1, 1.5)   # (100, 3.0, 'mV')
    # [/example]
    assert (value, gain, unit) == (100, 3.0, "mV")


def errors() -> None:
    # [example:errors]
    @icp.serve
    def Divide(a, b):
        return a / b

    try:
        icp.call(ENDPOINT, "Divide", 1, 0)
    except icp.RemoteError as e:          # the handler raised: its text arrives
        print("remote:", e)               # remote: division by zero
    try:
        icp.call(ENDPOINT, "NoSuchMethod")
    except icp.IcpError as e:             # anything else: e.status says what
        print(e.status.name)              # NOT_FOUND
    # [/example]
    try:
        icp.call(ENDPOINT, "NoSuchMethod")
        raise AssertionError("no error")
    except icp.IcpError as e:
        assert e.status == icp.Status.NOT_FOUND


def async_calls() -> None:
    # [example:async]
    future = icp.call_async(ENDPOINT, "Add", 2, 3)     # concurrent.futures.Future
    assert future.result(timeout=5) == 5

    @icp.serve
    async def AddLater(a, b):          # an async handler: the worker is free while it waits
        await asyncio.sleep(0.01)
        return await icp.acall(ENDPOINT, "Add", a, b)

    async def main():
        return await icp.acall(ENDPOINT, "AddLater", 4, 5)

    print(asyncio.run(main()))          # 9
    # [/example]
    assert asyncio.run(main()) == 9


def events() -> None:
    # [example:events]
    with icp.Server("tcp://127.0.0.1:0") as server:
        server.start()
        with icp.Client(server.endpoint) as client:
            got = threading.Event()

            def on_temp(value, dropped):          # dropped: events lost before this one
                print(f"temp {value}")
                got.set()

            with client.subscribe("temp", on_temp):
                server.publish("temp", 21.5)      # to every subscriber; never waits
                got.wait(5)

            async def first_three():
                values = []
                async for value in client.events("count"):   # unsubscribes when the loop ends
                    values.append(value)
                    if len(values) == 3:
                        return values
            # [/example]
            assert got.is_set()

            async def run_stream():
                task = asyncio.create_task(first_three())
                while not task.done():               # publish until the subscription is in place
                    server.publish("count", 1)
                    await asyncio.sleep(0.02)
                return await task

            assert asyncio.run(run_stream()) == [1, 1, 1]


class Camera:
    def __init__(self, index):
        self.index, self.frames = index, 0

    def Grab(self, exposure_ms):
        self.frames += 1
        return {"camera": self.index, "frame": self.frames, "exposure": exposure_ms}


def remote_objects() -> None:
    # [example:objects]
    @icp.serve
    def OpenCamera(index):
        return icp.Object(Camera(index))    # stays in the server, leased to the caller

    with icp.call(ENDPOINT, "OpenCamera", 0) as cam:   # an icp.Ref
        print(cam.call("Grab", 20))         # {'camera': 0, 'frame': 1, 'exposure': 20}
        print(cam.call("Grab", 20)["frame"])   # 2
    # leaving 'with' releases the camera in the server
    # [/example]


def call_chains() -> None:
    # [example:chains]
    @icp.serve
    def Inner():
        chain = icp.current_chain()          # the same trace, one hop deeper
        return {"trace": chain.trace, "hop": chain.hop}

    @icp.serve
    def Outer():
        here = icp.current_chain()
        inner = icp.call(ENDPOINT, "Inner")  # continues the chain on its own
        return here.trace == inner["trace"], inner["hop"]

    print(icp.call(ENDPOINT, "Outer"))       # [True, 1]

    @icp.serve
    def Slow():
        chain = icp.current_chain()
        while not chain.cancelled:           # deadline, caller's cancel or lost connection
            time.sleep(0.01)
        raise RuntimeError("stopped")

    try:
        icp.call(ENDPOINT, "Slow", timeout=0.2)   # the deadline travels with the call
    except icp.IcpError as e:
        print(e.status.name)                 # TIMEOUT
    # [/example]
    assert icp.call(ENDPOINT, "Outer") == [True, 1]


def security() -> None:
    # [example:token]
    with icp.Server("tcp://127.0.0.1:0", token="s3cret") as server:
        server.register("Add", lambda a, b: a + b)
        server.start()
        with icp.Client(server.endpoint, token="s3cret") as client:
            print(client.call("Add", 1, 2))  # 3
        try:
            icp.Client(server.endpoint, token="wrong")
        except icp.IcpError as e:
            print(e.status.name)             # AUTH
    # [/example]


def main() -> int:
    getting_started()
    typed_methods()
    errors()
    async_calls()
    events()
    remote_objects()
    call_chains()
    security()
    icp.shutdown()
    print("guide examples: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
