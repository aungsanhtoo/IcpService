# Service definition files

One TOML file per service describes its methods once; `tools/icpgen.py` generates the C++,
C# and Python code from it, so every language uses the same names, types, directions and
versions, and therefore the same signature hashes.

```
python tools/icpgen.py idl/device.toml --cpp device.icp.hpp --csharp Device.icp.cs --python device_icp.py
python tools/icpgen.py idl/device.toml --python device_icp.py --check    # exit 1 if out of date
```

In CMake, `icp_generate_cpp(<target> idl/device.toml)` generates `device.icp.hpp` at build time
and adds it to the target's include path (see `cmake/IcpGenerate.cmake`).

## Format

```toml
service = "Device"                          # required; the interface name
description = "Optional text for the generated documentation."

[cpp]
namespace = "device"                        # default: the service name in snake_case
[csharp]
namespace = "IcpSamples.Device"             # default: the service name

[structs.MoveResult]                        # a struct: fields travel as an array, in this order
fields = [["code", "i32"], ["position", "f64", "optional description"]]

[methods.Measure]
version = 1                                 # default 1; part of the signature
params = [                                  # [name, "direction type", "optional description"]
  ["channel", "i32"],                       #   in (the default)
  ["gain", "inout f64"],                    #   in/out: sent, changed, returned
  ["unit", "out string"],                   #   out: returned only
]
returns = "i32"                             # default void
```

Types: `bool`, `i32`, `i64`, `u64`, `f64`, `string`, `bytes`, `array<T>`, `map<K, V>` (keys:
`string`, `bool` or an integer type) and the structs of the file. Structs may contain other
structs, but not themselves.

Names are letters, digits and `_`, and must not be a keyword in C++, C# or Python, so the
same name works in every language. Parameter names are not part of the signature: renaming
one does not break callers. Adding a method does not affect the others; changing a method's
parameters or result needs a new `version`.

## What is generated

| | C++ (`icp.hpp`) | C# | Python |
|---|---|---|---|
| Structs | `struct` with `MSGPACK_DEFINE` and `ICP_STRUCT_NAME` | `record` with `[IcpStruct]`, `[Key(n)]` | `@icp.struct` dataclass |
| Methods | `icp::Method<...>` objects | interface `IDevice` with `[IcpMethod]` | `@icp.interface` class `Device` |
| Caller | `DeviceProxy(peer)` | `Icp.Proxy<IDevice>(peer)` | `icp.proxy(Device, peer)` |
| Server | derive from `DeviceService`, then `device::serve(impl)` or `register_service(server, impl)` | `Icp.Serve<IDevice>(impl)` | `icp.serve(Device, impl)` |

Type mapping: `i32` is `int32_t` / `int` / `int`; `i64` is `int64_t` / `long` / `icp.i64`;
`u64` is `uint64_t` / `ulong` / `icp.u64`; `f64` is `double` / `double` / `float`; `bytes` is
`icp::bytes` / `byte[]` / `bytes`; `array<T>` is `std::vector` / `T[]` / `list`; `map<K, V>` is
`std::map` / `Dictionary` / `dict`. C# struct properties are PascalCase (`code` becomes
`Code`); field order, not names, is what travels.
