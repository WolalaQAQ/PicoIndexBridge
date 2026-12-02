using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net.Http;
using System.Security.Principal;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Threading;
using Microsoft.Win32;
using Forms = System.Windows.Forms;

namespace PicoIndexBridgeGui;

internal static class Program
{
    [STAThread]
    private static int Main(string[] args)
    {
        Forms.Application.SetHighDpiMode(Forms.HighDpiMode.PerMonitorV2);
        if (args.FirstOrDefault() == "--self-test")
        {
            _ = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
            return SelfTest.Run(args.ElementAtOrDefault(1));
        }

        using var identity = WindowsIdentity.GetCurrent();
        var name = @"Local\PicoIndexBridge.Gui." + identity.User?.Value;
        using var activate = new EventWaitHandle(false, EventResetMode.AutoReset, name + ".Show");
        using var instance = new Mutex(true, name, out bool first);
        if (!first)
        {
            activate.Set();
            return 0;
        }

        try
        {
            var app = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
            bool show = args.Contains("--show");
            app.DispatcherUnhandledException += (_, e) =>
                TrayLog.Write($"WPF unhandled: {e.Exception.GetType().Name}: {e.Exception.Message}");
            TrayLog.Write($"starting show_requested={show}");
            using var gui = new TrayHost(app);
            var wait = ThreadPool.RegisterWaitForSingleObject(activate, (_, _) =>
                app.Dispatcher.InvokeAsync(gui.ShowPanel), null, Timeout.Infinite, false);
            try
            {
                gui.Start(show);
                return app.Run();
            }
            finally { wait.Unregister(null); }
        }
        finally { instance.ReleaseMutex(); }
    }
}

internal sealed class TrayHost : IDisposable
{
    public const int VisiblePollMs = 500;
    public const int HiddenPollMs = 2000;

    private readonly Application app;
    private readonly MainWindow window;
    private readonly DaemonFiles daemon = new(AppContext.BaseDirectory);
    private DaemonApi api;
    private SettingsWindow? settingsWindow;
    private readonly CancellationTokenSource lifetime = new();
    private readonly DispatcherTimer poll;
    private readonly TrayIcon tray;
    private readonly record struct SnapshotTarget(int? Pid, string? InstanceId);
    private sealed record VerifiedSnapshotBinding(int Pid, string? InstanceId, string? ConfigPath, bool ModernConfigVerified);

    private static SnapshotTarget TargetOf(BridgeStatus? s) =>
        new(s?.Pid, string.IsNullOrWhiteSpace(s?.InstanceId) ? null : s.InstanceId.Trim());

    private bool HasVerifiedOwnedSnapshot(BridgeStatus? s, VerifiedSnapshotBinding? b) =>
        s is not null && b is not null && TargetOf(s) == new SnapshotTarget(b.Pid, b.InstanceId);

    private BridgeStatus? snapshot;
    private VerifiedSnapshotBinding? verifiedSnapshotBinding;
    private int? loggedDaemonPid;
    private bool loggedPanelData;
    private bool running, refreshing, busy, exiting;
    private (string Action, Func<Task<string>> Run)? deferredAction;
    private bool autoStart = true;
    private long launchingSince;

    public TrayHost(Application app)
    {
        this.app = app;
        api = new(DaemonApi.ReadPort(daemon.Config));
        window = new MainWindow();
        app.MainWindow = window;
        window.StartRequested += () => _ = DoAsync(L10n.T("启动守护进程", "Starting daemon"), StartManuallyAsync);
        window.OpenConfigRequested += OpenSettings;
        window.ExportDiagnosticsRequested += ExportDiagnostics;
        window.OpenUpdateRequested += OpenReleaseUrl;
        window.CommandRequested += (cmd, pid, inst) => RunBle(cmd, new SnapshotTarget(pid, inst));
        poll = new DispatcherTimer(DispatcherPriority.Background, app.Dispatcher)
        {
            Interval = TimeSpan.FromMilliseconds(HiddenPollMs)
        };
        poll.Tick += (_, _) => _ = RefreshAsync();

        tray = new TrayIcon(TogglePanel, window.Hide, MenuItems);
        window.IsVisibleChanged += (_, _) =>
        {
            poll.Interval = TimeSpan.FromMilliseconds(window.IsVisible ? VisiblePollMs : HiddenPollMs);
            if (window.IsVisible)
            {
                Publish();
                if (poll.IsEnabled) _ = RefreshAsync();
            }
        };
        window.StateChanged += (_, _) =>
        {
            if (window.WindowState == WindowState.Minimized) window.Hide();
        };
        Publish();
    }

    public void Start(bool show)
    {
        // Register explicitly on the STA instead of depending on WPF Startup/idle.
        tray.Start();
        app.Dispatcher.InvokeAsync(() =>
        {
            if (show) ShowPanel();
            poll.Start();
            _ = RefreshAsync();
            _ = RunStartupUpdateCheckAsync();
        });
    }

    public void ShowPanel()
    {
        if (!exiting)
        {
            window.ShowPanel();
            Publish();
        }
    }

    private void TogglePanel()
    {
        if (window.IsVisible && window.WindowState != WindowState.Minimized) window.Hide();
        else ShowPanel();
    }

    private TrayMenuItem[] MenuItems()
    {
        var menuSnapshot = snapshot;
        var menuBinding = verifiedSnapshotBinding;
        var menuTarget = TargetOf(menuSnapshot);
        bool online = menuSnapshot is not null && !busy;
        bool ownedOnline = online && HasVerifiedOwnedSnapshot(menuSnapshot, menuBinding);
        bool hasManagedStations = menuSnapshot?.Stations.Any(s => s.Managed == true) == true;
        bool canStop = online && menuSnapshot?.Pid is not null;
        string? exePath = StartupRegistration.CurrentExePath();
        bool startWithWindows = StartupRegistration.IsEnabled(exePath);
        return
        [
            new(window.IsVisible ? L10n.T("隐藏状态面板", "Hide Status Panel") : L10n.T("打开状态面板", "Open Status Panel"), TogglePanel),
            new("", null),
            new(L10n.T("唤醒基站", "Wake Base Stations"), () => RunBle(DaemonCommand.Wake, menuTarget), ownedOnline && hasManagedStations),
            new(L10n.T("休眠基站", "Sleep Base Stations"), () => RunBle(DaemonCommand.Sleep, menuTarget), ownedOnline && hasManagedStations),
            new(L10n.T("重启守护进程", "Restart Daemon"),
                () => _ = DoAsync(L10n.T("重启守护进程", "Restarting daemon"), () => RestartAsync(menuTarget)), canStop && daemon.IsInstalled),
            new("", null),
            new(L10n.T("随 Windows 启动", "Start with Windows"), () => ToggleAutoStart(exePath, !startWithWindows),
                exePath is not null, startWithWindows),
            new(L10n.T("设置…", "Settings…"), OpenSettings, !busy),
            new(L10n.T("导出诊断包…", "Export Diagnostics…"), ExportDiagnostics, !busy),
            new(L10n.T("检查更新", "Check for Updates"), () => _ = CheckUpdatesAsync(manual: true), !busy),
            new(L10n.T("打开应用目录", "Open App Folder"), OpenAppFolder),
            new("", null),
            new(L10n.T("仅退出托盘界面", "Exit Tray Only"), Exit),
            new(L10n.T("退出并停止守护进程", "Exit & Stop Daemon"), () =>
                _ = DoAsync(L10n.T("停止守护进程", "Stopping daemon"), () => StopAndExitAsync(menuTarget)), canStop)
        ];
    }

