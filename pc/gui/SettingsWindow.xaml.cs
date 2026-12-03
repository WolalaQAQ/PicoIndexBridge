using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;

namespace PicoIndexBridgeGui;

public partial class SettingsWindow : Window
{
    private sealed class TrackerToggleItem : INotifyPropertyChanged
    {
        private bool selected;
        public string Serial { get; }
        public string Label { get; }
        public bool Selected
        {
            get => selected;
            set
            {
                if (selected == value) return;
                selected = value;
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Selected)));
            }
        }
        public TrackerToggleItem(string serial, string label, bool selected)
        {
            Serial = serial;
            Label = label;
            this.selected = selected;
        }
        public event PropertyChangedEventHandler? PropertyChanged;
    }

    private sealed class StationToggleItem : INotifyPropertyChanged
    {
        private bool managed;
        private string idHexInput;
        private string label;
        public EditableBaseStation Station { get; private set; }
        public string Label
        {
            get => label;
            private set
            {
                if (string.Equals(label, value, StringComparison.Ordinal)) return;
                label = value;
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Label)));
            }
        }
        internal string LastObservedIdInput { get; set; }
        public bool IsV1 => Station.Version == 1;
        public Visibility V1IdVisibility => IsV1 ? Visibility.Visible : Visibility.Collapsed;
        public string V1IdToolTip => L10n.T(
            "HTC 1.0 基站背面印刷的 8 位十六进制 ID（已用过 SteamVR 时通常会自动补齐）",
            "8-hex ID printed on the back of HTC Base Station 1.0 (usually auto-filled from SteamVR)");
        public bool Managed
        {
            get => managed;
            set
            {
                if (managed == value) return;
                managed = value;
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Managed)));
            }
        }
        public string IdHexInput
        {
            get => idHexInput;
            set
            {
                var v = value ?? "";
                if (idHexInput == v) return;
                idHexInput = v;
                PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(IdHexInput)));
            }
        }
        public StationToggleItem(EditableBaseStation station, string label)
        {
            Station = station;
            this.label = label;
            managed = station.Managed;
            var cleanId = station.IdHex.Trim();
            idHexInput = (station.Version == 1 && (cleanId.Length == 0 || cleanId.All(c => c == '0'))) ? "" : cleanId;
            LastObservedIdInput = idHexInput;
        }
        public void RefreshFromScan(EditableBaseStation scanned, string updatedLabel)
        {
            var nextChannel = string.IsNullOrWhiteSpace(scanned.Channel) ? Station.Channel : scanned.Channel;
            var nextName = string.IsNullOrWhiteSpace(Station.Name) ? scanned.Name : Station.Name;
            Station = Station with { Name = nextName, Channel = nextChannel };
            Label = updatedLabel;
            if (IsV1 && string.IsNullOrWhiteSpace(idHexInput) &&
                !string.IsNullOrWhiteSpace(scanned.IdHex) && !scanned.IdHex.All(c => c == '0'))
            {
                var autoId = scanned.IdHex.Trim();
                LastObservedIdInput = autoId;
                IdHexInput = autoId;
            }
        }
        public EditableBaseStation ToConfig()
        {
            string effectiveId = Station.IdHex;
            if (IsV1)
            {
                var trimmed = idHexInput.Trim();
                effectiveId = trimmed.Length == 0 ? "00000000" : trimmed;
            }
            return Station with { Managed = managed, IdHex = effectiveId };
        }
        public event PropertyChangedEventHandler? PropertyChanged;
    }

    private sealed class ExtraStationItem(EditableBaseStation station, string label, string addLabel)
    {
        public EditableBaseStation Station { get; } = station;
        public string Label { get; } = label;
        public string AddLabel { get; } = addLabel;
    }

    private readonly string configPath;
    private readonly string appDirectory;
    private readonly string? exePath;
    private readonly bool daemonRunning;
    private readonly BridgeStatus? liveStatus;
    private readonly Func<CancellationToken, Task<BleScanResult>>? scanStationsAsync;
    private CancellationTokenSource? scanCts;
    private bool scanningStations;
    private readonly ObservableCollection<TrackerToggleItem> bodyTrackerItems = [];
    private readonly ObservableCollection<StationToggleItem> stationItems = [];
    private readonly ObservableCollection<ExtraStationItem> extraStationItems = [];
    private readonly HashSet<string> userEditedFields = new(StringComparer.Ordinal);
    private bool initializing;

    internal bool Saved { get; private set; }
    internal bool ConfigChanged { get; private set; }
    internal bool RequiresRestart { get; private set; }
    internal bool StatusPortChanged { get; private set; }
    internal int NewStatusPort { get; private set; }
    internal string? SavedConfigSha256 { get; private set; }
    private EditableConfig initialConfig = new();
    private bool configPersisted;
    private int initialStatusPort;
    private bool hasLegacyStationsOnly;

    private static string AutoHeadOption => L10n.T("(自动跟随 SpaceSync / SpaceCalibrator)", "(Auto from SpaceSync / SpaceCalibrator)");

    internal SettingsWindow(
        string configPath,
        string appDirectory,
        string? exePath,
        bool daemonRunning,
        BridgeStatus? liveStatus = null,
        Func<CancellationToken, Task<BleScanResult>>? scanStationsAsync = null)
    {
        this.configPath = configPath;
        this.appDirectory = appDirectory;
        this.exePath = exePath;
        this.daemonRunning = daemonRunning;
        this.liveStatus = liveStatus;
        this.scanStationsAsync = scanStationsAsync;
        InitializeComponent();
        Closed += (_, _) => { try { scanCts?.Cancel(); scanCts?.Dispose(); } catch { } };
        WireUserEditTracking();
        BodyTrackersList.ItemsSource = bodyTrackerItems;
        StationsManageList.ItemsSource = stationItems;
        ExtraStationsList.ItemsSource = extraStationItems;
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
            "仅 Virtual Desktop 使用；残留的浮空原厂手柄会自动清理。",
            "Virtual Desktop only; any stale PICO controllers are cleared automatically.");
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

        DevicesConfigTitle.Text = L10n.T("设备角色与基站管理", "Devices & Base Stations");
        HeadTrackerLabel.Text = L10n.T("头戴定位器序列号", "Head Tracker Serial");
        HeadTrackerHint.Text = L10n.T(
            "留空或选择自动跟随时自动同步 SpaceSync / SpaceCalibrator 标定；手动指定后优先作为头戴定位器。",
            "Leave blank or choose Auto to follow SpaceSync / SpaceCalibrator; specify a serial to override.");
        CustomBodyTrackersBox.Content = L10n.T(
            "自定义身体定位器列表（关闭则自动从 Steam 识别）",
            "Customize body tracker list (off = auto-discover from Steam)");
        BodyTrackersHint.Text = L10n.T(
            "勾选需要随退出 SteamVR 或空闲时自动关机的身体 Tracker。",
            "Select body trackers to power off when exiting SteamVR or when idle.");
        BodyUnknownWarningText.Text = L10n.T(
            "上方「退出时自动关闭未在白名单的定位器」已开启，未勾选的定位器仍会被关闭；若需保留未勾选的定位器，请关闭该项。",
            "'Power off unknown trackers on exit' is ON, so unchecked trackers will still power off. Disable it to protect unchecked trackers.");
        DisableUnknownOffButton.Content = L10n.T("关闭该项", "Turn Off");
        ExtraBodyLabel.Text = L10n.T(
            "补充离线身体定位器序列号（逗号分隔，可选）",
            "Additional offline body tracker serials (comma-separated, optional)");
        CustomStationsBox.Content = L10n.T(
            "自定义基站管理开关（关闭则自动蓝牙发现 / 兼容 OVRLighthouseManager）",
            "Customize base station management (off = auto BLE discovery / OVRLighthouseManager)");
        StationsInfoHint.Text = L10n.T(
            "名称为基站出厂蓝牙名（1.0 为 HTC BS…，2.0 为 LHB-…）；1.0 的 8 位配对 ID 与通道（A/B/C）会自动从 Steam 读取，如未自动匹配可查看基站背面标签手动填入。",
            "Names are factory BLE names (HTC BS… for v1.0, LHB-… for v2.0). V1 8-hex pair IDs and channels (A/B/C) are auto-filled from Steam when available; enter the back-label ID if missing.");
        ScanStationsButton.Content = scanningStations
            ? L10n.T("扫描中…", "Scanning…")
            : L10n.T("扫描附近基站", "Scan Nearby");
        ScanStationsButton.IsEnabled = !scanningStations && scanStationsAsync is not null && liveStatus?.NoBleOverride != true;
        StationsManageEmpty.Text = hasLegacyStationsOnly
            ? L10n.T("检测到旧版守护进程未上报基站 MAC/版本，请先重启更新守护进程后再自定义基站管理。",
                     "Legacy daemon did not report base-station MAC/version; restart/update the daemon before customizing stations.")
            : L10n.T("暂未发现基站；点击右侧「扫描附近基站」通过蓝牙搜索，或确认基站已通电。",
                     "No base stations listed yet; click Scan Nearby to discover via Bluetooth.");

        OpenJsonButton.Content = L10n.T("高级 JSON", "Raw JSON");
        OpenFolderButton.Content = L10n.T("打开目录", "Open Folder");
        CancelButton.Content = L10n.T("取消", "Cancel");
        SaveButton.Content = daemonRunning
            ? L10n.T("保存并应用", "Save & Apply")
            : L10n.T("保存设置", "Save Settings");
    }

    private void LoadValues()
    {
        initializing = true;
        try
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
            ApplyConfigToControls(cfg);
            if (cfg.InvalidDiskFieldErrors.Count > 0)
                ShowValidation(cfg.InvalidDiskFieldErrors.Values.First());
        }
        finally
        {
            initializing = false;
        }
    }

    private void WireUserEditTracking()
    {
        void TrackText(TextBox box, string key, string? alias = null) =>
            box.TextChanged += (_, _) =>
            {
                if (initializing) return;
                userEditedFields.Add(key);
                if (alias is not null) userEditedFields.Add(alias);
            };
        void TrackCheck(CheckBox box, string key)
        {
            void Mark(object sender, RoutedEventArgs e) { if (!initializing) userEditedFields.Add(key); }
            box.Checked += Mark;
            box.Unchecked += Mark;
        }
        TrackText(HeadsetIpBox, "headset_ip");
        TrackText(HeadsetPortBox, "headset_port");
        TrackText(StatusPortBox, "status_port");
        TrackText(TokenBox, "token_hex");
        TrackText(SendHzBox, "send_hz", "poll_hz");
        TrackText(PutdownBox, "knuckles_putdown_sec");
        TrackText(NoPoseGraceBox, "no_pose_grace_sec", "hmd_no_pose_grace_sec");
        TrackText(BsGraceBox, "bs_sleep_grace_sec");
        TrackText(HeadOffBox, "head_tracker_idle_off_sec");
        TrackText(BodyOffIdleBox, "body_tracker_idle_off_sec");
        TrackText(CtrlOffBox, "controller_idle_off_sec");
        TrackCheck(SteamvrSuppressBox, "steamvr_suppress_hand_tracking");
        TrackCheck(SteamvrOverlayPulseBox, "steamvr_overlay_pulse");
        TrackCheck(NativeSuppressBox, "suppress_hand_tracking");
        TrackCheck(AutoReleaseBox, "auto_release_for_hand_tracking");
        TrackCheck(MainHandRightBox, "default_main_hand_right");
        TrackCheck(EnableBleBox, "enable_ble_power");
        TrackCheck(BodyOffBox, "power_off_body_trackers_on_steamvr_exit");
        TrackCheck(UnknownOffBox, "auto_power_off_unknown_trackers_on_exit");
        HeadTrackerBox.SelectionChanged += (_, _) => { if (!initializing) userEditedFields.Add("head_tracker_serial"); };
        TrackCheck(CustomBodyTrackersBox, "body_tracker_serials");
        TrackText(ExtraBodyTrackersBox, "body_tracker_serials");
        TrackCheck(CustomStationsBox, "base_stations");
    }

    private static string FieldText(EditableConfig cfg, string key, string formatted, string? alias = null) =>
        cfg.InvalidDiskFieldRawTexts.TryGetValue(key, out var raw) ? raw :
        (alias is not null && cfg.InvalidDiskFieldRawTexts.TryGetValue(alias, out var aliasRaw) ? aliasRaw : formatted);

    private void ApplyConfigToControls(EditableConfig cfg)
    {
        bool prevInit = initializing;
        initializing = true;
        userEditedFields.Clear();
        try
        {
            HeadsetIpBox.Text = FieldText(cfg, "headset_ip", cfg.HeadsetIp);
            HeadsetPortBox.Text = FieldText(cfg, "headset_port", cfg.HeadsetPort.ToString(CultureInfo.InvariantCulture));
            HeadsetPortBox.ToolTip = L10n.T(
                "须与头显 /data/adb/modules/pico_index_bridge/config/bridge.conf 中 udp_port 一致。",
                "Must match udp_port in headset /data/adb/modules/pico_index_bridge/config/bridge.conf.");
            StatusPortBox.Text = FieldText(cfg, "status_port", cfg.StatusPort.ToString(CultureInfo.InvariantCulture));
            TokenBox.Text = FieldText(cfg, "token_hex", cfg.TokenHex);
            SendHzBox.Text = FieldText(cfg, "send_hz", cfg.SendHz.ToString(CultureInfo.InvariantCulture), "poll_hz");

            SteamvrSuppressBox.IsChecked = cfg.SteamvrSuppressHandTracking;
            SteamvrOverlayPulseBox.IsChecked = cfg.SteamvrOverlayPulse;
            NativeSuppressBox.IsChecked = cfg.SuppressHandTracking;
            AutoReleaseBox.IsChecked = cfg.AutoReleaseForHandTracking;
            MainHandRightBox.IsChecked = cfg.DefaultMainHandRight;
            PutdownBox.Text = FieldText(cfg, "knuckles_putdown_sec", cfg.KnucklesPutdownSec.ToString("G15", CultureInfo.InvariantCulture));

            EnableBleBox.IsChecked = cfg.EnableBlePower;
            BodyOffBox.IsChecked = cfg.PowerOffBodyTrackersOnSteamvrExit;
            UnknownOffBox.IsChecked = cfg.AutoPowerOffUnknownTrackersOnExit;
            NoPoseGraceBox.Text = FieldText(cfg, "no_pose_grace_sec", cfg.NoPoseGraceSec.ToString(CultureInfo.InvariantCulture), "hmd_no_pose_grace_sec");
            BsGraceBox.Text = FieldText(cfg, "bs_sleep_grace_sec", cfg.BsSleepGraceSec.ToString(CultureInfo.InvariantCulture));
            HeadOffBox.Text = FieldText(cfg, "head_tracker_idle_off_sec", cfg.HeadTrackerIdleOffSec.ToString(CultureInfo.InvariantCulture));
            BodyOffIdleBox.Text = FieldText(cfg, "body_tracker_idle_off_sec", cfg.BodyTrackerIdleOffSec.ToString(CultureInfo.InvariantCulture));
            CtrlOffBox.Text = FieldText(cfg, "controller_idle_off_sec", cfg.ControllerIdleOffSec.ToString(CultureInfo.InvariantCulture));

            PopulateDevicesAndStations(cfg);
        }
        finally
        {
            initializing = prevInit;
        }
    }

    private void PopulateDevicesAndStations(EditableConfig cfg)
    {
        var knownTrackers = new List<(string Serial, string RoleHint)>();
        void AddTracker(string? serial, string roleHint)
        {
            var s = serial?.Trim() ?? "";
            if (s.Length == 0 || knownTrackers.Any(t => string.Equals(t.Serial, s, StringComparison.Ordinal)))
                return;
            knownTrackers.Add((s, roleHint));
        }

        if (liveStatus?.Devices is not null)
        {
            foreach (var d in liveStatus.Devices)
            {
                var roleKey = TextFormat.RoleKey(d.Role);
                if (roleKey is "head" or "body")
                    AddTracker(d.Serial, roleKey == "head" ? L10n.T("当前头戴", "Current head") : L10n.T("当前身体", "Current body"));
            }
        }
        AddTracker(cfg.HeadTrackerSerial, L10n.T("配置头戴", "Configured head"));
        foreach (var s in cfg.BodyTrackerSerials) AddTracker(s, L10n.T("配置身体", "Configured body"));

        HeadTrackerBox.Items.Clear();
        HeadTrackerBox.Items.Add(AutoHeadOption);
        foreach (var (serial, _) in knownTrackers) HeadTrackerBox.Items.Add(serial);
        HeadTrackerBox.Text = string.IsNullOrWhiteSpace(cfg.HeadTrackerSerial) ? AutoHeadOption : cfg.HeadTrackerSerial.Trim();

        CustomBodyTrackersBox.IsChecked = cfg.BodyTrackersExplicit;
        bodyTrackerItems.Clear();
        var selectedBodySet = new HashSet<string>(
            cfg.BodyTrackersExplicit
                ? cfg.BodyTrackerSerials
                : (liveStatus?.Devices ?? [])
                    .Where(d => TextFormat.RoleKey(d.Role) == "body" && !string.IsNullOrWhiteSpace(d.Serial))
                    .Select(d => d.Serial!),
            StringComparer.Ordinal);
        foreach (var (serial, hint) in knownTrackers)
        {
            bodyTrackerItems.Add(new TrackerToggleItem(serial, $"{serial} · {hint}", selectedBodySet.Contains(serial)));
        }
        ExtraBodyTrackersBox.Text = "";
        UpdateBodyControlsEnabled();

        // Populate base stations: when config has an explicit list, keep disk authoritative and offer
        // status-only live stations as explicit opt-in additions so unrelated saves never resurrect removed rows.
        var primaryStations = new List<EditableBaseStation>();
        var extraLiveStations = new List<EditableBaseStation>();
        var seenKeys = new HashSet<string>(StringComparer.Ordinal);
        bool diskExplicit = cfg.BaseStationsExplicit && cfg.BaseStations.Count > 0;
        if (diskExplicit)
        {
            foreach (var bs in cfg.BaseStations)
            {
                primaryStations.Add(bs);
                seenKeys.Add(ConfigEditor.StationKey(bs.Mac, bs.IdHex, bs.Name));
            }
        }
        bool sawLegacyStation = false;
        if (liveStatus?.Stations is not null)
        {
            foreach (var s in liveStatus.Stations)
            {
                // Require complete BLE identity (valid MAC + protocol version) before materializing a station override.
                if (string.IsNullOrWhiteSpace(s.Mac) || !ConfigEditor.IsValidMac(s.Mac) || s.Version is not (1 or 2))
                {
                    sawLegacyStation = true;
                    continue;
                }
                var bs = new EditableBaseStation(
                    s.Name ?? s.Id ?? "Base Station",
                    s.Mac.Trim(),
                    s.Id ?? "00000000",
                    s.Version.Value,
                    s.Managed ?? true,
                    Channel: s.Channel);
                var stKey = ConfigEditor.StationKey(bs.Mac, bs.IdHex, bs.Name);
                if (seenKeys.Add(stKey))
                {
                    if (diskExplicit) extraLiveStations.Add(bs);
                    else primaryStations.Add(bs);
                }
                else if (!string.IsNullOrWhiteSpace(s.Channel))
                {
                    // Enrich matching disk station row with live/Steam channel metadata for display.
                    int matchIdx = primaryStations.FindIndex(p =>
                        string.Equals(ConfigEditor.StationKey(p.Mac, p.IdHex, p.Name), stKey, StringComparison.Ordinal));
                    if (matchIdx >= 0 && string.IsNullOrWhiteSpace(primaryStations[matchIdx].Channel))
                        primaryStations[matchIdx] = primaryStations[matchIdx] with { Channel = s.Channel };
                }
            }
        }

        hasLegacyStationsOnly = sawLegacyStation && primaryStations.Count == 0;
        stationItems.Clear();
        foreach (var bs in primaryStations)
        {
            stationItems.Add(new StationToggleItem(bs, FormatStationLabel(bs)));
        }
        extraStationItems.Clear();
        var addLabel = L10n.T("+ 添加到配置", "+ Add to config");
        foreach (var bs in extraLiveStations)
        {
            extraStationItems.Add(new ExtraStationItem(bs, FormatStationLabel(bs), addLabel));
        }
        ExtraStationsHint.Text = L10n.T(
            "以下在线基站不在当前自定义配置中（点击添加后才会写入配置）：",
            "Live stations not in your custom config (click Add to include):");
        ExtraStationsPanel.Visibility = extraStationItems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        CustomStationsBox.IsChecked = cfg.BaseStationsExplicit && stationItems.Count > 0;
        CustomStationsBox.IsEnabled = stationItems.Count > 0;
        StationsManageEmpty.Text = hasLegacyStationsOnly
            ? L10n.T("检测到旧版守护进程未上报基站 MAC/版本，请先重启更新守护进程后再自定义基站管理。",
                     "Legacy daemon did not report base-station MAC/version; restart/update the daemon before customizing stations.")
            : L10n.T("暂未发现基站；点击右侧「扫描附近基站」通过蓝牙搜索，或确认基站已通电。",
                     "No base stations listed yet; click Scan Nearby to discover via Bluetooth.");
        StationsManageEmpty.Visibility = stationItems.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        UpdateStationControlsVisual();
        UpdateBodyUnknownWarning();
    }

    private static string FormatStationLabel(EditableBaseStation bs)
    {
        var parts = new List<string> { bs.Name };
        if (bs.Version == 1) parts.Add(L10n.T("1.0 基站", "v1.0"));
        else if (bs.Version == 2) parts.Add(L10n.T("2.0 基站", "v2.0"));
        else parts.Add($"v{bs.Version}?");
        if (!string.IsNullOrWhiteSpace(bs.Channel))
            parts.Add(L10n.T($"通道 {bs.Channel}", $"Ch {bs.Channel}"));
        if (!string.IsNullOrWhiteSpace(bs.Mac))
            parts.Add(bs.Mac);
        return string.Join(" · ", parts);
    }

    private void UpdateBodyControlsEnabled()
    {
        bool custom = CustomBodyTrackersBox.IsChecked == true;
        BodyTrackersList.Opacity = custom ? 1.0 : 0.65;
        ExtraBodyTrackersBox.IsEnabled = custom;
        ExtraBodyLabel.Opacity = custom ? 1.0 : 0.6;
        UpdateBodyUnknownWarning();
    }

    private string ResolveEffectiveHeadTrackerSerial()
    {
        var explicitHead = ResolveHeadTrackerSerial();
        if (explicitHead.Length > 0) return explicitHead;
        return liveStatus?.Devices
            .FirstOrDefault(d => TextFormat.RoleKey(d.Role) == "head" && !string.IsNullOrWhiteSpace(d.Serial))
            ?.Serial?.Trim() ?? "";
    }

    private void UpdateBodyUnknownWarning()
    {
        var head = ResolveEffectiveHeadTrackerSerial();
        bool hasUncheckedNonHead = bodyTrackerItems.Any(i => !i.Selected && !string.Equals(i.Serial, head, StringComparison.Ordinal));
        bool show = CustomBodyTrackersBox.IsChecked == true && UnknownOffBox.IsChecked == true && hasUncheckedNonHead;
        BodyUnknownWarningPanel.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
    }

    private void UpdateStationControlsVisual()
    {
        bool custom = CustomStationsBox.IsChecked == true;
        StationsManageList.Opacity = custom ? 1.0 : 0.65;
        ExtraStationsPanel.Visibility = custom && extraStationItems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    private void OnAddExtraStation(object sender, RoutedEventArgs e)
    {
        if (sender is not Button { Tag: ExtraStationItem item }) return;
        extraStationItems.Remove(item);
        stationItems.Add(new StationToggleItem(item.Station, item.Label));
        CustomStationsBox.IsEnabled = stationItems.Count > 0;
        CustomStationsBox.IsChecked = true;
        StationsManageEmpty.Visibility = Visibility.Collapsed;
        UpdateStationControlsVisual();
    }

    private void OnHeadTrackerChanged(object sender, SelectionChangedEventArgs e)
    {
        if (initializing) return;
        var chosen = ResolveHeadTrackerSerial();
        if (chosen.Length > 0)
        {
            foreach (var item in bodyTrackerItems)
            {
                if (string.Equals(item.Serial, chosen, StringComparison.Ordinal))
                    item.Selected = false;
            }
        }
        UpdateBodyUnknownWarning();
    }

    private void OnUnknownOffToggled(object sender, RoutedEventArgs e)
    {
        if (!initializing) UpdateBodyUnknownWarning();
    }

    private void OnDisableUnknownOff(object sender, RoutedEventArgs e)
    {
        UnknownOffBox.IsChecked = false;
        UpdateBodyUnknownWarning();
    }

    private void OnCustomBodyToggled(object sender, RoutedEventArgs e)
    {
        if (!initializing) UpdateBodyControlsEnabled();
    }

    private void OnBodyTrackerItemClicked(object sender, RoutedEventArgs e)
    {
        if (!initializing && CustomBodyTrackersBox.IsChecked != true)
            CustomBodyTrackersBox.IsChecked = true;
        if (!initializing) UpdateBodyUnknownWarning();
    }

    private void OnCustomStationsToggled(object sender, RoutedEventArgs e)
    {
        if (!initializing) UpdateStationControlsVisual();
    }

    private void OnStationItemClicked(object sender, RoutedEventArgs e)
    {
        if (initializing) return;
        if (sender is CheckBox { DataContext: StationToggleItem item } && item.Station.DiskIndex is int idx)
            userEditedFields.Add($"base_stations[{idx}].managed");
        if (CustomStationsBox.IsChecked != true)
            CustomStationsBox.IsChecked = true;
    }

    private void OnStationIdChanged(object sender, TextChangedEventArgs e)
    {
        if (initializing) return;
        if (sender is not TextBox { DataContext: StationToggleItem item } tb) return;
        // Ignore WPF's initial binding realization (and programmatic auto-fill) when text matches last observed value.
        if (string.Equals(tb.Text, item.LastObservedIdInput, StringComparison.Ordinal)) return;
        item.LastObservedIdInput = tb.Text;
        if (item.Station.DiskIndex is int idx)
            userEditedFields.Add($"base_stations[{idx}].id_hex");
        if (CustomStationsBox.IsChecked != true)
            CustomStationsBox.IsChecked = true;
    }

    private async void OnScanStations(object sender, RoutedEventArgs e)
    {
        if (scanningStations || scanStationsAsync is null) return;
        scanningStations = true;
        ScanStationsButton.IsEnabled = false;
        ScanStationsButton.Content = L10n.T("扫描中…", "Scanning…");
        ScanStationsStatus.Text = L10n.T("正在通过 Windows 蓝牙扫描附近基站（约 3–4 秒）…", "Scanning nearby Lighthouse base stations via Bluetooth (~3–4 s)…");
        ScanStationsStatus.Visibility = Visibility.Visible;
        scanCts?.Cancel();
        scanCts?.Dispose();
        scanCts = new CancellationTokenSource();
        try
        {
            var res = await scanStationsAsync(scanCts.Token);
            if (!IsLoaded) return;
            if (!res.Ok)
            {
                ScanStationsStatus.Text = res.Message;
                return;
            }
            if (res.Stations.Count == 0)
            {
                ScanStationsStatus.Text = L10n.T(
                    "未扫描到附近基站，请确认电脑蓝牙已开启且基站已通电。",
                    "No nearby base stations found; ensure Windows Bluetooth is on and base stations are powered.");
                return;
            }
            bool explicitMode = CustomStationsBox.IsChecked == true;
            int added = 0;
            int availableToAdd = 0;
            int needsV1Id = 0;
            string addLabel = L10n.T("添加到配置", "Add to config");
            foreach (var found in res.Stations)
            {
                if (found.Version == 1 && (string.IsNullOrWhiteSpace(found.IdHex) || found.IdHex.All(c => c == '0')))
                    ++needsV1Id;
                var key = ConfigEditor.StationKey(found.Mac, found.IdHex, found.Name);
                var existing = stationItems.FirstOrDefault(s =>
                    string.Equals(ConfigEditor.StationKey(s.Station.Mac, s.Station.IdHex, s.Station.Name), key, StringComparison.Ordinal));
                if (existing is not null)
                {
                    var nextChannel = string.IsNullOrWhiteSpace(found.Channel) ? existing.Station.Channel : found.Channel;
                    var nextName = string.IsNullOrWhiteSpace(existing.Station.Name) ? found.Name : existing.Station.Name;
                    var preview = existing.Station with { Name = nextName, Channel = nextChannel };
                    existing.RefreshFromScan(found, FormatStationLabel(preview));
                    continue;
                }
                var extraIdx = -1;
                for (int i = 0; i < extraStationItems.Count; ++i)
                {
                    var x = extraStationItems[i];
                    if (string.Equals(ConfigEditor.StationKey(x.Station.Mac, x.Station.IdHex, x.Station.Name), key, StringComparison.Ordinal))
                    {
                        extraIdx = i;
                        break;
                    }
                }
                if (explicitMode)
                {
                    // In explicit mode, keep excluded discoveries in the opt-in "Add to config" list
                    // so clicking Scan never silently mutates the saved station list.
                    var updatedExtra = new ExtraStationItem(found, FormatStationLabel(found), addLabel);
                    if (extraIdx >= 0) extraStationItems[extraIdx] = updatedExtra;
                    else
                    {
                        extraStationItems.Add(updatedExtra);
                        ++availableToAdd;
                    }
                    continue;
                }
                if (extraIdx >= 0) extraStationItems.RemoveAt(extraIdx);
                stationItems.Add(new StationToggleItem(found, FormatStationLabel(found)));
                ++added;
            }
            CustomStationsBox.IsEnabled = stationItems.Count > 0;
            StationsManageEmpty.Visibility = stationItems.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            UpdateStationControlsVisual();
            ScanStationsStatus.Text = explicitMode
                ? L10n.T($"扫描完成：发现 {res.Stations.Count} 台基站" +
                         (availableToAdd > 0 ? $"，有 {availableToAdd} 台未在当前列表中，可点击下方“添加到配置”加入。" : "，已刷新现有基站通道信息。"),
                         $"Scan finished: found {res.Stations.Count} station(s)" +
                         (availableToAdd > 0 ? $"; {availableToAdd} excluded station(s) listed below under Add to config." : "; refreshed channel info."))
                : needsV1Id > 0
                    ? L10n.T($"扫描完成：发现 {res.Stations.Count} 台基站（新增 {added} 台）。有 {needsV1Id} 台 1.0 基站未自动匹配到 ID，请填入背面 8 位 ID 后勾选保存。",
                             $"Scan finished: found {res.Stations.Count} station(s) ({added} added). Enter the 8-hex back-label ID for {needsV1Id} V1 station(s) before enabling.")
                    : L10n.T($"扫描完成：发现 {res.Stations.Count} 台基站（新增 {added} 台），1.0/2.0 信息均已就绪，勾选保存即可生效。",
                             $"Scan finished: found {res.Stations.Count} station(s) ({added} added); ready to save.");
        }
        catch (OperationCanceledException) { }
        finally
        {
            scanningStations = false;
            if (IsLoaded)
            {
                ScanStationsButton.Content = L10n.T("扫描附近基站", "Scan Nearby");
                ScanStationsButton.IsEnabled = scanStationsAsync is not null && liveStatus?.NoBleOverride != true;
            }
        }
    }

    private string ResolveHeadTrackerSerial()
    {
        var raw = (HeadTrackerBox.SelectedItem as string ?? HeadTrackerBox.Text ?? "").Trim();
        if (raw.Length == 0 || string.Equals(raw, AutoHeadOption, StringComparison.Ordinal))
            return "";
        return raw;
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

        cfg.HeadTrackerSerial = ResolveHeadTrackerSerial();
        cfg.BodyTrackersExplicit = CustomBodyTrackersBox.IsChecked == true;
        if (cfg.BodyTrackersExplicit)
        {
            var body = bodyTrackerItems.Where(i => i.Selected).Select(i => i.Serial).ToList();
            if (!string.IsNullOrWhiteSpace(ExtraBodyTrackersBox.Text))
            {
                body.AddRange(ExtraBodyTrackersBox.Text.Split([',', ';', ' ', '\r', '\n'],
                    StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries));
            }
            cfg.BodyTrackerSerials = EditableConfig.NormalizeSerials(body, cfg.HeadTrackerSerial);
        }

        cfg.BaseStationsExplicit = CustomStationsBox.IsChecked == true && stationItems.Count > 0;
        if (cfg.BaseStationsExplicit)
        {
            cfg.BaseStations = stationItems.Select(s => s.ToConfig()).ToList();
        }

        // Carry forward any invalid disk field errors for fields the user did NOT explicitly edit in this session,
        // so rebuilding the form for an unrelated save never silently treats an untouched invalid field as corrected.
        // For base_stations, per-row controls clear only their exact property (e.g. base_stations[i].managed);
        // disabling CustomStationsBox removes the whole base_stations property so its sub-errors no longer apply.
        bool removingBaseStations = !cfg.BaseStationsExplicit && userEditedFields.Contains("base_stations");
        foreach (var kv in initialConfig.InvalidDiskFieldErrors)
        {
            bool edited = userEditedFields.Contains(kv.Key) ||
                          (removingBaseStations && kv.Key.StartsWith("base_stations", StringComparison.Ordinal));
            if (!edited)
                cfg.InvalidDiskFieldErrors[kv.Key] = kv.Value;
        }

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
            if (changed)
            {
                var prevBaseline = initialConfig;
                var saveRes = ConfigEditor.SaveCommitted(configPath, cfg, baseline: prevBaseline);
                SavedConfigSha256 = saveRes.Sha256;
                var committed = saveRes.Committed;
                configPersisted = true;
                ConfigChanged = true;
                RequiresRestart = RequiresRestart || committed.RequiresRestartComparedTo(prevBaseline);
                NewStatusPort = committed.StatusPort;
                StatusPortChanged = StatusPortChanged || committed.StatusPort != initialStatusPort;
                // Advance BOTH baseline and form controls to the exact committed bytes so retrying after
                // a StartupRegistration error neither overwrites merged external edits nor self-conflicts.
                initialConfig = committed;
                ApplyConfigToControls(committed);
            }
        }
        catch (Exception ex)
        {
            ShowValidation(L10n.T($"保存配置失败：{ex.Message}", $"Failed to save settings: {ex.Message}"));
            return;
        }
        try
        {
            if (!string.IsNullOrWhiteSpace(exePath))
                StartupRegistration.SetEnabled(exePath, StartWithWindowsBox.IsChecked == true);
        }
        catch (Exception ex)
        {
            ShowValidation(configPersisted
                ? L10n.T($"配置已保存，但更新开机自启失败：{ex.Message}（可重试保存，或点击取消直接应用已保存配置）",
                         $"Config saved, but updating Windows startup failed: {ex.Message} (retry Save or Cancel to apply the saved config)")
                : L10n.T($"更新开机自启失败：{ex.Message}", $"Failed to update Windows startup: {ex.Message}"));
            return;
        }
        Saved = true;
        if (!ConfigChanged)
        {
            NewStatusPort = cfg.StatusPort;
            StatusPortChanged = cfg.StatusPort != initialStatusPort;
        }
        DialogResult = true;
        Close();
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
