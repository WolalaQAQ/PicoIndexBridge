using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace PicoIndexBridgeGui;

internal enum DaemonCommand { Wake, Sleep, Shutdown }

internal sealed record ReloadOutcome(
    bool Ok,
    bool RestartRequired,
    bool ConfigMismatch,
    bool Indeterminate,
    bool LegacyUnsupported,
    string? Message,
    int? Pid = null,
    string? InstanceId = null,
    bool NoBleOverride = false,
    string? ConfigPath = null,
    bool? ConfigExplicit = null,
    int? PeerPid = null);

internal sealed record BleScanResult(
    bool Ok,
    List<EditableBaseStation> Stations,
    string Message);

internal sealed class DaemonApi : IDisposable
{
    public const int DefaultPort = 29756;
    private static readonly HttpRequestOptionsKey<StrongBox<int?>> PeerPidOptionKey = new("PIB.PeerPid");
    private static readonly HttpRequestOptionsKey<int> ExpectedPeerPidOptionKey = new("PIB.ExpectedPeerPid");
    private readonly HttpClient http;
    public int Port { get; }

    public DaemonApi(int port, HttpMessageHandler? handler = null)
    {
        Port = port;
        http = new(handler ?? new SocketsHttpHandler
        {
            UseProxy = false,
            AllowAutoRedirect = false,
            ConnectTimeout = TimeSpan.FromMilliseconds(550),
            PooledConnectionLifetime = TimeSpan.Zero,
            ConnectCallback = async (ctx, ct) =>
            {
                var sock = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp)
                {
                    NoDelay = true
                };
                try
                {
                    await sock.ConnectAsync(new IPEndPoint(IPAddress.Loopback, port), ct).ConfigureAwait(false);
                    int? actualPeerPid = sock.LocalEndPoint is IPEndPoint localEp
                        ? DaemonFiles.TryGetLoopbackPeerPid(localEp.Port, port)
                        : null;
                    if (ctx.InitialRequestMessage is not null)
                    {
                        if (ctx.InitialRequestMessage.Options.TryGetValue(PeerPidOptionKey, out var box))
                            box.Value = actualPeerPid;
                        if (ctx.InitialRequestMessage.Options.TryGetValue(ExpectedPeerPidOptionKey, out int expectedPeerPid) &&
                            (!actualPeerPid.HasValue || actualPeerPid.Value != expectedPeerPid))
                        {
                            throw new InvalidOperationException(L10n.T(
                                "目标端口的实际响应进程已变化或无法核验，已中止发送请求。",
                                "Loopback endpoint owner PID changed or could not be verified before sending request; request aborted."));
                        }
                    }
                    return new NetworkStream(sock, ownsSocket: true);
                }
                catch
                {
                    sock.Dispose();
                    throw;
                }
            }
        })
        {
            BaseAddress = new($"http://127.0.0.1:{port}/"),
            Timeout = Timeout.InfiniteTimeSpan,
            MaxResponseContentBufferSize = 2 * 1024 * 1024
        };
    }

    public async Task<BridgeStatus?> GetStatusAsync(CancellationToken cancel) =>
        (await GetStatusWithPeerAsync(cancel).ConfigureAwait(false)).Status;

    public async Task<(BridgeStatus? Status, int? PeerPid)> GetStatusWithPeerAsync(CancellationToken cancel)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromMilliseconds(900));
        try
        {
            var peerPidBox = new StrongBox<int?>(null);
            using var request = new HttpRequestMessage(HttpMethod.Get, "api/status");
            request.Headers.ConnectionClose = true;
            request.Options.Set(PeerPidOptionKey, peerPidBox);
            using var response = await http.SendAsync(request, deadline.Token).ConfigureAwait(false);
            if (response.StatusCode != HttpStatusCode.OK) return (null, peerPidBox.Value);
            using var json = JsonDocument.Parse(await response.Content.ReadAsByteArrayAsync(deadline.Token)
                .ConfigureAwait(false));
            if (!BridgeStatus.LooksLikePibStatus(json.RootElement)) return (null, peerPidBox.Value);
            return (BridgeStatus.Parse(json.RootElement), peerPidBox.Value);
        }
        catch (Exception e) when (e is HttpRequestException or IOException or JsonException or InvalidOperationException ||
                                   e is OperationCanceledException && !cancel.IsCancellationRequested)
        {
            return (null, null);
        }
    }

    public async Task<string?> GetRawStatusJsonAsync(CancellationToken cancel) =>
        (await GetRawStatusWithPeerAsync(cancel).ConfigureAwait(false)).RawJson;

    public async Task<(string? RawJson, int? PeerPid)> GetRawStatusWithPeerAsync(CancellationToken cancel)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromMilliseconds(1200));
        try
        {
            var peerPidBox = new StrongBox<int?>(null);
            using var request = new HttpRequestMessage(HttpMethod.Get, "api/status");
            request.Headers.ConnectionClose = true;
            request.Options.Set(PeerPidOptionKey, peerPidBox);
            using var response = await http.SendAsync(request, deadline.Token).ConfigureAwait(false);
            if (response.StatusCode != HttpStatusCode.OK) return (null, peerPidBox.Value);
            return (await response.Content.ReadAsStringAsync(deadline.Token).ConfigureAwait(false), peerPidBox.Value);
        }
        catch (Exception e) when (e is HttpRequestException or IOException ||
                                   e is OperationCanceledException && !cancel.IsCancellationRequested)
        {
            return (null, null);
        }
    }

    public async Task<ReloadOutcome> ReloadAsync(string? expectedConfigSha256, CancellationToken cancel,
                                                 string? expectedConfigPath = null,
                                                 string? expectedInstanceId = null,
                                                 int? expectedPeerPid = null)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromSeconds(6));
        var peerPidBox = new StrongBox<int?>(null);
        using var request = new HttpRequestMessage(HttpMethod.Post, "api/reload");
        request.Headers.ConnectionClose = true;
        request.Options.Set(PeerPidOptionKey, peerPidBox);
        if (expectedPeerPid.HasValue)
            request.Options.Set(ExpectedPeerPidOptionKey, expectedPeerPid.Value);
        if (!string.IsNullOrWhiteSpace(expectedConfigSha256))
            request.Headers.TryAddWithoutValidation("X-PIB-Config-Sha256", expectedConfigSha256.Trim());
        if (!string.IsNullOrWhiteSpace(expectedConfigPath))
            request.Headers.TryAddWithoutValidation("X-PIB-Config-Path", Uri.EscapeDataString(Path.GetFullPath(expectedConfigPath)));
        if (!string.IsNullOrWhiteSpace(expectedInstanceId))
            request.Headers.TryAddWithoutValidation("X-PIB-Instance-Id", expectedInstanceId.Trim());
        using var response = await http.SendAsync(request, deadline.Token).ConfigureAwait(false);
        if (response.StatusCode == HttpStatusCode.NotFound)
            return new(false, true, false, false, true, null, PeerPid: peerPidBox.Value);
        string content = await response.Content.ReadAsStringAsync(deadline.Token).ConfigureAwait(false);
        bool? ok = null;
        bool restartRequired = response.StatusCode == HttpStatusCode.Conflict;
        bool configMismatch = response.StatusCode == HttpStatusCode.PreconditionFailed;
        bool indeterminate = response.StatusCode == HttpStatusCode.GatewayTimeout;
        string? message = null;
        int? pid = null;
        string? instanceId = null;
        bool noBleOverride = false;
        string? configPath = null;
        bool? configExplicit = null;
        if (content.AsSpan().TrimStart().StartsWith("{", StringComparison.Ordinal))
        {
            try
            {
                using var reply = JsonDocument.Parse(content);
                ok = reply.RootElement.Bool("ok");
                if (reply.RootElement.Bool("restart_required") == true) restartRequired = true;
                if (reply.RootElement.Bool("instance_mismatch") == true) restartRequired = false;
                if (reply.RootElement.Bool("config_mismatch") == true) configMismatch = true;
                if (reply.RootElement.Bool("indeterminate") == true) indeterminate = true;
                message = reply.RootElement.Text("message") ?? reply.RootElement.Text("error");
                pid = reply.RootElement.Int("pid");
                instanceId = reply.RootElement.Text("instance_id");
                noBleOverride = reply.RootElement.Bool("no_ble") == true;
                configPath = reply.RootElement.Text("config_path");
                configExplicit = reply.RootElement.Bool("config_explicit");
            }
            catch (JsonException) { }
        }
        if (response.IsSuccessStatusCode && ok == true)
            return new(true, false, false, false, false, message, pid, instanceId, noBleOverride, configPath, configExplicit, peerPidBox.Value);
        if (configMismatch)
            return new(false, false, true, false, false, message, pid, instanceId, noBleOverride, configPath, configExplicit, peerPidBox.Value);
        if (indeterminate)
            return new(false, false, false, true, false, message, pid, instanceId, noBleOverride, configPath, configExplicit, peerPidBox.Value);
        if (restartRequired)
            return new(false, true, false, false, false, message, pid, instanceId, noBleOverride, configPath, configExplicit, peerPidBox.Value);
        throw new InvalidOperationException(message ?? L10n.T(
            $"守护进程热重载配置失败（HTTP {(int)response.StatusCode}）。",
            $"Daemon failed to hot-reload settings (HTTP {(int)response.StatusCode})."));
    }

    public async Task PostAsync(DaemonCommand command, CancellationToken cancel, string? expectedInstanceId = null, int? expectedPeerPid = null)
    {
        string? inst = !string.IsNullOrWhiteSpace(expectedInstanceId) ? Uri.EscapeDataString(expectedInstanceId.Trim()) : null;
        string path = command switch
        {
            DaemonCommand.Wake => inst is not null ? $"api/ble/wake/{inst}" : "api/ble/wake",
            DaemonCommand.Sleep => inst is not null ? $"api/ble/sleep/{inst}" : "api/ble/sleep",
            _ => inst is not null ? $"api/shutdown/{inst}" : "api/shutdown"
        };
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromSeconds(command == DaemonCommand.Shutdown ? 8 : 45));
        using var request = new HttpRequestMessage(HttpMethod.Post, path);
        request.Headers.ConnectionClose = true;
        if (expectedPeerPid.HasValue)
            request.Options.Set(ExpectedPeerPidOptionKey, expectedPeerPid.Value);
        if (!string.IsNullOrWhiteSpace(expectedInstanceId))
            request.Headers.TryAddWithoutValidation("X-PIB-Instance-Id", expectedInstanceId.Trim());
        using var response = await http.SendAsync(request, deadline.Token).ConfigureAwait(false);
        if (!response.IsSuccessStatusCode)
            throw new InvalidOperationException(L10n.T(
                $"守护进程拒绝了请求（HTTP {(int)response.StatusCode}）。",
                $"Daemon rejected the request (HTTP {(int)response.StatusCode})."));
        string content = await response.Content.ReadAsStringAsync(deadline.Token).ConfigureAwait(false);
        if (content.AsSpan().TrimStart().StartsWith("{", StringComparison.Ordinal))
        {
            using var reply = JsonDocument.Parse(content);
            if (reply.RootElement.Bool("ok") == false || reply.RootElement.Bool("success") == false)
                throw new InvalidOperationException(reply.RootElement.Text("message") ??
                    reply.RootElement.Text("error") ?? L10n.T("守护进程未能执行操作。", "Daemon failed to complete the operation."));
        }
    }

    public async Task<BleScanResult> ScanBaseStationsAsync(
        CancellationToken cancel,
        string? expectedInstanceId = null,
        int? expectedPeerPid = null)
    {
        string? inst = !string.IsNullOrWhiteSpace(expectedInstanceId) ? Uri.EscapeDataString(expectedInstanceId.Trim()) : null;
        string path = inst is not null ? $"api/ble/scan/{inst}" : "api/ble/scan";
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromSeconds(12));
        using var request = new HttpRequestMessage(HttpMethod.Post, path);
        request.Headers.ConnectionClose = true;
        if (expectedPeerPid.HasValue)
            request.Options.Set(ExpectedPeerPidOptionKey, expectedPeerPid.Value);
        if (!string.IsNullOrWhiteSpace(expectedInstanceId))
            request.Headers.TryAddWithoutValidation("X-PIB-Instance-Id", expectedInstanceId.Trim());
        try
        {
            using var response = await http.SendAsync(request, deadline.Token).ConfigureAwait(false);
            string content = await response.Content.ReadAsStringAsync(deadline.Token).ConfigureAwait(false);
            if (response.StatusCode == HttpStatusCode.NotFound)
                return new(false, [], L10n.T("当前守护进程版本不支持蓝牙扫描，请先重启更新守护进程。",
                                             "Running daemon does not support BLE scan; restart/update the daemon first."));
            if (response.StatusCode == HttpStatusCode.Conflict)
                return new(false, [], L10n.T("守护进程实例已变化，请关闭设置后重试。",
                                             "Daemon instance changed; reopen Settings and try again."));
            if (!content.AsSpan().TrimStart().StartsWith("{", StringComparison.Ordinal))
                return new(false, [], L10n.T($"扫描请求失败（HTTP {(int)response.StatusCode}）。",
                                             $"BLE scan failed (HTTP {(int)response.StatusCode})."));
            using var doc = JsonDocument.Parse(content);
            bool ok = doc.RootElement.Bool("ok") == true && response.IsSuccessStatusCode;
            if (!ok)
            {
                string err = doc.RootElement.Text("error") ?? doc.RootElement.Text("message") ??
                             L10n.T($"蓝牙扫描失败（HTTP {(int)response.StatusCode}）。", $"BLE scan failed (HTTP {(int)response.StatusCode}).");
                return new(false, [], err);
            }
            var list = new List<EditableBaseStation>();
            if (doc.RootElement.TryGetProperty("stations", out var arr) && arr.ValueKind == JsonValueKind.Array)
            {
                foreach (var el in arr.EnumerateArray())
                {
                    if (el.ValueKind != JsonValueKind.Object) continue;
                    string name = el.Text("name") ?? "";
                    string mac = el.Text("mac") ?? "";
                    string idHex = el.Text("id_hex") ?? "00000000";
                    int ver = el.Int("version") ?? 1;
                    bool managed = el.Bool("managed") ?? (ver == 2);
                    string? channel = el.Text("channel");
                    if (string.IsNullOrWhiteSpace(mac) || !ConfigEditor.IsValidMac(mac) || ver is not (1 or 2))
                        continue;
                    list.Add(new EditableBaseStation(name, mac.Trim(), idHex.Trim(), ver, managed, Channel: channel));
                }
            }
            return new(true, list, "");
        }
        catch (OperationCanceledException) when (!cancel.IsCancellationRequested)
        {
            return new(false, [], L10n.T("蓝牙扫描超时，请检查电脑蓝牙是否开启。", "Bluetooth scan timed out; check that Windows Bluetooth is enabled."));
        }
        catch (Exception e) when (e is HttpRequestException or IOException or JsonException)
        {
            return new(false, [], L10n.T($"无法连接守护进程执行蓝牙扫描：{e.Message}", $"Could not reach daemon for BLE scan: {e.Message}"));
        }
    }

    public static int ReadPort(string path)
    {
        try { return ParsePort(File.ReadAllText(path)); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return DefaultPort; }
    }

    internal static int ParsePort(string json)
    {
        try
        {
            using var config = JsonDocument.Parse(json, new JsonDocumentOptions
            {
                AllowTrailingCommas = true, CommentHandling = JsonCommentHandling.Skip
            });
            return config.RootElement.Int("status_port") is >= 1 and <= 65535 and var port ? port : DefaultPort;
        }
        catch (JsonException) { return DefaultPort; }
    }

    public void Dispose() => http.Dispose();
}