    private void ToggleAutoStart(string? exePath, bool enable)
    {
        if (string.IsNullOrWhiteSpace(exePath)) return;
        try
        {
            StartupRegistration.SetEnabled(exePath, enable);
            Feedback(enable
                ? L10n.T("已开启随 Windows 自动启动。", "Start with Windows enabled.")
                : L10n.T("已关闭随 Windows 自动启动。", "Start with Windows disabled."), true);
        }
        catch (Exception e) when (e is UnauthorizedAccessException or IOException or InvalidOperationException or System.Security.SecurityException)
        {
            Feedback(L10n.T($"设置开机自启失败：{e.Message}", $"Failed to update startup setting: {e.Message}"), true);
        }
    }

    private void OpenSettings()
    {
        if (exiting) return;
        if (busy)
        {
            Feedback(L10n.T("当前有操作正在进行，请稍候完成后再打开设置。", "Another operation is in progress; please wait before opening Settings."), false);
            return;
        }
        if (settingsWindow is { IsLoaded: true })
        {
            if (settingsWindow.WindowState == WindowState.Minimized) settingsWindow.WindowState = WindowState.Normal;
            settingsWindow.Activate();
            return;
        }
        bool canRestart = snapshot?.Pid is not null && daemon.IsInstalled;
        Func<CancellationToken, Task<BleScanResult>>? scanCallback = canRestart
            ? async ct =>
            {
                var (st, peerPid) = await api.GetStatusWithPeerAsync(ct);
                if (st?.Pid is null)
                    return new(false, [], L10n.T("守护进程未运行，请先启动守护进程后再扫描蓝牙基站。",
                                                 "Daemon is not running; start the daemon before scanning for base stations."));
                if (st.NoBleOverride)
                    return new(false, [], L10n.T("守护进程以 --no-ble 启动，蓝牙功能已禁用。",
                                                 "Daemon was started with --no-ble; Bluetooth scanning is disabled."));
                if (string.IsNullOrWhiteSpace(st.InstanceId))
                    return new(false, [], L10n.T("当前运行的守护进程版本较旧，不支持蓝牙扫描，请重启守护进程后重试。",
                                                 "The running daemon is an older version that does not support BLE scan; please restart it and try again."));
                if (!VerifyModernDaemonOwnership(st.Pid, st.InstanceId, peerPid, out string reject))
                    return new(false, [], reject);
                return await api.ScanBaseStationsAsync(ct, st.InstanceId, peerPid);
            }
            : null;
        var dlg = new SettingsWindow(daemon.Config, daemon.Directory, StartupRegistration.CurrentExePath(), canRestart, snapshot, scanCallback);
        if (window.IsVisible) dlg.Owner = window;
        else dlg.WindowStartupLocation = WindowStartupLocation.CenterScreen;
        settingsWindow = dlg;
        try
        {
            bool? ok = dlg.ShowDialog();
            if ((ok != true || !dlg.Saved) && !dlg.ConfigChanged) return;
            if (!dlg.ConfigChanged)
            {
                Feedback(L10n.T("启动项设置已更新。", "Startup setting updated."), false);
                return;
            }
            if (canRestart)
            {
                int nextPort = dlg.NewStatusPort;
                bool requiresRestart = dlg.RequiresRestart;
                string? savedSha = dlg.SavedConfigSha256;
                string actionLabel = requiresRestart
                    ? L10n.T("保存并重启守护进程", "Applying settings & restarting daemon")
                    : L10n.T("热应用设置", "Applying settings live");
                QueueOrRunAsync(actionLabel, async () =>
                {
                    var (preStatus, prePeerPid) = await api.GetStatusWithPeerAsync(lifetime.Token);
                    if (preStatus?.Pid is null)
                        return L10n.T("设置已保存，但未能验证本地端口上的 PicoIndexBridge 守护进程，未发送热重载请求。",
                                      "Settings saved, but no verified PicoIndexBridge daemon responded on the status port; reload was not sent.");
                    int prePid = preStatus.Pid.Value;
                    string expectedConfigPath = Path.GetFullPath(daemon.Config);
                    string? observedInstanceId = !string.IsNullOrWhiteSpace(preStatus.InstanceId) ? preStatus.InstanceId : null;
                    if (observedInstanceId is not null)
                    {
                        if (!VerifyModernDaemonOwnership(prePid, observedInstanceId, prePeerPid, out string preReject))
                            return L10n.T($"设置已保存，但{preReject}", $"Settings saved, but {preReject}");
                        if (!DaemonFiles.AreSameFile(preStatus.ConfigPath, expectedConfigPath, requireIdentity: true))
                            return L10n.T("设置已保存，但运行中的守护进程加载了其他路径的配置文件，已取消热重载与重启。",
                                          "Settings saved, but the running daemon uses a different config file; neither reloaded nor stopped.");
                    }
                    else
                    {
                        if (!prePeerPid.HasValue || prePeerPid.Value != prePid)
                            return L10n.T("设置已保存，但无法核验本地端口的响应进程，未发送热重载请求。",
                                          "Settings saved, but the responding process on the status port could not be verified; reload was not sent.");
                        using var legacyProc = DaemonFiles.Open(prePeerPid.Value);
                        if (legacyProc is null)
                            return L10n.T("设置已保存，但响应端口的进程不是 pib_daemon，未发送热重载请求。",
                                          "Settings saved, but the process owning the status port is not pib_daemon; reload was not sent.");
                        var legacyExe = DaemonFiles.TryGetProcessPath(legacyProc);
                        if (legacyExe is null || !DaemonFiles.AreSameFile(legacyExe, daemon.Exe, requireIdentity: true))
                            return L10n.T(
                                legacyExe is not null
                                    ? $"设置已保存，但当前端口由其他目录的守护进程占用（{legacyExe}），未发送热重载请求。"
                                    : "设置已保存，但无法核验守护进程可执行文件路径，未发送热重载请求。",
                                legacyExe is not null
                                    ? $"Settings saved, but another installation's daemon owns this port ({legacyExe}); reload was not sent."
                                    : "Settings saved, but daemon executable path could not be verified; reload was not sent.");
                    }
                    // Bind reload to the verified OS socket peer PID, instance, intended config path, AND exact SHA-256
                    // (omit local config path header when probing a legacy daemon without instance_id; ConnectCallback
                    // verifies expectedPeerPid BEFORE transmitting any HTTP bytes or headers).
                    var reloaded = await api.ReloadAsync(savedSha, lifetime.Token,
                        observedInstanceId is not null ? expectedConfigPath : null, observedInstanceId,
                        expectedPeerPid: prePid);
                    if (reloaded.ConfigMismatch)
                        return L10n.T("设置已保存，但运行中的守护进程加载了其他路径的配置文件，已取消热重载与重启。",
                                      "Settings saved, but the running daemon uses a different config file; neither reloaded nor stopped.");
                    if (reloaded.Indeterminate)
                        return L10n.T("热重载等待超时但守护进程可能已开始应用，请查看日志或状态确认。",
                                      "Reload timed out after being accepted by the daemon; check status/logs to confirm.");
                    if (observedInstanceId is not null && !reloaded.LegacyUnsupported)
                    {
                        if (reloaded.Pid != prePid ||
                            reloaded.PeerPid != prePid ||
                            !string.Equals(reloaded.InstanceId, observedInstanceId, StringComparison.Ordinal) ||
                            !DaemonFiles.AreSameFile(reloaded.ConfigPath, expectedConfigPath, requireIdentity: true))
                        {
                            return L10n.T("设置已保存，但守护进程实例或配置绑定在热重载期间发生变化，已取消操作。",
                                          "Settings saved, but daemon identity or config binding changed during reload; action cancelled.");
                        }
                    }
                    if (reloaded.Ok)
                        return L10n.T("设置已热生效，无需重启守护进程。", "Settings applied live (no daemon restart needed).");
                    int targetPid;
                    string? targetInstanceId = null;
                    bool preserveNoBle = false;
                    string? explicitConfigPath = null;
                    if (reloaded.LegacyUnsupported)
                    {
                        if (!ConfirmLegacyDaemonRestart(prePid, prePeerPid, out preserveNoBle, out string declineMessage))
                            return declineMessage;
                        targetPid = prePid;
                    }
                    else
                    {
                        if (!VerifyModernDaemonOwnership(reloaded.Pid, reloaded.InstanceId, reloaded.PeerPid, out string rejectMessage))
                            return L10n.T($"设置已保存，但{rejectMessage}", $"Settings saved, but {rejectMessage}");
                        if (!DaemonFiles.AreSameFile(reloaded.ConfigPath, expectedConfigPath, requireIdentity: true))
                        {
                            return L10n.T("设置已保存，但守护进程未确认绑定到当前目录的配置文件，已取消自动重启。",
                                          "Settings saved, but daemon config path binding could not be verified; automatic restart cancelled.");
                        }
                        targetPid = reloaded.Pid!.Value;
                        targetInstanceId = reloaded.InstanceId;
                        preserveNoBle = reloaded.NoBleOverride;
                        if (reloaded.ConfigExplicit == true) explicitConfigPath = reloaded.ConfigPath;
                    }
                    return await RestartWithVerifiedConfigAsync(
                        targetPid, targetInstanceId, preserveNoBle, explicitConfigPath,
                        configPathToLock: explicitConfigPath ?? daemon.Config,
                        expectedSha256: savedSha,
                        successMessage: L10n.T("设置已保存，守护进程已重启生效。", "Settings saved and daemon restarted."));
                });
            }
            else
            {
                RebindApiIfNeeded(dlg.NewStatusPort);
                Feedback(L10n.T("设置已保存。", "Settings saved."), false);
            }
        }
        finally
        {
            if (ReferenceEquals(settingsWindow, dlg)) settingsWindow = null;
        }
    }

