using System.Runtime.InteropServices;
using System.Text;

namespace IcpService;

/// <summary>Wire types of icpservice.h (<c>icp_type</c>), with the same numbers.</summary>
public enum IcpType
{
    Void = 0, Bool = 1, I32 = 2, I64 = 3, U64 = 4, F64 = 5, String = 6, Bytes = 7,
    Array = 8, Map = 9, Struct = 10, Object = 11,
}

/// <summary>Parameter direction (<c>icp_param_dir</c>).</summary>
public enum IcpDirection { In = 0, Out = 1, InOut = 2 }

/// <summary>How a parameter travels (<c>icp_pass_mode</c>). Only <see cref="Value"/> is
/// accepted for registration until the later phases.</summary>
public enum IcpPassMode { Value = 0, RemoteRef = 1, SharedBuffer = 2, Callback = 3 }

/// <summary>One parameter of a typed method (<c>icp_param_desc</c>).</summary>
/// <param name="Name">Parameter name; not part of the signature.</param>
/// <param name="Type">Wire type.</param>
/// <param name="Direction">In, out or in/out.</param>
/// <param name="TypeName">Struct or object name, the same in every language; else null.</param>
/// <param name="TypeText">
/// Full wire type, required for Array and Map: <c>"array&lt;f64&gt;"</c>,
/// <c>"map&lt;string,array&lt;i64&gt;&gt;"</c>, <c>"array&lt;struct:MoveResult&gt;"</c>. Part of the signature.
/// </param>
/// <param name="Pass">Passing mode.</param>
/// <param name="Optional">May be left out by older callers; only trailing in parameters.</param>
public sealed record IcpParam(
    string Name,
    IcpType Type,
    IcpDirection Direction = IcpDirection.In,
    string? TypeName = null,
    string? TypeText = null,
    IcpPassMode Pass = IcpPassMode.Value,
    bool Optional = false);

/// <summary>
/// Description of a typed method (<c>icp_method_desc</c>): name, version, parameters and
/// result. The DLL derives the signature hash from it; the server rejects callers whose
/// hash differs.
/// </summary>
public class IcpMethod
{
    private ulong? _signature;

    public IcpMethod(string name, uint version, IcpParam result, params IReadOnlyList<IcpParam> parameters)
    {
        ArgumentException.ThrowIfNullOrEmpty(name);
        ArgumentNullException.ThrowIfNull(result);
        ArgumentNullException.ThrowIfNull(parameters);
        Name = name;
        Version = version;
        Result = result;
        Parameters = [.. parameters];
    }

    /// <summary>A method returning <paramref name="resultType"/>.</summary>
    public IcpMethod(string name, uint version, IcpType resultType, params IReadOnlyList<IcpParam> parameters)
        : this(name, version, new IcpParam("", resultType, IcpDirection.Out), parameters) { }

    public string Name { get; }
    public uint Version { get; }
    public IcpParam Result { get; }
    public IReadOnlyList<IcpParam> Parameters { get; }

    /// <summary>Signature hash (FNV-1a 64), computed by the DLL. Callers send it as "sig".</summary>
    /// <exception cref="IcpException">The description is invalid.</exception>
    public unsafe ulong Signature
    {
        get
        {
            if (_signature is { } cached) return cached;
            ulong hash = 0;
            using (var native = new NativeMethod(this))
                IcpException.Check(Native.icp_method_signature(native.Pointer, &hash));
            _signature = hash;
            return hash;
        }
    }

    public override string ToString() => $"{Name}@{Version}";
}

/// <summary>An <see cref="IcpMethod"/> copied into native memory for one call; the DLL copies
/// what it keeps, so the memory is freed on Dispose.</summary>
internal sealed unsafe class NativeMethod : IDisposable
{
    private readonly List<nint> _allocations = [];

    public NativeMethod(IcpMethod method)
    {
        try
        {
            var ps = (Native.ParamDescNative*)Alloc(Math.Max(1, method.Parameters.Count) * sizeof(Native.ParamDescNative));
            for (int i = 0; i < method.Parameters.Count; i++)
                ps[i] = Param(method.Parameters[i]);

            Pointer = (Native.MethodDescNative*)Alloc(sizeof(Native.MethodDescNative));
            Pointer->StructSize = (uint)sizeof(Native.MethodDescNative);
            Pointer->Method = Utf8(method.Name);
            Pointer->Version = method.Version;
            Pointer->Params = ps;
            Pointer->ParamCount = (nuint)method.Parameters.Count;
            Pointer->Result = Param(method.Result);
        }
        catch
        {
            Dispose();
            throw;
        }
    }

    public Native.MethodDescNative* Pointer { get; }

    private Native.ParamDescNative Param(IcpParam p)
    {
        ArgumentNullException.ThrowIfNull(p);
        return new Native.ParamDescNative
        {
            Name = Utf8(p.Name ?? ""),
            Type = (int)p.Type,
            TypeName = p.TypeName is null ? null : Utf8(p.TypeName),
            TypeText = p.TypeText is null ? null : Utf8(p.TypeText),
            Dir = (int)p.Direction,
            Pass = (int)p.Pass,
            Optional = p.Optional ? 1 : 0,
        };
    }

    private byte* Utf8(string s)
    {
        int n = Encoding.UTF8.GetByteCount(s);
        var p = (byte*)Alloc(n + 1);
        Encoding.UTF8.GetBytes(s, new Span<byte>(p, n));
        p[n] = 0;
        return p;
    }

    private void* Alloc(int bytes)
    {
        void* p = NativeMemory.AllocZeroed((nuint)bytes);
        _allocations.Add((nint)p);
        return p;
    }

    public void Dispose()
    {
        foreach (var p in _allocations) NativeMemory.Free((void*)p);
        _allocations.Clear();
    }
}
