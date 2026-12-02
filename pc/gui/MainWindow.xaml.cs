using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;

namespace PicoIndexBridgeGui;

public partial class MainWindow : Window
{
    private sealed record DeviceRow(string Title, string Detail, string Charge, double Percent, Brush Dot, Brush BatteryBrush);
    private sealed record StationRow(string Title, string Detail, Brush Dot);
    private DeviceRow[] deviceRows = [];
    private StationRow[] stationRows = [];
    private string[] logs = [];
    private VisualStatus? lastHealth;
    private string? pendingUpdateUrl;
    private string? pendingUpdateTag;
    private int? renderedPid;
    private string? renderedInstanceId;
    internal event Action? StartRequested;
    internal event Action? OpenConfigRequested;
    internal event Action? ExportDiagnosticsRequested;
    internal event Action<string>? OpenUpdateRequested;
    internal event Action<DaemonCommand, int?, string?>? CommandRequested;
    internal bool AllowClose { get; set; }

    public MainWindow()
    {
        InitializeComponent();
        ApplyLanguage();
        Width = Math.Min(Width, Math.Max(MinWidth, SystemParameters.WorkArea.Width - 32));
        Height = Math.Min(Height, Math.Max(MinHeight, SystemParameters.WorkArea.Height - 24));
    }

