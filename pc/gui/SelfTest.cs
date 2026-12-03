using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using Microsoft.Win32;
using Drawing = System.Drawing;
using Ellipse = System.Windows.Shapes.Ellipse;

namespace PicoIndexBridgeGui;

internal static class SelfTest
{
    private const string Fixture = """
        {
          "pid": 4567, "uptime_sec": 8627, "loop_hz": 120, "tx_hz": "120.0",
          "steamvr_running": false, "vrserver_running": false, "vrmonitor_running": false,
          "lh_active": 1, "openvr_active": false, "observer_active": false, "hand_suppressed": false,
          "focus_state": "system_ui", "steamvr_takeover": "Idle",
          "hmd_reachable": true, "hmd_6dof": true, "headset_ip": "192.0.2.25",
          "virtual_active": true, "active_mask": 3, "phys_pico_mask": 0,
          "align": {
            "locked": true, "pos_err_mm": 0.6, "rot_err_deg": 0.17,
            "hmd_scale": 1.0034, "mount_valid": true, "pair_mode": "interp",
            "pair_dt_ms": 0.2, "reject_count": 2, "relocal_count": 1
          },
          "power": {
            "bs_state": "grace_countdown", "bs_state_code": 2, "no_pose_sec": 63,
            "no_pose_grace_sec": 60, "bs_grace_remaining_sec": 177, "bs_sleep_grace_sec": 180, "last_reason": "no-pose"
          },
          "base_stations": [
            {"name":"HTC BS 演示 01","mac":"02:00:00:00:00:01","id_hex":"11223344","version":1,"managed":true,"awake":true,"last_ok":true},
            {"name":"HTC BS 演示 02","mac":"02:00:00:00:00:02","id_hex":"55667788","version":2,"managed":true,"awake":false,"last_ok":false}
          ],
          "devices": [
            {"role":"head_tracker","serial":"LHR-00000001","connected":false,"tracking":false,"battery_pct":95,"charging":false},
            {"role":"left_controller","serial":"LHR-00000002","connected":true,"tracking":true,"battery_pct":88,"charging":true},
            {"role":"right_controller","serial":"LHR-00000003","connected":true,"tracking":true,"battery_pct":72,"charging":false},
            {"role":"body_tracker","serial":"LHR-00000004","connected":true,"tracking":false,"battery_pct":18,"charging":false}
          ],
          "logs": ["22:00:01 [STAT] 跟踪已锁定", "22:00:02 [BLE] 基站 01 已响应"]
        }
        """;

