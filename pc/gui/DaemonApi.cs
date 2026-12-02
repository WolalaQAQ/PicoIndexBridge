using System;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace PicoIndexBridgeGui;

internal enum DaemonCommand { Wake, Sleep, Shutdown }

internal sealed class DaemonApi : IDisposable
{
    public const int DefaultPort = 29756;
    private readonly HttpClient http;

    public DaemonApi(int port, HttpMessageHandler? handler = null)
    {
        http = new(handler ?? new SocketsHttpHandler
        {
            UseProxy = false,
            AllowAutoRedirect = false,
            ConnectTimeout = TimeSpan.FromMilliseconds(550)
        })
        {
            BaseAddress = new($"http://127.0.0.1:{port}/"),
            Timeout = Timeout.InfiniteTimeSpan,
            MaxResponseContentBufferSize = 2 * 1024 * 1024
        };
    }

    public async Task<BridgeStatus?> GetStatusAsync(CancellationToken cancel)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromMilliseconds(900));
        try
        {
            using var response = await http.GetAsync("api/status", deadline.Token).ConfigureAwait(false);
            if (response.StatusCode != HttpStatusCode.OK) return null;
            using var json = JsonDocument.Parse(await response.Content.ReadAsByteArrayAsync(deadline.Token)
                .ConfigureAwait(false));
            return BridgeStatus.Parse(json.RootElement);
        }
        catch (Exception e) when (e is HttpRequestException or IOException or JsonException ||
                                   e is OperationCanceledException && !cancel.IsCancellationRequested)
        {
            return null;
        }
    }

    public async Task PostAsync(DaemonCommand command, CancellationToken cancel)
    {
        string path = command switch
        {
            DaemonCommand.Wake => "api/ble/wake",
            DaemonCommand.Sleep => "api/ble/sleep",
            _ => "api/shutdown"
        };
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancel);
        deadline.CancelAfter(TimeSpan.FromSeconds(command == DaemonCommand.Shutdown ? 8 : 45));
        using var response = await http.PostAsync(path, null, deadline.Token).ConfigureAwait(false);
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
    private string Exe => Path.Combine(directory, "pib_daemon.exe");
    public string Directory => directory;
    public string Config => Path.Combine(directory, "pib_config.json");
    public bool IsInstalled => File.Exists(Exe);

    public static bool IsRunning()
    {
        var matches = Process.GetProcessesByName("pib_daemon");
        foreach (var match in matches) match.Dispose();
        return matches.Length > 0;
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

    public void Start()
    {
        if (!IsInstalled)
            throw new FileNotFoundException(L10n.T("同目录未找到 pib_daemon.exe。", "pib_daemon.exe not found in the same folder."));
        var info = new ProcessStartInfo(Exe)
        {
            WorkingDirectory = directory, UseShellExecute = false, CreateNoWindow = true
        };
        if (File.Exists(Config))
        {
            info.ArgumentList.Add("--config");
            info.ArgumentList.Add(Config);
        }
        using var process = Process.Start(info) ??
            throw new InvalidOperationException(L10n.T("无法启动守护进程。", "Unable to start pib_daemon."));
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
