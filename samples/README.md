# Samples: the device service in C++, C# and Python

Each folder holds a server and a client of the same service, defined once in
[`idl/device.toml`](../idl/device.toml). Any client works with any server, in any language:

| Method | What it shows |
|---|---|
| `int Measure(int channel, inout double gain, out string unit)` | Typed call with in/out and out parameters; an exception in the server (channel outside 0–7) arrives at the caller as a remote error with its text |
| `MoveResult MoveTo(double target, double speed)` | A struct as result |
| `Add(a, b)` | A plain function, no definition needed |

| Folder | Server | Client | Generated code |
|---|---|---|---|
| [`cpp/measure`](cpp/measure) | `measure_server [endpoint]` | `measure_client [--bench N] [endpoint]` | `device.icp.hpp`, at build time (`icp_generate_cpp` in CMake) |
| [`dotnet/measure`](dotnet/measure) | `MeasureSample server [endpoint]` | `MeasureSample client [--bench N] [endpoint]` | `Device.icp.cs`, at build time (`tools/IcpGenerate.targets`) |
| [`python/measure`](python/measure) | `python measure.py server [endpoint]` | `python measure.py client [--bench N] [endpoint]` | `device_icp.py`, committed |

The endpoint defaults to `tcp://127.0.0.1:5555`; `tcp://127.0.0.1:0` picks a free port and
`pipe://Name` uses a named pipe (Windows). A server prints `listening on <endpoint>` and stops
when Enter is pressed or its input closes. A client exits 0 when every check passed; with
`--bench N` it then times N typed `Measure` calls and prints the median and 99th percentile.

## Running them

Build first (see the main README); the C++ samples are in `build/bin/Release`. The C# and
Python samples find the library through `ICPSERVICE_DLL`, and the Python sample needs the
`icpservice` package on its path:

```powershell
$env:ICPSERVICE_DLL = "$PWD\build\bin\Release\icpservice.dll"
$env:PYTHONPATH = "$PWD\python"
dotnet build samples/dotnet/measure -c Release

# Terminal 1: a server in any language
python samples/python/measure/measure.py server
# Terminal 2: a client in any other
build/bin/Release/measure_client.exe
dotnet samples/dotnet/measure/bin/Release/net10.0/MeasureSample.dll client
```

## The whole matrix

```
python samples/demo.py                            # all 9 server/client pairs over TCP
python samples/demo.py --transport both --bench 5000   # plus named pipes and latency
```

`demo.py` builds the C# sample, runs each pair through `run_pair.py` (server on a free port,
client against it) and prints a result table, and with `--bench` a latency table. ctest runs
the same pairs as `interop.<server>.<client>` (and `.pipe` on Windows):

```
ctest --preset release -R interop
```

After changing `idl/device.toml`, regenerate the committed Python code (ctest
`tools.icpgen.samples` fails until you do):

```
python tools/icpgen.py idl/device.toml --python samples/python/measure/device_icp.py
```

## The Inspect demo (call chaining)

[`inspect.md`](inspect.md): one call chain through four processes, A (C# UI) → B (C#
service) → C (Python AI) → D (C++ motion), with a scenario for each feature of call
chaining: trace, error origin, a call back into the caller, deadline, cancel, loops, and a
remote object. ctest: `demo.inspect`.
