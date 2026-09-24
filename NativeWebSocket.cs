using System.Runtime.InteropServices;

public enum SocketState : int
{
    Connecting = 0,
    Open = 1,
    Closing = 2,
    Closed = 3,
}

public static class NativeWebSocket
{
    [DllImport("NativeWebSocket.dll", EntryPoint = "initialize_network", CallingConvention = CallingConvention.Cdecl)]
    public static extern void InitializeNetwork();

    [DllImport("NativeWebSocket.dll", EntryPoint = "finalize_network", CallingConvention = CallingConvention.Cdecl)]
    public static extern void FinalizeNetwork();

    [DllImport("NativeWebSocket.dll", EntryPoint = "set_url_w", CallingConvention = CallingConvention.Cdecl)]
    public static extern void SetUrl([MarshalAs(UnmanagedType.LPWStr)] string path);

    /// mbedtls does not use the OS certificate store; point this at a PEM CA
    /// bundle before Start() so wss:// peers can be verified.
    [DllImport("NativeWebSocket.dll", EntryPoint = "set_ca_file_w", CallingConvention = CallingConvention.Cdecl)]
    public static extern void SetCaFile([MarshalAs(UnmanagedType.LPWStr)] string path);

    [DllImport("NativeWebSocket.dll", EntryPoint = "set_ping_interval", CallingConvention = CallingConvention.Cdecl)]
    public static extern void SetPingInterval(int seconds);

    [DllImport("NativeWebSocket.dll", EntryPoint = "set_auto_reconnect", CallingConvention = CallingConvention.Cdecl)]
    public static extern void SetAutoReconnect([MarshalAs(UnmanagedType.I1)] bool enabled);

    [DllImport("NativeWebSocket.dll", EntryPoint = "start", CallingConvention = CallingConvention.Cdecl)]
    public static extern void Start();

    [DllImport("NativeWebSocket.dll", EntryPoint = "send_text_w", CallingConvention = CallingConvention.Cdecl)]
    public static extern void SendText([MarshalAs(UnmanagedType.LPWStr)] string data);

    [DllImport("NativeWebSocket.dll", EntryPoint = "send_binary", CallingConvention = CallingConvention.Cdecl)]
    private static extern void SendBinaryRaw(byte[] data, int length);

    public static void SendBinary(byte[] data)
    {
        SendBinaryRaw(data, data.Length);
    }

    [DllImport("NativeWebSocket.dll", EntryPoint = "stop", CallingConvention = CallingConvention.Cdecl)]
    public static extern void Stop();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_state", CallingConvention = CallingConvention.Cdecl)]
    public static extern SocketState GetState();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_open_count", CallingConvention = CallingConvention.Cdecl)]
    public static extern int GetOpenCount();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_error_count", CallingConvention = CallingConvention.Cdecl)]
    public static extern int GetErrorCount();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_close_count", CallingConvention = CallingConvention.Cdecl)]
    public static extern int GetCloseCount();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_last_error", CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr GetLastErrorRaw(out int length);

    public static string GetLastError()
    {
        var pointer = GetLastErrorRaw(out var length);
        if (pointer == IntPtr.Zero || length == 0)
        {
            return "";
        }

        var bytes = new byte[length];
        Marshal.Copy(pointer, bytes, 0, length);
        return System.Text.Encoding.UTF8.GetString(bytes);
    }

    [DllImport("NativeWebSocket.dll", EntryPoint = "has_pending_message", CallingConvention = CallingConvention.Cdecl)]
    [return: MarshalAs(UnmanagedType.I1)]
    public static extern bool HasPendingMessage();

    [DllImport("NativeWebSocket.dll", EntryPoint = "get_pending_message", CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr GetPendingMessage(out int length);

    [DllImport("NativeWebSocket.dll", EntryPoint = "pop_pending_message", CallingConvention = CallingConvention.Cdecl)]
    private static extern void PopPendingMessage();

    public static IEnumerable<byte> GetPendingMessage()
    {
        var message = GetPendingMessage(out var length);
        if (message == IntPtr.Zero)
        {
            return null;
        }

        var bytes = new byte[length];
        Marshal.Copy(message, bytes, 0, length);
        PopPendingMessage();
        return bytes;
    }
}
