using System;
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
    private LinkMode? lastMode;
    internal event Action? StartRequested;
    internal event Action<DaemonCommand>? CommandRequested;
    internal bool AllowClose { get; set; }

    public MainWindow()
    {
        InitializeComponent();
        Width = Math.Min(Width, Math.Max(MinWidth, SystemParameters.WorkArea.Width - 32));
        Height = Math.Min(Height, Math.Max(MinHeight, SystemParameters.WorkArea.Height - 24));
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

    internal void SetControls(bool apiReady, bool mayStart, bool installed, bool busy)
    {
        WakeButton.IsEnabled = SleepButton.IsEnabled = apiReady && !busy;
        StartButton.Visibility = mayStart ? Visibility.Visible : Visibility.Collapsed;
        StartButton.IsEnabled = installed && !busy;
        StartButton.ToolTip = installed ? null : "请将 pib_gui.exe 与 pib_daemon.exe 放在同一目录。";
    }

    internal void SetFeedback(string message) => Feedback.Text = message;

    internal void RenderStatus(BridgeStatus? status, VisualStatus health)
    {
        if (lastMode != health.Mode)
        {
            lastMode = health.Mode;
            HealthDot.Fill = HealthText.Foreground = health.Brush();
            HealthText.Text = health.Label;
            HealthDetail.Text = health.Description;
        }

        LastSample.Text = status is null ? "本机状态 · 等待响应" : $"更新于 {DateTime.Now:HH:mm:ss}";
        LoopRate.Text = TextFormat.Number(status?.LoopHz, "0.0", " Hz");
        SendRate.Text = TextFormat.Number(status?.TxHz, "0.0", " Hz");
        RunTime.Text = $"{status?.Pid?.ToString() ?? TextFormat.Unknown} · {TextFormat.Uptime(status?.Uptime)}";
        HidOwner.Text = status?.SteamVr == true ? "SteamVR" :
            TextFormat.Flag(status?.Lighthouse, "Bridge", "暂未接管");
        SteamParts.Text = $"Server {TextFormat.Flag(status?.VrServer, "运行", "未运行")} · Monitor {TextFormat.Flag(status?.VrMonitor, "运行", "未运行")}";
        Hands.Text = $"{TextFormat.Hands(status?.ActiveMask)} / {TextFormat.Hands(status?.PhysicalMask)}";

        var align = status?.Align;
        Headset.Text = $"{status?.HeadsetIp ?? TextFormat.Unknown} · {TextFormat.Flag(status?.HmdReachable, "在线", "失联")}";
        Pose.Text = TextFormat.Flag(status?.Hmd6Dof, "有效", "无有效位姿");
        Mount.Text = $"{TextFormat.Flag(align?.MountValid, "已标定", "未标定")} · 尺度 {TextFormat.Number(align?.HmdScale, "0.0000")}";
        AlignmentText.Text = $"{TextFormat.Flag(align?.Locked, "已锁定", "未锁定")} · " +
            $"{TextFormat.Number(align?.PosError, "0.0", " mm")} / {TextFormat.Number(align?.RotError, "0.00", "°")}";
        Pairing.Text = $"{TextFormat.Pair(align?.PairMode)} · {TextFormat.Number(align?.PairTime, "+0.0;-0.0;0.0", " ms")}";
        Rejects.Text = $"{align?.Rejects?.ToString() ?? TextFormat.Unknown} / {align?.Relocations?.ToString() ?? TextFormat.Unknown}";

        var power = status?.Power;
        BasePower.Text = TextFormat.Power(power);
        NoPose.Text = TextFormat.Seconds(power?.NoPose);
        var policy = power is null || (power.NoPoseGrace is null && power.SleepGrace is null)
            ? "等待守护进程上报电源策略。" :
            $"无位姿宽限 {TextFormat.Seconds(power.NoPoseGrace)} + 基站休眠宽限 {TextFormat.Seconds(power.SleepGrace)}";
        PowerPolicy.Text = power?.Reason is { } reason ? $"{policy}\n最近原因：{reason}" : policy;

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
            LogTitle.Text = $"实时日志 · {logs.Length} 条";
            CopyButton.IsEnabled = logs.Length > 0;
            if (LogPanel.IsExpanded) RefreshLogText();
        }
    }

    private static DeviceRow ToRow(Device d)
    {
        var connected = TextFormat.Flag(d.Connected, "已连接", "未连接");
        var tracking = TextFormat.Flag(d.Tracking, "光学追踪", "未追踪");
        var dot = d.Connected == false ? Palette.Neutral :
            d.Tracking == true ? Palette.Good : d.Connected == true ? Palette.Waiting : Palette.Neutral;
        return new(TextFormat.Role(d.Role), $"{d.Serial ?? TextFormat.Unknown} · {connected} · {tracking}",
            d.Charging == true ? $"⚡ {TextFormat.Percent(d.Battery)} 充电中" : TextFormat.Percent(d.Battery),
            d.Battery ?? 0, dot, d.Battery is <= 20 ? Palette.Warn : Palette.Good);
    }

    private static StationRow ToRow(BaseStation s)
    {
        var dot = s.LastOk == false ? Palette.Warn : s.Awake == true ? Palette.Good : Palette.Neutral;
        var awake = TextFormat.Flag(s.Awake, "唤醒", "休眠 / 未唤醒");
        var connection = TextFormat.Flag(s.LastOk, "最近通信成功", "最近指令失败");
        var managed = TextFormat.Flag(s.Managed, "自动管理", "不参与管理");
        return new(s.Name ?? s.Id ?? "未命名基站", $"{awake} · {connection} · {managed}", dot);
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
            SetFeedback($"已复制 {logs.Length} 条日志。");
        }
        catch (ExternalException) { SetFeedback("剪贴板暂时不可用，请重试。"); }
    }

    private void OnStart(object sender, RoutedEventArgs e) => StartRequested?.Invoke();
    private void OnWake(object sender, RoutedEventArgs e) => CommandRequested?.Invoke(DaemonCommand.Wake);
    private void OnSleep(object sender, RoutedEventArgs e) => CommandRequested?.Invoke(DaemonCommand.Sleep);
}