    private void RebindApiIfNeeded(int nextPort)
    {
        if (nextPort is >= 1 and <= 65535 && nextPort != api.Port)
        {
            var oldApi = api;
            api = new(nextPort);
            oldApi.Dispose();
        }
    }

    private bool VerifyModernDaemonOwnership(int? pid, string? instanceId, int? socketPeerPid, out string message)
    {
        if (!pid.HasValue || string.IsNullOrWhiteSpace(instanceId))
        {
            message = L10n.T("未获取到完整的守护进程实例身份信息，已取消操作。",
                             "Daemon did not provide verified instance identity; action cancelled.");
            return false;
        }
        if (!socketPeerPid.HasValue || socketPeerPid.Value != pid.Value)
        {
            message = L10n.T("无法核验响应端口的实际进程归属，已取消操作。",
                             "Unable to verify that this daemon process owns the HTTP connection; action cancelled.");
            return false;
        }
        using var proc = DaemonFiles.Open(socketPeerPid.Value);
        if (proc is null)
        {
            message = L10n.T("无法打开目标守护进程 PID，未停止任何进程。",
                             "Daemon PID could not be verified; left running.");
            return false;
        }
        var actualExe = DaemonFiles.TryGetProcessPath(proc);
        if (actualExe is null || !DaemonFiles.AreSameFile(actualExe, daemon.Exe, requireIdentity: true))
        {
            message = L10n.T(
                actualExe is not null
                    ? $"当前端口由其他目录的守护进程占用（{actualExe}），未停止该进程。"
                    : "无法核验守护进程可执行文件路径，未停止该进程。",
                actualExe is not null
                    ? $"Another installation's daemon owns this port ({actualExe}); left running."
                    : "Daemon executable path could not be verified; left running.");
            return false;
        }
        message = "";
        return true;
    }

