"""Remote objects (Phase 3, task 6): icp.Object in a handler's result, icp.Ref on the
caller's side, leases, revoke and leak checks."""

from __future__ import annotations

import asyncio
import gc
import threading
import time
import unittest

import icpservice as icp
from icpservice import Client, IcpError, RemoteError, Server, Status
from icpservice import _objects

from . import _default


def eventually(condition, timeout: float = 3.0) -> bool:
    until = time.monotonic() + timeout
    while not condition() and time.monotonic() < until:
        time.sleep(0.01)
    return condition()


class Camera:
    alive = 0
    lock = threading.Lock()

    def __init__(self, index: int):
        self.index = index
        self.frames = 0
        self.closed = False
        with Camera.lock:
            Camera.alive += 1

    def Grab(self, exposure):
        with Camera.lock:
            self.frames += 1
            return self.index * 100 + exposure + self.frames

    def Frames(self):
        return self.frames

    async def GrabLater(self, exposure):
        await asyncio.sleep(0.01)
        return self.Grab(exposure)

    def Twin(self, offset):   # an object returning an object
        return icp.Object(Camera(self.index + offset))

    def Fail(self):
        raise ValueError("lens cap is on")

    def _secret(self):
        return 42

    def close(self):   # runs when the object is freed (no on_free given)
        self.closed = True
        with Camera.lock:
            Camera.alive -= 1


