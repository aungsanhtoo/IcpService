# Phase 4 (production, v1.0 Local): plan and decisions

Branch `phase4/production`, based on `main` after `v1.0-rc.1`. Weeks 14–15 of the development
plan. Exit criterion (M4): *named-pipe ACL; packages built; documentation complete*, and the
release **v1.0 Local** (version 1.0.0).

The C API is frozen since 1.0.0-rc.1: Phase 4 only appends functions to `icpservice.h`, adds
optional handshake keys and sends new frame types only to peers that announce them.

## Tasks

| Task | What | Exit |
|---|---|---|
| 1 Events | One-way messages from a server to the clients that subscribed to a topic (sensor readings, images, progress). C API, C++ wrapper, C# and Python | Publish and subscribe in every language pair; reconnect re-subscribes; a slow subscriber never blocks the publisher |
| 2 Pipe access | A function that admits more accounts to a named pipe than the default (the server's user and SYSTEM), for example a group or a service account | DACL read back in a test; another account admitted only when listed |
| 3 Packages | NuGet `IcpService.Net` and the Python wheel `icpservice`, each with the native library inside (Windows x64 and Linux x64), and a C++ ZIP with headers, import library, DLL and a CMake package config; built by CI | A sample runs from each package in a clean folder, in CI |
| 4 Documentation | User guide (getting started in each language, concepts, errors, threading, call chains, remote objects, events, security, deployment) and a C API reference; README rewritten for users | Every public function and binding feature documented; the guide's examples run as tests |
| 5 M4 | M4 report, version 1.0.0 (suffix dropped), merge into `main`, tag `v1.0.0`, report and plan v2.5 | CI green on `main` |

Optional, if time is left (otherwise Phase 5): asynchronous methods in the code generator,
reference types in typed methods, lower overhead of Python `async def` handlers (all three
open points of the M3 report).

## Task 1: events, design (implemented; see the decisions below)

**C API** (appended):

```c
typedef void (*icp_event_cb)(const char* topic, const uint8_t* data, size_t len,
                             uint64_t dropped, void* user_data);

/* Send 'data' to every client connected to 'server' that subscribed to 'topic'. Never
   blocks: each connection has a bounded queue of events (see below). */
ICP_API int icp_server_publish(icp_server* server, const char* topic,
                               const uint8_t* data, size_t len);

/* Receive the events of 'topic' from the server 'client' is connected to. 'callback' runs
   on the client handle's event thread, one event at a time, in the order the server
   published. Re-subscribed automatically after a reconnect. */
ICP_API int icp_client_subscribe(icp_client* client, const char* topic,
                                 icp_event_cb callback, void* user_data);
ICP_API int icp_client_unsubscribe(icp_client* client, const char* topic);
```

**Protocol** (still version 1): a client that knows events announces `"ev": true` in its
handshake. Subscribing is a request to the reserved method `"#sub"` (unsubscribing `"#unsub"`)
with the topic as the raw UTF-8 payload (not MessagePack); the server replies with an empty
response. An event is an `Event` frame (type 4, already reserved) with the topic in the method
field, the data as payload, and the number of earlier events of the topic dropped for this
connection in the request-id field (0 normally). A server sends `Event` frames only
to clients that announced `"ev"` and subscribed, so older clients never see one.

**Topics:** exact names (UTF-8, at most 255 bytes, like method names); no wildcards in v1.0.

**A slow subscriber** must never block the publisher or other subscribers. Each connection
keeps at most 1000 events or 16 MiB of events waiting to be sent, whichever comes first;
when full, the oldest waiting events of that connection are dropped. The next event delivered
carries the number dropped (`dropped`), so a subscriber can tell that it missed some. Events
are not stored for clients that are not connected.

**Bindings:**

| | Publish | Subscribe |
|---|---|---|
| C++ | `server.publish("temp", 21.5)` | `auto sub = client.subscribe<double>("temp", [](double t) { ... });` (unsubscribes when destroyed) |
| C# | `server.Publish("temp", 21.5)` | `using var sub = client.Subscribe<double>("temp", t => ...);` and `await foreach (var t in client.Events<double>("temp", ct))` |
| Python | `server.publish("temp", 21.5)` | `with client.subscribe("temp", on_temp):` and `async for t in client.events("temp"):` |

Values are MessagePack, as for calls. Tests in native code, the C++ wrapper, C# and Python. The
cross-language sample (a C++ sensor publishing to C# and Python subscribers) comes with task 4,
the documentation: every binding uses the same native code, so the tests already cover the wire.

## Task 2: pipe access, design (implemented; see the decisions below)

```c
/* Before icp_server_start: also admit these accounts to a pipe:// server, besides the
   server's own user and SYSTEM. 'accounts': user or group names separated by ';'
   ("BUILTIN\\Users;CONTOSO\\svc-icp"), or a complete SDDL string starting with "D:".
   ICP_ERR_INVALID_ARG for an unknown account, for a tcp:// server, or off Windows. */
ICP_API int icp_server_set_pipe_access(icp_server* server, const char* accounts);
```

The default stays as frozen: only the server's user and SYSTEM. Bindings: `Server` option in
each language. Test: read the DACL back and check the listed account's SID is in it.

## Decisions

Recorded per task as the work goes on, as in Phases 1–3.

### Task 1: events

1. **Three functions appended** (`icp_server_publish`, `icp_client_subscribe`,
   `icp_client_unsubscribe`) and the callback type `icp_event_cb`: 44 functions. Nothing frozen
   changed; the handshake key `"ev"` is optional, so 1.0.0-rc.1 peers still work with 1.0 peers
   both ways (an old client simply cannot subscribe: `"#sub"` from a client that did not announce
   events gets `ICP_ERR_STATE`).
2. **The topic travels as raw UTF-8**, in `"#sub"`/`"#unsub"` payloads and in the Event frame's
   method field: it is a name, like a method name, so it needs no MessagePack. Topic rules are
   those of method names: 1 to 255 bytes, no NUL; exact names, no wildcards.
3. **The drop count travels in the Event frame's request-id field**, which events did not use
   (the frame check no longer requires 0 there; heartbeats still do). No payload wrapping, so an
   event's payload is exactly the published bytes.
4. **Two bounded queues, one rule.** The server keeps at most 1000 events or 16 MiB waiting per
   connection (`ServerOptions::max_queued_events` / `max_queued_event_bytes`); the client keeps
   as many waiting for its callbacks. When full, the oldest waiting event is dropped (never the
   one being written), and the next event of the same topic carries the count, including counts
   that the dropped event itself carried. So for every subscriber, events delivered plus drops
   reported equals events published while it was subscribed and connected (tested with 5000
   events into a blocked callback). Calls and replies are never dropped: only events.
5. **One event thread per client handle**, started by the first subscribe. Callbacks run there
   one at a time, so a slow callback delays the other topics of that handle but never the I/O
   threads, other handles, or calls. A callback may unsubscribe (also its own topic) and make
   calls; it must not wait for another event of the same handle.
6. **No callback after unsubscribe or destroy returns**, except when called from that callback:
   both wait for a running callback of that topic (destroy: of any topic). This lets a binding
   free its callback state right after, as the C# and Python bindings do.
7. **Reconnect**: when the connection closes, the event thread reconnects with a backoff from
   100 ms doubling to 5 s and re-subscribes every topic. Events published in between are lost
   (not counted as dropped: the server cannot know). Subscribing waits for the server's answer,
   with the connect timeout (5 s if none was given).
8. **Bindings**: C++ `server.publish<T>` and `client.subscribe<T>` returning an RAII
   `icp::Subscription` (the callback may take `(value)` or `(value, dropped)`); C# `Publish<T>`,
   `Subscribe<T>` returning `IcpSubscription` (`IDisposable`, with an optional `onError` for
   exceptions and undecodable events), and `Events<T>` as `IAsyncEnumerable<T>`; Python
   `publish`, `subscribe` returning a `Subscription` (context manager; exceptions go to
   `sys.unraisablehook`), and `events` as an async iterator. The async streams keep at most 1000
   events waiting for a slow loop, dropping the oldest.

### Task 2: pipe access

1. **One function appended**, `icp_server_set_pipe_access(server, accounts)`: 45 functions.
   Bindings: C++ `server.set_pipe_access(...)`, C# `server.SetPipeAccess(...)`, Python
   `server.set_pipe_access(...)`, all before start. The default is unchanged: only the server's
   user and SYSTEM.
2. **Listed accounts are clients only.** They get `0x12019B` (`FILE_GENERIC_READ |
   FILE_GENERIC_WRITE` without `FILE_APPEND_DATA`, which on a pipe is
   `FILE_CREATE_PIPE_INSTANCE`), not full access: another account could otherwise create more
   instances of the same name and pose as the server to the other clients. To match, clients now
   open pipes with exactly these rights instead of `GENERIC_READ | GENERIC_WRITE`; for the
   server's own user (full access) nothing changes. A 1.0.0-rc.1 client of another account would
   ask for more than it is granted and be refused, but rc.1 never admitted other accounts, so
   nothing that worked stops working.
3. **Names are resolved when the function is called** (`LookupAccountNameW`), so a typo fails
   at once with `ICP_ERR_INVALID_ARG` naming the account, not at start. String SIDs
   (`S-1-5-32-545`) are accepted as well, for accounts whose names depend on the language of
   Windows. The pipe's DACL stays protected (`D:P`): nothing is inherited.
4. **A complete DACL** (a string starting with `D:`) replaces the default, checked at once. The
   caller is then responsible for it, including whether other accounts may create instances.
5. **Errors**: `ICP_ERR_INVALID_ARG` for a `tcp://` server, an unknown account or invalid SDDL
   (and off Windows, though `pipe://` servers are refused there already when created);
   `ICP_ERR_STATE` once started. NULL or "" restores the default.
6. **Tests** read the running pipe's DACL back: four ACEs for two listed accounts, the client
   rights for each, nothing for Everyone; a complete DACL as given. A test across two real user
   accounts needs a second account and is left to the manual release checklist (task 4).

### Task 3: packages

1. **Three packages, built by CI on every push** and kept as workflow artifacts (job
   `packages`): the NuGet package `IcpService.Net`, the Python wheels `icpservice` (one for
   Windows x64, one for Linux x64), and the C++ package (`IcpService-<version>-win-x64.zip`,
   `IcpService-<version>-linux-x64.tar.gz`). Nothing is published to nuget.org or PyPI yet: the
   license is still to be chosen (open item of the project owner), and the packages carry no
   license field until then.
2. **NuGet**: one package for both platforms; the native library sits in
   `runtimes/win-x64/native/` and `runtimes/linux-x64/native/`, where .NET loads it from by
   itself (`ICPSERVICE_DLL` still overrides). `dotnet pack` takes the two libraries as
   properties (`IcpNativeWinX64`, `IcpNativeLinuxX64`), so a local pack with only the Windows
   library works too.
3. **Python wheel**: written directly by `tools/package_wheel.py` (a wheel is a ZIP with a
   `.dist-info` folder), so it needs no build tools or network. The binding is pure Python
   (ctypes), so one wheel per platform serves every Python from 3.11 on: `py3-none-win_amd64`
   and `py3-none-linux_x86_64`. The Linux tag is not `manylinux`: PyPI would need a manylinux
   build checked with auditwheel, which comes with publishing (Phase 5). Unit tests check names,
   tags, contents and the RECORD hashes.
4. **C++ package**: CMake install rules, a package config (`find_package(IcpService 1.0 CONFIG)`
   gives `IcpService::icpservice` with the include folder, `MSGPACK_NO_BOOST` and C++20) and CPack.
   It carries msgpack-cxx's headers, which `icp.hpp` uses (header-only, Boost Software License;
   its license file is included), so nothing else needs installing. Version compatibility is
   `SameMajorVersion`: 1.x only appends to the C API. On Windows the DLL goes next to the program
   (the check copies it after building).
5. **Runtime**: the Windows library uses the shared MSVC runtime (as before); PCs without the
   Visual C++ Redistributable (x64) need it installed. Python brings its own copy; .NET programs
   on a bare PC do not. The Linux library has no SONAME version (Python and .NET load it by file
   name).
6. **Checked as a user would** (job `package-check`, Windows and Linux): each package is installed
   into a clean folder and a small program (`tests/packages`) starts a server, calls `Add` and
   receives an event: the wheel with pip in a new virtual environment, the NuGet package from a
   local folder with `dotnet run`, the C++ package with `find_package` and a new CMake project.

### Task 4: documentation

1. **Where**: the user documentation is in `docs/` (the design documents stay in `Doc/`): a user
   guide in nine pages (`docs/guide`: getting started, concepts, errors, threading, call chains,
   remote objects, events, security, deployment), the C API reference
   (`docs/reference/c-api.md`, every function with its signature, behaviour and errors), and the
   README rewritten for users (what it is, an example across languages, packages, links), with
   building from source moved to its end.
2. **The guide's code runs as tests.** Every example in the guide comes from three example
   programs (`docs/examples/python/guide.py`, `docs/examples/cpp/guide.cpp`,
   `docs/examples/dotnet/Program.cs`), one region per topic, each checking its own result;
   ctest runs them (`docs.examples.python`, `.cpp`, `.dotnet`). `tools/doc_examples.py --check`
   (ctest `docs.check`) fails if a code block in the guide differs from its region, so the guide
   cannot drift from code that works; `--write` copies the regions in.
3. **Every C function is documented**: `docs.check` also fails when a function declared with
   `ICP_API` in `icpservice.h` has no section in the reference, or the reference has a section
   for a function that does not exist.
4. **Binding features** are shown side by side in tables (Python, C++, C#) on each page, with
   the full examples for the main features in all three languages. Gaps found while writing: the
   C++ wrapper has no methods for the object grace period, revoke and the object count; the guide
   shows the C functions with `server.handle()` (as the Inspect demo does). The one-line default
   server takes no token and cannot publish events; the guide says so.
5. **Not in 1.0, said plainly**: traffic is not encrypted (the token travels in the clear),
   peer configuration (`icp_configure`) returns `ICP_ERR_STATE`; both come with the network
   release. The manual check of pipe access with a second Windows account (task 2) is left for
   the release checklist of M4.

### Task 5: M4

1. **Version 1.0.0**: the pre-release suffix is dropped (`ICP_VERSION_SUFFIX` empty); NuGet,
   Python and `vcpkg.json` say `1.0.0`. Started by the project owner on 19 December 2026.
2. **Report**: [`Phase4_M4_Report.md`](Phase4_M4_Report.md), with the release checklist. The
   manual pipe check with a second Windows account and the license are the owner's steps; they
   do not hold back the tag, because nothing is published before the license is chosen.