internal sealed class DaemonFiles(string directory)
{
    public string Exe => Path.Combine(directory, "pib_daemon.exe");
    public string Directory => directory;
    public string Config => Path.Combine(directory, "pib_config.json");
    public bool IsInstalled => File.Exists(Exe);

    public static bool IsRunning()
    {
        var matches = Process.GetProcessesByName("pib_daemon");
        foreach (var match in matches) match.Dispose();
        return matches.Length > 0;
    }

    public static bool HasOtherRunningDaemon(int excludePid)
    {
        var matches = Process.GetProcessesByName("pib_daemon");
        bool other = false;
        foreach (var match in matches)
        {
            if (match.Id != excludePid) other = true;
            match.Dispose();
        }
        return other;
    }

    // Tests whether 127.0.0.1:<port> can actually be bound using the daemon's exact SO_EXCLUSIVEADDRUSE
    // option. Catches LISTEN sockets, bound-not-listening sockets, excluded port ranges, and fails closed
    // on any indeterminate socket error.
    public static bool CanBindLoopbackPortExclusive(int port)
    {
        if (port is < 1 or > 65535) return false;
        try
        {
            using var sock = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
            sock.ExclusiveAddressUse = true;
            sock.Bind(new IPEndPoint(IPAddress.Loopback, port));
            return true;
        }
        catch (Exception)
        {
            return false;
        }
    }

