using System.Runtime.InteropServices;

namespace IcpService;

/// <summary>
/// A subscription to the events of one topic, made with
/// <see cref="IcpClient.Subscribe{T}(string, Action{T}, Action{Exception}?)"/>. Dispose it to
/// unsubscribe: when <see cref="Dispose"/> returns the callback no longer runs (unless it is
/// called from that callback). Disposing the client ends its subscriptions too.
/// </summary>
public sealed unsafe class IcpSubscription : IDisposable
{
    internal sealed record Callback(Action<byte[], ulong> OnEvent, Action<Exception>? OnError);

    private readonly ClientHandle _client;
    private GCHandle _pin;
    private int _disposed;

    private IcpSubscription(ClientHandle client, string topic, GCHandle pin)
    {
        _client = client;
        Topic = topic;
        _pin = pin;
    }

    /// <summary>The topic subscribed to.</summary>
    public string Topic { get; }

    internal static IcpSubscription Start(ClientHandle client, string topic, Callback callback)
    {
        var pin = client.Pin(callback);
        int status = Native.icp_client_subscribe(client, topic, &OnEvent, GCHandle.ToIntPtr(pin));
        if (status != 0)
        {
            var error = IcpException.From(status);
            client.Unpin(pin);
            throw error;
        }
        return new IcpSubscription(client, topic, pin);
    }

    /// <summary>Unsubscribes. Idempotent.</summary>
    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        try
        {
            int status = Native.icp_client_unsubscribe(_client, Topic);
            if (status != 0 && status != (int)IcpStatus.NotFound) throw IcpException.From(status);
        }
        catch (ObjectDisposedException)
        {
            // The client is disposed: its release ended the subscription and freed the pin.
        }
        finally
        {
            _client.Unpin(_pin);
        }
    }

    [UnmanagedCallersOnly]
    private static void OnEvent(byte* topic, byte* data, nuint len, ulong dropped, nint userData)
    {
        var callback = (Callback)GCHandle.FromIntPtr(userData).Target!;
        try
        {
            callback.OnEvent(len == 0 ? [] : new ReadOnlySpan<byte>(data, checked((int)len)).ToArray(), dropped);
        }
        catch (Exception ex)
        {
            try { callback.OnError?.Invoke(ex); }
            catch { /* nothing may escape into the DLL */ }
        }
    }
}
