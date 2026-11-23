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
        var app = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
        if (args.FirstOrDefault() == "--self-test")
            return SelfTest.Run(args.ElementAtOrDefault(1));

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
            using var gui = new TrayHost(app);
            var wait = ThreadPool.RegisterWaitForSingleObject(activate, (_, _) =>
                app.Dispatcher.InvokeAsync(gui.ShowPanel), null, Timeout.Infinite, false);
            try
            {
                app.Startup += (_, _) => gui.Start(args.Contains("--show"));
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
    private readonly DaemonApi api;
    private readonly CancellationTokenSource lifetime = new();
    private readonly DispatcherTimer poll;
    private readonly Forms.NotifyIcon tray = new();
    private readonly Forms.ContextMenuStrip menu = new();
    private readonly Forms.ToolStripMenuItem toggle;
    private readonly Forms.ToolStripMenuItem wake;
    private readonly Forms.ToolStripMenuItem sleep;
    private readonly Forms.ToolStripMenuItem restart;
    private readonly Forms.ToolStripMenuItem stopAndExit;
    private System.Drawing.Icon? icon;
    private uint iconColor;
    private BridgeStatus? snapshot;
    private bool running, refreshing, busy, exiting;
    private bool autoStart = true;
    private long launchingSince;
    private long lastMouseToggle;

    public TrayHost(Application app)
    {
        this.app = app;
        api = new(DaemonApi.ReadPort(daemon.Config));
        window = new MainWindow();
        app.MainWindow = window;
        window.StartRequested += () => _ = DoAsync("启动守护进程", StartManuallyAsync);
        window.CommandRequested += RunBle;
        poll = new DispatcherTimer(DispatcherPriority.Background, app.Dispatcher)
        {
            Interval = TimeSpan.FromMilliseconds(HiddenPollMs)
        };
        poll.Tick += (_, _) => _ = RefreshAsync();

        toggle = Item("打开状态面板", TogglePanel);
        menu.Items.Add(new Forms.ToolStripSeparator());
        wake = Item("唤醒基站", () => RunBle(DaemonCommand.Wake));
        sleep = Item("休眠基站", () => RunBle(DaemonCommand.Sleep));
        restart = Item("重启守护进程", () => _ = DoAsync("重启守护进程", RestartAsync));
        menu.Items.Add(new Forms.ToolStripSeparator());
        Item("仅退出托盘界面", Exit);
        stopAndExit = Item("退出并停止守护进程", () =>
            _ = DoAsync("停止守护进程", async () => { await StopDaemonAsync(); Exit(); return ""; }));
        window.IsVisibleChanged += (_, _) =>
        {
            toggle.Text = window.IsVisible ? "隐藏状态面板" : "打开状态面板";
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
        tray.ContextMenuStrip = menu;
        tray.MouseClick += (_, e) => TrayClick(e);
        tray.MouseDoubleClick += (_, e) => TrayClick(e);
        Publish();
    }

    public void Start(bool show)
    {
        tray.Visible = true;
        if (show) ShowPanel();
        poll.Start();
        _ = RefreshAsync();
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

    private void TrayClick(Forms.MouseEventArgs e)
    {
        if (e.Button != Forms.MouseButtons.Left) return;
        // Windows reports both click and double-click for a physical double-click.
        long now = Environment.TickCount64;
        if (lastMouseToggle != 0 && now - lastMouseToggle <= Forms.SystemInformation.DoubleClickTime) return;
        lastMouseToggle = now;
        TogglePanel();
    }

    private Forms.ToolStripMenuItem Item(string text, Action use)
    {
        var item = new Forms.ToolStripMenuItem(text);
        item.Click += (_, _) => use();
        menu.Items.Add(item);
        return item;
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
            Feedback($"无法读取或启动守护进程：{e.Message}", false);
            Publish();
        }
        finally { refreshing = false; }
    }

    private void Publish()
    {
        bool launching = launchingSince != 0 && Environment.TickCount64 - launchingSince < 8000;
        var health = VisualStatus.From(snapshot, running, snapshot is null && (autoStart || launching));
        if (icon is null || iconColor != health.Color)
        {
            var old = icon;
            icon = TrayIcon.Draw(health.Color);
            tray.Icon = icon;
            iconColor = health.Color;
            old?.Dispose();
        }

        var tooltip = health.Tooltip(snapshot);
        if (tooltip.Length > 63) tooltip = tooltip[..63];
        if (tray.Text != tooltip) tray.Text = tooltip;
        if (window.IsVisible || autoStart)
            window.RenderStatus(snapshot, health);
        bool ready = snapshot is not null && !busy;
        wake.Enabled = sleep.Enabled = ready;
        stopAndExit.Enabled = ready && snapshot?.Pid is not null;
        restart.Enabled = stopAndExit.Enabled && daemon.IsInstalled;
        window.SetControls(snapshot is not null, health.Mode == LinkMode.Offline, daemon.IsInstalled, busy);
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
            return "守护进程已经运行，正在等待状态接口。";
        Launch();
        return "守护进程已启动，正在等待状态接口。";
    }

    private void RunBle(DaemonCommand command)
    {
        string action = command == DaemonCommand.Wake ? "唤醒基站" : "休眠基站";
        _ = DoAsync(action, async () =>
        {
            await api.PostAsync(command, lifetime.Token);
            return $"{action}请求已受理，请查看基站状态。";
        });
    }

    private async Task StopDaemonAsync()
    {
        var current = await api.GetStatusAsync(lifetime.Token);
        using var process = DaemonFiles.Open(current?.Pid) ??
            throw new InvalidOperationException("无法确认守护进程 PID，未发送停止请求。");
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
            throw new FileNotFoundException("同目录未找到 pib_daemon.exe，未停止现有守护进程。");
        await StopDaemonAsync();
        if (DaemonFiles.IsRunning())
            return "检测到另一个守护进程已运行，未重复启动。";
        Launch();
        return "守护进程已重新启动，正在等待状态接口。";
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
            if (!exiting) Feedback($"{action}超时。未强制结束任何进程。", true);
        }
        catch (Exception e) when (e is HttpRequestException or IOException or Win32Exception or
                                          UnauthorizedAccessException or InvalidOperationException or JsonException)
        {
            if (!exiting) Feedback($"{action}失败：{e.Message}", true);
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
            tray.ShowBalloonTip(2500, "PicoIndexBridge", message, Forms.ToolTipIcon.Info);
    }

    private void Exit()
    {
        if (exiting) return;
        exiting = true;
        poll.Stop();
        lifetime.Cancel();
        tray.Visible = false;
        window.AllowClose = true;
        app.Shutdown();
    }

    public void Dispose()
    {
        poll.Stop();
        lifetime.Cancel();
        tray.Visible = false;
        tray.Dispose();
        icon?.Dispose();
        menu.Dispose();
        api.Dispose();
        lifetime.Dispose();
    }
}