    public static Process? Open(int? pid)
    {
        if (!pid.HasValue) return null;
        try
        {
            var p = Process.GetProcessById(pid.Value);
            if (p.ProcessName.Equals("pib_daemon", StringComparison.OrdinalIgnoreCase)) return p;
            p.Dispose();
        }
        catch (ArgumentException) { }
        return null;
    }

    public static string? TryGetProcessPath(Process process)
    {
        try
        {
            var buf = new char[1024];
            int size = buf.Length;
            if (QueryFullProcessImageNameW(process.SafeHandle.DangerousGetHandle(), 0, buf, ref size) && size > 0)
                return Path.GetFullPath(new string(buf, 0, size));
        }
        catch { }
        try { return process.MainModule?.FileName is { Length: > 0 } p ? Path.GetFullPath(p) : null; }
        catch { return null; }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool QueryFullProcessImageNameW(IntPtr hProcess, int dwFlags, [Out] char[] lpExeName, ref int lpdwSize);

    // Exact 52-byte Win32 BY_HANDLE_FILE_INFORMATION layout (FILETIME is two 4-byte DWORDs, NOT 8-byte aligned long).
    [StructLayout(LayoutKind.Sequential)]
    internal struct ByHandleFileInformation
    {
        public uint FileAttributes;
        public uint CreationTimeLow;
        public uint CreationTimeHigh;
        public uint LastAccessTimeLow;
        public uint LastAccessTimeHigh;
        public uint LastWriteTimeLow;
        public uint LastWriteTimeHigh;
        public uint VolumeSerialNumber;
        public uint FileSizeHigh;
        public uint FileSizeLow;
        public uint NumberOfLinks;
        public uint FileIndexHigh;
        public uint FileIndexLow;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFileW(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode, IntPtr lpSecurityAttributes,
        uint dwCreationDisposition, uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetFileInformationByHandle(
        Microsoft.Win32.SafeHandles.SafeFileHandle hFile, out ByHandleFileInformation lpFileInformation);

    private static bool TryGetFileIdentity(string path, out (uint Vol, uint Hi, uint Lo) id)
    {
        id = default;
        using var handle = CreateFileW(path, 0, 0x7u, IntPtr.Zero, 3u, 0x02000000u, IntPtr.Zero);
        if (handle.IsInvalid) return false;
        if (!GetFileInformationByHandle(handle, out var info)) return false;
        id = (info.VolumeSerialNumber, info.FileIndexHigh, info.FileIndexLow);
        return true;
    }

    public static bool IsSameFileAsHandle(Microsoft.Win32.SafeHandles.SafeFileHandle openHandle, string? otherPath)
    {
        if (openHandle.IsInvalid || string.IsNullOrWhiteSpace(otherPath)) return false;
        try
        {
            if (!GetFileInformationByHandle(openHandle, out var infoA)) return false;
            if (!TryGetFileIdentity(otherPath, out var idB)) return false;
            return (infoA.VolumeSerialNumber, infoA.FileIndexHigh, infoA.FileIndexLow) == idB;
        }
        catch
        {
            return false;
        }
    }

    // Matches Windows std::filesystem::equivalent (volume serial + file index), handling 8.3 short paths,
    // symlinks, and distinct volumes accurately. When requireIdentity is true (for ownership decisions),
    // fails closed if OS file identity cannot be obtained for both paths.
    public static bool AreSameFile(string? pathA, string? pathB, bool requireIdentity = false)
    {
        if (string.IsNullOrWhiteSpace(pathA) || string.IsNullOrWhiteSpace(pathB)) return false;
        try
        {
            bool hasA = TryGetFileIdentity(pathA, out var idA);
            bool hasB = TryGetFileIdentity(pathB, out var idB);
            if (hasA && hasB) return idA == idB;
            if (requireIdentity || hasA != hasB) return false;
            return string.Equals(Path.GetFullPath(pathA), Path.GetFullPath(pathB), StringComparison.OrdinalIgnoreCase);
        }
        catch
        {
            return false;
        }
    }

    // Win32 IP Helper API: look up the exact OS process owning the server end of our ESTABLISHED
    // loopback TCP connection (127.0.0.1:serverPort <-> 127.0.0.1:clientLocalPort).
    private const int AfInet = 2;
    private const int TcpTableOwnerPidAll = 5;
    private const uint MibTcpStateEstab = 5;
    private const uint ErrorInsufficientBuffer = 122;

    [StructLayout(LayoutKind.Sequential)]
    private struct MibTcpRowOwnerPid
    {
        public uint State;
        public uint LocalAddr;
        public uint LocalPort;
        public uint RemoteAddr;
        public uint RemotePort;
        public uint OwningPid;
    }

    [DllImport("iphlpapi.dll", SetLastError = true)]
    private static extern uint GetExtendedTcpTable(
        IntPtr pTcpTable, ref int pdwSize, bool bOrder, int ulAf, int tableClass, uint reserved);

    public static int? TryGetLoopbackPeerPid(int clientLocalPort, int serverPort)
    {
        if (clientLocalPort <= 0 || clientLocalPort > 65535 || serverPort <= 0 || serverPort > 65535)
            return null;
        const uint loopbackAddr = 0x0100007Fu; // 127.0.0.1 in network byte order (LE uint)
        uint netClientPort = (uint)(((clientLocalPort & 0xFF) << 8) | ((clientLocalPort >> 8) & 0xFF));
        uint netServerPort = (uint)(((serverPort & 0xFF) << 8) | ((serverPort >> 8) & 0xFF));
        int size = 0;
        uint rc = GetExtendedTcpTable(IntPtr.Zero, ref size, false, AfInet, TcpTableOwnerPidAll, 0);
        if (rc != ErrorInsufficientBuffer || size <= 0) return null;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            size += 4096;
            IntPtr buf = Marshal.AllocHGlobal(size);
            try
            {
                rc = GetExtendedTcpTable(buf, ref size, false, AfInet, TcpTableOwnerPidAll, 0);
                if (rc == ErrorInsufficientBuffer) continue;
                if (rc != 0) return null;
                int count = Marshal.ReadInt32(buf);
                int rowSize = Marshal.SizeOf<MibTcpRowOwnerPid>();
                IntPtr rowPtr = IntPtr.Add(buf, 4);
                for (int i = 0; i < count; ++i)
                {
                    var row = Marshal.PtrToStructure<MibTcpRowOwnerPid>(IntPtr.Add(rowPtr, i * rowSize));
                    if (row.State == MibTcpStateEstab &&
                        row.LocalAddr == loopbackAddr &&
                        (row.LocalPort & 0xFFFFu) == netServerPort &&
                        row.RemoteAddr == loopbackAddr &&
                        (row.RemotePort & 0xFFFFu) == netClientPort &&
                        row.OwningPid > 0 && row.OwningPid <= int.MaxValue)
                    {
                        return (int)row.OwningPid;
                    }
                }
                return null;
            }
            finally
            {
                Marshal.FreeHGlobal(buf);
            }
        }
        return null;
    }

    private const uint DriveRemovable = 2;
    private const uint DriveFixed = 3;
    private const uint DriveRamDisk = 6;
    private const uint InvalidFileAttributes = 0xFFFFFFFFu;
    private const uint FileAttributeDirectory = 0x10u;
    private const uint FileAttributeReparsePoint = 0x400u;
    private const uint IoReparseTagMountPoint = 0xA0000003u;
    private const uint IoReparseTagSymlink = 0xA000000Cu;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetDriveTypeW(string lpRootPathName);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetFileAttributesW(string lpFileName);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint QueryDosDeviceW(string lpDeviceName, [Out] char[] lpTargetPath, uint ucchMax);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetFinalPathNameByHandleW(
        Microsoft.Win32.SafeHandles.SafeFileHandle hFile, [Out] char[] lpszFilePath, uint cchFilePath, uint dwFlags);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool GetVolumePathNameW(string lpszFileName, [Out] char[] lpszVolumePathName, uint cchBufferLength);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct Win32FindDataW
    {
        public uint dwFileAttributes;
        public uint ftCreationTimeLow, ftCreationTimeHigh;
        public uint ftLastAccessTimeLow, ftLastAccessTimeHigh;
        public uint ftLastWriteTimeLow, ftLastWriteTimeHigh;
        public uint nFileSizeHigh, nFileSizeLow;
        public uint dwReserved0, dwReserved1;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string cFileName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 14)] public string cAlternateFileName;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindFirstFileW(string lpFileName, out Win32FindDataW lpFindFileData);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool FindClose(IntPtr hFindFile);

    private static bool TryGetReparseTag(string path, out uint tag)
    {
        tag = 0;
        IntPtr h = FindFirstFileW(path, out var data);
        if (h == IntPtr.Zero || h == new IntPtr(-1)) return false;
        try
        {
            tag = data.dwReserved0;
            return true;
        }
        finally
        {
            FindClose(h);
        }
    }

    private static bool IsLocalDriveLetter(char driveLetter, int depth)
    {
        if (depth > 8 || !char.IsAsciiLetter(driveLetter)) return false;
        char up = char.ToUpperInvariant(driveLetter);
        uint driveType = GetDriveTypeW($"{up}:\\");
        if (driveType is not (DriveFixed or DriveRemovable or DriveRamDisk))
            return false;
        var dosBuf = new char[1024];
        uint dosLen = QueryDosDeviceW($"{up}:", dosBuf, (uint)dosBuf.Length);
        if (dosLen == 0) return false;
        int nul = Array.IndexOf(dosBuf, '\0', 0, (int)Math.Min(dosLen, (uint)dosBuf.Length));
        string target = new string(dosBuf, 0, nul >= 0 ? nul : (int)Math.Min(dosLen, (uint)dosBuf.Length));
        if (target.Contains("LanmanRedirector", StringComparison.OrdinalIgnoreCase) ||
            target.Contains(@"\Mup", StringComparison.OrdinalIgnoreCase) ||
            target.Contains(@"\UNC\", StringComparison.OrdinalIgnoreCase) ||
            target.Contains("WebClient", StringComparison.OrdinalIgnoreCase) ||
            target.Contains("DavWWWRoot", StringComparison.OrdinalIgnoreCase))
            return false;
        if (target.StartsWith(@"\??\", StringComparison.Ordinal))
        {
            string substTarget = target[4..];
            if (substTarget.StartsWith("UNC\\", StringComparison.OrdinalIgnoreCase)) return false;
            return IsSafeLocalPathCore(substTarget, requireExisting: false, depth + 1);
        }
        return true;
    }

    // Verifies that a path is strictly local (fixed/removable/RAM disk): rejects UNC paths,
    // mapped network drives, subst-to-UNC drives, and symlinks/junctions resolving to remote targets
    // BEFORE opening the target file, and verifies the resolved final volume handle when existing.
    public static bool IsSafeLocalPath(string? path, bool requireExisting = false) =>
        IsSafeLocalPathCore(path, requireExisting, 0);

    private static bool IsSafeLocalPathCore(string? path, bool requireExisting, int depth)
    {
        if (depth > 8 || string.IsNullOrWhiteSpace(path)) return false;
        var p = path.Trim();
        if (p.StartsWith(@"\\", StringComparison.Ordinal) || p.StartsWith("//", StringComparison.Ordinal))
            return false;
        if (!Path.IsPathFullyQualified(p) || p.Length < 3 || !char.IsAsciiLetter(p[0]) || p[1] != ':' || (p[2] != '\\' && p[2] != '/'))
            return false;
        string full;
        try { full = Path.GetFullPath(p); }
        catch { return false; }
        if (full.StartsWith(@"\\", StringComparison.Ordinal) || full.Length < 3 || !char.IsAsciiLetter(full[0]) || full[1] != ':' || full[2] != '\\')
            return false;
        if (!IsLocalDriveLetter(full[0], depth + 1))
            return false;

        // Walk each path segment without traversing reparse points over the network.
        string root = full[..3];
        string rel = full[3..].TrimEnd('\\');
        string[] parts = rel.Length == 0 ? [] : rel.Split('\\', StringSplitOptions.RemoveEmptyEntries);
        string cur = root;
        bool exists = true;
        for (int i = 0; i < parts.Length; ++i)
        {
            cur = i == 0 ? root + parts[0] : cur + "\\" + parts[i];
            uint attrs = GetFileAttributesW(cur);
            if (attrs == InvalidFileAttributes)
            {
                exists = false;
                if (requireExisting) return false;
                break;
            }
            if ((attrs & FileAttributeReparsePoint) != 0)
            {
                if (!TryGetReparseTag(cur, out uint tag)) return false;
                if (tag is IoReparseTagSymlink or IoReparseTagMountPoint)
                {
                    string? linkTarget;
                    try
                    {
                        linkTarget = (attrs & FileAttributeDirectory) != 0
                            ? new DirectoryInfo(cur).LinkTarget
                            : new FileInfo(cur).LinkTarget;
                    }
                    catch { return false; }
                    if (string.IsNullOrWhiteSpace(linkTarget)) return false;
                    if (linkTarget.StartsWith(@"\\", StringComparison.Ordinal) ||
                        linkTarget.StartsWith("//", StringComparison.Ordinal) ||
                        linkTarget.StartsWith(@"\??\", StringComparison.Ordinal))
                        return false;
                    string parent = Path.GetDirectoryName(cur) ?? root;
                    string resolved;
                    try
                    {
                        resolved = Path.IsPathFullyQualified(linkTarget)
                            ? Path.GetFullPath(linkTarget)
                            : Path.GetFullPath(Path.Combine(parent, linkTarget));
                    }
                    catch { return false; }
                    if (i + 1 < parts.Length)
                        resolved = Path.Combine(new[] { resolved }.Concat(parts[(i + 1)..]).ToArray());
                    return IsSafeLocalPathCore(resolved, requireExisting, depth + 1);
                }
                // Unknown/non-standard reparse point: fail closed when locality cannot be established.
                return false;
            }
        }

        if (!exists) return !requireExisting;

        // Verify the resolved final path and volume mount point via kernel handle.
        using var handle = CreateFileW(full, 0, 0x7u, IntPtr.Zero, 3u, 0x02000000u, IntPtr.Zero);
        if (handle.IsInvalid) return false;
        var finalBuf = new char[2048];
        uint finalLen = GetFinalPathNameByHandleW(handle, finalBuf, (uint)finalBuf.Length, 0u);
        if (finalLen == 0 || finalLen >= finalBuf.Length) return false;
        string finalPath = new string(finalBuf, 0, (int)finalLen);
        if (!finalPath.StartsWith(@"\\?\", StringComparison.Ordinal) ||
            finalPath.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase) ||
            finalPath.Length < 7 || !char.IsAsciiLetter(finalPath[4]) || finalPath[5] != ':' || finalPath[6] != '\\')
            return false;
        if (!IsLocalDriveLetter(finalPath[4], depth + 1)) return false;
        var volBuf = new char[1024];
        if (!GetVolumePathNameW(finalPath[4..], volBuf, (uint)volBuf.Length)) return false;
        int volNul = Array.IndexOf(volBuf, '\0');
        string volRoot = volNul >= 0 ? new string(volBuf, 0, volNul) : new string(volBuf);
        uint volType = GetDriveTypeW(volRoot);
        return volType is DriveFixed or DriveRemovable or DriveRamDisk;
    }

    private const uint FileTypeDisk = 1;
    private const uint FileReadData = 0x00000001u;
    private const uint FileListDirectory = 0x00000001u;
    private const uint FileTraverse = 0x00000020u;
    private const uint FileReadAttributes = 0x00000080u;
    private const uint Synchronize = 0x00100000u;
    private const uint FileFlagBackupSemantics = 0x02000000u;
    private const uint FileOpen = 1u;
    private const uint FileSynchronousIoNonalert = 0x00000020u;
    private const uint FileOpenReparsePointOption = 0x00200000u;
    private const uint ObjCaseInsensitive = 0x00000040u;
    private const uint FsctlGetReparsePoint = 0x000900A8u;
    private const int StatusObjectNameNotFound = unchecked((int)0xC0000034);
    private const int StatusObjectPathNotFound = unchecked((int)0xC000003A);

    [StructLayout(LayoutKind.Sequential)]
    private struct UnicodeString
    {
        public ushort Length;
        public ushort MaximumLength;
        public IntPtr Buffer;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ObjectAttributes
    {
        public int Length;
        public IntPtr RootDirectory;
        public IntPtr ObjectName;
        public uint Attributes;
        public IntPtr SecurityDescriptor;
        public IntPtr SecurityQualityOfService;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct IoStatusBlock
    {
        public IntPtr Status;
        public IntPtr Information;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint GetFileType(Microsoft.Win32.SafeHandles.SafeFileHandle hFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(
        Microsoft.Win32.SafeHandles.SafeFileHandle hDevice,
        uint dwIoControlCode,
        IntPtr lpInBuffer,
        uint nInBufferSize,
        [Out] byte[] lpOutBuffer,
        uint nOutBufferSize,
        out uint lpBytesReturned,
        IntPtr lpOverlapped);

    [DllImport("ntdll.dll", ExactSpelling = true)]
    private static extern int NtCreateFile(
        out Microsoft.Win32.SafeHandles.SafeFileHandle fileHandle,
        uint desiredAccess,
        ref ObjectAttributes objectAttributes,
        out IoStatusBlock ioStatusBlock,
        IntPtr allocationSize,
        uint fileAttributes,
        uint shareAccess,
        uint createDisposition,
        uint createOptions,
        IntPtr eaBuffer,
        uint eaLength);

    private static int NtOpenRelativeNoFollow(
        Microsoft.Win32.SafeHandles.SafeFileHandle parentDir,
        string childName,
        uint desiredAccess,
        out Microsoft.Win32.SafeHandles.SafeFileHandle childHandle)
    {
        childHandle = new Microsoft.Win32.SafeHandles.SafeFileHandle(IntPtr.Zero, ownsHandle: true);
        if (string.IsNullOrEmpty(childName) || childName.Contains('\\') || childName.Contains('/'))
            return unchecked((int)0xC0000033); // STATUS_OBJECT_NAME_INVALID
        byte[] nameBytes = Encoding.Unicode.GetBytes(childName);
        if (nameBytes.Length > ushort.MaxValue - 2)
            return unchecked((int)0xC0000106); // STATUS_NAME_TOO_LONG
        IntPtr nameBuf = Marshal.AllocHGlobal(nameBytes.Length);
        IntPtr usPtr = Marshal.AllocHGlobal(Marshal.SizeOf<UnicodeString>());
        try
        {
            Marshal.Copy(nameBytes, 0, nameBuf, nameBytes.Length);
            var us = new UnicodeString
            {
                Length = (ushort)nameBytes.Length,
                MaximumLength = (ushort)nameBytes.Length,
                Buffer = nameBuf
            };
            Marshal.StructureToPtr(us, usPtr, false);
            var oa = new ObjectAttributes
            {
                Length = Marshal.SizeOf<ObjectAttributes>(),
                RootDirectory = parentDir.DangerousGetHandle(),
                ObjectName = usPtr,
                Attributes = ObjCaseInsensitive,
                SecurityDescriptor = IntPtr.Zero,
                SecurityQualityOfService = IntPtr.Zero
            };
            return NtCreateFile(
                out childHandle,
                desiredAccess,
                ref oa,
                out _,
                IntPtr.Zero,
                0u,
                0x7u,
                FileOpen,
                FileOpenReparsePointOption | FileSynchronousIoNonalert,
                IntPtr.Zero,
                0u);
        }
        finally
        {
            Marshal.FreeHGlobal(usPtr);
            Marshal.FreeHGlobal(nameBuf);
        }
    }

    private static bool TryReadReparseTargetFromHandle(
        Microsoft.Win32.SafeHandles.SafeFileHandle handle,
        out string? target,
        out bool isRelative)
    {
        target = null;
        isRelative = false;
        var buf = new byte[16384];
        if (!DeviceIoControl(handle, FsctlGetReparsePoint, IntPtr.Zero, 0, buf, (uint)buf.Length, out uint len, IntPtr.Zero) || len < 16)
            return false;
        uint tag = BitConverter.ToUInt32(buf, 0);
        int headerBase;
        if (tag == IoReparseTagSymlink)
        {
            if (len < 20) return false;
            isRelative = (BitConverter.ToUInt32(buf, 16) & 1u) != 0;
            headerBase = 20;
        }
        else if (tag == IoReparseTagMountPoint)
        {
            headerBase = 16;
        }
        else
        {
            return false;
        }
        ushort subOff = BitConverter.ToUInt16(buf, 8);
        ushort subLen = BitConverter.ToUInt16(buf, 10);
        int start = headerBase + subOff;
        if (subLen == 0 || start < headerBase || start + subLen > len) return false;
        string raw = Encoding.Unicode.GetString(buf, start, subLen);
        if (!isRelative)
        {
            if (raw.StartsWith(@"\??\UNC\", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith(@"\??\Volume{", StringComparison.OrdinalIgnoreCase) ||
                raw.StartsWith(@"\\?\Volume{", StringComparison.OrdinalIgnoreCase))
                return false;
            if (raw.StartsWith(@"\??\", StringComparison.Ordinal) || raw.StartsWith(@"\\?\", StringComparison.Ordinal))
                raw = raw[4..];
            if (raw.StartsWith(@"\", StringComparison.Ordinal) || raw.StartsWith("/", StringComparison.Ordinal))
                return false;
        }
        target = raw;
        return true;
    }

    private static bool VerifyOpenedHandleIsLocal(Microsoft.Win32.SafeHandles.SafeFileHandle handle, int depth, bool requireRegularFile)
    {
        if (handle.IsInvalid) return false;
        if (requireRegularFile)
        {
            if (GetFileType(handle) != FileTypeDisk) return false;
            if (!GetFileInformationByHandle(handle, out var info)) return false;
            if ((info.FileAttributes & (FileAttributeDirectory | FileAttributeReparsePoint)) != 0) return false;
        }
        var finalBuf = new char[2048];
        uint finalLen = GetFinalPathNameByHandleW(handle, finalBuf, (uint)finalBuf.Length, 0u);
        if (finalLen == 0 || finalLen >= finalBuf.Length) return false;
        string finalPath = new string(finalBuf, 0, (int)finalLen);
        if (!finalPath.StartsWith(@"\\?\", StringComparison.Ordinal) ||
            finalPath.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase) ||
            finalPath.Length < 7 || !char.IsAsciiLetter(finalPath[4]) || finalPath[5] != ':' || finalPath[6] != '\\')
            return false;
        if (!IsLocalDriveLetter(finalPath[4], depth + 1)) return false;
        var volBuf = new char[1024];
        if (!GetVolumePathNameW(finalPath[4..], volBuf, (uint)volBuf.Length)) return false;
        int volNul = Array.IndexOf(volBuf, '\0');
        string volRoot = volNul >= 0 ? new string(volBuf, 0, volNul) : new string(volBuf);
        uint volType = GetDriveTypeW(volRoot);
        return volType is DriveFixed or DriveRemovable or DriveRamDisk;
    }

    // Traverses strictly relative to each verified parent directory handle via NtCreateFile(RootDirectory)
    // with FILE_OPEN_REPARSE_POINT (Windows equivalent of openat(..., O_NOFOLLOW)) so no ancestor rename
    // or swapped symlink can redirect any component open over SMB or to a different local directory,
    // returning the exact verified FileStream for reading.
    public static bool TryOpenSafeLocalReadStream(string? path, out FileStream? stream, out string? failureReason)
    {
        stream = null;
        failureReason = null;
        return TryOpenSafeLocalReadStreamCore(path, 0, out stream, out failureReason);
    }

    private static bool TryOpenSafeLocalReadStreamCore(string? path, int depth, out FileStream? stream, out string? failureReason)
    {
        stream = null;
        failureReason = "config path is not a verified local file";
        if (depth > 8 || string.IsNullOrWhiteSpace(path)) return false;
        var p = path.Trim();
        if (p.StartsWith(@"\\", StringComparison.Ordinal) || p.StartsWith("//", StringComparison.Ordinal))
            return false;
        if (!Path.IsPathFullyQualified(p) || p.Length < 3 || !char.IsAsciiLetter(p[0]) || p[1] != ':' || (p[2] != '\\' && p[2] != '/'))
            return false;
        string full;
        try { full = Path.GetFullPath(p); }
        catch { return false; }
        if (full.StartsWith(@"\\", StringComparison.Ordinal) || full.Length < 3 || !char.IsAsciiLetter(full[0]) || full[1] != ':' || full[2] != '\\')
            return false;
        if (!IsLocalDriveLetter(full[0], depth + 1))
            return false;

        string root = full[..3];
        string rel = full[3..].TrimEnd('\\');
        string[] parts = rel.Length == 0 ? [] : rel.Split('\\', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length == 0) return false;

        var dirStack = new List<Microsoft.Win32.SafeHandles.SafeFileHandle>(parts.Length + 1);
        var rootHandle = CreateFileW(root, FileListDirectory | FileTraverse | FileReadAttributes | Synchronize,
                                     0x7u, IntPtr.Zero, 3u, FileFlagBackupSemantics, IntPtr.Zero);
        if (rootHandle.IsInvalid || !VerifyOpenedHandleIsLocal(rootHandle, depth + 1, requireRegularFile: false))
        {
            rootHandle.Dispose();
            return false;
        }
        dirStack.Add(rootHandle);
        try
        {
            var pending = new Queue<string>(parts);
            int symlinkHops = depth;
            while (pending.Count > 0)
            {
                string segment = pending.Dequeue();
                if (segment.Length == 0 || segment == ".")
                    continue;
                if (segment == "..")
                {
                    // Walk up strictly along the pinned ancestor handle stack; never escape above root.
                    if (dirStack.Count <= 1) return false;
                    dirStack[^1].Dispose();
                    dirStack.RemoveAt(dirStack.Count - 1);
                    continue;
                }
                bool isLeaf = pending.Count == 0;
                uint access = isLeaf
                    ? (FileReadData | FileReadAttributes | Synchronize)
                    : (FileListDirectory | FileTraverse | FileReadAttributes | Synchronize);
                var currentDir = dirStack[^1];
                int ntStatus = NtOpenRelativeNoFollow(currentDir, segment, access, out var childHandle);
                if (ntStatus != 0 || childHandle.IsInvalid)
                {
                    childHandle.Dispose();
                    if (ntStatus is StatusObjectNameNotFound or StatusObjectPathNotFound)
                        failureReason = "config file does not exist on disk";
                    return false;
                }
                if (!GetFileInformationByHandle(childHandle, out var info))
                {
                    childHandle.Dispose();
                    return false;
                }
                if ((info.FileAttributes & FileAttributeReparsePoint) != 0)
                {
                    bool gotTarget = TryReadReparseTargetFromHandle(childHandle, out string? linkTarget, out bool isRelative);
                    childHandle.Dispose();
                    if (!gotTarget || string.IsNullOrWhiteSpace(linkTarget)) return false;
                    if (++symlinkHops > 8) return false;
                    if (isRelative)
                    {
                        // Resolve relative symlink strictly against the still-open parent handle stack
                        // (NEVER re-resolving parent directory strings from the drive root).
                        if (linkTarget.StartsWith(@"\", StringComparison.Ordinal) ||
                            linkTarget.StartsWith("/", StringComparison.Ordinal) ||
                            linkTarget.Contains(':'))
                            return false;
                        var relParts = linkTarget.Split(['\\', '/'], StringSplitOptions.RemoveEmptyEntries);
                        if (relParts.Length == 0) return false;
                        var nextQueue = new Queue<string>(relParts.Length + pending.Count);
                        foreach (var rp in relParts) nextQueue.Enqueue(rp);
                        while (pending.Count > 0) nextQueue.Enqueue(pending.Dequeue());
                        pending = nextQueue;
                        continue;
                    }
                    // Absolute local target (e.g. NTFS directory junction \??\C:\...): start fresh traversal on target root.
                    string resolved;
                    try { resolved = Path.GetFullPath(linkTarget); }
                    catch { return false; }
                    if (pending.Count > 0)
                        resolved = Path.Combine(new[] { resolved }.Concat(pending).ToArray());
                    return TryOpenSafeLocalReadStreamCore(resolved, symlinkHops, out stream, out failureReason);
                }
                if (!isLeaf)
                {
                    if ((info.FileAttributes & FileAttributeDirectory) == 0 ||
                        !VerifyOpenedHandleIsLocal(childHandle, symlinkHops + 1, requireRegularFile: false))
                    {
                        childHandle.Dispose();
                        return false;
                    }
                    dirStack.Add(childHandle);
                }
                else
                {
                    if (!VerifyOpenedHandleIsLocal(childHandle, symlinkHops + 1, requireRegularFile: true))
                    {
                        childHandle.Dispose();
                        return false;
                    }
                    stream = new FileStream(childHandle, FileAccess.Read);
                    failureReason = null;
                    return true;
                }
            }
            return false;
        }
        finally
        {
            foreach (var h in dirStack) h.Dispose();
        }
    }

    internal sealed record PreflightResult(bool Ok, int StatusPort, string Error);

    // Asynchronously preflights the exact locked config bytes via stdin using the target pib_daemon.exe
    // binary's own parser + startup token validation. Always passes --status-only alongside --validate-config
    // so a legacy binary (which ignores --validate-config) exits read-only without starting a second daemon!
    public async Task<PreflightResult> PreflightRestartConfigAsync(byte[] configBytes, string configPath, CancellationToken cancel)
    {
        if (!IsInstalled)
            return new(false, DaemonApi.DefaultPort,
                L10n.T("同目录未找到 pib_daemon.exe，未停止现有守护进程。", "pib_daemon.exe not found; existing daemon left running."));
        if (configBytes is null || configBytes.Length == 0)
            return new(false, DaemonApi.DefaultPort,
                L10n.T("配置文件内容为空，已取消重启。", "Config file is empty; restart cancelled."));
        try
        {
            var info = new ProcessStartInfo(Exe)
            {
                WorkingDirectory = directory,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            info.ArgumentList.Add("--validate-config");
            info.ArgumentList.Add("--status-only");
            info.ArgumentList.Add("--config-from-stdin");
            if (!string.IsNullOrWhiteSpace(configPath))
            {
                info.ArgumentList.Add("--config");
                info.ArgumentList.Add(configPath);
            }
            using var proc = Process.Start(info);
            if (proc is null)
                return new(false, DaemonApi.DefaultPort,
                    L10n.T("无法启动配置预检进程，已取消重启。", "Unable to launch config preflight check; restart cancelled."));
            using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancel);
            timeoutCts.CancelAfter(TimeSpan.FromSeconds(5));
            var stdoutTask = proc.StandardOutput.ReadToEndAsync(timeoutCts.Token);
            var stderrTask = proc.StandardError.ReadToEndAsync(timeoutCts.Token);
            try
            {
                await proc.StandardInput.BaseStream.WriteAsync(configBytes, timeoutCts.Token).ConfigureAwait(false);
                await proc.StandardInput.BaseStream.FlushAsync(timeoutCts.Token).ConfigureAwait(false);
            }
            catch (IOException) { } // Legacy binary may exit immediately before reading stdin.
            finally
            {
                try { proc.StandardInput.Close(); } catch { }
            }
            try
            {
                await proc.WaitForExitAsync(timeoutCts.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException) when (!cancel.IsCancellationRequested)
            {
                try { proc.Kill(entireProcessTree: true); } catch { }
                return new(false, DaemonApi.DefaultPort,
                    L10n.T("配置预检超时，已取消重启。", "Config preflight check timed out; restart cancelled."));
            }
            string stdout = (await stdoutTask.ConfigureAwait(false)).Trim();
            string stderr = (await stderrTask.ConfigureAwait(false)).Trim();
            if (proc.ExitCode == 0)
            {
                try
                {
                    using var doc = JsonDocument.Parse(stdout);
                    if (doc.RootElement.ValueKind == JsonValueKind.Object &&
                        doc.RootElement.Bool("ok") == true &&
                        doc.RootElement.Int("status_port") is >= 0 and <= 65535 and var parsedPort)
                    {
                        if (parsedPort == 0)
                        {
                            return new(false, 0, L10n.T(
                                "配置中的 status_port 为 0（已禁用状态接口），托盘无法管理无状态接口的重启；已保留原守护进程继续运行。",
                                "Config sets status_port to 0 (status API disabled); tray-managed restart cancelled before stopping the running daemon."));
                        }
                        return new(true, parsedPort, "");
                    }
                }
                catch (JsonException) { }
                return new(false, DaemonApi.DefaultPort, L10n.T(
                    "同目录的 pib_daemon.exe 为旧版（不支持 --validate-config 预检），为安全起见已取消自动重启。",
                    "The installed pib_daemon.exe did not return a structured validation result (legacy build); restart cancelled."));
            }
            string detail = string.IsNullOrWhiteSpace(stderr) ? $"exit code {proc.ExitCode}" : stderr;
            return new(false, DaemonApi.DefaultPort, L10n.T(
                $"配置预检未通过，已保留原守护进程继续运行：{detail}",
                $"Config validation failed; existing daemon left running: {detail}"));
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            return new(false, DaemonApi.DefaultPort, L10n.T(
                $"配置预检失败，已保留原守护进程继续运行：{ex.Message}",
                $"Config validation failed; existing daemon left running: {ex.Message}"));
        }
    }

    public Process StartAndTrack(bool noBle = false, string? explicitConfigPath = null, bool redirectStdin = false)
    {
        if (!IsInstalled)
            throw new FileNotFoundException(L10n.T("同目录未找到 pib_daemon.exe。", "pib_daemon.exe not found in the same folder."));
        var info = new ProcessStartInfo(Exe)
        {
            WorkingDirectory = directory,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardInput = redirectStdin
        };
        if (!string.IsNullOrWhiteSpace(explicitConfigPath))
        {
            info.ArgumentList.Add("--config");
            info.ArgumentList.Add(explicitConfigPath);
        }
        else if (!redirectStdin && File.Exists(Config))
        {
            info.ArgumentList.Add("--config");
            info.ArgumentList.Add(Config);
        }
        if (redirectStdin) info.ArgumentList.Add("--config-from-stdin");
        if (noBle) info.ArgumentList.Add("--no-ble");
        return Process.Start(info) ??
            throw new InvalidOperationException(L10n.T("无法启动守护进程。", "Unable to start pib_daemon."));
    }

    public static async Task WriteStdinConfigAsync(Process process, byte[] configBytes, CancellationToken cancel)
    {
        try
        {
            await process.StandardInput.BaseStream.WriteAsync(configBytes, cancel).ConfigureAwait(false);
            await process.StandardInput.BaseStream.FlushAsync(cancel).ConfigureAwait(false);
        }
        catch (Exception ex) when (ex is IOException or ObjectDisposedException or OperationCanceledException) { }
        finally
        {
            try { process.StandardInput.Close(); } catch { }
        }
    }

    public void Start(bool noBle = false, string? explicitConfigPath = null)
    {
        using var process = StartAndTrack(noBle, explicitConfigPath, redirectStdin: false);
        if (process.WaitForExit(250))
        {
            throw new InvalidOperationException(process.ExitCode == 2
                ? L10n.T("守护进程已退出：请打开“设置”填写正确的 64 位配对密钥 (token_hex)。",
                         "Daemon exited immediately: open Settings and configure the 64-hex auth token (token_hex).")
                : L10n.T($"守护进程启动后立即退出（退出码 {process.ExitCode}），请检查配置与运行环境。",
                         $"Daemon exited immediately (exit code {process.ExitCode}); check pib_config.json and logs."));
        }
    }

    public static void OpenInShell(string path)
    {
        using var _ = Process.Start(new ProcessStartInfo(path) { UseShellExecute = true });
    }
}

internal static class StartupRegistration
{
    internal const string DefaultRunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    internal const string ValueName = "PicoIndexBridge";

    public static string? CurrentExePath()
    {
        var path = Environment.ProcessPath;
        return !string.IsNullOrWhiteSpace(path) && File.Exists(path) ? Path.GetFullPath(path) : null;
    }

    public static bool IsEnabled(string? exePath, string subKey = DefaultRunKey)
    {
        if (string.IsNullOrWhiteSpace(exePath)) return false;
        try
        {
            using var key = Registry.CurrentUser.OpenSubKey(subKey, writable: false);
            if (key?.GetValue(ValueName) is not string raw || string.IsNullOrWhiteSpace(raw)) return false;
            var configured = UnquoteFirstToken(raw);
            return string.Equals(Path.GetFullPath(configured), Path.GetFullPath(exePath), StringComparison.OrdinalIgnoreCase);
        }
        catch (Exception e) when (e is ArgumentException or IOException or UnauthorizedAccessException or System.Security.SecurityException)
        {
            return false;
        }
    }

    public static void SetEnabled(string exePath, bool enable, string subKey = DefaultRunKey)
    {
        using var key = Registry.CurrentUser.CreateSubKey(subKey, writable: true) ??
            throw new InvalidOperationException(L10n.T("无法访问 Windows 启动项注册表。", "Unable to access Windows startup registry key."));
        if (enable)
            key.SetValue(ValueName, $"\"{Path.GetFullPath(exePath)}\"", RegistryValueKind.String);
        else
            key.DeleteValue(ValueName, throwOnMissingValue: false);
    }

    private static string UnquoteFirstToken(string command)
    {
        var trimmed = command.Trim();
        if (trimmed.StartsWith('"'))
        {
            int end = trimmed.IndexOf('"', 1);
            return end > 1 ? trimmed[1..end] : trimmed.Trim('"');
        }
        int space = trimmed.IndexOf(' ');
        return space > 0 ? trimmed[..space] : trimmed;
    }
}