    public static int Run(string? report)
    {
        var results = new List<string>();
        try
        {
            L10n.ForceChinese = true;
            var full = Parse(Fixture);
            Require(full.Pid == 4567 && full.Uptime == 8627 && full.LoopHz == 120 && full.TxHz == 120 &&
                full.SteamVr == false && full.VrServer == false && full.VrMonitor == false && full.Lighthouse == true &&
                full.OpenVrActive == false && full.ObserverActive == false && full.HandSuppressed == false &&
                full.FocusState == "system_ui" && full.SteamVrTakeover == "Idle" &&
                full.HmdReachable == true && full.Hmd6Dof == true && full.HeadsetIp == "192.0.2.25" &&
                full.VirtualActive == true && full.ActiveMask == 3 && full.PhysicalMask == 0, "status fields");
            Require(full.Align == new Alignment(true, 0.6, 0.17, 1.0034, true, "interp", 0.2, 2, 1), "alignment fields");
            Require(full.Power == new PowerState("grace_countdown", 2, 63, 60, 177, 180, "no-pose"), "power fields");
            Require(full.Stations[0] == new BaseStation("HTC BS 演示 01", "11223344", true, true, true, "02:00:00:00:00:01", 1) &&
                full.Stations[1].LastOk == false && full.Stations[1].Version == 2, "station fields");
            Require(full.Devices[1] == new Device("left_controller", "LHR-00000002", true, true, 88, true) &&
                full.Devices[2].Battery == 72 && full.Logs.Length == 2, "device fields and logs");
            var partial = Parse("""
                {"pid":"broken", "loop_hz":"NaN", "align":[], "power":null, "base_stations":[null,{"awake":"false"}],
                 "devices":[false, {"battery_pct":127,"connected":null}], "logs":[42,"ok",null]}
                """);
            Require(partial.Pid is null && partial.LoopHz is null && partial.Align.PairTime is null &&
                partial.Power.State is null && partial.Stations.Single().Awake == false &&
                partial.Devices.Single().Battery is null && partial.Logs.Single() == "ok", "partial JSON");
            Require(Parse("{}").Devices.Length == 0, "empty object");
            var history = Enumerable.Range(1, 101).Select(n => $"00:00:00 log {n}").ToArray();
            var limited = Parse(JsonSerializer.Serialize(new { logs = history }));
            Require(limited.Logs.Length == 80 && limited.Logs[0] == history[21] && limited.Logs[^1] == history[^1], "trailing logs");
            Require(DaemonApi.ParsePort("""{"status_port":30900}""") == 30900 &&
                DaemonApi.ParsePort("""{"status_port":"30901"}""") == 30901 &&
                DaemonApi.ParsePort("""{"status_port":65536}""") == 29756 &&
                DaemonApi.ParsePort("invalid") == 29756, "port defaults");
            results.Add("PASS: full/missing/invalid JSON fields, port defaults, 80-log truncation.");

            var idle = full with { VirtualActive = false };
            var handoff = idle with { SteamVr = true };
            var headsetOffline = idle with { HmdReachable = false };
            (BridgeStatus? State, VisualStatus Health, LinkMode Mode, uint Color, string PreviewLabel)[] samples =
            [
                (full, VisualStatus.From(full, true, false), LinkMode.Active, 0x6FA07A, "Active"),
                (handoff, VisualStatus.From(handoff, true, false), LinkMode.Handoff, 0xA98BC6, "SteamVR"),
                (idle, VisualStatus.From(idle, true, false), LinkMode.Idle, 0x8DA5BA, "Idle"),
                (null, VisualStatus.From(null, false, true), LinkMode.Loading, 0xD6CFC3, "Loading"),
                (headsetOffline, VisualStatus.From(headsetOffline, true, false), LinkMode.HeadsetOffline, 0xD9A05B, "Warning"),
                (null, VisualStatus.From(null, false, false), LinkMode.Offline, 0xD96B5B, "Offline"),
                (null, VisualStatus.From(null, true, false), LinkMode.ApiUnavailable, 0xD9A05B, "")
            ];
            var health = samples[0].Health;
            Require(health.Tooltip(full).Contains("左 88% 右 72%"), "status tooltip");
            foreach (var sample in samples)
            {
                Require(sample.Health.Mode == sample.Mode && sample.Health.Color == sample.Color, $"palette for {sample.Mode}");
                using var bitmap = TrayIcon.Render(sample.Health.Color, 32);
                int argb = unchecked((int)(0xFF000000 | sample.Color));
                int lamp = bitmap.GetPixel(22, 22).ToArgb();
                // Match the stroke across nearby pixels rather than pinning the antialiased edge to one sample.
                Require(lamp == argb && Enumerable.Range(0, 4).Any(y => bitmap.GetPixel(15, y).ToArgb() == argb),
                    $"tray lamp and rim for {sample.Mode}: lamp #{lamp:X8}, rim " +
                    string.Join(", ", Enumerable.Range(0, 4).Select(y => $"#{bitmap.GetPixel(15, y).ToArgb():X8}")));
            }
            if (report is not null)
                SaveTrayPreview(Path.ChangeExtension(report, ".tray.png"),
                    samples.Where(s => s.PreviewLabel != "").Select(s => (s.Health.Color, s.PreviewLabel)).ToArray());
            results.Add("PASS: all status colors, tray lamp and rim; 16 / 24 / 32 px preview on dark and light.");
            using (var icon = TrayIcon.Draw(health.Color))
                Require(!icon.IsInvalid && !icon.IsClosed, "owned native tray icon");
            Require(Marshal.SizeOf<TrayIcon.NotificationData>() == (IntPtr.Size == 8 ? 976 : 956),
                "NOTIFYICONDATAW layout");
            bool hide = false;
            using (var tray = new TrayIcon(() => { }, () => hide = true, () => []))
            {
                IntPtr owner = tray.Handle;
                Require(owner != IntPtr.Zero && !IsWindowVisible(owner), "hidden native tray message window");
                SendMessage(owner, 0x0010, 0, 0);
                Require(hide && IsWindow(owner), "tray WM_CLOSE hides instead of destroying the owner");
            }
            results.Add("PASS: native tray window, owned icon, Win32 layout and tooltip.");

            ExerciseHttpAsync().GetAwaiter().GetResult();
            results.Add("PASS: mocked GET /api/status and all three POST routes; HTTP and JSON failure handling.");

            var window = new MainWindow { AllowClose = true, ShowInTaskbar = false };
            try
            {
                var handle = new WindowInteropHelper(window).EnsureHandle();
                Require(handle != IntPtr.Zero && !window.IsVisible, "hidden native window");
                Require(AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(handle), new IntPtr(-4)),
                    "PerMonitorV2 window DPI context");
                foreach (var sample in samples)
                {
                    window.RenderStatus(sample.State, sample.Health);
                    CheckDot((Ellipse)window.FindName("HealthDot"), 14, Palette.Brush(sample.Color).Color);
                }
                window.RenderStatus(full, health);
                window.SetControls(true, false, true, false);
                Require(Label(window, "HealthText") == "原生接管中" && Label(window, "LoopRate") == "120.0 Hz" &&
                    Label(window, "PowerPolicy").Contains("60 秒 + 基站休眠宽限 180 秒") &&
                    Label(window, "BasePower").Contains("177 秒"), "rendered labels");
                Require(((ItemsControl)window.FindName("Devices")).Items.Count == 4 &&
                    ((ItemsControl)window.FindName("Stations")).Items.Count == 2, "rendered device lists");
                var root = (FrameworkElement)window.Content;
                CheckLayout(root, window, 1000, true);
                CheckCardDots(window, "Devices", Palette.Neutral, Palette.Good, Palette.Good, Palette.Warn);
                CheckCardDots(window, "Stations", Palette.Good, Palette.Warn);
                results.Add("PASS: 14 DIP badge and 11 DIP device / station lamps use the shared palette.");
                var expander = (Expander)window.FindName("LogPanel");
                expander.IsExpanded = true;
                Require(((TextBox)window.FindName("LogText")).Text.Contains("22:00:02") &&
                    ((Button)window.FindName("CopyButton")).IsEnabled &&
                    ((Button)window.FindName("ExportDiagnosticsButton")).IsEnabled, "expanded logs and diagnostics button");
                expander.IsExpanded = false;
                window.ShowUpdateBanner("v9.9.9", "https://github.com/WolalaQAQ/PicoIndexBridge/releases/tag/v9.9.9");
                Require(((Border)window.FindName("UpdateBanner")).Visibility == Visibility.Visible &&
                    Label(window, "UpdateBannerText").Contains("v9.9.9"), "update banner show");
                window.HideUpdateBanner();
                Require(((Border)window.FindName("UpdateBanner")).Visibility == Visibility.Collapsed, "update banner hide");
                var narrow = CheckLayout(root, window, 520, false);
                if (report is not null)
                {
                    SavePng(narrow, Path.ChangeExtension(report, ".narrow.png"));
                    SavePng(CheckLayout(root, window, 1000, true), Path.ChangeExtension(report, ".png"));
                }
                window.RenderStatus(null, VisualStatus.From(null, false, false));
                window.SetControls(false, true, true, false);
                Require(Label(window, "HealthText") == "守护进程未运行" &&
                    ((Button)window.FindName("StartButton")).Visibility == Visibility.Visible, "offline labels");

                var uncalibrated = idle with { Align = idle.Align with { MountValid = false, MountSource = "none", SpaceCalUncalibrated = false } };
                window.RenderStatus(uncalibrated, VisualStatus.From(uncalibrated, true, false));
                Require(Label(window, "HealthText") == "待标定" &&
                    Label(window, "HealthDetail").Contains("SpaceSync / SpaceCalibrator"), "uncalibrated badge");
                CheckDot((Ellipse)window.FindName("HealthDot"), 14, Palette.Brush(Palette.Warning).Color);

                var legacyUncal = idle with { Align = idle.Align with { MountValid = false, MountSource = null, SpaceCalUncalibrated = null } };
                window.RenderStatus(legacyUncal, VisualStatus.From(legacyUncal, true, false));
                Require(!Label(window, "HealthDetail").Contains("SpaceCalibrator"), "legacy daemon neutral uncalibrated text");

                var spaceCalUncal = idle with { Align = idle.Align with { MountValid = false, MountSource = "none", SpaceCalUncalibrated = true } };
                window.RenderStatus(spaceCalUncal, VisualStatus.From(spaceCalUncal, true, false));
                Require(Label(window, "HealthText") == "待标定" &&
                    Label(window, "HealthDetail").Contains("关闭 Lock relative transform") &&
                    Label(window, "Mount").Contains("SpaceCalibrator"), "SpaceCalibrator uncalibrated guidance");

                var spaceCalOk = idle with { Align = idle.Align with { MountValid = true, MountSource = "spacecalibrator", SpaceCalUncalibrated = false } };
                window.RenderStatus(spaceCalOk, VisualStatus.From(spaceCalOk, true, false));
                Require(Label(window, "Mount").Contains("SpaceCalibrator"), "SpaceCalibrator mount source label");

                window.RenderStatus(idle, VisualStatus.From(idle, true, false));
                Require(Label(window, "HealthText") == "待机在线", "uncalibrated to idle badge update");
                CheckDot((Ellipse)window.FindName("HealthDot"), 14, Palette.Brush(Palette.Idle).Color);

                var svrState = handoff with { OpenVrActive = true, ObserverActive = true, HandSuppressed = true, FocusState = "app", SteamVrTakeover = "ClientMenu" };
                window.RenderStatus(svrState, VisualStatus.From(svrState, true, false));
                Require(Label(window, "ObserverTakeover").Contains("观察驱动在线") &&
                    Label(window, "FocusHand").Contains("应用内") &&
                    Label(window, "FocusHand").Contains("手追压制中"), "Chinese observer/focus labels");

                L10n.ForceChinese = false;
                window.ApplyLanguage();
                window.RenderStatus(svrState, VisualStatus.From(svrState, true, false));
                Require(window.Title.Contains("Status") &&
                    Label(window, "HealthText") == "SteamVR Handoff" &&
                    Label(window, "ObserverTakeover").Contains("Observer Online") &&
                    Label(window, "FocusHand").Contains("Hands Suppressed") &&
                    VisualStatus.From(full, true, false).Tooltip(full).Contains("L 88% R 72%"), "English localization");
            }
            finally
            {
                L10n.ForceChinese = null;
                window.Close();
            }
            Require(TrayLog.LogDirectory.EndsWith(Path.Combine("PicoIndexBridge", "logs"), StringComparison.OrdinalIgnoreCase),
                "clean PicoIndexBridge log directory");
            const string testRunKey = @"Software\PicoIndexBridge.SelfTest";
            try
            {
                var fakeExe = Path.Combine(Path.GetTempPath(), "pib_gui_selftest.exe");
                StartupRegistration.SetEnabled(fakeExe, true, testRunKey);
                Require(StartupRegistration.IsEnabled(fakeExe, testRunKey), "startup enable");
                StartupRegistration.SetEnabled(fakeExe, false, testRunKey);
                Require(!StartupRegistration.IsEnabled(fakeExe, testRunKey), "startup disable");
            }
            finally { Registry.CurrentUser.DeleteSubKeyTree(testRunKey, throwOnMissingSubKey: false); }

            var tempCfgPath = Path.Combine(Path.GetTempPath(), $"pib_selftest_cfg_{Environment.ProcessId}.json");
            try
            {
                File.WriteAllText(tempCfgPath, """
                    {
                      "headset_ip": "192.0.2.10",
                      "token_hex": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                      "suppress_hand_tracking": false,
                      "steamvr_suppress_hand_tracking": true,
                      "knuckles_putdown_sec": 1.0,
                      "mount": { "hmd_scale": 1.0034 },
                      "left_aim_offset": { "yaw_deg": 4.2 }
                    }
                    """);
                var loaded = ConfigEditor.Load(tempCfgPath);
                Require(loaded.HeadsetIp == "192.0.2.10" && loaded.SteamvrSuppressHandTracking &&
                    !loaded.SuppressHandTracking && loaded.KnucklesPutdownSec == 1.0, "config load");
                loaded.HeadsetIp = "";
                loaded.KnucklesPutdownSec = 0.8;
                loaded.NoPoseGraceSec = 45;
                ConfigEditor.Save(tempCfgPath, loaded);
                var reloaded = ConfigEditor.Load(tempCfgPath);
                Require(reloaded.HeadsetIp == "" && Math.Abs(reloaded.KnucklesPutdownSec - 0.8) < 1e-6 &&
                    reloaded.NoPoseGraceSec == 45, "config roundtrip");
                Require(loaded.RequiresRestartComparedTo(ConfigEditor.Load(tempCfgPath)) == false, "same network config needs no restart");
                var netChanged = ConfigEditor.Load(tempCfgPath);
                netChanged.HeadsetPort = 29799;
                Require(netChanged.RequiresRestartComparedTo(reloaded), "port change requires restart");

                // Device roles and base station management round-trip + unknown station field preservation + auto-discovery removal
                reloaded.HeadTrackerSerial = "LHR-00000001";
                reloaded.BodyTrackersExplicit = true;
                reloaded.BodyTrackerSerials = ["LHR-00000004", "LHR-00000001"]; // head serial must be stripped
                reloaded.BaseStationsExplicit = true;
                reloaded.BaseStations = [
                    new("HTC BS 01", "02:00:00:00:00:01", "11223344", 1, true,
                        System.Text.Json.Nodes.JsonNode.Parse("""{"custom_note":"keep-me"}""")!.AsObject()),
                    new("LHB-02", "02:00:00:00:00:02", "55667788", 2, false)
                ];
                Require(!reloaded.RequiresRestartComparedTo(loaded), "role & station changes hot-reload without restart");
                ConfigEditor.Save(tempCfgPath, reloaded);
                var reloaded2 = ConfigEditor.Load(tempCfgPath);
                Require(reloaded2.HeadTrackerSerial == "LHR-00000001" && reloaded2.BodyTrackersExplicit &&
                    reloaded2.BodyTrackerSerials.SequenceEqual(["LHR-00000004"]) &&
                    reloaded2.BaseStationsExplicit && reloaded2.BaseStations.Count == 2 &&
                    reloaded2.BaseStations[1].Version == 2 && !reloaded2.BaseStations[1].Managed,
                    "device roles & base station roundtrip");
                // Saving an unrelated setting must preserve both existing AND fresher on-disk per-station metadata
                reloaded2.SendHz = 90;
                var fresherJson = File.ReadAllText(tempCfgPath).Replace("keep-me", "updated-on-disk");
                File.WriteAllText(tempCfgPath, fresherJson);
                var savedSha = ConfigEditor.Save(tempCfgPath, reloaded2);
                Require(savedSha == ConfigEditor.ComputeBytesSha256(File.ReadAllBytes(tempCfgPath)),
                    "Save returns exact SHA-256 of written bytes");
                using (var doc = JsonDocument.Parse(File.ReadAllText(tempCfgPath)))
                {
                    Require(doc.RootElement.GetProperty("base_stations")[0].GetProperty("custom_note").GetString() == "updated-on-disk",
                        "preserve latest on-disk per-station JSON metadata");
                }
                // Reject empty MAC, managed HTC v1 with zero id_hex, and unsupported protocol version
                var badStation = ConfigEditor.Load(tempCfgPath);
                badStation.BaseStations = [new("Broken BS", "", "11223344", 1, true)];
                Require(ConfigEditor.Validate(badStation) is not null, "reject empty station MAC");
                var badV1Id = ConfigEditor.Load(tempCfgPath);
                badV1Id.BaseStations = [new("V1 No Id", "02:00:00:00:00:01", "00000000", 1, true)];
                Require(ConfigEditor.Validate(badV1Id) is not null, "reject managed HTC v1 station with zero id_hex");
                var badV2Id = ConfigEditor.Load(tempCfgPath);
                badV2Id.BaseStations = [new("V2 Bad Id", "02:00:00:00:00:01", "12zz34", 2, true)];
                Require(ConfigEditor.Validate(badV2Id) is not null, "reject invalid id_hex on v2 station too");
                var dupMac = ConfigEditor.Load(tempCfgPath);
                dupMac.BaseStations = [
                    new("Dup A", "02:00:00:00:00:01", "00000000", 2, false),
                    new("Dup B", "020000000001", "00000000", 2, true)
                ];
                Require(ConfigEditor.Validate(dupMac) is not null, "reject duplicate normalized station MACs");
                var prefixedV1 = ConfigEditor.Load(tempCfgPath);
                prefixedV1.BaseStations = [new("V1 Prefix", "02:00:00:00:00:01", "0x12345678", 1, true)];
                Require(ConfigEditor.Validate(prefixedV1) is null, "accept 0x-prefixed hex32 id_hex");
                var wsV2 = ConfigEditor.Load(tempCfgPath);
                wsV2.BaseStations = [new("V2 WS", "02:00:00:00:00:02", "   ", 2, true)];
                Require(ConfigEditor.Validate(wsV2) is null, "accept whitespace optional id_hex on v2");
                var wsPath = tempCfgPath + ".ws.json";
                try
                {
                    ConfigEditor.Save(wsPath, wsV2);
                    using var wsDoc = JsonDocument.Parse(File.ReadAllText(wsPath));
                    Require(wsDoc.RootElement.GetProperty("base_stations")[0].GetProperty("id_hex").GetString() == "",
                        "canonicalize whitespace-only optional id_hex to empty string on save");
                }
                finally { if (File.Exists(wsPath)) File.Delete(wsPath); }

                // Unrelated save (updateHeadTracker/updateBodyTrackers/updateBaseStations: false) must preserve concurrent disk edits;
                // intentional edits with conflict check enabled detect concurrent disk modifications.
                var loadedBeforeDiskEdit = ConfigEditor.Load(tempCfgPath);
                var editedOnDisk = ConfigEditor.Load(tempCfgPath);
                editedOnDisk.HeadTrackerSerial = "LHR-DISK-HEAD";
                editedOnDisk.BodyTrackersExplicit = true;
                editedOnDisk.BodyTrackerSerials = ["LHR-DISK-BODY"];
                editedOnDisk.BaseStations = [editedOnDisk.BaseStations[0] with { Managed = false }]; // B removed, A disabled on disk
                ConfigEditor.Save(tempCfgPath, editedOnDisk, updateBaseStations: true, updateHeadTracker: true, updateBodyTrackers: true);
                loadedBeforeDiskEdit.SendHz = 120;
                ConfigEditor.Save(tempCfgPath, loadedBeforeDiskEdit,
                    updateBaseStations: false, updateHeadTracker: false, updateBodyTrackers: false);
                var afterUnrelatedSave = ConfigEditor.Load(tempCfgPath);
                Require(afterUnrelatedSave.SendHz == 120 &&
                    afterUnrelatedSave.HeadTrackerSerial == "LHR-DISK-HEAD" &&
                    afterUnrelatedSave.BodyTrackerSerials.SequenceEqual(["LHR-DISK-BODY"]) &&
                    afterUnrelatedSave.BaseStations.Count == 1 &&
                    !afterUnrelatedSave.BaseStations[0].Managed,
                    "unrelated save preserves concurrent on-disk head, body, and station edits");
                bool stationConflictCaught = false;
                try
                {
                    ConfigEditor.Save(tempCfgPath, loadedBeforeDiskEdit, updateBaseStations: true,
                        expectedDiskBaseStationsRawJson: loadedBeforeDiskEdit.InitialBaseStationsRawJson,
                        checkStationConflict: true);
                }
                catch (IOException) { stationConflictCaught = true; }
                Require(stationConflictCaught, "intentional station edit detects concurrent disk conflict");
                bool headConflictCaught = false;
                try
                {
                    ConfigEditor.Save(tempCfgPath, loadedBeforeDiskEdit, updateBaseStations: false,
                        updateHeadTracker: true, expectedDiskHeadTrackerRaw: loadedBeforeDiskEdit.InitialHeadTrackerRaw,
                        checkHeadConflict: true, updateBodyTrackers: false);
                }
                catch (IOException) { headConflictCaught = true; }
                Require(headConflictCaught, "intentional head tracker edit detects concurrent disk conflict");

                // Baseline per-field scalar diff: editing only BodyTrackerSerials must NOT revert concurrent disk edits to enable_ble_power/token_hex;
                // editing the SAME scalar field concurrently raises IOException conflict.
                var dialogBaseline = ConfigEditor.Load(tempCfgPath);
                var dialogEdited = ConfigEditor.Load(tempCfgPath);
                var externalEdit = ConfigEditor.Load(tempCfgPath);
                const string rotatedToken = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
                externalEdit.EnableBlePower = false;
                externalEdit.TokenHex = rotatedToken;
                ConfigEditor.Save(tempCfgPath, externalEdit);
                dialogEdited.BodyTrackersExplicit = true;
                dialogEdited.BodyTrackerSerials = ["LHR-NEW-BODY"];
                ConfigEditor.Save(tempCfgPath, dialogEdited, baseline: dialogBaseline);
                var afterScalarPreserve = ConfigEditor.Load(tempCfgPath);
                Require(!afterScalarPreserve.EnableBlePower && afterScalarPreserve.TokenHex == rotatedToken &&
                    afterScalarPreserve.BodyTrackerSerials.SequenceEqual(["LHR-NEW-BODY"]),
                    "baseline diff save preserves concurrent disk edits to unrelated scalars");
                bool scalarConflictCaught = false;
                try
                {
                    var conflictBaseline = ConfigEditor.Load(tempCfgPath);
                    var conflictEdited = ConfigEditor.Load(tempCfgPath);
                    var extAgain = ConfigEditor.Load(tempCfgPath);
                    extAgain.SendHz = 90;
                    ConfigEditor.Save(tempCfgPath, extAgain);
                    conflictEdited.SendHz = 144;
                    ConfigEditor.Save(tempCfgPath, conflictEdited, baseline: conflictBaseline);
                }
                catch (IOException) { scalarConflictCaught = true; }
                Require(scalarConflictCaught, "baseline diff save detects concurrent conflict on edited scalar");

                // Deleting an existing config file while Settings is open must be treated as a conflict (leave it absent!)
                var delPath = tempCfgPath + ".deleted.json";
                File.Copy(tempCfgPath, delPath, overwrite: true);
                try
                {
                    var delBaseline = ConfigEditor.Load(delPath);
                    var delEdited = ConfigEditor.Load(delPath);
                    delEdited.SendHz = 144;
                    File.Delete(delPath);
                    bool deletedConflictCaught = false;
                    try { ConfigEditor.Save(delPath, delEdited, baseline: delBaseline); }
                    catch (IOException) { deletedConflictCaught = true; }
                    Require(deletedConflictCaught && !File.Exists(delPath),
                        "baseline diff save refuses to recreate an externally deleted config file");
                }
                finally { if (File.Exists(delPath)) File.Delete(delPath); }

                // Concurrent write AFTER read and BEFORE File.Move commit must abort instead of losing the external edit
                var racePath = tempCfgPath + ".race.json";
                File.Copy(tempCfgPath, racePath, overwrite: true);
                try
                {
                    var raceBaseline = ConfigEditor.Load(racePath);
                    var raceEdited = ConfigEditor.Load(racePath);
                    raceEdited.SendHz = 144;
                    bool raceCaught = false;
                    try
                    {
                        ConfigEditor.SaveCommitted(racePath, raceEdited, baseline: raceBaseline, beforeCommitHook: () =>
                        {
                            // Simulate an uncooperating external editor disabling BLE right before commit
                            var text = File.ReadAllText(racePath, System.Text.Encoding.UTF8).Replace("\"enable_ble_power\": true", "\"enable_ble_power\": false");
                            File.WriteAllText(racePath, text + "\n", System.Text.Encoding.UTF8);
                        });
                    }
                    catch (IOException) { raceCaught = true; }
                    Require(raceCaught && !ConfigEditor.Load(racePath).EnableBlePower,
                        "SaveCommitted detects mid-save external write and preserves it");

                    // Post-precheck external write + post-replace newer external write:
                    // displaced backup must be retained on disk with the displaced edit, AND newer edit must NOT be overwritten!
                    var replaceRacePath = tempCfgPath + ".replacrace.json";
                    File.Copy(tempCfgPath, replaceRacePath, overwrite: true);
                    string? preservedBackup = null;
                    try
                    {
                        var rrBaseline = ConfigEditor.Load(replaceRacePath);
                        var rrEdited = ConfigEditor.Load(replaceRacePath);
                        rrEdited.SendHz = 144;
                        string? conflictMsg = null;
                        try
                        {
                            ConfigEditor.SaveCommitted(
                                replaceRacePath, rrEdited, baseline: rrBaseline,
                                beforeReplaceHook: () =>
                                {
                                    // External Edit A arrives AFTER pre-check hash and BEFORE File.Replace
                                    var t = File.ReadAllText(replaceRacePath, System.Text.Encoding.UTF8)
                                        .Replace("\"enable_ble_power\": true", "\"enable_ble_power\": false");
                                    File.WriteAllText(replaceRacePath, t, System.Text.Encoding.UTF8);
                                },
                                afterReplaceHook: () =>
                                {
                                    // External Edit B arrives AFTER File.Replace; must NOT be clobbered by rollback
                                    var t = File.ReadAllText(replaceRacePath, System.Text.Encoding.UTF8)
                                        .Replace("\"send_hz\": 144", "\"send_hz\": 60");
                                    File.WriteAllText(replaceRacePath, t, System.Text.Encoding.UTF8);
                                });
                        }
                        catch (IOException ex) { conflictMsg = ex.Message; }
                        var baks = Directory.GetFiles(Path.GetDirectoryName(replaceRacePath)!, $".{Path.GetFileName(replaceRacePath)}.*.bak");
                        preservedBackup = baks.FirstOrDefault();
                        Require(conflictMsg is not null && preservedBackup is not null &&
                                conflictMsg.Contains(Path.GetFileName(preservedBackup), StringComparison.Ordinal) &&
                                !ConfigEditor.Load(preservedBackup).EnableBlePower &&
                                ConfigEditor.Load(replaceRacePath).SendHz == 60,
                            "SaveCommitted preserves displaced backup and avoids overwriting newer concurrent edit");
                    }
                    finally
                    {
                        if (File.Exists(replaceRacePath)) File.Delete(replaceRacePath);
                        if (preservedBackup is not null && File.Exists(preservedBackup)) File.Delete(preservedBackup);
                    }

                    // Verify native 52-byte BY_HANDLE_FILE_INFORMATION struct size, distinct volumes, fail-closed AreSameFile, and IsSafeLocalPath
                    Require(System.Runtime.InteropServices.Marshal.SizeOf<DaemonFiles.ByHandleFileInformation>() == 52,
                        "BY_HANDLE_FILE_INFORMATION matches 52-byte Win32 layout");
                    if (Directory.Exists(@"C:\") && Directory.Exists(@"D:\"))
                        Require(!DaemonFiles.AreSameFile(@"C:\", @"D:\", requireIdentity: true),
                            "AreSameFile distinguishes distinct volumes C:\\ vs D:\\");
                    Require(DaemonFiles.AreSameFile(racePath, racePath.ToUpperInvariant(), requireIdentity: true),
                        "AreSameFile matches same existing file");
                    Require(!DaemonFiles.AreSameFile(racePath, tempCfgPath, requireIdentity: true),
                        "AreSameFile distinguishes different files on same volume");
                    var nonexistent = Path.Combine(Path.GetTempPath(), $"pib_missing_{Guid.NewGuid():N}.json");
                    Require(!DaemonFiles.AreSameFile(nonexistent, nonexistent, requireIdentity: true),
                        "AreSameFile fails closed with requireIdentity=true for nonexistent files");
                    Require(DaemonFiles.IsSafeLocalPath(racePath, requireExisting: true),
                        "IsSafeLocalPath accepts existing local file");
                    Require(!DaemonFiles.IsSafeLocalPath(@"\\server\share\pib_config.json") &&
                            !DaemonFiles.IsSafeLocalPath("//server/share/pib_config.json") &&
                            !DaemonFiles.IsSafeLocalPath(@"\\?\UNC\server\share\pib_config.json") &&
                            !DaemonFiles.IsSafeLocalPath("pib_config.json") &&
                            !DaemonFiles.IsSafeLocalPath(nonexistent, requireExisting: true),
                        "IsSafeLocalPath rejects UNC, relative, and missing paths when requireExisting=true");
                    // Non-object JSON root replacing an existing config on disk must be rejected (never overwritten with {})
                    var arrayPath = tempCfgPath + ".array.json";
                    File.Copy(tempCfgPath, arrayPath, overwrite: true);
                    try
                    {
                        var arrBaseline = ConfigEditor.Load(arrayPath);
                        var arrEdited = ConfigEditor.Load(arrayPath);
                        arrEdited.SendHz = 144;
                        const string rawArray = "[1,2,3]";
                        File.WriteAllText(arrayPath, rawArray, new System.Text.UTF8Encoding(false));
                        bool saveRejected = false;
                        try { ConfigEditor.SaveCommitted(arrayPath, arrEdited, baseline: arrBaseline); }
                        catch (IOException) { saveRejected = true; }
                        bool loadRejected = false;
                        try { _ = ConfigEditor.Load(arrayPath); }
                        catch (IOException) { loadRejected = true; }
                        Require(saveRejected && loadRejected && File.ReadAllText(arrayPath, System.Text.Encoding.UTF8) == rawArray,
                            "ConfigEditor rejects non-object JSON root on load/save and leaves [1,2,3] byte-for-byte intact");
                    }
                    finally { if (File.Exists(arrayPath)) File.Delete(arrayPath); }

                    // Verify single-handle NtCreateFile relative traversal (regular local file + local directory junction)
                    Require(DaemonFiles.TryOpenSafeLocalReadStream(racePath, out var verifiedStream, out _) && verifiedStream is not null,
                        "TryOpenSafeLocalReadStream returns verified FileStream for local file");
                    verifiedStream?.Dispose();
                    Require(!DaemonFiles.TryOpenSafeLocalReadStream(@"\\server\share\pib_config.json", out var uncStream, out _) && uncStream is null,
                        "TryOpenSafeLocalReadStream rejects UNC paths");
                    {
                        var jTarget = Path.Combine(Path.GetTempPath(), $"pib_jt_{Guid.NewGuid():N}");
                        var jLink = Path.Combine(Path.GetTempPath(), $"pib_jl_{Guid.NewGuid():N}");
                        Directory.CreateDirectory(jTarget);
                        try
                        {
                            var jFile = Path.Combine(jTarget, "j_cfg.json");
                            File.WriteAllText(jFile, "{\"send_hz\":90}", new System.Text.UTF8Encoding(false));
                            using var mk = System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo("cmd.exe", $"/c mklink /J \"{jLink}\" \"{jTarget}\"")
                            {
                                UseShellExecute = false, CreateNoWindow = true
                            });
                            mk?.WaitForExit(3000);
                            if (Directory.Exists(jLink))
                            {
                                Require(DaemonFiles.TryOpenSafeLocalReadStream(Path.Combine(jLink, "j_cfg.json"), out var jStream, out _) && jStream is not null,
                                    "TryOpenSafeLocalReadStream resolves local NTFS directory junction via handle FSCTL_GET_REPARSE_POINT");
                                using (jStream!)
                                using (var jr = new StreamReader(jStream!))
                                    Require(jr.ReadToEnd().Contains("\"send_hz\":90"), "junction stream reads exact file bytes");
                            }
                        }
                        finally
                        {
                            try { if (Directory.Exists(jLink)) Directory.Delete(jLink, recursive: false); } catch { }
                            try { if (Directory.Exists(jTarget)) Directory.Delete(jTarget, recursive: true); } catch { }
                        }
                    }

                    // Test real loopback TCP peer PID lookup + ConnectCallback pre-send abort on wrong expectedPeerPid
                    {
                        using var listener = new System.Net.Sockets.TcpListener(System.Net.IPAddress.Loopback, 0);
                        listener.Start();
                        int listenPort = ((System.Net.IPEndPoint)listener.LocalEndpoint).Port;
                        int bytesReceivedOnMismatchedPost = -1;
                        int bytesReceivedOnMismatchedReload = -1;
                        var serverTask = Task.Run(async () =>
                        {
                            // 1. Normal GET status -> peer PID matches
                            using (var c1 = await listener.AcceptTcpClientAsync().ConfigureAwait(false))
                            using (var s1 = c1.GetStream())
                            {
                                var buf = new byte[2048];
                                _ = await s1.ReadAsync(buf).ConfigureAwait(false);
                                string payload = $"{{\"service\":\"pico_index_bridge\",\"pid\":{Environment.ProcessId},\"instance_id\":\"selfpeer01\",\"uptime_sec\":1,\"align\":{{\"locked\":true,\"mount_valid\":true}},\"power\":{{\"bs_state\":\"awake\",\"no_pose_sec\":0}}}}";
                                byte[] resp = System.Text.Encoding.UTF8.GetBytes(
                                    $"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {System.Text.Encoding.UTF8.GetByteCount(payload)}\r\nConnection: close\r\n\r\n{payload}");
                                await s1.WriteAsync(resp).ConfigureAwait(false);
                            }
                            // 2. Mismatched expectedPeerPid on legacy shutdown -> client MUST abort before sending any bytes!
                            using (var c2 = await listener.AcceptTcpClientAsync().ConfigureAwait(false))
                            using (var s2 = c2.GetStream())
                            {
                                var buf = new byte[2048];
                                bytesReceivedOnMismatchedPost = await s2.ReadAsync(buf).ConfigureAwait(false);
                            }
                            // 3. Mismatched expectedPeerPid on reload -> client MUST abort before sending X-PIB-Config-Path!
                            using (var c3 = await listener.AcceptTcpClientAsync().ConfigureAwait(false))
                            using (var s3 = c3.GetStream())
                            {
                                var buf = new byte[2048];
                                bytesReceivedOnMismatchedReload = await s3.ReadAsync(buf).ConfigureAwait(false);
                            }
                            // 4. Matching expectedPeerPid on legacy wake -> succeeds!
                            using (var c4 = await listener.AcceptTcpClientAsync().ConfigureAwait(false))
                            using (var s4 = c4.GetStream())
                            {
                                var buf = new byte[2048];
                                _ = await s4.ReadAsync(buf).ConfigureAwait(false);
                                byte[] resp = System.Text.Encoding.UTF8.GetBytes(
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\nConnection: close\r\n\r\n{\"ok\":true}");
                                await s4.WriteAsync(resp).ConfigureAwait(false);
                            }
                        });
                        using var liveApi = new DaemonApi(listenPort);
                        var (liveSt, peerPid) = liveApi.GetStatusWithPeerAsync(default).GetAwaiter().GetResult();
                        bool shutdownAborted = false;
                        try { liveApi.PostAsync(DaemonCommand.Shutdown, default, expectedInstanceId: null, expectedPeerPid: Environment.ProcessId + 99999).GetAwaiter().GetResult(); }
                        catch (Exception) { shutdownAborted = true; }
                        bool reloadAborted = false;
                        try { liveApi.ReloadAsync(null, default, expectedConfigPath: racePath, expectedInstanceId: null, expectedPeerPid: Environment.ProcessId + 99999).GetAwaiter().GetResult(); }
                        catch (Exception) { reloadAborted = true; }
                        liveApi.PostAsync(DaemonCommand.Wake, default, expectedInstanceId: null, expectedPeerPid: Environment.ProcessId).GetAwaiter().GetResult();
                        serverTask.GetAwaiter().GetResult();
                        Require(liveSt?.Pid == Environment.ProcessId && peerPid == Environment.ProcessId,
                            "DaemonApi binds live loopback HTTP status to OS kernel peer PID");
                        Require(shutdownAborted && bytesReceivedOnMismatchedPost == 0 &&
                                reloadAborted && bytesReceivedOnMismatchedReload == 0,
                            "DaemonApi ConnectCallback aborts mismatched expectedPeerPid BEFORE transmitting any HTTP bytes");
                    }

                    // Non-integer fractional timing/rate value on disk (e.g. send_hz: 120.9) must surface a field error
                    // instead of silently rounding; unrelated saves fail, while explicit correction to 121 writes integer 121.
                    var fracCfgPath = tempCfgPath + ".frac_edit.json";
                    File.WriteAllText(fracCfgPath,
                        "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"send_hz\":120.9,\"enable_ble_power\":true}",
                        new System.Text.UTF8Encoding(false));
                    try
                    {
                        var fracBaseline = ConfigEditor.Load(fracCfgPath);
                        Require(fracBaseline.InvalidDiskFieldErrors.ContainsKey("send_hz") &&
                                fracBaseline.InvalidDiskFieldRawTexts["send_hz"] == "120.9" &&
                                ConfigEditor.Validate(fracBaseline) is not null,
                            "ConfigEditor retains invalid raw fractional value as field error instead of silently rounding");
                        var unrelatedEdit = ConfigEditor.Load(fracCfgPath);
                        unrelatedEdit.EnableBlePower = false;
                        bool unrelatedRejected = false;
                        try { ConfigEditor.SaveCommitted(fracCfgPath, unrelatedEdit, baseline: fracBaseline); }
                        catch (ArgumentException) { unrelatedRejected = true; }
                        Require(unrelatedRejected && File.ReadAllText(fracCfgPath).Contains("120.9"),
                            "unrelated save rejects unresolved invalid disk field and leaves file untouched");
                        var fixedEdit = ConfigEditor.Load(fracCfgPath);
                        fixedEdit.SendHz = 121;
                        Require(!fixedEdit.ValueEquals(fracBaseline) && ConfigEditor.Validate(fixedEdit) is null,
                            "explicitly setting SendHz=121 clears field error and marks config dirty");
                        ConfigEditor.SaveCommitted(fracCfgPath, fixedEdit, baseline: fracBaseline);
                        var reloadedFixed = ConfigEditor.Load(fracCfgPath);
                        Require(reloadedFixed.SendHz == 121 && reloadedFixed.InvalidDiskFieldErrors.Count == 0 &&
                                !File.ReadAllText(fracCfgPath).Contains("120.9"),
                            "saving explicit correction replaces 120.9 with exact integer 121");

                        // Quoted string integer ("121") preserves quotes verbatim; string boolean ("true") fails merged validation;
                        // out-of-range knuckles_putdown_sec (0.199) corrected to boundary 0.2 writes exact 0.2.
                        File.WriteAllText(fracCfgPath,
                            "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"send_hz\":\"121\",\"enable_ble_power\":\"true\",\"knuckles_putdown_sec\":0.199}",
                            new System.Text.UTF8Encoding(false));
                        var badMixBase = ConfigEditor.Load(fracCfgPath);
                        Require(badMixBase.InvalidDiskFieldRawTexts["send_hz"] == "\"121\"" &&
                                badMixBase.InvalidDiskFieldErrors.ContainsKey("enable_ble_power") &&
                                badMixBase.InvalidDiskFieldErrors.ContainsKey("knuckles_putdown_sec"),
                            "ConfigEditor preserves exact raw quoted text, detects string boolean, and records double range errors");
                        var badMixUnrelated = ConfigEditor.Load(fracCfgPath);
                        badMixUnrelated.BsSleepGraceSec = 240;
                        bool mixRejected = false;
                        try { ConfigEditor.SaveCommitted(fracCfgPath, badMixUnrelated, baseline: badMixBase); }
                        catch (ArgumentException) { mixRejected = true; }
                        Require(mixRejected && File.ReadAllText(fracCfgPath).Contains("\"enable_ble_power\":\"true\""),
                            "merged validation rejects malformed known bool/string/range fields and leaves disk untouched");
                        var badMixFixed = ConfigEditor.Load(fracCfgPath);
                        badMixFixed.SendHz = 121;
                        badMixFixed.EnableBlePower = true;
                        badMixFixed.KnucklesPutdownSec = 0.2;
                        ConfigEditor.SaveCommitted(fracCfgPath, badMixFixed, baseline: badMixBase);
                        var fixedAll = ConfigEditor.Load(fracCfgPath);
                        Require(fixedAll.InvalidDiskFieldErrors.Count == 0 &&
                                fixedAll.SendHz == 121 && fixedAll.EnableBlePower &&
                                Math.Abs(fixedAll.KnucklesPutdownSec - 0.2) < 1e-9,
                            "explicitly correcting quoted int, string bool, and 0.199->0.2 commits valid JSON");

                        // Malformed body_tracker_serials conflict detection: changing the on-disk string before save must conflict.
                        File.WriteAllText(fracCfgPath,
                            "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"body_tracker_serials\":\"bad-v1\"}",
                            new System.Text.UTF8Encoding(false));
                        var badBodyBase = ConfigEditor.Load(fracCfgPath);
                        var badBodyFix = ConfigEditor.Load(fracCfgPath);
                        badBodyFix.BodyTrackersExplicit = true;
                        badBodyFix.BodyTrackerSerials = ["LHR-11111111"];
                        badBodyFix.InvalidDiskFieldErrors.Remove("body_tracker_serials");
                        File.WriteAllText(fracCfgPath,
                            "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"body_tracker_serials\":\"bad-v2\"}",
                            new System.Text.UTF8Encoding(false));
                        bool bodyConflict = false;
                        try { ConfigEditor.SaveCommitted(fracCfgPath, badBodyFix, baseline: badBodyBase); }
                        catch (IOException) { bodyConflict = true; }
                        Require(bodyConflict && File.ReadAllText(fracCfgPath).Contains("bad-v2"),
                            "repairing malformed body_tracker_serials detects concurrent non-array edits");

                        // Explicit null station name/managed must fail merged validation (matching native config.cpp).
                        File.WriteAllText(fracCfgPath,
                            "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"base_stations\":[{\"name\":null,\"mac\":\"AA:BB:CC:DD:EE:FF\",\"version\":2,\"managed\":null}]}",
                            new System.Text.UTF8Encoding(false));
                        var nullBsBase = ConfigEditor.Load(fracCfgPath);
                        Require(nullBsBase.InvalidDiskFieldErrors.ContainsKey("base_stations[0].name") &&
                                nullBsBase.InvalidDiskFieldErrors.ContainsKey("base_stations[0].managed"),
                            "explicit null base_stations name/managed flagged as invalid");

                        // Duplicate keys inside unknown extension must be rejected instead of committed.
                        File.WriteAllText(fracCfgPath,
                            "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"extension\":{\"nested\":1,\"nested\":2}}",
                            new System.Text.UTF8Encoding(false));
                        bool dupExtRejected = false;
                        try { ConfigEditor.Load(fracCfgPath); }
                        catch (ArgumentException) { dupExtRejected = true; }
                        Require(dupExtRejected, "duplicate keys inside unknown extension rejected by ConfigEditor");
                    }
                    finally { if (File.Exists(fracCfgPath)) File.Delete(fracCfgPath); }

                    // Test SO_EXCLUSIVEADDRUSE loopback bind probe on a bound-but-NOT-listening exclusive socket!
                    {
                        using var boundOnly = new System.Net.Sockets.Socket(
                            System.Net.Sockets.AddressFamily.InterNetwork,
                            System.Net.Sockets.SocketType.Stream,
                            System.Net.Sockets.ProtocolType.Tcp);
                        boundOnly.ExclusiveAddressUse = true;
                        boundOnly.Bind(new System.Net.IPEndPoint(System.Net.IPAddress.Loopback, 0));
                        int boundPort = ((System.Net.IPEndPoint)boundOnly.LocalEndPoint!).Port;
                        Require(!DaemonFiles.CanBindLoopbackPortExclusive(boundPort),
                            "CanBindLoopbackPortExclusive detects bound-not-listening exclusive socket");
                        boundOnly.Dispose();
                        Require(DaemonFiles.CanBindLoopbackPortExclusive(boundPort),
                            "CanBindLoopbackPortExclusive succeeds once exclusive socket is closed");
                    }

                    // PreflightRestartConfigAsync uses pib_daemon.exe --validate-config --status-only --config-from-stdin
                    var guiDir = Path.GetDirectoryName(Environment.ProcessPath) ?? "";
                    var testDaemonFiles = new DaemonFiles(guiDir);
                    if (testDaemonFiles.IsInstalled)
                    {
                        var validPfPath = tempCfgPath + ".pf_ok.json";
                        var badTokPfPath = tempCfgPath + ".pf_badtok.json";
                        var corruptPfPath = tempCfgPath + ".pf_corrupt.json";
                        var zeroPortPfPath = tempCfgPath + ".pf_zero.json";
                        var fracPfPath = tempCfgPath + ".pf_frac.json";
                        try
                        {
                            File.WriteAllText(validPfPath,
                                "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"status_port\":31234}",
                                new System.Text.UTF8Encoding(false));
                            File.WriteAllText(badTokPfPath,
                                "{\"token_hex\":\"not-a-valid-token\",\"status_port\":31234}",
                                new System.Text.UTF8Encoding(false));
                            File.WriteAllText(corruptPfPath, "{ \"token_hex\": ", new System.Text.UTF8Encoding(false));
                            File.WriteAllText(zeroPortPfPath,
                                "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"status_port\":0}",
                                new System.Text.UTF8Encoding(false));
                            File.WriteAllText(fracPfPath,
                                "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"send_hz\":120.9}",
                                new System.Text.UTF8Encoding(false));
                            // Verify FileShare.Read lock + stdin-bound async preflight blocks concurrent writes!
                            using (var cfgLock = new FileStream(validPfPath, FileMode.Open, FileAccess.Read, FileShare.Read))
                            {
                                using var ms = new MemoryStream();
                                cfgLock.CopyTo(ms);
                                var pfRes = testDaemonFiles.PreflightRestartConfigAsync(ms.ToArray(), validPfPath, default).GetAwaiter().GetResult();
                                Require(pfRes.Ok && pfRes.StatusPort == 31234,
                                    "PreflightRestartConfigAsync accepts locked stdin bytes and returns status_port");
                                bool writeBlocked = false;
                                try { File.WriteAllText(validPfPath, "{}"); }
                                catch (IOException) { writeBlocked = true; }
                                Require(writeBlocked, "FileShare.Read lock blocks external writes during restart window");
                            }
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(File.ReadAllBytes(badTokPfPath), badTokPfPath, default).GetAwaiter().GetResult().Ok,
                                "PreflightRestartConfigAsync rejects invalid startup token_hex");
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(File.ReadAllBytes(corruptPfPath), corruptPfPath, default).GetAwaiter().GetResult().Ok,
                                "PreflightRestartConfigAsync rejects truncated/corrupt JSON");
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(File.ReadAllBytes(zeroPortPfPath), zeroPortPfPath, default).GetAwaiter().GetResult().Ok,
                                "PreflightRestartConfigAsync declines tray-managed restart when status_port is 0");
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(File.ReadAllBytes(fracPfPath), fracPfPath, default).GetAwaiter().GetResult().Ok,
                                "PreflightRestartConfigAsync rejects fractional integer timing fields");
                            // Binary-mode stdin parity: trailing 0x1A + garbage must NOT truncate at Ctrl-Z,
                            // and >2 MiB raw bytes padded with CRLF must NOT pass via CRLF->LF text translation.
                            var ctrlZPayload = System.Text.Encoding.UTF8.GetBytes(
                                "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}")
                                .Concat(new byte[] { 0x1A })
                                .Concat(System.Text.Encoding.UTF8.GetBytes("not-json"))
                                .ToArray();
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(ctrlZPayload, validPfPath, default).GetAwaiter().GetResult().Ok,
                                "binary stdin rejects valid JSON followed by 0x1A and trailing non-JSON");
                            var crlfOver2MiB = new byte[2 * 1024 * 1024 + 100];
                            var prefixBytes = System.Text.Encoding.UTF8.GetBytes(
                                "{\"token_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}");
                            Array.Copy(prefixBytes, crlfOver2MiB, prefixBytes.Length);
                            for (int bi = prefixBytes.Length; bi + 1 < crlfOver2MiB.Length; bi += 2)
                            {
                                crlfOver2MiB[bi] = (byte)'\r';
                                crlfOver2MiB[bi + 1] = (byte)'\n';
                            }
                            Require(!testDaemonFiles.PreflightRestartConfigAsync(crlfOver2MiB, validPfPath, default).GetAwaiter().GetResult().Ok,
                                "binary stdin enforces 2 MiB limit on raw CRLF bytes");
                        }
                        finally
                        {
                            foreach (var f in new[] { validPfPath, badTokPfPath, corruptPfPath, zeroPortPfPath, fracPfPath })
                                if (File.Exists(f)) File.Delete(f);
                        }
                    }

                    // Body tracker membership comparison ignores live-device ordering and preserves disk order on unrelated save
                    var orderPath = tempCfgPath + ".order.json";
                    File.Copy(tempCfgPath, orderPath, overwrite: true);
                    try
                    {
                        var initOrder = ConfigEditor.Load(orderPath);
                        initOrder.BodyTrackersExplicit = true;
                        initOrder.BodyTrackerSerials = ["LHR-B", "LHR-A"];
                        ConfigEditor.Save(orderPath, initOrder);
                        var orderBaseline = ConfigEditor.Load(orderPath);
                        var reorderedForm = ConfigEditor.Load(orderPath);
                        reorderedForm.BodyTrackerSerials = ["LHR-A", "LHR-B"];
                        Require(reorderedForm.BodyTrackersEqual(orderBaseline) && reorderedForm.ValueEquals(orderBaseline),
                            "body tracker dirty check compares normalized membership regardless of order");
                        reorderedForm.SendHz = 90;
                        ConfigEditor.SaveCommitted(orderPath, reorderedForm, baseline: orderBaseline);
                        Require(ConfigEditor.Load(orderPath).BodyTrackerSerials.SequenceEqual(["LHR-B", "LHR-A"]),
                            "unrelated save preserves original on-disk body_tracker_serials order");
                    }
                    finally { if (File.Exists(orderPath)) File.Delete(orderPath); }
                }
                finally { if (File.Exists(racePath)) File.Delete(racePath); }
                var badVerPath = tempCfgPath + ".badver.json";
                try
                {
                    File.WriteAllText(badVerPath, """
                        {
                          "token_hex": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                          "base_stations": [
                            { "name": "Future BS", "mac": "02:00:00:00:00:09", "id_hex": "99887766", "version": 3, "managed": true }
                          ]
                        }
                        """);
                    var badVerCfg = ConfigEditor.Load(badVerPath);
                    Require(badVerCfg.BaseStations.Count == 1 && badVerCfg.BaseStations[0].Version == 3 &&
                        ConfigEditor.Validate(badVerCfg) is not null, "preserve and reject unsupported station version 3");
                }
                finally { if (File.Exists(badVerPath)) File.Delete(badVerPath); }