class ObjectTest(unittest.TestCase):
    def setUp(self):
        Camera.alive = 0
        self.opened: list[Camera] = []
        server = Server("tcp://127.0.0.1:0")
        self.server = server

        def open_camera(index):
            camera = Camera(index)
            self.opened.append(camera)
            return icp.Object(camera)

        async def open_later(index):
            await asyncio.sleep(0.01)
            return icp.Object(Camera(index))

        def open_pair(index):   # objects inside a larger result
            return {"left": icp.Object(Camera(index)), "right": icp.Object(Camera(index + 1))}

        def open_then_fail(index):
            return [icp.Object(Camera(index)), object()]   # cannot be encoded: the export is undone

        def grab_through(ref, exposure):   # a reference received as an argument
            self.assertFalse(ref.bound)
            return ref.on(self.peer).call("Grab", exposure)

        server.register("Open", open_camera)
        server.register("OpenLater", open_later)
        server.register("OpenPair", open_pair)
        server.register("OpenThenFail", open_then_fail)
        server.register("GrabThrough", grab_through)
        server.start(4)
        self.peer = server.endpoint

    def tearDown(self):
        self.server.close()
        self.assertEqual(Camera.alive, 0)
        self.assertEqual(_objects.exported_count(), 0)

    def count(self) -> int:
        return self.server.object_count

    def test_call_and_release_through_the_pool(self):
        cam = icp.call(self.peer, "Open", 3)
        self.assertIsInstance(cam, icp.Ref)
        self.assertTrue(cam.bound)
        self.assertTrue(cam.owner)
        self.assertEqual(cam.call("Grab", 20), 321)
        self.assertEqual(cam.call_async("Grab", 20).result(5), 322)
        self.assertEqual(asyncio.run(cam.acall("GrabLater", 20)), 323)   # an async def method
        self.assertEqual(cam.call("Frames"), 3)
        self.assertEqual(self.count(), 1)
        self.assertEqual(Camera.alive, 1)
        cam.release()
        self.assertFalse(cam.owner)
        cam.release()   # idempotent
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))
        self.assertTrue(self.opened[0].closed)
        with self.assertRaises(IcpError) as caught:
            cam.call("Grab", 0)
        self.assertEqual(caught.exception.status, Status.NOT_FOUND)

    def test_with_block_and_objects_returned_by_objects(self):
        with icp.call(self.peer, "Open", 3) as cam:
            with cam.call("Twin", 4) as twin:
                self.assertTrue(twin.owner)
                self.assertNotEqual(twin.id, cam.id)
                self.assertEqual(twin.call("Grab", 0), 701)
                self.assertEqual(self.count(), 2)
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))

    def test_method_errors(self):
        with icp.call(self.peer, "Open", 1) as cam:
            with self.assertRaisesRegex(RemoteError, "no method 'Nope'"):
                cam.call("Nope")
            with self.assertRaisesRegex(RemoteError, "no method '_secret'"):
                cam.call("_secret")
            with self.assertRaisesRegex(RemoteError, "no method '__init__'"):
                cam.call("__init__", 1)
            with self.assertRaisesRegex(RemoteError, "no method 'close'"):   # only the server frees it
                cam.call("close")
            with self.assertRaisesRegex(RemoteError, "lens cap is on"):
                cam.call("Fail")
            with self.assertRaisesRegex(RemoteError, "expects 1 argument"):
                cam.call("Grab")
            self.assertEqual(cam.call("Grab", 0), 101)   # still usable

    def test_client_handle_deferred_reply_and_async_call(self):
        with Client(self.peer) as client:
            later = client.call("OpenLater", 5)   # exported through a deferred reply
            self.assertEqual(later.call("Grab", 1), 502)
            ref = client.call_async("Open", 6).result(5)
            self.assertEqual(ref.call("Grab", 0), 601)
            ref.release()   # one-way through the client
            self.assertTrue(eventually(lambda: self.count() == 1))
            with self.assertRaises(IcpError) as caught:
                ref.call("Grab", 0)
            self.assertEqual(caught.exception.status, Status.NOT_FOUND)
            later.release()
        self.assertTrue(eventually(lambda: self.count() == 0))

    def test_objects_inside_a_larger_result(self):
        pair = icp.call(self.peer, "OpenPair", 2)
        self.assertEqual(pair["left"].call("Grab", 0), 201)
        self.assertEqual(pair["right"].call("Grab", 0), 301)
        self.assertEqual(self.count(), 2)
        for ref in pair.values():
            ref.release()
        self.assertTrue(eventually(lambda: self.count() == 0))

    def test_a_failed_reply_frees_its_exports(self):
        with self.assertRaises(RemoteError):
            icp.call(self.peer, "OpenThenFail", 1)
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))

    def test_reference_passed_as_an_argument(self):
        with icp.call(self.peer, "Open", 5) as cam:
            self.assertEqual(icp.call(self.peer, "GrabThrough", cam, 0), 501)
            passed = icp.unpack(icp.pack(cam))   # read outside a reply: not bound, no lease
            self.assertEqual(passed, cam)
            self.assertFalse(passed.bound)
            self.assertFalse(passed.owner)
            with self.assertRaises(IcpError) as caught:
                passed.call("Grab", 0)
            self.assertEqual(caught.exception.status, Status.STATE)
            bound = passed.on(self.peer)
            self.assertFalse(bound.owner)
            self.assertEqual(bound.call("Grab", 0), 502)
            del passed, bound
            gc.collect()
            self.assertEqual(self.count(), 1)   # references without the lease never release

    def test_garbage_collection_releases(self):
        cam = icp.call(self.peer, "Open", 1)
        self.assertEqual(self.count(), 1)
        del cam
        gc.collect()
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))

    def test_revoke(self):
        cam = icp.call(self.peer, "Open", 1)
        self.server.revoke(cam.id)
        self.assertEqual(self.count(), 0)
        self.assertTrue(eventually(lambda: Camera.alive == 0))
        with self.assertRaises(IcpError) as caught:
            cam.call("Grab", 0)
        self.assertEqual(caught.exception.status, Status.NOT_FOUND)
        with self.assertRaises(IcpError) as caught:
            self.server.revoke(cam.id)
        self.assertEqual(caught.exception.status, Status.NOT_FOUND)
        cam.release()   # the object is gone: nothing happens

    def test_lease_ends_when_the_client_goes(self):
        self.server.set_object_grace(0)
        client = Client(self.peer)
        cam = client.call("Open", 1)
        self.assertEqual(self.count(), 1)
        client.close()   # 'cam' keeps the Python object, not the connection
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))
        cam.release()    # the client is closed: ignored
        with self.assertRaises(ValueError):
            cam.call("Grab", 0)

    def test_grace_period_keeps_objects(self):
        self.server.set_object_grace(30)
        client = Client(self.peer)
        cam = client.call("Open", 1)
        client.close()
        time.sleep(0.2)
        self.assertEqual(self.count(), 1)   # within the grace period
        cam.release()   # goes to a closed client: ignored; the server frees it when it stops
        with self.assertRaises(ValueError):
            self.server.set_object_grace(-1)

    def test_server_stop_frees_every_object(self):
        refs = [icp.call(self.peer, "Open", i) for i in range(3)]
        self.assertEqual(self.count(), 3)
        self.server.stop()
        self.assertEqual(self.count(), 0)
        self.assertEqual(Camera.alive, 0)
        self.assertEqual(_objects.exported_count(), 0)
        del refs

    def test_on_free(self):
        freed = threading.Event()
        server = Server("tcp://127.0.0.1:0")
        server.register("Make", lambda: icp.Object({"a": 1}, on_free=freed.set))
        server.start()
        try:
            ref = icp.call(server.endpoint, "Make")
            with self.assertRaisesRegex(RemoteError, "no method 'keys_'"):
                ref.call("keys_")
            self.assertEqual(ref.call("get", "a"), 1)   # a dict's own method
            ref.release()
            self.assertTrue(freed.wait(3))
        finally:
            server.close()

    def test_object_outside_a_result(self):
        with self.assertRaises(IcpError) as caught:
            icp.pack(icp.Object(object()))
        self.assertEqual(caught.exception.status, Status.STATE)
        with self.assertRaises(TypeError):
            icp.Object(None)

        # ... also as an argument of a call a handler makes
        def relay():
            return icp.call(self.peer, "GrabThrough", icp.Object(Camera(0)), 0)

        server = Server("tcp://127.0.0.1:0")
        server.register("Relay", relay)
        server.start()
        try:
            with self.assertRaisesRegex(RemoteError, "only be returned"):
                icp.call(server.endpoint, "Relay")
        finally:
            server.close()
        Camera.alive = 0   # the Camera made by relay() was never exported

    def test_many_objects_do_not_leak(self):
        with Client(self.peer) as client:
            for i in range(200):
                with client.call("Open", i) as cam:
                    cam.call("Grab", 0)
        self.assertTrue(eventually(lambda: self.count() == 0 and Camera.alive == 0))
        self.assertTrue(eventually(lambda: _objects.exported_count() == 0))

    def test_method_name(self):
        ref = icp.Ref(0x00A1B2C3D4E5F607)
        self.assertEqual(ref.method_name("Grab"), "#00a1b2c3d4e5f607.Grab")
        self.assertEqual(repr(ref), "icp.Ref(00a1b2c3d4e5f607)")
        self.assertEqual(icp.pack(ref), b"\xd7\x01\x00\xa1\xb2\xc3\xd4\xe5\xf6\x07")   # fixext 8, type 1


class DefaultServerObjectTest(unittest.TestCase):
    """Objects of the default server (icp.serve)."""

    def test_default_server(self):
        icp.serve("ObjectsOpenCamera", lambda index: icp.Object(Camera(index)))
        peer = _default.endpoint()
        Camera.alive = 0
        with icp.call(peer, "ObjectsOpenCamera", 7) as cam:
            self.assertEqual(cam.call("Grab", 0), 701)
            self.assertEqual(Camera.alive, 1)
        self.assertTrue(eventually(lambda: Camera.alive == 0))


if __name__ == "__main__":
    unittest.main()
