# Package checks (Phase 4, task 3)

Small programs that use IcpService only through an installed package, in a folder of their
own, as a user would. CI builds the packages, then runs each check on Windows x64 and Linux x64:

| Package | Check | Run |
|---|---|---|
| C++ ZIP / .tar.gz | `cpp/` | `cmake -S tests/packages/cpp -B <dir> -DCMAKE_PREFIX_PATH=<unpacked package>`, build, run `package_check` |
| Python wheel | `python/check.py` | `pip install <wheel>` into a new virtual environment, then `python check.py` |
| NuGet | `dotnet/` | `dotnet run --project tests/packages/dotnet -p:IcpPackageSource=<folder with the .nupkg> -p:IcpPackageVersion=<version>` |

Each check starts a server on a free TCP port, calls `Add`, receives an event, prints
`package check: ok` and the library version, and exits with 0.
