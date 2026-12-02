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
    private BridgeStatus? snapshot;
    private int? loggedDaemonPid;
    private bool loggedPanelData;
    private bool running, refreshing, busy, exiting;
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
        window.CommandRequested += RunBle;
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
        });
    }

    public void ShowPanel()
    {
        if (!exiting) window.ShowPanel();
    }

    private void TogglePanel()
    {
        if (window.IsVisible && window.WindowState != WindowState.Minimized) window.Hide();
        else ShowPanel();
    }

    private TrayMenuItem[] MenuItems()
    {
        bool online = snapshot is not null && !busy;
        bool hasManagedStations = snapshot?.Stations.Any(s => s.Managed == true) == true;
        bool canStop = online && snapshot?.Pid is not null;
        string? exePath = StartupRegistration.CurrentExePath();
        bool startWithWindows = StartupRegistration.IsEnabled(exePath);
        return
        [
            new(window.IsVisible ? L10n.T("隐藏状态面板", "Hide Status Panel") : L10n.T("打开状态面板", "Open Status Panel"), TogglePanel),
            new("", null),
            new(L10n.T("唤醒基站", "Wake Base Stations"), () => RunBle(DaemonCommand.Wake), online && hasManagedStations),
            new(L10n.T("休眠基站", "Sleep Base Stations"), () => RunBle(DaemonCommand.Sleep), online && hasManagedStations),
            new(L10n.T("重启守护进程", "Restart Daemon"),
                () => _ = DoAsync(L10n.T("重启守护进程", "Restarting daemon"), RestartAsync), canStop && daemon.IsInstalled),
            new("", null),
            new(L10n.T("随 Windows 启动", "Start with Windows"), () => ToggleAutoStart(exePath, !startWithWindows),
                exePath is not null, startWithWindows),
            new(L10n.T("设置…", "Settings…"), OpenSettings),
            new(L10n.T("打开应用目录", "Open App Folder"), OpenAppFolder),
            new("", null),
            new(L10n.T("仅退出托盘界面", "Exit Tray Only"), Exit),
            new(L10n.T("退出并停止守护进程", "Exit & Stop Daemon"), () =>
                _ = DoAsync(L10n.T("停止守护进程", "Stopping daemon"), async () => { await StopDaemonAsync(); Exit(); return ""; }), canStop)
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
        if (settingsWindow is { IsLoaded: true })
        {
            if (settingsWindow.WindowState == WindowState.Minimized) settingsWindow.WindowState = WindowState.Normal;
            settingsWindow.Activate();
            return;
        }
        bool canRestart = snapshot?.Pid is not null && daemon.IsInstalled;
        var dlg = new SettingsWindow(daemon.Config, daemon.Directory, StartupRegistration.CurrentExePath(), canRestart);
        if (window.IsVisible) dlg.Owner = window;
        else dlg.WindowStartupLocation = WindowStartupLocation.CenterScreen;
        settingsWindow = dlg;
        try
        {
            bool? ok = dlg.ShowDialog();
            if (ok != true || !dlg.Saved) return;
            if (!dlg.ConfigChanged)
            {
                Feedback(L10n.T("启动项设置已更新。", "Startup setting updated."), false);
                return;
            }
            if (canRestart)
            {
                int nextPort = dlg.NewStatusPort;
                bool portChanged = dlg.StatusPortChanged;
                _ = DoAsync(L10n.T("保存并重启守护进程", "Applying settings & restarting daemon"), async () =>
                {
                    await StopDaemonAsync();
                    if (portChanged && nextPort is >= 1 and <= 65535)
                    {
                        var oldApi = api;
                        api = new(nextPort);
                        oldApi.Dispose();
                    }
                    if (DaemonFiles.IsRunning())
                        return L10n.T("设置已保存，但检测到另一个守护进程正在运行。", "Settings saved, but another daemon instance is already running.");
                    Launch();
                    return L10n.T("设置已保存，守护进程已重启生效。", "Settings saved and daemon restarted.");
                });
            }
            else
            {
                if (dlg.StatusPortChanged && dlg.NewStatusPort is >= 1 and <= 65535)
                {
                    var oldApi = api;
                    api = new(dlg.NewStatusPort);
                    oldApi.Dispose();
                }
                Feedback(L10n.T("设置已保存。", "Settings saved."), false);
            }
        }
        finally
        {
            if (ReferenceEquals(settingsWindow, dlg)) settingsWindow = null;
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
            var value = await api.GetStatusAsync(lifetime.Token);
            if (exiting) return;
            snapshot = value;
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
        bool hasManagedStations = snapshot?.Stations.Any(s => s.Managed == true) == true;
        window.SetControls(snapshot is not null, health.Mode == LinkMode.Offline, daemon.IsInstalled, busy, hasManagedStations);
    }

    private void Launch()
    {
        daemon.Start();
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

    private void RunBle(DaemonCommand command)
    {
        string action = command == DaemonCommand.Wake
            ? L10n.T("唤醒基站", "Wake base stations")
            : L10n.T("休眠基站", "Sleep base stations");
        bool steamvrActive = snapshot?.SteamVr == true;
        _ = DoAsync(action, async () =>
        {
            await api.PostAsync(command, lifetime.Token);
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

    private async Task StopDaemonAsync()
    {
        var current = await api.GetStatusAsync(lifetime.Token);
        using var process = DaemonFiles.Open(current?.Pid) ??
            throw new InvalidOperationException(L10n.T("无法确认守护进程 PID，未发送停止请求。", "Unable to confirm daemon PID; shutdown skipped."));
        // Retain a handle to the original process before asking it to exit.
        _ = process.SafeHandle;
        await api.PostAsync(DaemonCommand.Shutdown, lifetime.Token);
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(lifetime.Token);
        deadline.CancelAfter(TimeSpan.FromSeconds(12));
        await process.WaitForExitAsync(deadline.Token);
        snapshot = null;
        running = false;
        launchingSince = 0;
    }

    private async Task<string> RestartAsync()
    {
        if (!daemon.IsInstalled)
            throw new FileNotFoundException(L10n.T("同目录未找到 pib_daemon.exe，未停止现有守护进程。", "pib_daemon.exe not found; existing daemon left running."));
        await StopDaemonAsync();
        if (DaemonFiles.IsRunning())
            return L10n.T("检测到另一个守护进程已运行，未重复启动。", "Another daemon instance is already running.");
        Launch();
        return L10n.T("守护进程已重新启动，正在等待状态接口。", "Daemon restarted; waiting for status API.");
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
                Publish();
                _ = RefreshAsync();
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
