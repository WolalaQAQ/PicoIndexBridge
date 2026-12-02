using System;
using System.Collections.Generic;
using System.IO;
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
            {"name":"HTC BS 演示 01","id_hex":"11223344","managed":true,"awake":true,"last_ok":true},
            {"name":"HTC BS 演示 02","id_hex":"55667788","managed":true,"awake":false,"last_ok":false}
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
            Require(full.Stations[0] == new BaseStation("HTC BS 演示 01", "11223344", true, true, true) &&
                full.Stations[1].LastOk == false, "station fields");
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
                    ((Button)window.FindName("CopyButton")).IsEnabled, "expanded logs");
                expander.IsExpanded = false;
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

                var uncalibrated = idle with { Align = idle.Align with { MountValid = false } };
                window.RenderStatus(uncalibrated, VisualStatus.From(uncalibrated, true, false));
                Require(Label(window, "HealthText") == "待标定", "uncalibrated badge");
                CheckDot((Ellipse)window.FindName("HealthDot"), 14, Palette.Brush(Palette.Warning).Color);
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
                using (var doc = JsonDocument.Parse(File.ReadAllText(tempCfgPath)))
                {
                    Require(doc.RootElement.GetProperty("mount").GetProperty("hmd_scale").GetDouble() == 1.0034 &&
                        doc.RootElement.GetProperty("left_aim_offset").GetProperty("yaw_deg").GetDouble() == 4.2,
                        "preserve untouched JSON sections");
                }
                loaded.TokenHex = "bad-token";
                Require(ConfigEditor.Validate(loaded) is not null, "reject invalid token");

                L10n.ForceChinese = true;
                var settings = new SettingsWindow(tempCfgPath, Path.GetTempPath(), null, daemonRunning: true)
                {
                    ShowInTaskbar = false
                };
                try
                {
                    _ = new WindowInteropHelper(settings).EnsureHandle();
                    if (report is not null)
                    {
                        var rootEl = (FrameworkElement)settings.Content;
                        rootEl.Measure(new Size(660, 740));
                        rootEl.Arrange(new Rect(0, 0, 660, 740));
                        rootEl.UpdateLayout();
                        var bmp = new RenderTargetBitmap(660, 740, 96, 96, PixelFormats.Pbgra32);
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
        handler.Body = """{"ok":false,"message":"test rejection"}""";
        try { await api.PostAsync(DaemonCommand.Wake, default).ConfigureAwait(false); }
        catch (InvalidOperationException e) when (e.Message == "test rejection") { return; }
        throw new InvalidOperationException("Expected a rejected command");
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