    private VerifiedSnapshotBinding? BuildVerifiedBinding(BridgeStatus? st, int? peerPid)
    {
        if (st?.Pid is not int pid || !peerPid.HasValue || peerPid.Value != pid) return null;
        using var proc = DaemonFiles.Open(peerPid.Value);
        if (proc is null) return null;
        var actualExe = DaemonFiles.TryGetProcessPath(proc);
        if (actualExe is null || !DaemonFiles.AreSameFile(actualExe, daemon.Exe, requireIdentity: true))
            return null;
        if (!string.IsNullOrWhiteSpace(st.InstanceId))
        {
            string? safeCfg = DaemonFiles.IsSafeLocalPath(st.ConfigPath) ? st.ConfigPath!.Trim() : null;
            return new(pid, st.InstanceId.Trim(), safeCfg, ModernConfigVerified: true);
        }
        return new(pid, InstanceId: null, ConfigPath: null, ModernConfigVerified: false);
    }

    private bool ConfirmLegacyDaemonRestart(int? pid, int? socketPeerPid, out bool preserveNoBle, out string message)
    {
        preserveNoBle = false;
        if (!pid.HasValue || !socketPeerPid.HasValue || socketPeerPid.Value != pid.Value)
        {
            message = L10n.T("设置已保存，但无法核验旧版守护进程对端口的实际归属，未停止任何进程。",
                             "Settings saved, but the legacy daemon's ownership of the HTTP connection could not be verified; left running.");
            return false;
        }
        using var proc = DaemonFiles.Open(socketPeerPid.Value);
        if (proc is null)
        {
            message = L10n.T("设置已保存，但无法确认旧版守护进程 PID，未停止任何进程。",
                             "Settings saved, but the legacy daemon PID could not be verified; left running.");
            return false;
        }
        var actualExe = DaemonFiles.TryGetProcessPath(proc);
        if (actualExe is null || !DaemonFiles.AreSameFile(actualExe, daemon.Exe, requireIdentity: true))
        {
            message = L10n.T(
                actualExe is not null
                    ? $"设置已保存，但当前端口由其他目录的守护进程占用（{actualExe}），未停止该进程。"
                    : "设置已保存，但无法核验旧版守护进程可执行文件路径，未停止该进程。",
                actualExe is not null
                    ? $"Settings saved, but another installation's daemon owns this port ({actualExe}); left running."
                    : "Settings saved, but legacy daemon executable path could not be verified; left running.");
            return false;
        }
        var prompt = L10n.T(
            $"检测到运行中的守护进程为旧版（PID {proc.Id}），无法自动核验其配置文件路径及启动参数（如是否带 --no-ble）。\n\n" +
            "• 是(Yes)：停止旧进程并按新配置常规重启\n" +
            "• 否(No)：停止旧进程并附加 --no-ble 重启（保持禁用自动 BLE）\n" +
            "• 取消(Cancel)：保留旧进程继续运行",
            $"The running daemon (PID {proc.Id}) is a legacy build whose config binding and launch flags (such as --no-ble) cannot be verified automatically.\n\n" +
            "• Yes: stop and restart normally with this folder's updated config\n" +
            "• No: stop and restart with --no-ble (keep automatic BLE disabled)\n" +
            "• Cancel: leave the legacy daemon running");
        var owner = window.IsVisible ? window : null;
        var choice = owner is not null
            ? MessageBox.Show(owner, prompt, "PicoIndexBridge", MessageBoxButton.YesNoCancel, MessageBoxImage.Question, MessageBoxResult.Cancel)
            : MessageBox.Show(prompt, "PicoIndexBridge", MessageBoxButton.YesNoCancel, MessageBoxImage.Question, MessageBoxResult.Cancel);
        if (choice == MessageBoxResult.Cancel)
        {
            message = L10n.T("设置已保存；已按你的选择保留旧版守护进程继续运行。",
                             "Settings saved; legacy daemon left running per your choice.");
            return false;
        }
        preserveNoBle = choice == MessageBoxResult.No;
        message = "";
        return true;
    }

    private void QueueOrRunAsync(string action, Func<Task<string>> run)
    {
        if (exiting) return;
        if (busy)
        {
            deferredAction = (action, run);
            Feedback(L10n.T($"设置已保存，将在当前操作完成后自动执行：{action}…",
                            $"Settings saved; queued {action} after the current operation completes…"), false);
            return;
        }
        _ = DoAsync(action, run);
    }