                // With an explicit 1-station config on disk while live status reports 2 stations,
                // SettingsWindow keeps the disk list authoritative and puts status-only stations in ExtraStationsList.
                reloaded2.BaseStationsExplicit = true;
                reloaded2.BaseStations = [new("HTC BS 01", "02:00:00:00:00:01", "11223344", 1, true)];
                ConfigEditor.Save(tempCfgPath, reloaded2);
                var explicitStationsSettings = new SettingsWindow(tempCfgPath, Path.GetTempPath(), null, daemonRunning: true, liveStatus: full)
                {
                    ShowInTaskbar = false
                };
                try
                {
                    _ = new WindowInteropHelper(explicitStationsSettings).EnsureHandle();
                    Require(((ItemsControl)explicitStationsSettings.FindName("StationsManageList")).Items.Count == 1 &&
                        ((ItemsControl)explicitStationsSettings.FindName("ExtraStationsList")).Items.Count == 1,
                        "explicit disk base_stations stays authoritative while status-only stations are opt-in");
                }
                finally { explicitStationsSettings.Close(); }

                // Auto head tracker + explicit body trackers with all non-head trackers selected must NOT trigger unknown-off warning
                reloaded2.HeadTrackerSerial = "";
                reloaded2.BodyTrackersExplicit = true;
                reloaded2.BodyTrackerSerials = ["LHR-00000004"]; // live head LHR-00000001 is auto-discovered, not a body tracker
                reloaded2.AutoPowerOffUnknownTrackersOnExit = true;
                reloaded2.BaseStationsExplicit = false;
                ConfigEditor.Save(tempCfgPath, reloaded2);
                var autoHeadWarnSettings = new SettingsWindow(tempCfgPath, Path.GetTempPath(), null, daemonRunning: true, liveStatus: full)
                {
                    ShowInTaskbar = false
                };
                try
                {
                    _ = new WindowInteropHelper(autoHeadWarnSettings).EnsureHandle();
                    Require(((Border)autoHeadWarnSettings.FindName("BodyUnknownWarningPanel")).Visibility == Visibility.Collapsed,
                        "auto-discovered head tracker does not trigger body-tracker unknown-off warning");
                }
                finally { autoHeadWarnSettings.Close(); }

