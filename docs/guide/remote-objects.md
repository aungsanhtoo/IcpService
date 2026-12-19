# Remote objects

A handler can return an **object that stays in the server**; the caller gets a reference and
calls the object's methods. This fits anything with state and a lifetime: a camera, a file, a
session, a measurement in progress.

<!-- example: docs/examples/python/guide.py#objects -->
```python
@icp.serve
def OpenCamera(index):
    return icp.Object(Camera(index))    # stays in the server, leased to the caller

with icp.call(ENDPOINT, "OpenCamera", 0) as cam:   # an icp.Ref
    print(cam.call("Grab", 20))         # {'camera': 0, 'frame': 1, 'exposure': 20}
    print(cam.call("Grab", 20)["frame"])   # 2
# leaving 'with' releases the camera in the server
```

<!-- example: docs/examples/cpp/guide.cpp#objects-class -->
```cpp
struct Camera {
  int index;
  int frames = 0;
  int grab(int exposure_ms) { return index * 1000 + exposure_ms + ++frames; }
};
```

<!-- example: docs/examples/cpp/guide.cpp#objects -->
```cpp
static const auto camera = icp::Class<Camera>().on("Grab", &Camera::grab);
icp::serve("OpenCamera", [](int index) {
  return icp::Object(std::make_shared<Camera>(Camera{index}), camera);   // stays in the server
});

icp::Ref cam = icp::call<icp::Ref>(endpoint, "OpenCamera", 2);
std::cout << cam.call<int>("Grab", 20) << "\n";   // 2021
// the last copy of 'cam' releases the camera in the server
```

<!-- example: docs/examples/dotnet/Program.cs#objects -->
```csharp
Icp.Serve("OpenCamera", (int index) => new IcpObject(new Camera(index)));   // stays in the server

using (IcpRef cam = Icp.Call<IcpRef>(endpoint, "OpenCamera", 2))
{
    Console.WriteLine(cam.Call<int>("Grab", 20));    // 2021
    Console.WriteLine(cam.Call<int>("Grab", 20));    // 2022
}   // Dispose releases the camera in the server
```

| | Python | C++ | C# |
|---|---|---|---|
| Return an object | `icp.Object(obj)` | `icp::Object(shared_ptr, icp::Class<T>().on(...))` | `new IcpObject(obj)` |
| Reference | `icp.Ref` (`with`, `release()`) | `icp::Ref` (last copy releases) | `IcpRef` (`Dispose`) |
| Call | `ref.call("Grab", 20)` | `ref.call<int>("Grab", 20)` | `ref.Call<int>("Grab", 20)`, or a typed view `ref.As<ICamera>()` |

Python and C# export the object's public methods by name; C++ lists them in an `icp::Class`.

## Lifetime: leases

An object belongs to the server; the caller holds a **lease** on it:

- It lives while the calling client is connected.
- When the client's last connection closes, a **grace period** starts (default 10 s,
  `set_object_grace`). A reconnect within it keeps the objects; otherwise they are freed.
  A crashed client therefore never leaks objects in the server.
- The caller releases it at once by releasing the reference (`with`, `Dispose`, the last
  `icp::Ref`).
- The server can **revoke** it at any time (`revoke(id)`), for example when the device is
  unplugged; later calls fail with `NOT_FOUND`.
- Stopping the server frees all its objects.

The object is freed (its destructor, `Dispose`, or `close` runs) once, after the last call on it
has finished. Calls on one object can run at the same time: make it thread-safe like a handler.
`object_count` shows how many objects a server holds, for leak checks in tests.

| | Python | C++ | C# |
|---|---|---|---|
| Grace period | `server.set_object_grace(seconds)` | `icp_server_set_object_grace(server.handle(), ms)` | `server.ObjectGrace = TimeSpan` |
| Revoke | `server.revoke(id)` | `icp_server_revoke(server.handle(), id)` | `server.Revoke(id)` |
| Count | `server.object_count` | `icp_server_object_count(server.handle())` | `server.ObjectCount` |