    private void ExportDiagnostics()
    {
        if (exiting || busy) return;
        var desktop = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
        var dlg = new SaveFileDialog
        {
            Title = L10n.T("导出脱敏诊断包", "Export Sanitized Diagnostics Bundle"),
            Filter = L10n.T("ZIP 压缩包 (*.zip)|*.zip", "ZIP Archive (*.zip)|*.zip"),
            DefaultExt = ".zip",
            InitialDirectory = Directory.Exists(desktop) ? desktop : daemon.Directory,
            FileName = $"PicoIndexBridge-diagnostics-{DateTime.Now:yyyyMMdd-HHmmss}.zip"
        };
        if (dlg.ShowDialog(window.IsVisible ? window : null) != true || string.IsNullOrWhiteSpace(dlg.FileName))
            return;
        string targetPath = dlg.FileName;
        var currentSnapshot = snapshot;
        var currentBinding = verifiedSnapshotBinding;
        _ = DoAsync(L10n.T("导出脱敏诊断包", "Exporting diagnostics bundle"), async () =>
        {
            var (rawStatus, livePeerPid) = await api.GetRawStatusWithPeerAsync(lifetime.Token);
            BridgeStatus? liveStatus = null;
            if (!string.IsNullOrWhiteSpace(rawStatus))
            {
                try
                {
                    using var doc = JsonDocument.Parse(rawStatus);
                    if (BridgeStatus.LooksLikePibStatus(doc.RootElement))
                        liveStatus = BridgeStatus.Parse(doc.RootElement);
                }
                catch (Exception e) when (e is JsonException or InvalidOperationException) { }
            }
            // Bind live status to the OS-reported owner of the loopback TCP connection BEFORE opening
            // any reported config_path; for cached snapshots, rely ONLY on the binding verified at capture time.
            string? configToExport = daemon.Config;
            bool configBindingVerified = false;
            string? configOmissionReason = null;
            if (!string.IsNullOrWhiteSpace(rawStatus))
            {
                if (liveStatus is not null &&
                    !string.IsNullOrWhiteSpace(liveStatus.InstanceId) &&
                    VerifyModernDaemonOwnership(liveStatus.Pid, liveStatus.InstanceId, livePeerPid, out _))
                {
                    if (!string.IsNullOrWhiteSpace(liveStatus.ConfigPath))
                    {
                        configToExport = liveStatus.ConfigPath;
                        configBindingVerified = true;
                    }
                    else
                    {
                        configToExport = "";
                        configOmissionReason = "running daemon has no active config file on disk";
                    }
                }
                else
                {
                    configToExport = "";
                    configOmissionReason = "running daemon ownership or config binding could not be verified";
                }
            }
            else if (currentSnapshot is not null)
            {
                if (currentBinding is { ModernConfigVerified: true } &&
                    currentSnapshot.Pid == currentBinding.Pid &&
                    string.Equals(currentSnapshot.InstanceId?.Trim(), currentBinding.InstanceId, StringComparison.Ordinal))
                {
                    if (!string.IsNullOrWhiteSpace(currentBinding.ConfigPath))
                    {
                        configToExport = currentBinding.ConfigPath;
                        configBindingVerified = true;
                    }
                    else
                    {
                        configToExport = "";
                        configOmissionReason = "daemon snapshot config path is not a verified local path";
                    }
                }
                else
                {
                    configToExport = "";
                    configOmissionReason = "running daemon ownership or config binding could not be verified";
                }
            }
            var input = new DiagnosticsInput
            {
                AppDirectory = daemon.Directory,
                ConfigPath = configToExport ?? "",
                ConfigBindingVerified = configBindingVerified,
                ConfigOmissionReason = configOmissionReason,
                GuiLogPath = Path.Combine(TrayLog.LogDirectory, "pib_gui.log"),
                RawStatusJson = rawStatus,
                Snapshot = currentSnapshot
            };
            await Task.Run(() => DiagnosticsExporter.ExportZip(targetPath, input), lifetime.Token);
            return L10n.T($"已导出脱敏诊断包：{Path.GetFileName(targetPath)}",
                          $"Exported sanitized diagnostics bundle: {Path.GetFileName(targetPath)}");
        });
    }

    private async Task RunStartupUpdateCheckAsync()
    {
        try
        {
            await Task.Delay(TimeSpan.FromSeconds(5), lifetime.Token);
            if (!exiting) await CheckUpdatesAsync(manual: false);
        }
        catch (OperationCanceledException) { }
    }

    private async Task CheckUpdatesAsync(bool manual)
    {
        if (exiting) return;
        if (manual) Feedback(L10n.T("正在检查更新…", "Checking for updates…"), false);
        try
        {
            var res = await UpdateChecker.CheckLatestAsync(lifetime.Token);
            if (exiting) return;
            if (res.Status == UpdateStatus.UpdateAvailable && res.TagName is not null && res.ReleaseUrl is not null)
            {
                TrayLog.Write($"update available current={UpdateChecker.FormatVersion(res.Current)} latest={res.TagName}");
                window.ShowUpdateBanner(res.TagName, res.ReleaseUrl);
                if (manual)
                    Feedback(L10n.T($"发现新版本 {res.TagName}，可在面板上方点击「前往下载」。",
                                    $"Update {res.TagName} is available. Click Download in the status panel."), true);
            }
            else if (res.Status == UpdateStatus.UpToDate)
            {
                if (manual)
                    Feedback(L10n.T($"当前已是最新版本 v{UpdateChecker.FormatVersion(res.Current)}。",
                                    $"You are on the latest version (v{UpdateChecker.FormatVersion(res.Current)})."), true);
            }
            else if (manual)
            {
                Feedback(L10n.T($"检查更新失败：{res.Error}", $"Update check failed: {res.Error}"), true);
            }
        }
        catch (OperationCanceledException) { }
    }

    private void OpenReleaseUrl(string url)
    {
        if (!url.StartsWith(UpdateChecker.AllowedReleaseUrlPrefix, StringComparison.OrdinalIgnoreCase)) return;
        try { DaemonFiles.OpenInShell(url); }
        catch (Exception e) when (e is Win32Exception or IOException or InvalidOperationException)
        {
            Feedback(L10n.T($"无法打开下载页面：{e.Message}", $"Failed to open release page: {e.Message}"), true);
        }
    }

    private void OpenAppFolder()
    {
        try
        {
            DaemonFiles.OpenInShell(daemon.Directory);
        }
        catch (Exception e) when (e is Win32Exception or IOException or InvalidOperationException)
        {
            Feedback(L10n.T($"打开目录失败：{e.Message}", $"Failed to open folder: {e.Message}"), true);
        }
    }

    private async Task RefreshAsync()
    {
        if (refreshing || exiting) return;
        refreshing = true;
        try
        {
            var (value, peerPid) = await api.GetStatusWithPeerAsync(lifetime.Token);
            if (exiting) return;
            snapshot = value;
            verifiedSnapshotBinding = BuildVerifiedBinding(value, peerPid);
            running = value is not null || DaemonFiles.IsRunning();
            if (value is not null) launchingSince = 0;
            if (autoStart)
            {
                autoStart = false;
                if (!running && daemon.IsInstalled) Launch();
            }
            Publish();
        }
        catch (OperationCanceledException) when (exiting) { }
        catch (Exception e) when (e is Win32Exception or UnauthorizedAccessException or IOException or InvalidOperationException)
        {
            Feedback(L10n.T($"无法读取或启动守护进程：{e.Message}", $"Unable to query or start daemon: {e.Message}"), false);
            Publish();
        }
        finally { refreshing = false; }
    }

    private void Publish()
    {
        bool launching = launchingSince != 0 && Environment.TickCount64 - launchingSince < 8000;
        var health = VisualStatus.From(snapshot, running, snapshot is null && (autoStart || launching));
        tray.Appearance(health.Color, health.Tooltip(snapshot));
        if (window.IsVisible || autoStart)
            window.RenderStatus(snapshot, health);
        if (snapshot?.Pid is int pid && (loggedDaemonPid != pid || window.IsVisible && !loggedPanelData))
        {
            TrayLog.Write($"status applied http=200 daemon_pid={pid} panel_visible={window.IsVisible}");
            loggedDaemonPid = pid;
            loggedPanelData = window.IsVisible;
        }
        else if (snapshot is null)
            loggedDaemonPid = null;
        bool owned = HasVerifiedOwnedSnapshot(snapshot, verifiedSnapshotBinding);
        bool hasManagedStations = snapshot?.Stations.Any(s => s.Managed == true) == true;
        window.SetControls(snapshot is not null, health.Mode == LinkMode.Offline, daemon.IsInstalled, busy, owned && hasManagedStations);
    }

