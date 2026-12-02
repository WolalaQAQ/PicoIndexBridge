using System;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;

namespace PicoIndexBridgeGui;

public partial class SettingsWindow : Window
{
    private readonly string configPath;
    private readonly string appDirectory;
    private readonly string? exePath;
    private readonly bool daemonRunning;

    internal bool Saved { get; private set; }
    internal bool ConfigChanged { get; private set; }
    internal bool StatusPortChanged { get; private set; }
    internal int NewStatusPort { get; private set; }
    private EditableConfig initialConfig = new();
    private int initialStatusPort;

    public SettingsWindow(string configPath, string appDirectory, string? exePath, bool daemonRunning)
    {
        this.configPath = configPath;
        this.appDirectory = appDirectory;
        this.exePath = exePath;
        this.daemonRunning = daemonRunning;
        InitializeComponent();
        ApplyLanguage();
        LoadValues();
        Width = Math.Min(Width, Math.Max(MinWidth, SystemParameters.WorkArea.Width - 40));
        Height = Math.Min(Height, Math.Max(MinHeight, SystemParameters.WorkArea.Height - 40));
    }

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        int dark = 1;
        DwmSetWindowAttribute(new WindowInteropHelper(this).Handle, 20, ref dark, sizeof(int));
    }

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);

    internal void ApplyLanguage()
    {
        Title = L10n.T("PicoIndexBridge · 设置", "PicoIndexBridge · Settings");
        SettingsHeader.Text = L10n.T("设置", "Settings");
        GeneralTitle.Text = L10n.T("常规与连接", "General & Connection");
        StartWithWindowsBox.Content = L10n.T("随 Windows 自动启动", "Start with Windows");
        HeadsetIpLabel.Text = L10n.T("头显 IP 地址", "Headset IP");
        HeadsetPortLabel.Text = L10n.T("头显端口", "Headset Port");
        SendHzLabel.Text = L10n.T("发送频率 (Hz)", "Send Rate (Hz)");
        HeadsetIpHint.Text = L10n.T(
            "留空自动局域网发现；填写固定 IP 时失联 5 秒也会自动广播找回。",
            "Leave blank for LAN broadcast; fixed IP also falls back to broadcast after 5 s offline.");
        TokenLabel.Text = L10n.T("配对密钥（64 位十六进制）", "Auth Token (64 hex chars)");
        StatusPortLabel.Text = L10n.T("状态接口端口", "Status Port");

        HandTitle.Text = L10n.T("指虎与手追切换", "Knuckles & Hand Tracking");
        SteamvrSuppressBox.Content = L10n.T("SteamVR 游玩期压制 PICO 裸手（推荐）", "Suppress PICO hands during SteamVR gameplay (recommended)");
        SteamvrSuppressHint.Text = L10n.T(
            "防止游玩 SteamVR 时 PICO 原生光学裸手突然冒出或误触。",
            "Prevents PICO optical hands from popping up while holding Knuckles in SteamVR.");
        NativeSuppressBox.Content = L10n.T("PICO 原生桌面压制系统手追", "Suppress hand tracking in PICO native OS");
        NativeSuppressHint.Text = L10n.T(
            "通常保持关闭：虚拟指虎原生即屏蔽手势且归中更快。",
            "Usually keep OFF: virtual controllers suppress hand gestures natively and keep recenter instant.");
        AutoReleaseBox.Content = L10n.T("放下指虎静止后自动切回裸手", "Auto-release to optical hands when Knuckles are set down");
        MainHandRightBox.Content = L10n.T("默认主手为右手", "Default primary pointer hand: Right");
        SteamvrOverlayPulseBox.Content = L10n.T(
            "启用 SteamVR 双摇杆 (L3+R3) 性能浮窗快捷键",
            "Enable L3+R3 performance overlay shortcut in SteamVR");
        SteamvrOverlayPulseHint.Text = L10n.T(
            "仅 Virtual Desktop 使用；开启后按 L3+R3 可能会触发浮空原厂手柄。",
            "Virtual Desktop only; enabling may spawn ghost PICO controllers when L3+R3 is pressed.");
        PutdownLabel.Text = L10n.T("放下静止判定时长（秒）", "Put-down dwell (seconds)");

        PowerTitle.Text = L10n.T("基站与电源管理", "Base Stations & Power");
        EnableBleBox.Content = L10n.T("启用基站蓝牙自动唤醒与休眠", "Enable automatic BLE base-station wake & sleep");
        BodyOffBox.Content = L10n.T("退出 SteamVR 时自动关闭身体定位器", "Power off body trackers when SteamVR exits");
        UnknownOffBox.Content = L10n.T("退出时自动关闭未在白名单的定位器", "Power off unknown trackers on exit");
        NoPoseGraceLabel.Text = L10n.T("摘下头显宽限（秒）", "Headset no-pose grace (s)");
        BsGraceLabel.Text = L10n.T("基站休眠倒计时（秒）", "Base station sleep grace (s)");
        HeadOffLabel.Text = L10n.T("头戴 Tracker 空闲关机（秒，0=关闭）", "Head tracker idle off (s, 0=off)");
        BodyOffIdleLabel.Text = L10n.T("身体 Tracker 空闲关机（秒，0=关闭）", "Body tracker idle off (s, 0=off)");
        CtrlOffLabel.Text = L10n.T("指虎空闲关机（秒，0=关闭）", "Controller idle off (s, 0=off)");

        OpenJsonButton.Content = L10n.T("高级 JSON", "Raw JSON");
        OpenFolderButton.Content = L10n.T("打开目录", "Open Folder");
        CancelButton.Content = L10n.T("取消", "Cancel");
        SaveButton.Content = daemonRunning
            ? L10n.T("保存并重启生效", "Save & Restart Daemon")
            : L10n.T("保存设置", "Save Settings");
    }

    private void LoadValues()
    {
        StartWithWindowsBox.IsEnabled = !string.IsNullOrWhiteSpace(exePath);
        StartWithWindowsBox.IsChecked = StartupRegistration.IsEnabled(exePath);

        EditableConfig cfg;
        try { cfg = ConfigEditor.Load(configPath); }
        catch (Exception e)
        {
            cfg = new EditableConfig();
            ShowValidation(L10n.T($"读取配置失败，已加载默认值：{e.Message}", $"Failed to read config, loaded defaults: {e.Message}"));
        }
        initialConfig = cfg;
        initialStatusPort = cfg.StatusPort;

        HeadsetIpBox.Text = cfg.HeadsetIp;
        HeadsetPortBox.Text = cfg.HeadsetPort.ToString(CultureInfo.InvariantCulture);
        HeadsetPortBox.ToolTip = L10n.T(
            "须与头显 /data/adb/modules/pico_index_bridge/config/bridge.conf 中 udp_port 一致。",
            "Must match udp_port in headset /data/adb/modules/pico_index_bridge/config/bridge.conf.");
        StatusPortBox.Text = cfg.StatusPort.ToString(CultureInfo.InvariantCulture);
        TokenBox.Text = cfg.TokenHex;
        SendHzBox.Text = cfg.SendHz.ToString(CultureInfo.InvariantCulture);

        SteamvrSuppressBox.IsChecked = cfg.SteamvrSuppressHandTracking;
        SteamvrOverlayPulseBox.IsChecked = cfg.SteamvrOverlayPulse;
        NativeSuppressBox.IsChecked = cfg.SuppressHandTracking;
        AutoReleaseBox.IsChecked = cfg.AutoReleaseForHandTracking;
        MainHandRightBox.IsChecked = cfg.DefaultMainHandRight;
        PutdownBox.Text = cfg.KnucklesPutdownSec.ToString("0.##", CultureInfo.InvariantCulture);

        EnableBleBox.IsChecked = cfg.EnableBlePower;
        BodyOffBox.IsChecked = cfg.PowerOffBodyTrackersOnSteamvrExit;
        UnknownOffBox.IsChecked = cfg.AutoPowerOffUnknownTrackersOnExit;
        NoPoseGraceBox.Text = cfg.NoPoseGraceSec.ToString(CultureInfo.InvariantCulture);
        BsGraceBox.Text = cfg.BsSleepGraceSec.ToString(CultureInfo.InvariantCulture);
        HeadOffBox.Text = cfg.HeadTrackerIdleOffSec.ToString(CultureInfo.InvariantCulture);
        BodyOffIdleBox.Text = cfg.BodyTrackerIdleOffSec.ToString(CultureInfo.InvariantCulture);
        CtrlOffBox.Text = cfg.ControllerIdleOffSec.ToString(CultureInfo.InvariantCulture);
    }

    private bool TryBuildConfig(out EditableConfig cfg, out string error)
    {
        cfg = new EditableConfig();
        error = "";
        if (!TryInt(HeadsetPortBox.Text, out int headsetPort) ||
            !TryInt(StatusPortBox.Text, out int statusPort) ||
            !TryInt(SendHzBox.Text, out int sendHz) ||
            !TryInt(NoPoseGraceBox.Text, out int noPose) ||
            !TryInt(BsGraceBox.Text, out int bsGrace) ||
            !TryInt(HeadOffBox.Text, out int headOff) ||
            !TryInt(BodyOffIdleBox.Text, out int bodyOffIdle) ||
            !TryInt(CtrlOffBox.Text, out int ctrlOff))
        {
            error = L10n.T("端口、频率与超时时间必须为有效整数。", "Ports, send rate, and timeouts must be valid integers.");
            return false;
        }
        var putdownText = PutdownBox.Text.Trim();
        if (!double.TryParse(putdownText, NumberStyles.Float, CultureInfo.InvariantCulture, out double putdown) &&
            !double.TryParse(putdownText, NumberStyles.Float, CultureInfo.CurrentCulture, out putdown))
        {
            error = L10n.T("放下静止判定时长必须为有效数字。", "Put-down dwell must be a valid number.");
            return false;
        }

        cfg.HeadsetIp = HeadsetIpBox.Text.Trim();
        cfg.HeadsetPort = headsetPort;
        cfg.StatusPort = statusPort;
        cfg.TokenHex = TokenBox.Text.Trim();
        cfg.SendHz = sendHz;
        cfg.SteamvrSuppressHandTracking = SteamvrSuppressBox.IsChecked == true;
        cfg.SteamvrOverlayPulse = SteamvrOverlayPulseBox.IsChecked == true;
        cfg.SuppressHandTracking = NativeSuppressBox.IsChecked == true;
        cfg.AutoReleaseForHandTracking = AutoReleaseBox.IsChecked == true;
        cfg.DefaultMainHandRight = MainHandRightBox.IsChecked == true;
        cfg.KnucklesPutdownSec = putdown;
        cfg.EnableBlePower = EnableBleBox.IsChecked == true;
        cfg.PowerOffBodyTrackersOnSteamvrExit = BodyOffBox.IsChecked == true;
        cfg.AutoPowerOffUnknownTrackersOnExit = UnknownOffBox.IsChecked == true;
        cfg.NoPoseGraceSec = noPose;
        cfg.BsSleepGraceSec = bsGrace;
        cfg.HeadTrackerIdleOffSec = headOff;
        cfg.BodyTrackerIdleOffSec = bodyOffIdle;
        cfg.ControllerIdleOffSec = ctrlOff;

        if (ConfigEditor.Validate(cfg) is { } validationError)
        {
            error = validationError;
            return false;
        }
        return true;
    }

    private static bool TryInt(string text, out int value) =>
        int.TryParse(text.Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out value);

    private void ShowValidation(string message)
    {
        ValidationText.Text = message;
        ValidationText.Visibility = Visibility.Visible;
    }

    private void OnSave(object sender, RoutedEventArgs e)
    {
        if (!TryBuildConfig(out var cfg, out var err))
        {
            ShowValidation(err);
            return;
        }
        try
        {
            bool changed = !cfg.ValueEquals(initialConfig) || !File.Exists(configPath);
            if (changed) ConfigEditor.Save(configPath, cfg);
            if (!string.IsNullOrWhiteSpace(exePath))
                StartupRegistration.SetEnabled(exePath, StartWithWindowsBox.IsChecked == true);
            Saved = true;
            ConfigChanged = changed;
            NewStatusPort = cfg.StatusPort;
            StatusPortChanged = cfg.StatusPort != initialStatusPort;
            DialogResult = true;
            Close();
        }
        catch (Exception ex)
        {
            ShowValidation(L10n.T($"保存配置失败：{ex.Message}", $"Failed to save settings: {ex.Message}"));
        }
    }

    private void OnCancel(object sender, RoutedEventArgs e)
    {
        DialogResult = false;
        Close();
    }

    private void OnOpenJson(object sender, RoutedEventArgs e)
    {
        try
        {
            DaemonFiles.OpenInShell(File.Exists(configPath) ? configPath : appDirectory);
            // Close the modal so saving stale GUI values cannot overwrite manual JSON edits.
            DialogResult = false;
            Close();
        }
        catch (Exception ex)
        {
            ShowValidation(L10n.T($"无法打开配置文件：{ex.Message}", $"Failed to open config file: {ex.Message}"));
        }
    }

    private void OnOpenFolder(object sender, RoutedEventArgs e)
    {
        try { DaemonFiles.OpenInShell(appDirectory); }
        catch (Exception ex)
        {
            ShowValidation(L10n.T($"无法打开应用目录：{ex.Message}", $"Failed to open app folder: {ex.Message}"));
        }
    }
}