    internal void ApplyLanguage()
    {
        Title = L10n.T("PicoIndexBridge · 状态面板", "PicoIndexBridge · Status");
        HeaderSubtitle.Text = L10n.T("状态面板", "Status Panel");
        HealthText.Text = L10n.T("正在连接", "Connecting");
        HealthDetail.Text = L10n.T("正在等待本机守护进程的状态接口。", "Waiting for the local daemon status API.");
        OpenConfigButton.Content = L10n.T("设置", "Settings");
        StartButton.Content = L10n.T("启动守护进程", "Start Daemon");
        OverviewTitle.Text = L10n.T("运行总览", "Overview");
        LoopRateLabel.Text = L10n.T("主循环", "Main Loop");
        SendRateLabel.Text = L10n.T("发包频率", "TX Rate");
        RunTimeLabel.Text = L10n.T("PID · 运行时长", "PID · Uptime");
        HidOwnerLabel.Text = L10n.T("HID 归属", "HID Owner");
        SteamPartsLabel.Text = L10n.T("SteamVR 组件", "SteamVR");
        ObserverTakeoverLabel.Text = L10n.T("观察驱动 / 接管", "Observer / Mode");
        FocusHandLabel.Text = L10n.T("焦点 / 手追压制", "Focus / Hands");
        HandsLabel.Text = L10n.T("接管 / 原厂手柄", "Virtual / Stock");
        HeadsetAlignTitle.Text = L10n.T("头显与空间对齐", "Headset & Alignment");
        HeadsetLabel.Text = L10n.T("头显地址", "Headset IP");
        PoseLabel.Text = "6DoF";
        MountLabel.Text = "SpaceSync";
        AlignmentLabel.Text = L10n.T("对齐 / 残差", "Align / Error");
        PairingLabel.Text = L10n.T("配对 / 延迟", "Pair / Skew");
        RejectsLabel.Text = L10n.T("拒收 / 重定位", "Reject / Reloc");
        DevicesTitle.Text = L10n.T("设备状态", "Devices");
        DevicesEmpty.Text = L10n.T("暂无设备数据", "No device data yet");
        PowerTitle.Text = L10n.T("基站与电源管理", "Base Stations & Power");
        BasePowerLabel.Text = L10n.T("基站状态", "Stations");
        NoPoseLabel.Text = L10n.T("无位姿时长", "No-Pose Time");
        PowerPolicy.Text = L10n.T("等待守护进程上报电源策略。", "Waiting for daemon power policy.");
        StationsEmpty.Text = L10n.T("暂无基站数据", "No base station data yet");
        WakeButton.Content = L10n.T("唤醒基站", "Wake Stations");
        SleepButton.Content = L10n.T("休眠基站", "Sleep Stations");
        LogTitle.Text = L10n.T($"实时日志 · {logs.Length} 条", $"Live Logs · {logs.Length}");
        ExportDiagnosticsButton.Content = L10n.T("导出诊断包", "Export Diagnostics");
        CopyButton.Content = L10n.T("复制日志", "Copy Logs");
        UpdateOpenButton.Content = L10n.T("前往下载", "Download");
        UpdateDismissButton.Content = L10n.T("忽略", "Dismiss");
        if (pendingUpdateTag is not null)
            UpdateBannerText.Text = FormatUpdateBanner(pendingUpdateTag);
        LogCaption.Text = L10n.T("最近 80 条 · 保留守护进程时间戳", "Last 80 lines · daemon timestamps preserved");
        LastSample.Text = L10n.T("本机状态 · —", "Local · —");
        Feedback.Text = L10n.T("关闭窗口后继续在托盘运行。", "Closing this window keeps PicoIndexBridge running in the tray.");
        lastHealth = null;
    }

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        int dark = 1;
        DwmSetWindowAttribute(new WindowInteropHelper(this).Handle, 20, ref dark, sizeof(int));
    }

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);

    protected override void OnClosing(CancelEventArgs e)
    {
        if (!AllowClose)
        {
            e.Cancel = true;
            Hide();
        }
        base.OnClosing(e);
    }

    internal void ShowPanel()
    {
        if (WindowState == WindowState.Minimized) WindowState = WindowState.Normal;
        Show();
        if (WindowState == WindowState.Minimized)
        {
            WindowState = WindowState.Normal;
            if (!IsVisible) Show();
        }
        Activate();
    }

    internal void SetControls(bool apiReady, bool mayStart, bool installed, bool busy, bool hasManagedStations = true)
    {
        WakeButton.IsEnabled = SleepButton.IsEnabled = apiReady && hasManagedStations && !busy;
        OpenConfigButton.IsEnabled = !busy;
        StartButton.Visibility = mayStart ? Visibility.Visible : Visibility.Collapsed;
        StartButton.IsEnabled = installed && !busy;
        StartButton.ToolTip = installed
            ? null
            : L10n.T("请将 pib_gui.exe 与 pib_daemon.exe 放在同一目录。",
                     "Keep pib_gui.exe and pib_daemon.exe in the same directory.");
    }

    internal void SetFeedback(string message) => Feedback.Text = message;

    internal void ShowUpdateBanner(string tagName, string releaseUrl)
    {
        pendingUpdateTag = tagName;
        pendingUpdateUrl = releaseUrl;
        UpdateBannerText.Text = FormatUpdateBanner(tagName);
        UpdateBanner.Visibility = Visibility.Visible;
    }

    internal void HideUpdateBanner()
    {
        pendingUpdateTag = null;
        pendingUpdateUrl = null;
        UpdateBanner.Visibility = Visibility.Collapsed;
    }

    private static string FormatUpdateBanner(string tagName) =>
        L10n.T($"发现新版本 {tagName}（当前 v{UpdateChecker.FormatVersion(UpdateChecker.CurrentVersion())}）。",
               $"Update {tagName} available (current v{UpdateChecker.FormatVersion(UpdateChecker.CurrentVersion())}).");

    internal void RenderStatus(BridgeStatus? status, VisualStatus health)
    {
        renderedPid = status?.Pid;
        renderedInstanceId = string.IsNullOrWhiteSpace(status?.InstanceId) ? null : status.InstanceId.Trim();
        if (lastHealth != health)
        {
            lastHealth = health;
            HealthDot.Fill = health.Brush();
            HealthBadge.Background = Palette.Tint(health.Color, 0x16);
            HealthBadge.BorderBrush = Palette.Tint(health.Color, 0x4A);
            HealthText.Text = health.Label;
            HealthDetail.Text = health.Description;
        }

        LastSample.Text = status is null
            ? L10n.T("本机状态 · 等待响应", "Local · Waiting")
            : L10n.T($"更新于 {DateTime.Now:HH:mm:ss}", $"Updated {DateTime.Now:HH:mm:ss}");
        LoopRate.Text = TextFormat.Number(status?.LoopHz, "0.0", " Hz");
        SendRate.Text = TextFormat.Number(status?.TxHz, "0.0", " Hz");
        RunTime.Text = $"{status?.Pid?.ToString() ?? TextFormat.Unknown} · {TextFormat.Uptime(status?.Uptime)}";
        HidOwner.Text = status?.SteamVr == true ? "SteamVR" :
            TextFormat.Flag(status?.Lighthouse, "Bridge", L10n.T("暂未接管", "Standby"));
        SteamParts.Text = $"Server {TextFormat.Flag(status?.VrServer, L10n.T("运行", "On"), L10n.T("未运行", "Off"))} · Monitor {TextFormat.Flag(status?.VrMonitor, L10n.T("运行", "On"), L10n.T("未运行", "Off"))}";
        ObserverTakeover.Text = TextFormat.ObserverSummary(status);
        FocusHand.Text = TextFormat.FocusAndHandSummary(status);
        Hands.Text = $"{TextFormat.Hands(status?.ActiveMask)} / {TextFormat.Hands(status?.PhysicalMask)}";

        var align = status?.Align;
        Headset.Text = $"{status?.HeadsetIp ?? TextFormat.Unknown} · {TextFormat.Flag(status?.HmdReachable, L10n.T("在线", "Online"), L10n.T("失联", "Offline"))}";
        Pose.Text = TextFormat.Flag(status?.Hmd6Dof, L10n.T("有效", "Valid"), L10n.T("无有效位姿", "No Pose"));
        Mount.Text = $"{TextFormat.Flag(align?.MountValid, L10n.T("已标定", "Calibrated"), L10n.T("未标定", "Uncalibrated"))} · " +
            L10n.T($"尺度 {TextFormat.Number(align?.HmdScale, "0.0000")}", $"Scale {TextFormat.Number(align?.HmdScale, "0.0000")}");
        AlignmentText.Text = $"{TextFormat.Flag(align?.Locked, L10n.T("已锁定", "Locked"), L10n.T("未锁定", "Unlocked"))} · " +
            $"{TextFormat.Number(align?.PosError, "0.0", " mm")} / {TextFormat.Number(align?.RotError, "0.00", "°")}";
        Pairing.Text = $"{TextFormat.Pair(align?.PairMode)} · {TextFormat.Number(align?.PairTime, "+0.0;-0.0;0.0", " ms")}";
        Rejects.Text = $"{align?.Rejects?.ToString() ?? TextFormat.Unknown} / {align?.Relocations?.ToString() ?? TextFormat.Unknown}";

        var power = status?.Power;
        BasePower.Text = TextFormat.Power(power);
        NoPose.Text = TextFormat.Seconds(power?.NoPose);
        var policy = power is null || (power.NoPoseGrace is null && power.SleepGrace is null)
            ? L10n.T("等待守护进程上报电源策略。", "Waiting for daemon power policy.")
            : L10n.T($"无位姿宽限 {TextFormat.Seconds(power.NoPoseGrace)} + 基站休眠宽限 {TextFormat.Seconds(power.SleepGrace)}",
                     $"No-pose grace {TextFormat.Seconds(power.NoPoseGrace)} + station sleep grace {TextFormat.Seconds(power.SleepGrace)}");
        PowerPolicy.Text = power?.Reason is { } reason
            ? L10n.T($"{policy}\n最近原因：{TextFormat.PowerReason(reason)}", $"{policy}\nLast reason: {TextFormat.PowerReason(reason)}")
            : policy;

        var newDevices = status?.Devices.Select(ToRow).ToArray() ?? [];
        if (!deviceRows.SequenceEqual(newDevices))
        {
            deviceRows = newDevices;
            Devices.ItemsSource = newDevices;
            DevicesEmpty.Visibility = newDevices.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
        }
        var newStations = status?.Stations.Select(ToRow).ToArray() ?? [];
        if (!stationRows.SequenceEqual(newStations))
        {
            stationRows = newStations;
            Stations.ItemsSource = newStations;
            StationsEmpty.Visibility = newStations.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
        }
        if (status?.Logs is { } newLogs && !logs.SequenceEqual(newLogs))
        {
            logs = newLogs;
            LogTitle.Text = L10n.T($"实时日志 · {logs.Length} 条", $"Live Logs · {logs.Length}");
            CopyButton.IsEnabled = logs.Length > 0;
            if (LogPanel.IsExpanded) RefreshLogText();
        }
    }

    private static DeviceRow ToRow(Device d)
    {
        var connected = TextFormat.Flag(d.Connected, L10n.T("已连接", "Connected"), L10n.T("未连接", "Disconnected"));
        var tracking = TextFormat.Flag(d.Tracking, L10n.T("光学追踪", "Tracking"), L10n.T("未追踪", "No Tracking"));
        var dot = d.Connected == false ? Palette.Neutral :
            d.Tracking == true ? Palette.Good : d.Connected == true ? Palette.Warn : Palette.Neutral;
        return new(TextFormat.Role(d.Role), $"{d.Serial ?? TextFormat.Unknown} · {connected} · {tracking}",
            d.Charging == true
                ? L10n.T($"⚡ {TextFormat.Percent(d.Battery)} 充电中", $"⚡ {TextFormat.Percent(d.Battery)} Charging")
                : TextFormat.Percent(d.Battery),
            d.Battery ?? 0, dot, d.Battery is <= 20 ? Palette.Warn : Palette.Good);
    }

    private static StationRow ToRow(BaseStation s)
    {
        var dot = s.LastOk == false ? Palette.Warn : s.Awake == true ? Palette.Good : Palette.Neutral;
        var titleParts = new List<string> { s.Name ?? s.Id ?? L10n.T("未命名基站", "Base Station") };
        if (s.Version == 1) titleParts.Add(L10n.T("1.0 基站", "v1.0"));
        else if (s.Version == 2) titleParts.Add(L10n.T("2.0 基站", "v2.0"));
        if (!string.IsNullOrWhiteSpace(s.Channel))
            titleParts.Add(L10n.T($"通道 {s.Channel}", $"Ch {s.Channel}"));

        var detailParts = new List<string>();
        var idClean = s.Id?.Trim();
        bool hasId = !string.IsNullOrWhiteSpace(idClean) && !idClean.All(c => c == '0');
        if (s.Version == 1)
            detailParts.Add(hasId ? $"ID {idClean}" : L10n.T("未填写 8 位 ID", "Missing 8-hex ID"));
        else if (hasId && (s.Name is null || !s.Name.Contains(idClean!, StringComparison.OrdinalIgnoreCase)))
            detailParts.Add($"ID {idClean}");

        detailParts.Add(TextFormat.Flag(s.Awake, L10n.T("唤醒", "Awake"), L10n.T("休眠 / 未唤醒", "Asleep")));
        detailParts.Add(s.LastOk is null
            ? L10n.T("待命", "Standby")
            : TextFormat.Flag(s.LastOk, L10n.T("最近通信成功", "Last BLE OK"), L10n.T("最近指令失败", "Last BLE Failed")));
        detailParts.Add(TextFormat.Flag(s.Managed, L10n.T("自动管理", "Managed"), L10n.T("不参与管理", "Unmanaged")));
        return new(string.Join(" · ", titleParts), string.Join(" · ", detailParts), dot);
    }

    private void RefreshLogText(bool follow = false)
    {
        follow |= LogText.ExtentHeight - LogText.ViewportHeight <= LogText.VerticalOffset + 2;
        var offset = LogText.VerticalOffset;
        LogText.Text = string.Join(Environment.NewLine, logs);
        if (follow) LogText.ScrollToEnd();
        else LogText.ScrollToVerticalOffset(offset);
    }

    private void OnLogsExpanded(object sender, RoutedEventArgs e) => RefreshLogText(true);

    private void OnCopy(object sender, RoutedEventArgs e)
    {
        try
        {
            Clipboard.SetText(string.Join(Environment.NewLine, logs));
            SetFeedback(L10n.T($"已复制 {logs.Length} 条日志。", $"Copied {logs.Length} log lines."));
        }
        catch (ExternalException) { SetFeedback(L10n.T("剪贴板暂时不可用，请重试。", "Clipboard is busy; please try again.")); }
    }

    private void OnStart(object sender, RoutedEventArgs e) => StartRequested?.Invoke();
    private void OnOpenConfig(object sender, RoutedEventArgs e) => OpenConfigRequested?.Invoke();
    private void OnExportDiagnostics(object sender, RoutedEventArgs e) => ExportDiagnosticsRequested?.Invoke();
    private void OnOpenUpdate(object sender, RoutedEventArgs e)
    {
        if (!string.IsNullOrWhiteSpace(pendingUpdateUrl))
            OpenUpdateRequested?.Invoke(pendingUpdateUrl);
    }
    private void OnDismissUpdate(object sender, RoutedEventArgs e) => HideUpdateBanner();
    private void OnWake(object sender, RoutedEventArgs e) => CommandRequested?.Invoke(DaemonCommand.Wake, renderedPid, renderedInstanceId);
    private void OnSleep(object sender, RoutedEventArgs e) => CommandRequested?.Invoke(DaemonCommand.Sleep, renderedPid, renderedInstanceId);
}