    private bool ConfirmLegacyDaemonStop(int? pid, int? socketPeerPid, out string message)
    {
        if (!pid.HasValue || !socketPeerPid.HasValue || socketPeerPid.Value != pid.Value)
        {
            message = L10n.T("无法核验旧版守护进程对端口的实际归属，未停止任何进程。",
                             "The legacy daemon's ownership of the HTTP connection could not be verified; left running.");
            return false;
        }
        using var proc = DaemonFiles.Open(socketPeerPid.Value);
        if (proc is null)
        {
            message = L10n.T("无法确认旧版守护进程 PID，未停止任何进程。",
                             "The legacy daemon PID could not be verified; left running.");
            return false;
        }
        var actualExe = DaemonFiles.TryGetProcessPath(proc);
        if (actualExe is null || !DaemonFiles.AreSameFile(actualExe, daemon.Exe, requireIdentity: true))
        {
            message = L10n.T(
                actualExe is not null
                    ? $"当前端口由其他目录的守护进程占用（{actualExe}），未停止该进程。"
                    : "无法核验旧版守护进程可执行文件路径，未停止该进程。",
                actualExe is not null
                    ? $"Another installation's daemon owns this port ({actualExe}); left running."
                    : "Legacy daemon executable path could not be verified; left running.");
            return false;
        }
        var prompt = L10n.T(
            $"检测到运行中的守护进程为旧版（PID {proc.Id}），无法自动核验其安装目录与配置绑定。\n\n是否仍要停止该守护进程并退出托盘？",
            $"The running daemon (PID {proc.Id}) is a legacy build whose installation and config binding cannot be verified automatically.\n\nStop it and exit the tray anyway?");
        var choice = MessageBox.Show(prompt, "PicoIndexBridge", MessageBoxButton.YesNo, MessageBoxImage.Warning, MessageBoxResult.No);
        if (choice != MessageBoxResult.Yes)
        {
            message = L10n.T("已取消停止旧版守护进程。", "Legacy daemon stop cancelled.");
            return false;
        }
        message = "";
        return true;
    }

    private void Launch(bool noBle = false, string? explicitConfigPath = null)
    {
        daemon.Start(noBle, explicitConfigPath);
        running = true;
        launchingSince = Environment.TickCount64;
    }

    private async Task<string> StartManuallyAsync()
    {
        if (DaemonFiles.IsRunning() || await api.GetStatusAsync(lifetime.Token) is not null || DaemonFiles.IsRunning())
            return L10n.T("守护进程已经运行，正在等待状态接口。", "Daemon is already running; waiting for status API.");
        Launch();
        return L10n.T("守护进程已启动，正在等待状态接口。", "Daemon started; waiting for status API.");
    }

    private void RunBle(DaemonCommand command, SnapshotTarget? expectedTarget = null)
    {
        string action = command == DaemonCommand.Wake
            ? L10n.T("唤醒基站", "Wake base stations")
            : L10n.T("休眠基站", "Sleep base stations");
        var currentBinding = verifiedSnapshotBinding;
        var currentTarget = TargetOf(snapshot);
        if (!HasVerifiedOwnedSnapshot(snapshot, currentBinding) ||
            (expectedTarget is { } captured && captured != currentTarget))
        {
            Feedback(L10n.T("守护进程归属未核验或实例已变化，已取消操作，请重试。",
                            "Daemon ownership could not be verified or instance changed; action cancelled."), false);
            return;
        }
        bool steamvrActive = snapshot!.SteamVr == true;
        int targetPid = currentBinding!.Pid;
        string? displayedInstanceId = currentBinding.InstanceId;
        _ = DoAsync(action, async () =>
        {
            if (!HasVerifiedOwnedSnapshot(snapshot, verifiedSnapshotBinding) || TargetOf(snapshot) != currentTarget)
                return L10n.T("守护进程归属未核验或实例已变化，已取消操作，请重试。",
                              "Daemon ownership could not be verified or instance changed; action cancelled.");
            await api.PostAsync(command, lifetime.Token, displayedInstanceId, expectedPeerPid: targetPid);
            if (command == DaemonCommand.Sleep)
            {
                return steamvrActive
                    ? L10n.T("休眠基站请求已受理（SteamVR 运行期间仅休眠基站，退出 SteamVR 后可再次点击关闭设备）。",
                             "Base-station sleep requested (SteamVR owns USB dongles, so devices stay on until SteamVR exits).")
                    : L10n.T("休眠基站请求已受理，正在休眠基站并关闭运行中的基站设备。",
                             "Sleep request accepted; sleeping base stations and powering off active Lighthouse devices.");
            }
            return L10n.T($"{action}请求已受理，请查看基站状态。", $"{action} request accepted.");
        });
    }

    private async Task StopDaemonAsync(int? expectedPid = null, string? expectedInstanceId = null)
    {
        int? pidToWait = expectedPid;
        string? effectiveInstanceId = expectedInstanceId;
        if (string.IsNullOrWhiteSpace(effectiveInstanceId))
        {
            var (current, peerPid) = await api.GetStatusWithPeerAsync(lifetime.Token);
            if (expectedPid.HasValue && (current?.Pid != expectedPid || peerPid != expectedPid))
                throw new InvalidOperationException(L10n.T("守护进程实例已变化，已取消停止请求。", "Daemon instance changed before shutdown; stop cancelled."));
            pidToWait = peerPid ?? current?.Pid;
            if (!string.IsNullOrWhiteSpace(current?.InstanceId))
                effectiveInstanceId = current.InstanceId;
        }
        using var process = DaemonFiles.Open(pidToWait) ??
            throw new InvalidOperationException(L10n.T("无法确认守护进程 PID，未发送停止请求。", "Unable to confirm daemon PID; shutdown skipped."));
        // Retain a handle to the original process before asking it to exit, and enforce its exact
        // OS socket peer PID inside ConnectCallback before transmitting POST /api/shutdown.
        _ = process.SafeHandle;
        await api.PostAsync(DaemonCommand.Shutdown, lifetime.Token, effectiveInstanceId, expectedPeerPid: process.Id);
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(lifetime.Token);
        deadline.CancelAfter(TimeSpan.FromSeconds(12));
        await process.WaitForExitAsync(deadline.Token);
        snapshot = null;
        verifiedSnapshotBinding = null;
        running = false;
        launchingSince = 0;
    }