                reloaded2.HeadTrackerSerial = "";
                reloaded2.BodyTrackersExplicit = false;
                reloaded2.BaseStationsExplicit = false;
                ConfigEditor.Save(tempCfgPath, reloaded2);
                using (var doc = JsonDocument.Parse(File.ReadAllText(tempCfgPath)))
                {
                    Require(!doc.RootElement.TryGetProperty("head_tracker_serial", out _) &&
                        !doc.RootElement.TryGetProperty("body_tracker_serials", out _) &&
                        !doc.RootElement.TryGetProperty("base_stations", out _) &&
                        doc.RootElement.GetProperty("mount").GetProperty("hmd_scale").GetDouble() == 1.0034 &&
                        doc.RootElement.GetProperty("left_aim_offset").GetProperty("yaw_deg").GetDouble() == 4.2,
                        "auto-discovery key removal and untouched JSON sections preserved");
                }
                loaded.TokenHex = "bad-token";
                Require(ConfigEditor.Validate(loaded) is not null, "reject invalid token");

                L10n.ForceChinese = true;
                // Legacy daemon status (missing mac/version) must not enable broken station customization
                var legacyStatus = full with
                {
                    Stations = [new BaseStation("Legacy BS", "11223344", true, true, true, null, null)]
                };
                var legacySettings = new SettingsWindow(tempCfgPath, Path.GetTempPath(), null, daemonRunning: true, liveStatus: legacyStatus)
                {
                    ShowInTaskbar = false
                };
                try
                {
                    _ = new WindowInteropHelper(legacySettings).EnsureHandle();
                    Require(((ItemsControl)legacySettings.FindName("StationsManageList")).Items.Count == 0 &&
                        !((CheckBox)legacySettings.FindName("CustomStationsBox")).IsEnabled,
                        "legacy daemon disables station override without MAC/version");
                }
                finally { legacySettings.Close(); }

