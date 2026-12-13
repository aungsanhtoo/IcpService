// Hand-written P/Invoke for the eCAL 6.1 C API (ecal_core_c.dll), service part only.
// eCAL ships no packaged C# binding: its own C# binding is C++/CLI, Windows-only, off by
// default and built only from source. Struct layouts follow lang/c/core/include/ecal_c
// (x64, natural alignment); run_matrix.ps1 checks the sizes against the C headers.

using System.Runtime.InteropServices;

namespace EcalEval;

[StructLayout(LayoutKind.Sequential)]
internal struct DataTypeInformation
{
    public nint Name;          // const char*
    public nint Encoding;      // const char*
    public nint Descriptor;    // const void*
    public nuint DescriptorLength;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ServiceMethodInformation
{
    public nint MethodName;    // const char*
    public DataTypeInformation RequestType;
    public DataTypeInformation ResponseType;
}

[StructLayout(LayoutKind.Sequential)]
internal struct EntityId
{
    public ulong Id;
    public int ProcessId;
    public nint HostName;      // const char*
}

[StructLayout(LayoutKind.Sequential)]
internal struct ServiceId
{
    public EntityId Id;
    public nint ServiceName;   // const char*
}

[StructLayout(LayoutKind.Sequential)]
internal struct ServiceResponse
{
    public int CallState;      // 1 = executed
    public ServiceId ServerId;
    public ServiceMethodInformation MethodInformation;
    public int RetState;
    public nint Response;      // const void*
    public nuint ResponseLength;
    public nint ErrorMessage;  // const char*
}

internal static unsafe partial class Ecal
{
    private const string Lib = "ecal_core_c";

    public const int CallStateExecuted = 1;
    public const uint InitDefault = 0x001 | 0x002 | 0x004 | 0x010 | 0x020;

    // All functions return 0 on success.
    [LibraryImport(Lib, EntryPoint = "eCAL_Initialize", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int Initialize(string unitName, uint* components, nint config);

    [LibraryImport(Lib, EntryPoint = "eCAL_Finalize")]
    public static partial int Finalize();

    [LibraryImport(Lib, EntryPoint = "eCAL_Ok")]
    public static partial int Ok();

    [LibraryImport(Lib, EntryPoint = "eCAL_Malloc")]
    public static partial void* Malloc(nuint size);

    [LibraryImport(Lib, EntryPoint = "eCAL_Free")]
    public static partial void Free(void* ptr);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceServer_New", StringMarshalling = StringMarshalling.Utf8)]
    public static partial nint ServerNew(string serviceName, nint eventCallback);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceServer_Delete")]
    public static partial void ServerDelete(nint server);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceServer_SetMethodCallback")]
    public static partial int ServerSetMethodCallback(
        nint server, ServiceMethodInformation* methodInfo,
        delegate* unmanaged<ServiceMethodInformation*, void*, nuint, void**, nuint*, void*, int> callback,
        void* userArgument);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceClient_New", StringMarshalling = StringMarshalling.Utf8)]
    public static partial nint ClientNew(string serviceName, ServiceMethodInformation* methods, nuint methodCount, nint eventCallback);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceClient_Delete")]
    public static partial void ClientDelete(nint client);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceClient_IsConnected")]
    public static partial int ClientIsConnected(nint client);

    [LibraryImport(Lib, EntryPoint = "eCAL_ServiceClient_CallWithResponse", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ClientCallWithResponse(
        nint client, string methodName, void* request, nuint requestLength,
        ServiceResponse** responses, nuint* responseCount, int* timeoutMs);
}