    private async Task<string> StopAndExitAsync(SnapshotTarget? expectedTarget = null)
    {
        var (current, peerPid) = await api.GetStatusWithPeerAsync(lifetime.Token);
        if (current?.Pid is null)
            throw new InvalidOperationException(L10n.T("无法确认守护进程 PID，未发送停止请求。", "Unable to confirm daemon PID; shutdown skipped."));
        if (expectedTarget is { } captured && captured != TargetOf(current))
            return L10n.T("守护进程实例已变化，已取消停止操作，请重试。",
                          "Daemon instance changed while menu was open; stop cancelled.");
        int targetPid = current.Pid.Value;
        string? targetInstanceId = null;
        if (!string.IsNullOrWhiteSpace(current.InstanceId))
        {
            if (!VerifyModernDaemonOwnership(current.Pid, current.InstanceId, peerPid, out string rejectMessage))
                return rejectMessage;
            targetInstanceId = current.InstanceId;
        }
        else
        {
            if (!ConfirmLegacyDaemonStop(current.Pid, peerPid, out string declineMessage))
                return declineMessage;
        }
        await StopDaemonAsync(targetPid, targetInstanceId);
        Exit();
        return "";
    }

    private async Task<string> RestartAsync(SnapshotTarget? expectedTarget = null)
    {
        if (!daemon.IsInstalled)
            throw new FileNotFoundException(L10n.T("同目录未找到 pib_daemon.exe，未停止现有守护进程。", "pib_daemon.exe not found; existing daemon left running."));
        var (current, peerPid) = await api.GetStatusWithPeerAsync(lifetime.Token);
        if (current?.Pid is null)
            throw new InvalidOperationException(L10n.T("无法确认守护进程 PID，未发送重启请求。", "Unable to confirm daemon PID; restart skipped."));
        if (expectedTarget is { } captured && captured != TargetOf(current))
            return L10n.T("守护进程实例已变化，已取消重启操作，请重试。",
                          "Daemon instance changed while menu was open; restart cancelled.");
        int targetPid = current.Pid.Value;
        string? targetInstanceId = null;
        bool preserveNoBle = false;
        string? explicitConfigPath = null;
        string preflightConfigPath = daemon.Config;
        bool verifySameAsDefault = false;
        if (!string.IsNullOrWhiteSpace(current.InstanceId))
        {
            if (!VerifyModernDaemonOwnership(current.Pid, current.InstanceId, peerPid, out string rejectMessage))
                return rejectMessage;
            if (!current.ConfigExplicit.HasValue || string.IsNullOrWhiteSpace(current.ConfigPath))
                return L10n.T("守护进程未报告配置文件绑定信息，已取消自动重启以免切换配置。",
                              "Daemon did not report its config binding; automatic restart cancelled to avoid switching configs.");
            if (current.ConfigExplicit.Value)
            {
                explicitConfigPath = current.ConfigPath;
                preflightConfigPath = current.ConfigPath;
            }
            else
            {
                preflightConfigPath = current.ConfigPath;
                verifySameAsDefault = true;
            }
            targetInstanceId = current.InstanceId;
            preserveNoBle = current.NoBleOverride;
        }
        else
        {
            if (!ConfirmLegacyDaemonRestart(current.Pid, peerPid, out preserveNoBle, out string declineMessage))
                return declineMessage;
        }
        return await RestartWithVerifiedConfigAsync(
            targetPid, targetInstanceId, preserveNoBle, explicitConfigPath,
            configPathToLock: preflightConfigPath,
            expectedSha256: null,
            successMessage: L10n.T("守护进程已重新启动。", "Daemon restarted."),
            verifySameAsDefaultConfig: verifySameAsDefault);
    }