                var settings = new SettingsWindow(tempCfgPath, Path.GetTempPath(), null, daemonRunning: true, liveStatus: full)
                {
                    ShowInTaskbar = false
                };
                try
                {
                    _ = new WindowInteropHelper(settings).EnsureHandle();
                    Require(((ItemsControl)settings.FindName("BodyTrackersList")).Items.Count == 2 &&
                        ((ItemsControl)settings.FindName("StationsManageList")).Items.Count == 2,
                        "SettingsWindow populates trackers and base stations from live status");
                    var rootEl = (FrameworkElement)settings.Content;
                    rootEl.Measure(new Size(660, 820));
                    rootEl.Arrange(new Rect(0, 0, 660, 820));
                    rootEl.UpdateLayout();
                    // Opening Settings with auto-discovered V1 station rows must NOT flip CustomStationsBox via TextChanged binding init
                    Require(((CheckBox)settings.FindName("CustomStationsBox")).IsChecked == false,
                        "SettingsWindow layout realization does not spuriously check CustomStationsBox");
                    // Verify editable HeadTrackerBox text area is hit-testable (not obscured by DropDownToggle)
                    var headCombo = (ComboBox)settings.FindName("HeadTrackerBox");
                    headCombo.ApplyTemplate();
                    var hit = VisualTreeHelper.HitTest(headCombo, new Point(20, headCombo.ActualHeight / 2));
                    Require(hit?.VisualHit is DependencyObject hitObj && HasAncestor<TextBox>(hitObj),
                        "editable ComboBox text area routes clicks to TextBox");
                    if (report is not null)
                    {
                        var bmp = new RenderTargetBitmap(660, 820, 96, 96, PixelFormats.Pbgra32);
                        bmp.Render(rootEl);
                        SavePng(bmp, Path.ChangeExtension(report, ".settings.png"));
                    }
                }
                finally { settings.Close(); L10n.ForceChinese = null; }
            }
            finally
            {
                if (File.Exists(tempCfgPath)) File.Delete(tempCfgPath);
            }

            ExerciseUpdateCheckerAsync().GetAwaiter().GetResult();
            ExerciseDiagnosticsExport(full);
            results.Add("PASS: hot-reload API, device/station settings UI, update checker, and sanitized diagnostics ZIP export.");
            results.Add("PASS: lossless ConfigEditor roundtrip, validation, and SettingsWindow rendering.");
            results.Add("PASS: hidden PerMonitorV2 WPF HWND creation / close, two/one-column layout, EN/ZH localization, log dir, startup toggle, and offline UI.");
            if (report is not null) File.WriteAllLines(report, results);
            return 0;
        }
        catch (Exception e)
        {
            L10n.ForceChinese = null;
            results.Add("FAIL: " + e);
            if (report is not null) File.WriteAllLines(report, results);
            return 1;
        }
    }

    private static void CheckDot(Ellipse dot, double size, Color color) =>
        Require(dot.Width == size && dot.Height == size && dot.Fill is SolidColorBrush fill && fill.Color == color,
            $"{size} DIP lamp with color {color}");

    private static void CheckCardDots(Window window, string name, params SolidColorBrush[] brushes)
    {
        var items = (ItemsControl)window.FindName(name);
        for (int i = 0; i < brushes.Length; ++i)
        {
            var row = (ContentPresenter)items.ItemContainerGenerator.ContainerFromIndex(i);
            CheckDot((Ellipse)items.ItemTemplate.FindName("RowDot", row), 11, brushes[i].Color);
        }
    }

    private static void SaveTrayPreview(string path, (uint Color, string Label)[] samples)
    {
        const int column = 74, header = 24, row = 40, left = 44;
        int[] sizes = [16, 24, 32];
        using var preview = new Drawing.Bitmap(left + column * samples.Length, header + 2 * row * sizes.Length);
        using var canvas = Drawing.Graphics.FromImage(preview);
        using var font = new Drawing.Font("Segoe UI", 10, Drawing.GraphicsUnit.Pixel);
        canvas.Clear(Drawing.Color.FromArgb(0x1A, 0x19, 0x17));
        canvas.InterpolationMode = Drawing.Drawing2D.InterpolationMode.HighQualityBicubic;
        int darkHeight = row * sizes.Length;
        canvas.FillRectangle(Drawing.Brushes.WhiteSmoke, 0, header + darkHeight, preview.Width, darkHeight);
        for (int i = 0; i < samples.Length; ++i)
        {
            int x = left + i * column;
            canvas.DrawString(samples[i].Label, font, Drawing.Brushes.White, x, 6);
            using var icon = TrayIcon.Render(samples[i].Color, 32);
            for (int j = 0; j < sizes.Length; ++j)
            {
                int size = sizes[j], y = header + j * row;
                int iconX = x + (column - size) / 2;
                int iconY = y + (row - size) / 2;
                canvas.DrawImage(icon, iconX, iconY, size, size);
                canvas.DrawImage(icon, iconX, iconY + darkHeight, size, size);
                if (i != 0) continue;
                canvas.DrawString($"{size} px", font, Drawing.Brushes.White, 8, y + 12);
                canvas.DrawString($"{size} px", font, Drawing.Brushes.Black, 8, y + 12 + darkHeight);
            }
        }
        preview.Save(path, Drawing.Imaging.ImageFormat.Png);
    }

    private static async Task ExerciseHttpAsync()
    {
        using var handler = new FakeHandler();
        using var api = new DaemonApi(30900, handler);
        Require((await api.GetStatusAsync(default).ConfigureAwait(false))?.Pid == 4567, "GET status");
        foreach (var action in Enum.GetValues<DaemonCommand>())
            await api.PostAsync(action, default).ConfigureAwait(false);
        Require(handler.Routes.SequenceEqual(new[] {
            "GET http://127.0.0.1:30900/api/status", "POST http://127.0.0.1:30900/api/ble/wake",
            "POST http://127.0.0.1:30900/api/ble/sleep", "POST http://127.0.0.1:30900/api/shutdown"
        }), "HTTP method and path");
        handler.Code = HttpStatusCode.ServiceUnavailable;
        Require(await api.GetStatusAsync(default).ConfigureAwait(false) is null, "unavailable status");
        handler.Code = HttpStatusCode.OK;
        handler.Body = "[]";
        Require(await api.GetStatusAsync(default).ConfigureAwait(false) is null, "invalid status document");
        // Foreign local HTTP services (including pid=0, generic pid>0 device monitor, and wrong service tag)
        // must be rejected identically by BOTH polling and diagnostics export.
        foreach (var foreignBody in new[]
        {
            """{"service":"other","logs":["private diagnostic note"]}""",
            """{"pid":0,"uptime_sec":1,"devices":[],"logs":["private note"]}""",
            """{"pid":42,"uptime_sec":1,"devices":[],"logs":["private note"]}""",
            """{"service":"other","pid":42,"uptime_sec":1,"align":{"locked":true,"mount_valid":true},"power":{"bs_state":"awake","no_pose_sec":0},"logs":["private note"]}"""
        })
        {
            handler.Body = foreignBody;
            var foreignPolled = await api.GetStatusAsync(default).ConfigureAwait(false);
            Require(foreignPolled is null, "foreign service status rejected by GetStatusAsync");
            var foreignRaw = await api.GetRawStatusJsonAsync(default).ConfigureAwait(false);
            var foreignZip = Path.Combine(Path.GetTempPath(), $"pib_foreign_poll_{Environment.ProcessId}.zip");
            try
            {
                DiagnosticsExporter.ExportZip(foreignZip, new DiagnosticsInput
                {
                    AppDirectory = Path.GetTempPath(),
                    ConfigPath = "",
                    GuiLogPath = "",
                    VrServerLogPath = null,
                    RawStatusJson = foreignRaw,
                    Snapshot = foreignPolled
                });
                using var fz = ZipFile.OpenRead(foreignZip);
                Require(fz.GetEntry("status.sanitized.json") is null && fz.GetEntry("daemon_logs.txt") is null,
                    "foreign two-step poll + export omits both status and daemon_logs");
            }
            finally { if (File.Exists(foreignZip)) File.Delete(foreignZip); }
        }
        handler.Body = """{"ok":false,"message":"test rejection"}""";
        bool rejected = false;
        try { await api.PostAsync(DaemonCommand.Wake, default).ConfigureAwait(false); }
        catch (InvalidOperationException e) when (e.Message == "test rejection") { rejected = true; }
        Require(rejected, "Expected a rejected command");

        // ReloadAsync: 200 OK requires explicit ok:true; 409 -> restart; 404 -> legacy fallback; 412 -> mismatch; 504 -> indeterminate
        handler.Code = HttpStatusCode.OK;
        handler.Body = """{"ok":true,"restart_required":false,"message":""}""";
        var reloadOk = await api.ReloadAsync("abc123", default).ConfigureAwait(false);
        Require(reloadOk.Ok && !reloadOk.RestartRequired, "reload 200");
        handler.Body = """{}""";
        bool malformedRejected = false;
        try { await api.ReloadAsync(null, default).ConfigureAwait(false); }
        catch (InvalidOperationException) { malformedRejected = true; }
        Require(malformedRejected, "reload 200 without explicit ok:true must fail");

        // ScanBaseStationsAsync: 200 parses V1/V2 stations, 409/503 returns clean failure
        handler.Code = HttpStatusCode.OK;
        handler.Body = """{"ok":true,"stations":[{"name":"LHB-1A2B3C4D","mac":"02:00:00:00:00:10","id_hex":"00000000","version":2,"channel":"5","managed":true},{"name":"HTC BS 115678","mac":"02:00:00:00:00:11","id_hex":"12345678","version":1,"channel":"B","managed":true}]}""";
        var scanOk = await api.ScanBaseStationsAsync(default, expectedInstanceId: "inst-1").ConfigureAwait(false);
        Require(scanOk.Ok && scanOk.Stations.Count == 2 &&
                scanOk.Stations[0].Version == 2 && scanOk.Stations[0].Channel == "5" &&
                scanOk.Stations[1].IdHex == "12345678" && scanOk.Stations[1].Channel == "B",
            "ScanBaseStationsAsync parses discovered V1/V2 stations with channels");
        handler.Code = HttpStatusCode.Conflict;
        handler.Body = """{"ok":false,"instance_mismatch":true}""";
        var scanConflict = await api.ScanBaseStationsAsync(default, expectedInstanceId: "wrong").ConfigureAwait(false);
        Require(!scanConflict.Ok && scanConflict.Stations.Count == 0, "ScanBaseStationsAsync handles 409 conflict");
        handler.Code = HttpStatusCode.ServiceUnavailable;
        handler.Body = """{"ok":false,"error":"BLE disabled"}""";
        var scanErr = await api.ScanBaseStationsAsync(default).ConfigureAwait(false);
        Require(!scanErr.Ok && scanErr.Message.Contains("BLE disabled"), "ScanBaseStationsAsync reports daemon error");
        handler.Code = HttpStatusCode.Conflict;
        handler.Body = """{"ok":false,"restart_required":true,"pid":4242,"instance_id":"inst1234","no_ble":true,"message":"port changed"}""";
        var reloadRestart = await api.ReloadAsync(null, default).ConfigureAwait(false);
        Require(!reloadRestart.Ok && reloadRestart.RestartRequired && !reloadRestart.LegacyUnsupported &&
            reloadRestart.Pid == 4242 && reloadRestart.InstanceId == "inst1234" && reloadRestart.NoBleOverride,
            "reload 409 carries pid, instance_id, and no_ble");
        // Exercise instance-specific routes for Wake, Sleep, and Shutdown
        handler.Code = HttpStatusCode.OK;
        handler.Body = """{"ok":true}""";
        await api.PostAsync(DaemonCommand.Wake, default, "inst1234").ConfigureAwait(false);
        Require(handler.Routes.Last() == "POST http://127.0.0.1:30900/api/ble/wake/inst1234",
            "modern wake uses instance-specific route");
        await api.PostAsync(DaemonCommand.Sleep, default, "inst1234").ConfigureAwait(false);
        Require(handler.Routes.Last() == "POST http://127.0.0.1:30900/api/ble/sleep/inst1234",
            "modern sleep uses instance-specific route");
        await api.PostAsync(DaemonCommand.Shutdown, default, "inst1234").ConfigureAwait(false);
        Require(handler.Routes.Last() == "POST http://127.0.0.1:30900/api/shutdown/inst1234",
            "modern shutdown uses instance-specific route");
        handler.Code = HttpStatusCode.PreconditionFailed;
        handler.Body = """{"ok":false,"config_mismatch":true,"message":"different file"}""";
        var reloadMismatch = await api.ReloadAsync("abc123", default).ConfigureAwait(false);
        Require(!reloadMismatch.Ok && reloadMismatch.ConfigMismatch, "reload 412 mismatch");
        handler.Code = HttpStatusCode.GatewayTimeout;
        handler.Body = """{"ok":false,"indeterminate":true,"message":"claimed"}""";
        var reloadIndet = await api.ReloadAsync(null, default).ConfigureAwait(false);
        Require(!reloadIndet.Ok && reloadIndet.Indeterminate, "reload 504 indeterminate");
        handler.Code = HttpStatusCode.NotFound;
        handler.Body = """{"ok":false}""";
        var reloadLegacy = await api.ReloadAsync(null, default).ConfigureAwait(false);
        Require(!reloadLegacy.Ok && reloadLegacy.RestartRequired && reloadLegacy.LegacyUnsupported, "reload 404 legacy fallback");
    }

    private static async Task ExerciseUpdateCheckerAsync()
    {
        Require(UpdateChecker.TryParseStableTagVersion("v1.2.3", out var v) && v == new Version(1, 2, 3), "semver parse");
        Require(!UpdateChecker.TryParseStableTagVersion("v1.2.3-rc1", out _), "reject prerelease tag");
        Require(!UpdateChecker.TryParseStableTagVersion("v1.2.3.4", out _), "reject 4-part tag");
        Require(!UpdateChecker.TryParseStableTagVersion("v1.2.3.invalid", out _), "reject trailing garbage tag");
        using var handler = new FakeHandler
        {
            Code = HttpStatusCode.OK,
            Body = """{"tag_name":"v1.3.0","html_url":"https://github.com/WolalaQAQ/PicoIndexBridge/releases/tag/v1.3.0","draft":false,"prerelease":false}"""
        };
        var avail = await UpdateChecker.CheckLatestAsync(default, handler, new Version(1, 0, 2)).ConfigureAwait(false);
        Require(avail.Status == UpdateStatus.UpdateAvailable && avail.TagName == "v1.3.0" &&
            avail.ReleaseUrl == "https://github.com/WolalaQAQ/PicoIndexBridge/releases/tag/v1.3.0", "update available");
        handler.Body = """{"tag_name":"v1.0.2","html_url":"https://evil.example/fake","draft":false,"prerelease":false}""";
        var same = await UpdateChecker.CheckLatestAsync(default, handler, new Version(1, 0, 2)).ConfigureAwait(false);
        Require(same.Status == UpdateStatus.UpToDate &&
            same.ReleaseUrl == "https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest", "up-to-date and URL allowlist");
        // Lone surrogate in tag_name must return UpdateStatus.Error instead of throwing InvalidOperationException
        var badSurrogate = UpdateChecker.ParseReleaseJson("""{"tag_name":"\uD800"}""", new Version(1, 0, 2));
        Require(badSurrogate.Status == UpdateStatus.Error, "lone surrogate release tag returns Error");
    }

    private static void ExerciseDiagnosticsExport(BridgeStatus sample)
    {
        var dir = Path.Combine(Path.GetTempPath(), $"pib_diag_test_{Environment.ProcessId}");
        Directory.CreateDirectory(dir);
        try
        {
            var cfgPath = Path.Combine(dir, "pib_config.json");
            var guiLog = Path.Combine(dir, "pib_gui.log");
            var vrLog = Path.Combine(dir, "vrserver.txt");
            var zipPath = Path.Combine(dir, "diag.zip");
            var siblingTmp = zipPath + ".tmp";
            File.WriteAllText(siblingTmp, "unrelated-user-file");
            File.WriteAllText(cfgPath, """
                {
                  "headset_ip": "192.168.5.2",
                  "token_hex": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                  "head_tracker_serial": "LHR-AABB1122",
                  "room_map_path": "C:\\Users\\Jane Doe\\AppData\\Local\\room.json",
                  "mount": { "discovered_hmd_serial": "PA0000DEMO0000001", "hmd_scale": 1.0034 },
                  "base_stations": [
                    { "name": "LHB-1234ABCD", "mac": "AA BB CC DD EE FF", "id_hex": "DEADBEEF", "version": 2, "managed": true }
                  ]
                }
                """);
            File.WriteAllText(guiLog,
                "2026-12-02 22:00:00 path=C:\\Users\\Jane Doe\\AppData\\Local\\PicoIndexBridge ip=10.0.0.7 loopback=127.0.0.1 mac=AABBCCDDEEFF dev=BTHLE\\Dev_AABBCCDDEEFF grouped=AABB:CCDD:EEFF id=DEADBEEF station=LHB-1234ABCD\n" +
                "2026-12-02 22:00:01 BLE OK: Study\n[PrivateRoom] (665544332211)\n" +
                "2026-12-02 22:00:02 BLE OK: StudyCR\r[PrivateCR] (554433221100)\n" +
                "2026-12-02 22:00:03 BLE OK: StudyTS\n22:15:00 [PrivateTSRoom] (443322110099)\n" +
                "2026-12-02 22:00:04 BLE OK: Study ()\nPrivateOffice (223344556677)\n" +
                "2026-12-02 22:00:05 BLE OK: Study2\nPrivatePrefix BLE OK: label (332211009988)\n");
            File.WriteAllText(vrLog,
                "unrelated noise\nWed Dec 02 [Info] - pib_observer: cleared stale oculus_touch device=6 serial=LHR-AABB1122 dev=BTHLE\\Dev_AABBCCDDEEFF\n");
            var offlineSnapshot = sample with
            {
                Stations = [
                    new BaseStation("LHB-1234ABCD", "DEADBEEF", true, true, true, "AA:BB:CC:DD:EE:FF", 2, "5"),
                    new BaseStation("HTC BS 112233", "11223344", true, true, true, "02:00:00:00:00:99", 1, "secret-channel-leak")
                ],
                Logs = [
                    "22:00:01 [BLE] LHB-1234ABCD (AABB:CCDD:EEFF) BTHLE\\Dev_AABBCCDDEEFF id=DEADBEEF path=C:\\Users\\Jane Doe\\x",
                    "22:00:02 [BLE]   BLE OK: Former study station (112233445566)",
                    "22:00:03 [BLE]   BLE FAIL: Study (north) (665544332211): error (timeout)",
                    "22:00:04 [BLE]   BLE OK: Study (north): bedside (001122334455)",
                    "22:00:05 [BLE]   BLE OK: Study (): bedside (998877665544)",
                    "22:00:06 [BLE]   BLE FAIL: Study (): bedside (445566778899): error (timeout)",
                    "22:00:07 [BLE]   BLE FAIL: Ambiguous (): secretname (): error (detail)",
                    "22:00:08 [BLE]   BLE OK: BaseStation-Bedroom (aabbcc112233)",
                    "22:00:09 [BLE]   BLE OK: Study\nPrivateBedroom (776655443322)",
                    "22:00:10 [BLE]   BLE FAIL: Hall\nPrivateAttic (334455667788): error (timeout)"
                ]
            };
            // Exercise verified-binding offline snapshot fallback so all 6 ZIP entries are verified
            DiagnosticsExporter.ExportZip(zipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = cfgPath,
                ConfigBindingVerified = true,
                GuiLogPath = guiLog,
                VrServerLogPath = vrLog,
                RawStatusJson = null,
                Snapshot = offlineSnapshot,
                UserProfileOverride = @"C:\Users\Jane Doe",
                UserNameOverride = "Jane Doe"
            });
            Require(File.Exists(siblingTmp) && File.ReadAllText(siblingTmp) == "unrelated-user-file",
                "export never touches pre-existing .tmp sibling file");
            using (var zip = ZipFile.OpenRead(zipPath))
            {
                string ReadZip(string name)
                {
                    using var r = new StreamReader(zip.GetEntry(name)!.Open());
                    return r.ReadToEnd();
                }
                var summaryOut = ReadZip("summary.txt");
                var statusOut = ReadZip("status.sanitized.json");
                var cfgOut = ReadZip("pib_config.sanitized.json");
                var daemonOut = ReadZip("daemon_logs.txt");
                var guiOut = ReadZip("pib_gui.log");
                var vrOut = ReadZip("vrserver_pib.txt");
                foreach (var content in new[] { summaryOut, statusOut, cfgOut, daemonOut, guiOut, vrOut })
                {
                    Require(!content.Contains("0123456789abcdef") && !content.Contains("192.168.5.2") &&
                        !content.Contains("10.0.0.7") && !content.Contains("AA:BB:CC:DD:EE:FF") &&
                        !content.Contains("AA BB CC DD EE FF") && !content.Contains("AABBCCDDEEFF") &&
                        !content.Contains("AABB:CCDD:EEFF") &&
                        !content.Contains("Former study station") && !content.Contains("112233445566") &&
                        !content.Contains("Study (north)") && !content.Contains("665544332211") &&
                        !content.Contains("bedside") && !content.Contains("001122334455") &&
                        !content.Contains("998877665544") && !content.Contains("445566778899") &&
                        !content.Contains("secretname") &&
                        !content.Contains("PrivateBedroom") && !content.Contains("776655443322") &&
                        !content.Contains("PrivateAttic") && !content.Contains("334455667788") &&
                        !content.Contains("PrivateRoom") && !content.Contains("PrivateCR") && !content.Contains("554433221100") &&
                        !content.Contains("PrivateTSRoom") && !content.Contains("443322110099") &&
                        !content.Contains("PrivateOffice") && !content.Contains("223344556677") &&
                        !content.Contains("PrivatePrefix") && !content.Contains("332211009988") &&
                        !content.Contains("BaseStation-Bedroom") && !content.Contains("aabbcc112233") &&
                        !content.Contains("PA0000DEMO0000001") && !content.Contains("DEADBEEF") &&
                        !content.Contains("LHB-1234ABCD") && !content.Contains("LHR-AABB1122") &&
                        !content.Contains("Jane Doe") && !content.Contains("Doe"),
                        "no secret, removed station, hardware ID, BTHLE MAC, grouped MAC, or spaced username leaks in any ZIP entry");
                }
                var aliasMatch = System.Text.RegularExpressions.Regex.Match(cfgOut, @"LHR-ANON-\d\d");
                Require(aliasMatch.Success && vrOut.Contains(aliasMatch.Value) && vrOut.Contains("pib_observer") &&
                    !vrOut.Contains("unrelated noise"), "vrserver filter & consistent serial map");
                Require(statusOut.Contains("\"channel\": \"5\"") && !statusOut.Contains("secret-channel-leak"),
                    "cached snapshot diagnostics preserve valid channel and strip invalid free text");
                Require(daemonOut.Contains("error (timeout)"), "BLE FAIL error detail preserved after redaction");
                Require(guiOut.Contains("127.0.0.1"), "gui log preserves loopback");
            }

            // Malformed config (e.g. missing closing brace) must be OMITTED rather than regex-dumped with custom names/IDs
            var badCfgPath = Path.Combine(dir, "broken_config.json");
            var badZipPath = Path.Combine(dir, "diag_broken.zip");
            File.WriteAllText(badCfgPath, """
                {
                  "base_stations": [
                    { "name": "MySecretRoomStation", "mac": "AA:BB:CC:DD:EE:FF", "id_hex": "CAFEBABE", "version": 2 }
                  ]
                """);
            DiagnosticsExporter.ExportZip(badZipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = badCfgPath,
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = null,
                Snapshot = null,
                UserProfileOverride = @"C:\Users\Jane Doe",
                UserNameOverride = "Jane Doe"
            });
            using (var badZip = ZipFile.OpenRead(badZipPath))
            {
                Require(badZip.GetEntry("pib_config.sanitized.json") is null,
                    "malformed config is omitted from diagnostics ZIP");
                using var sr = new StreamReader(badZip.GetEntry("summary.txt")!.Open());
                var sum = sr.ReadToEnd();
                Require(sum.Contains("malformed JSON") && !sum.Contains("MySecretRoomStation") && !sum.Contains("CAFEBABE"),
                    "summary records omission without leaking unparsed identifiers");
            }

            // Duplicate JSON properties with a sensitive identifier key must omit the entry AND never copy the key into summary.txt
            var dupCfgPath = Path.Combine(dir, "dup_config.json");
            var dupZipPath = Path.Combine(dir, "diag_dup.zip");
            File.WriteAllText(dupCfgPath, """{"LHR-AABB1122": 90, "LHR-AABB1122": 120}""");
            DiagnosticsExporter.ExportZip(dupZipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = dupCfgPath,
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = null,
                Snapshot = null
            });
            using (var dupZip = ZipFile.OpenRead(dupZipPath))
            {
                Require(dupZip.GetEntry("pib_config.sanitized.json") is null, "duplicate-key config is omitted");
                using var sr = new StreamReader(dupZip.GetEntry("summary.txt")!.Open());
                var sum = sr.ReadToEnd();
                Require(sum.Contains("duplicate JSON property") && !sum.Contains("LHR-AABB1122"),
                    "summary records duplicate-key omission without disclosing the key");
            }

            // Lone UTF-16 surrogate escape (\uD800) must be omitted cleanly instead of aborting export with InvalidOperationException
            var surCfgPath = Path.Combine(dir, "surrogate_config.json");
            var surZipPath = Path.Combine(dir, "diag_surrogate.zip");
            File.WriteAllText(surCfgPath, """{"note": "\uD800"}""");
            DiagnosticsExporter.ExportZip(surZipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = surCfgPath,
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = null,
                Snapshot = null
            });
            using (var surZip = ZipFile.OpenRead(surZipPath))
            {
                Require(surZip.GetEntry("pib_config.sanitized.json") is null, "lone-surrogate config is omitted");
                using var sr = new StreamReader(surZip.GetEntry("summary.txt")!.Open());
                Require(sr.ReadToEnd().Contains("malformed JSON"), "summary records malformed JSON on lone surrogate");
            }

            // Foreign local HTTP service /api/status must be rejected and omitted rather than exporting arbitrary secrets
            var foreignZipPath = Path.Combine(dir, "diag_foreign.zip");
            DiagnosticsExporter.ExportZip(foreignZipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = "",
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = """{"access_token":"synthetic-session-secret","ok":true}""",
                Snapshot = null
            });
            using (var foreignZip = ZipFile.OpenRead(foreignZipPath))
            {
                Require(foreignZip.GetEntry("status.sanitized.json") is null, "unrecognized service status is omitted");
                using var sr = new StreamReader(foreignZip.GetEntry("summary.txt")!.Open());
                var sum = sr.ReadToEnd();
                Require(!sum.Contains("synthetic-session-secret") && sum.Contains("did not match PicoIndexBridge status schema"),
                    "foreign service secrets never enter summary or archive");
            }

            // Non-string token_hex, BaseStation-Bedroom, 0x-prefixed & short padded id_hex in free text,
            // short station name "A" (must NOT corrupt schema keys!), unknown extension credentials dropped
            // by config allowlist, and modern status allowlist (dropping access_token, instance_id, config_path).
            var trickyCfgPath = Path.Combine(dir, "tricky_config.json");
            var trickyGuiLog = Path.Combine(dir, "tricky_gui.log");
            var trickyZipPath = Path.Combine(dir, "diag_tricky.zip");
            const string numericToken = "1234567890123456789012345678901234567890123456789012345678901234";
            File.WriteAllText(trickyCfgPath, $$"""
                {
                  "token_hex": {{numericToken}},
                  "left_aim_offset": { "roll_deg": 1.5, "unknown_off_key": "drop-me" },
                  "base_stations": [
                    { "name": "A", "mac": "02:00:00:00:00:01", "id_hex": "0x1234abcd", "version": 1, "managed": true, "secret_note": "drop-nested-secret" },
                    { "name": "BaseStation-Bedroom", "mac": "02:00:00:00:00:02", "id_hex": "0xabc", "version": 2, "managed": true }
                  ],
                  "extensions": {
                    "access_token": "synthetic-session-secret",
                    "LHR-AABB1122": { "note": "ok" }
                  }
                }
                """);
            File.WriteAllText(trickyGuiLog,
                "station_id=0x1234abcd raw=1234ABCD short_prefixed=0x00000ABC short_pad=00000ABC short_lbl=id=abc prose=abc\n");
            var trickyCfgEscaped = JsonEncodedText.Encode(trickyCfgPath).ToString();
            DiagnosticsExporter.ExportZip(trickyZipPath, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = trickyCfgPath, // Verified owned daemon config path
                ConfigBindingVerified = true,
                GuiLogPath = trickyGuiLog,
                VrServerLogPath = null,
                RawStatusJson = $$"""{"service":"pico_index_bridge","pid":123,"instance_id":"secretinst99","config_path":"{{trickyCfgEscaped}}","config_explicit":true,"uptime_sec":10,"active_mask":3,"access_token":"should-be-dropped","align":{"locked":true,"mount_valid":true,"mount_source":"freeform-leak","mount_spacecal_uncalibrated":"not-a-bool"},"power":{"bs_state":"awake","no_pose_sec":0},"base_stations":[{"name":"A","mac":"02:00:00:00:00:01","id_hex":"1234ABCD","version":1,"managed":true,"awake":true,"last_ok":true}]}""",
                Snapshot = null
            });
            using (var trickyZip = ZipFile.OpenRead(trickyZipPath))
            {
                using var cr = new StreamReader(trickyZip.GetEntry("pib_config.sanitized.json")!.Open());
                var trickyOut = cr.ReadToEnd();
                using var sr = new StreamReader(trickyZip.GetEntry("status.sanitized.json")!.Open());
                var statusOut = sr.ReadToEnd();
                using var gr = new StreamReader(trickyZip.GetEntry("pib_gui.log")!.Open());
                var guiTrickyOut = gr.ReadToEnd();
                using var smr = new StreamReader(trickyZip.GetEntry("summary.txt")!.Open());
                var summaryTrickyOut = smr.ReadToEnd();
                Require(!trickyOut.Contains(numericToken) && !trickyOut.Contains("LHR-AABB1122") &&
                    !trickyOut.Contains("BaseStation-Bedroom") &&
                    !trickyOut.Contains("synthetic-session-secret") && !trickyOut.Contains("drop-nested-secret") &&
                    !trickyOut.Contains("drop-me") && !trickyOut.Contains("extensions") &&
                    !guiTrickyOut.Contains("1234abcd", StringComparison.OrdinalIgnoreCase) &&
                    !guiTrickyOut.Contains("00000ABC", StringComparison.OrdinalIgnoreCase) &&
                    !guiTrickyOut.Contains("id=abc", StringComparison.OrdinalIgnoreCase) &&
                    guiTrickyOut.Contains("prose=abc") &&
                    trickyOut.Contains("<redacted-token>") &&
                    trickyOut.Contains("\"base_stations\"") && trickyOut.Contains("\"managed\"") &&
                    summaryTrickyOut.Contains("omitted 3 unrecognized extension/unknown") &&
                    !summaryTrickyOut.Contains("synthetic-session-secret") &&
                    statusOut.Contains("\"active_mask\"") && !statusOut.Contains("should-be-dropped") &&
                    !statusOut.Contains("freeform-leak") && !statusOut.Contains("not-a-bool") &&
                    !statusOut.Contains("\"mount_source\"") && !statusOut.Contains("\"mount_spacecal_uncalibrated\"") &&
                    !statusOut.Contains("secretinst99") && !statusOut.Contains("tricky_config.json"),
                    "config allowlist drops extensions/credentials/offset unknowns, follows verified daemon config_path, and preserves schema");
            }
            // Live legacy daemon AND cached legacy snapshot without verified binding must BOTH omit adjacent config
            // (and an unverified live status claiming a config_path must never cause the exporter to open that path).
            var legacyBindZip = Path.Combine(dir, "diag_legacy_bind.zip");
            DiagnosticsExporter.ExportZip(legacyBindZip, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = cfgPath,
                ConfigBindingVerified = false,
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = $$"""{"service":"pico_index_bridge","pid":123,"instance_id":"unverified","config_path":"{{trickyCfgEscaped}}","config_explicit":true,"uptime_sec":10,"align":{"locked":true,"mount_valid":true},"power":{"bs_state":"awake","no_pose_sec":0},"base_stations":[],"devices":[]}""",
                Snapshot = null
            });
            using (var lbz = ZipFile.OpenRead(legacyBindZip))
            {
                Require(lbz.GetEntry("pib_config.sanitized.json") is null,
                    "unverified daemon status omits config instead of following untrusted config_path");
                using var smr = new StreamReader(lbz.GetEntry("summary.txt")!.Open());
                Require(smr.ReadToEnd().Contains("ownership or config binding could not be verified"),
                    "summary explains unverified config binding without disclosing paths");
            }
            var cachedLegacyZip = Path.Combine(dir, "diag_cached_legacy.zip");
            DiagnosticsExporter.ExportZip(cachedLegacyZip, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = cfgPath,
                ConfigBindingVerified = false,
                GuiLogPath = "",
                VrServerLogPath = null,
                RawStatusJson = null,
                Snapshot = offlineSnapshot
            });
            using (var clz = ZipFile.OpenRead(cachedLegacyZip))
            {
                Require(clz.GetEntry("pib_config.sanitized.json") is null,
                    "cached legacy snapshot applies the same unverified config omission rule as live status");
                using var smr = new StreamReader(clz.GetEntry("summary.txt")!.Open());
                Require(smr.ReadToEnd().Contains("ownership or config binding could not be verified"),
                    "cached snapshot summary explains unverified config omission");
            }

            // 400-line cutoff must sanitize complete records BEFORE truncating tail, and byte-truncated leading
            // fragments must be discarded when their opening record origin cannot be established.
            var cutoffLog = Path.Combine(dir, "cutoff_gui.log");
            var cutoffZip = Path.Combine(dir, "diag_cutoff.zip");
            var cutoffLines = new List<string>(405)
            {
                "2026-12-02 22:00:00 BLE OK: Study",
                "PrivateCutoffOffice (443322110099)"
            };
            for (int i = 0; i < 399; ++i)
                cutoffLines.Add($"2026-12-02 22:01:{i % 60:00} ordinary status line #{i}");
            File.WriteAllLines(cutoffLog, cutoffLines);
            DiagnosticsExporter.ExportZip(cutoffZip, new DiagnosticsInput
            {
                AppDirectory = dir,
                ConfigPath = "",
                GuiLogPath = cutoffLog,
                VrServerLogPath = null,
                RawStatusJson = null,
                Snapshot = null
            });
            using (var cz = ZipFile.OpenRead(cutoffZip))
            {
                using var gr = new StreamReader(cz.GetEntry("pib_gui.log")!.Open());
                var cOut = gr.ReadToEnd();
                Require(!cOut.Contains("PrivateCutoffOffice") && !cOut.Contains("443322110099") &&
                        cOut.Contains("ordinary status line #398"),
                    "400-line cutoff sanitizes complete BLE multiline records before taking tail");
            }
            var droppedFrag = DiagnosticsExporter.DropTruncatedLeadingFragment(
                "mid-line-fragment\nPrivateOrphanOffice (443322110099)\n" +
                "2026-12-02 22:05:00 PrivateCutoffOffice BLE OK: label (443322110099)\n" +
                "2026-12-02T22:05:00.500+08:00 gui_pid=1234 PrivateForgedOffice BLE OK: label (443322110099)\n" +
                "2026-12-02T22:05:01.000+08:00 gui_pid=1234 clean record",
                truncatedByBytes: true, isVrServerLog: false);
            var sanitizedDroppedFrag = new DiagnosticsSanitizer().SanitizeText(droppedFrag);
            Require(!sanitizedDroppedFrag.Contains("PrivateOrphanOffice") &&
                    !sanitizedDroppedFrag.Contains("PrivateCutoffOffice") &&
                    !sanitizedDroppedFrag.Contains("PrivateForgedOffice") &&
                    !sanitizedDroppedFrag.Contains("443322110099") &&
                    !sanitizedDroppedFrag.Contains("BLE OK") &&
                    sanitizedDroppedFrag.Contains("clean record"),
                "byte-truncated ambiguous leading lines including timestamp+BLE continuation are completely omitted");
            var vrTruncatedClean = DiagnosticsExporter.DropTruncatedLeadingFragment(
                "partial-cut-line\n" +
                "Wed Dec 02 2026 22:00:00.123456 - knuckles disconnected\n" +
                "Wed Dec 02 2026 22:00:01.123456 - [Info] PicoIndexBridge BLE OK: StudyRoom (AA:BB:CC:DD:EE:FF)\n" +
                "Wed Dec 02 2026 22:00:02.123456 - vrserver running",
                truncatedByBytes: true, isVrServerLog: true);
            var vrTruncatedFiltered = DiagnosticsExporter.FilterVrServerLog(vrTruncatedClean, new DiagnosticsSanitizer(), 500);
            Require(vrTruncatedFiltered.Contains("knuckles disconnected") &&
                    vrTruncatedFiltered.Contains("PicoIndexBridge BLE OK:") &&
                    !vrTruncatedFiltered.Contains("StudyRoom") &&
                    !vrTruncatedFiltered.Contains("AA:BB:CC:DD:EE:FF") &&
                    vrTruncatedFiltered.Contains("vrserver running"),
                "byte-truncated SteamVR log preserves all complete records after first confirmed SteamVR header");
            // Ambiguous byte-truncated SteamVR BLE continuation with arbitrary intervening text before BLE OK: must be dropped!
            var vrAmbiguousClean = DiagnosticsExporter.DropTruncatedLeadingFragment(
                "partial-cut-line\n" +
                "Wed Dec 02 2026 22:00:01.123456 - [Info] PicoIndexBridge PrivateOffice BLE OK: label (AA:BB:CC:DD:EE:FF)\n" +
                "Wed Dec 02 2026 22:00:02.123456 - vrserver running",
                truncatedByBytes: true, isVrServerLog: true);
            var vrAmbiguousFiltered = DiagnosticsExporter.FilterVrServerLog(vrAmbiguousClean, new DiagnosticsSanitizer(), 500);
            Require(!vrAmbiguousFiltered.Contains("PrivateOffice") &&
                    !vrAmbiguousFiltered.Contains("AA:BB:CC:DD:EE:FF") &&
                    !vrAmbiguousFiltered.Contains("BLE OK") &&
                    vrAmbiguousFiltered.Contains("vrserver running"),
                "byte-truncated SteamVR continuation with intervening text before BLE OK is omitted");
            // Timestamp-shaped continuation with NO BLE OK: on line 1, followed by orphan closing MAC on line 2!
            var vrMultilineOrphanClean = DiagnosticsExporter.DropTruncatedLeadingFragment(
                "partial-cut-line\n" +
                "Wed Dec 02 2026 22:00:00.123456 - [Info] knuckles PrivateOffice\n" +
                "continuation (020000000001)\n" +
                "Wed Dec 02 2026 22:00:02.123456 - vrserver running",
                truncatedByBytes: true, isVrServerLog: true);
            var vrMultilineOrphanFiltered = DiagnosticsExporter.FilterVrServerLog(vrMultilineOrphanClean, new DiagnosticsSanitizer(), 500);
            Require(!vrMultilineOrphanFiltered.Contains("PrivateOffice") &&
                    !vrMultilineOrphanFiltered.Contains("020000000001") &&
                    vrMultilineOrphanFiltered.Contains("vrserver running"),
                "byte-truncated SteamVR candidate followed by orphan closing MAC continuation is omitted");
            // Two consecutive timestamp-shaped continuation lines ending with orphan closing MAC must BOTH be omitted!
            var vrDoubleTsOrphanClean = DiagnosticsExporter.DropTruncatedLeadingFragment(
                "partial-cut-line\n" +
                "Wed Dec 02 2026 22:00:00.123456 - [Info] knuckles PrivateOffice\n" +
                "Wed Dec 02 2026 22:00:01.123456 - [Info] knuckles PrivateFloor (020000000001)\n" +
                "Wed Dec 02 2026 22:00:02.123456 - vrserver running",
                truncatedByBytes: true, isVrServerLog: true);
            var vrDoubleTsOrphanFiltered = DiagnosticsExporter.FilterVrServerLog(vrDoubleTsOrphanClean, new DiagnosticsSanitizer(), 500);
            Require(!vrDoubleTsOrphanFiltered.Contains("PrivateOffice") &&
                    !vrDoubleTsOrphanFiltered.Contains("PrivateFloor") &&
                    !vrDoubleTsOrphanFiltered.Contains("020000000001") &&
                    vrDoubleTsOrphanFiltered.Contains("vrserver running"),
                "two consecutive timestamp-shaped continuation lines before orphan closing MAC are both omitted");
        }
        finally
        {
            if (Directory.Exists(dir)) Directory.Delete(dir, recursive: true);
        }
    }

    private static bool HasAncestor<T>(DependencyObject? obj) where T : DependencyObject
    {
        while (obj is not null)
        {
            if (obj is T) return true;
            obj = VisualTreeHelper.GetParent(obj);
        }
        return false;
    }

    private sealed class FakeHandler : HttpMessageHandler
    {
        public List<string> Routes { get; } = [];
        public HttpStatusCode Code { get; set; } = HttpStatusCode.OK;
        public string? Body { get; set; }

        protected override Task<HttpResponseMessage> SendAsync(HttpRequestMessage request, CancellationToken cancellationToken)
        {
            Routes.Add($"{request.Method} {request.RequestUri}");
            return Task.FromResult(new HttpResponseMessage(Code)
                { Content = new StringContent(Body ?? (request.Method == HttpMethod.Get ? Fixture : """{"ok":true}""")) });
        }
    }

    private static RenderTargetBitmap CheckLayout(FrameworkElement root, Window window, int width, bool twoColumns)
    {
        const int height = 780;
        root.Measure(new Size(width, height));
        root.Arrange(new Rect(0, 0, width, height));
        root.UpdateLayout();
        var cards = (Panel)window.FindName("Cards");
        var second = VisualTreeHelper.GetOffset(cards.Children[1]);
        Require(twoColumns ? second.X > 0 && second.Y == 0 : second.X == 0 && second.Y > 0,
            $"responsive layout at {width} DIP ({second})");
        var bitmap = new RenderTargetBitmap(width, height, 96, 96, PixelFormats.Pbgra32);
        bitmap.Render(root);
        return bitmap;
    }

    private static void SavePng(BitmapSource bitmap, string path)
    {
        var png = new PngBitmapEncoder();
        png.Frames.Add(BitmapFrame.Create(bitmap));
        using var target = File.Create(path);
        png.Save(target);
    }

    private static string Label(Window window, string name) => ((TextBlock)window.FindName(name)).Text;

    private static BridgeStatus Parse(string json)
    {
        using var doc = JsonDocument.Parse(json);
        return BridgeStatus.Parse(doc.RootElement);
    }

    private static void Require(bool condition, string label)
    {
        if (!condition) throw new InvalidOperationException("Self-test failed: " + label);
    }

    [DllImport("user32.dll")]
    private static extern IntPtr GetWindowDpiAwarenessContext(IntPtr hwnd);

    [DllImport("user32.dll")]
    private static extern bool AreDpiAwarenessContextsEqual(IntPtr first, IntPtr second);

    [DllImport("user32.dll")] private static extern bool IsWindow(IntPtr hwnd);
    [DllImport("user32.dll")] private static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll", EntryPoint = "SendMessageW")]
    private static extern IntPtr SendMessage(IntPtr hwnd, int message, IntPtr wparam, IntPtr lparam);
}
