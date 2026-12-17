using System.Buffers;
using MessagePack;
using MessagePack.Resolvers;

namespace IcpService;

/// <summary>
/// Names a class or struct used in a typed method. The name is part of the signature hash
/// and must be the same in every language (C++: <c>ICP_STRUCT_NAME</c>).
/// <code>
/// [IcpStruct("MoveResult"), MessagePackObject]
/// public record MoveResult([property: Key(0)] int Code, [property: Key(1)] double Position);
/// </code>
/// Fields with <c>[Key(0)]</c>, <c>[Key(1)]</c> ... travel as an array, like C++
/// <c>MSGPACK_DEFINE</c>; string keys travel as a map, like <c>MSGPACK_DEFINE_MAP</c>.
/// </summary>
[AttributeUsage(AttributeTargets.Class | AttributeTargets.Struct, Inherited = false)]
public sealed class IcpStructAttribute(string name) : Attribute
{
    public string Name { get; } = name;
}

/// <summary>MessagePack encoding of values and the C# type → <see cref="IcpType"/> mapping.</summary>
internal static class Codec
{
    // Contractless: classes without MessagePack attributes travel as maps of their public
    // members. UntrustedData: limits on depth and hash collisions for requests from peers.
    internal static readonly MessagePackSerializerOptions DefaultOptions =
        ContractlessStandardResolver.Options.WithSecurity(MessagePackSecurity.UntrustedData);

    internal static MessagePackSerializerOptions Options => Icp.SerializerOptions;

    internal static void Write(ref MessagePackWriter writer, Type type, object? value)
    {
        if (value is null) writer.WriteNil();
        else MessagePackSerializer.Serialize(type, ref writer, value, Options);
    }

    /// <summary>Reads one value; a value of another type becomes an IcpException with
    /// <paramref name="status"/> and the text "<paramref name="what"/> has the wrong type".</summary>
    internal static object? Read(ref MessagePackReader reader, Type type, string what, IcpStatus status)
    {
        try
        {
            return MessagePackSerializer.Deserialize(type, ref reader, Options);
        }
        catch (MessagePackSerializationException ex)
        {
            throw new IcpException(status, $"{what} has the wrong type ({Inner(ex).Message})");
        }
    }

    private static Exception Inner(Exception ex) => ex.InnerException is { } inner ? Inner(inner) : ex;

    /// <summary>The arguments as one MessagePack array: the request of a dynamic call.</summary>
    internal static byte[] PackArgs(object?[] args)
    {
        var buffer = new ArrayBufferWriter<byte>(64);
        var writer = new MessagePackWriter(buffer);
        args ??= [null];   // Call("M", null): one nil argument
        writer.WriteArrayHeader(args.Length);
        foreach (var arg in args) Write(ref writer, arg?.GetType() ?? typeof(object), arg);
        writer.Flush();
        return buffer.WrittenSpan.ToArray();
    }

    /// <summary>The result of a dynamic call.</summary>
    internal static T Unpack<T>(byte[] reply, string method)
    {
        if (reply.Length == 0)
            throw new IcpException(IcpStatus.Protocol, $"'{method}': empty reply, expected a {typeof(T).Name}");
        var reader = new MessagePackReader(reply);
        return (T)Read(ref reader, typeof(T), $"'{method}' result", IcpStatus.Protocol)!;
    }

    // ---- type mapping (the same rules as icp.hpp) ----------------------------------------

    /// <summary>Wire type of a C# type: integers by size and sign as in C++ (up to 32-bit
    /// signed and 16-bit unsigned → I32; long, uint → I64; ulong → U64), byte[] → Bytes,
    /// arrays and lists → Array, dictionaries → Map, [IcpStruct] types → Struct.</summary>
    /// <summary>Wire type of a .NET type: top-level type, struct name and the full type text
    /// (<c>icp_param_desc.type_text</c>), e.g. <c>"map&lt;string,array&lt;f64&gt;&gt;"</c>.</summary>
    internal static (IcpType Type, string? TypeName, string? TypeText) Describe(Type type)
    {
        if (type == typeof(void)) return (IcpType.Void, null, null);
        if (IsBytes(type)) return (IcpType.Bytes, null, "bytes");
        if (ElementOf(type) is { } element)
            return (IcpType.Array, null, $"array<{Describe(element).TypeText}>");
        if (MapTypes(type) is var (key, value))
        {
            var k = Describe(key);
            if (k.Type is not (IcpType.String or IcpType.I32 or IcpType.I64 or IcpType.U64 or IcpType.Bool))
                throw new ArgumentException($"Map keys must be string, bool or an integer type, not {key.Name}.");
            return (IcpType.Map, null, $"map<{k.TypeText},{Describe(value).TypeText}>");
        }
        if (StructName(type) is { } name) return (IcpType.Struct, name, $"struct:{name}");
        var scalar = Scalar(type) ?? throw Unsupported(type);
        return (scalar, null, Word(scalar));
    }

    private static string Word(IcpType t) => t switch
    {
        IcpType.Bool => "bool", IcpType.I32 => "i32", IcpType.I64 => "i64", IcpType.U64 => "u64",
        IcpType.F64 => "f64", IcpType.String => "string", IcpType.Bytes => "bytes",
        _ => throw new ArgumentOutOfRangeException(nameof(t)),
    };

    private static IcpType? Scalar(Type type)
    {
        if (type.IsEnum) type = Enum.GetUnderlyingType(type);
        return Type.GetTypeCode(type) switch
        {
            TypeCode.Boolean => IcpType.Bool,
            TypeCode.SByte or TypeCode.Int16 or TypeCode.Int32 => IcpType.I32,
            TypeCode.Byte or TypeCode.UInt16 or TypeCode.Char => IcpType.I32,
            TypeCode.Int64 or TypeCode.UInt32 => IcpType.I64,
            TypeCode.UInt64 => IcpType.U64,
            TypeCode.Single or TypeCode.Double => IcpType.F64,
            TypeCode.String => IcpType.String,
            _ => null,
        };
    }

    private static bool IsBytes(Type t) =>
        t == typeof(byte[]) || t == typeof(ReadOnlyMemory<byte>) || t == typeof(Memory<byte>);

    private static Type? ElementOf(Type t)
    {
        if (t.IsArray) return t.GetArrayRank() == 1 ? t.GetElementType() : null;
        if (!t.IsGenericType) return null;
        var def = t.GetGenericTypeDefinition();
        return def == typeof(List<>) || def == typeof(IList<>) || def == typeof(IReadOnlyList<>) ||
               def == typeof(ICollection<>) || def == typeof(IReadOnlyCollection<>) || def == typeof(IEnumerable<>)
            ? t.GetGenericArguments()[0]
            : null;
    }

    private static (Type Key, Type Value)? MapTypes(Type t)
    {
        if (!t.IsGenericType) return null;
        var def = t.GetGenericTypeDefinition();
        if (def != typeof(Dictionary<,>) && def != typeof(IDictionary<,>) &&
            def != typeof(IReadOnlyDictionary<,>) && def != typeof(SortedDictionary<,>)) return null;
        var args = t.GetGenericArguments();
        return (args[0], args[1]);
    }

    private static string? StructName(Type t) =>
        (Attribute.GetCustomAttribute(t, typeof(IcpStructAttribute)) as IcpStructAttribute)?.Name;

    private static ArgumentException Unsupported(Type t) => new(
        $"type {t.Name} cannot be used in a typed method: use bool, integers, float, double, string, " +
        "byte[], arrays, lists, dictionaries, or a class or struct marked [IcpStruct(\"Name\")]");
}