    // Unified restart path for both Settings-triggered and manual restarts:
    // 1. Opens, verifies identity (for implicit default configs), and reads config bytes under a
    //    FileShare.Read lock OFF the WPF dispatcher so unavailable network shares never freeze the UI.
    // 2. Asynchronously preflights those EXACT bytes via --validate-config --status-only --config-from-stdin.
    // 3. Checks for conflicting pib_daemon processes and tests SO_EXCLUSIVEADDRUSE bind on a changed port
    //    BEFORE stopping the running target.
    // 4. Launches the replacement returning its Process handle immediately, applies ONE unified deadline
    //    to both async stdin transfer and verified child startup confirmation, and retains configLock throughout.
    private async Task<string> RestartWithVerifiedConfigAsync(
        int targetPid,
        string? targetInstanceId,
        bool preserveNoBle,
        string? explicitConfigPath,
        string configPathToLock,
        string? expectedSha256,
        string successMessage,
        bool verifySameAsDefaultConfig = false)
    {
        FileStream? configLock = null;
        byte[] lockedBytes;
        string lockedSha;
        try
        {
            (configLock, lockedBytes, lockedSha) = await Task.Run(() =>
            {
                var fs = new FileStream(configPathToLock, FileMode.Open, FileAccess.Read, FileShare.Read);
                try
                {
                    if (verifySameAsDefaultConfig && !DaemonFiles.IsSameFileAsHandle(fs.SafeFileHandle, daemon.Config))
                    {
                        throw new InvalidOperationException(L10n.T(
                            $"守护进程使用了不同工作目录的默认配置（{configPathToLock}），已取消自动重启。",
                            $"Daemon uses a default config from a different working directory ({configPathToLock}); automatic restart cancelled."));
                    }
                    if (fs.Length > 2 * 1024 * 1024)
                        throw new IOException("Config file exceeds 2 MiB limit.");
                    using var ms = new MemoryStream();
                    fs.CopyTo(ms);
                    var bytes = ms.ToArray();
                    var sha = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(bytes)).ToLowerInvariant();
                    return (fs, bytes, sha);
                }
                catch
                {
                    fs.Dispose();
                    throw;
                }
            }, lifetime.Token);
        }
        catch (InvalidOperationException ex)
        {
            return ex.Message;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return L10n.T($"无法锁定或读取配置文件进行重启预检，已保留原守护进程继续运行：{ex.Message}",
                          $"Unable to lock or read config file for restart preflight; existing daemon left running: {ex.Message}");
        }
        using (configLock)
        {
            if (!string.IsNullOrWhiteSpace(expectedSha256) &&
                !string.Equals(lockedSha, expectedSha256.Trim(), StringComparison.OrdinalIgnoreCase))
            {
                return L10n.T("配置文件在重启前被外部修改，已取消重启以保护现有守护进程，请重新检查设置。",
                              "Config file changed on disk before restart; restart cancelled to protect the running daemon.");
            }
            var preflight = await daemon.PreflightRestartConfigAsync(lockedBytes, configPathToLock, lifetime.Token);
            if (!preflight.Ok)
                return preflight.Error;
            int nextStatusPort = preflight.StatusPort;

            // Pre-shutdown conflict checks: never stop a working daemon when another pib_daemon is running
            // or a changed target status port cannot be exclusively bound (SO_EXCLUSIVEADDRUSE).
            if (DaemonFiles.HasOtherRunningDaemon(targetPid))
            {
                return L10n.T("检测到本机已有其他 pib_daemon 进程运行，已取消重启以保留当前守护进程。",
                              "Another pib_daemon process is already running; restart cancelled to protect the active daemon.");
            }
            if (nextStatusPort != api.Port && !DaemonFiles.CanBindLoopbackPortExclusive(nextStatusPort))
            {
                return L10n.T($"目标状态端口 {nextStatusPort} 无法独占绑定（可能已被其他程序占用），已取消重启以保留当前守护进程。",
                              $"Target status port {nextStatusPort} cannot be exclusively bound (already in use or unavailable); restart cancelled to protect the active daemon.");
            }

            await StopDaemonAsync(targetPid, targetInstanceId);
            RebindApiIfNeeded(nextStatusPort);
            if (DaemonFiles.IsRunning())
                return L10n.T("检测到另一个守护进程已运行，未重复启动。", "Another daemon instance is already running.");
            if (!DaemonFiles.CanBindLoopbackPortExclusive(nextStatusPort))
                return L10n.T($"目标状态端口 {nextStatusPort} 已被其他程序占用，未启动新守护进程。",
                              $"Target status port {nextStatusPort} became unavailable after shutdown; replacement daemon not started.");

            using var childProc = daemon.StartAndTrack(preserveNoBle, explicitConfigPath, redirectStdin: true);
            int childPid = childProc.Id;
            running = true;
            launchingSince = Environment.TickCount64;

            // Apply ONE unified 4-second deadline to both async stdin transfer and verified child startup confirmation.
            using var startupCts = CancellationTokenSource.CreateLinkedTokenSource(lifetime.Token);
            startupCts.CancelAfter(TimeSpan.FromSeconds(4));
            var stdinTask = DaemonFiles.WriteStdinConfigAsync(childProc, lockedBytes, startupCts.Token);
            try
            {
                while (!startupCts.IsCancellationRequested && !exiting)
                {
                    if (childProc.HasExited)
                    {
                        running = DaemonFiles.IsRunning();
                        launchingSince = 0;
                        Publish();
                        return L10n.T($"新守护进程（PID {childPid}）启动后已退出（退出码 {childProc.ExitCode}），请检查配置与日志。",
                                      $"Replacement daemon (PID {childPid}) exited during startup (exit code {childProc.ExitCode}); check config and logs.");
                    }
                    var (started, startedPeerPid) = await api.GetStatusWithPeerAsync(startupCts.Token);
                    if (started is not null && startedPeerPid == childPid && started.Pid == childPid)
                    {
                        var verified = BuildVerifiedBinding(started, startedPeerPid);
                        if (verified is not null)
                        {
                            snapshot = started;
                            verifiedSnapshotBinding = verified;
                            running = true;
                            launchingSince = 0;
                            Publish();
                            return successMessage;
                        }
                    }
                    await Task.Delay(100, startupCts.Token);
                }
            }
            catch (OperationCanceledException) when (!lifetime.IsCancellationRequested && !exiting)
            {
                // Shared startup deadline expired during GetStatusWithPeerAsync or Task.Delay;
                // fall through to inspect childProc.HasExited and report exact replacement status.
            }
            finally
            {
                startupCts.Cancel();
                try { childProc.StandardInput.Close(); } catch { }
                try { await stdinTask; } catch { }
            }
            if (childProc.HasExited)
            {
                running = DaemonFiles.IsRunning();
                launchingSince = 0;
                Publish();
                return L10n.T($"新守护进程（PID {childPid}）启动后已退出（退出码 {childProc.ExitCode}），请检查配置与日志。",
                              $"Replacement daemon (PID {childPid}) exited during startup (exit code {childProc.ExitCode}); check config and logs.");
            }
            return L10n.T($"新守护进程（PID {childPid}）已启动，但在超时时间内尚未通过状态接口核验，请稍候查看面板。",
                          $"Replacement daemon (PID {childPid}) started, but status verification timed out; check the panel shortly.");
        }
    }

    private async Task DoAsync(string action, Func<Task<string>> run)
    {
        if (busy || exiting) return;
        busy = true;
        Publish();
        Feedback($"{action}…", false);
        try
        {
            var result = await run();
            if (!exiting) Feedback(result, true);
        }
        catch (OperationCanceledException)
        {
            if (!exiting) Feedback(L10n.T($"{action}超时。未强制结束任何进程。", $"{action} timed out; no process was terminated."), true);
        }
        catch (Exception e) when (e is HttpRequestException or IOException or Win32Exception or
                                          UnauthorizedAccessException or InvalidOperationException or JsonException)
        {
            if (!exiting) Feedback(L10n.T($"{action}失败：{e.Message}", $"{action} failed: {e.Message}"), true);
        }
        finally
        {
            busy = false;
            if (!exiting)
            {
                var next = deferredAction;
                deferredAction = null;
                if (next is not null)
                {
                    _ = DoAsync(next.Value.Action, next.Value.Run);
                }
                else
                {
                    Publish();
                    _ = RefreshAsync();
                }
            }
        }
    }

    private void Feedback(string message, bool notifyWhenHidden)
    {
        window.SetFeedback(message);
        if (notifyWhenHidden && !window.IsVisible)
            tray.Notify(message);
    }

    private void Exit()
    {
        if (exiting) return;
        exiting = true;
        poll.Stop();
        lifetime.Cancel();
        tray.Dispose();
        window.AllowClose = true;
        app.Shutdown();
    }

    public void Dispose()
    {
        poll.Stop();
        lifetime.Cancel();
        tray.Dispose();
        api.Dispose();
        lifetime.Dispose();
    }
}
