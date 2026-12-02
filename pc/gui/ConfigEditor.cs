using System;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace PicoIndexBridgeGui;

internal sealed class EditableConfig
{
    public string HeadsetIp { get; set; } = "";
    public int HeadsetPort { get; set; } = 29755;
    public int StatusPort { get; set; } = 29756;
    public string TokenHex { get; set; } = "";
    public int SendHz { get; set; } = 120;

    public bool SteamvrSuppressHandTracking { get; set; } = true;
    public bool SteamvrOverlayPulse { get; set; } = false;
    public bool SuppressHandTracking { get; set; } = false;
    public bool AutoReleaseForHandTracking { get; set; } = true;
    public double KnucklesPutdownSec { get; set; } = 1.0;
    public bool DefaultMainHandRight { get; set; } = true;

    public bool EnableBlePower { get; set; } = true;
    public bool PowerOffBodyTrackersOnSteamvrExit { get; set; } = true;
    public bool AutoPowerOffUnknownTrackersOnExit { get; set; } = true;
    public int NoPoseGraceSec { get; set; } = 60;
    public int BsSleepGraceSec { get; set; } = 180;
    public int HeadTrackerIdleOffSec { get; set; } = 120;
    public int BodyTrackerIdleOffSec { get; set; } = 300;
    public int ControllerIdleOffSec { get; set; } = 300;

    public bool ValueEquals(EditableConfig o) =>
        HeadsetIp.Trim() == o.HeadsetIp.Trim() &&
        HeadsetPort == o.HeadsetPort &&
        StatusPort == o.StatusPort &&
        TokenHex.Trim() == o.TokenHex.Trim() &&
        SendHz == o.SendHz &&
        SteamvrSuppressHandTracking == o.SteamvrSuppressHandTracking &&
        SteamvrOverlayPulse == o.SteamvrOverlayPulse &&
        SuppressHandTracking == o.SuppressHandTracking &&
        AutoReleaseForHandTracking == o.AutoReleaseForHandTracking &&
        Math.Abs(Math.Round(KnucklesPutdownSec, 2) - Math.Round(o.KnucklesPutdownSec, 2)) < 1e-6 &&
        DefaultMainHandRight == o.DefaultMainHandRight &&
        EnableBlePower == o.EnableBlePower &&
        PowerOffBodyTrackersOnSteamvrExit == o.PowerOffBodyTrackersOnSteamvrExit &&
        AutoPowerOffUnknownTrackersOnExit == o.AutoPowerOffUnknownTrackersOnExit &&
        NoPoseGraceSec == o.NoPoseGraceSec &&
        BsSleepGraceSec == o.BsSleepGraceSec &&
        HeadTrackerIdleOffSec == o.HeadTrackerIdleOffSec &&
        BodyTrackerIdleOffSec == o.BodyTrackerIdleOffSec &&
        ControllerIdleOffSec == o.ControllerIdleOffSec;
}

internal static class ConfigEditor
{
    private static readonly JsonSerializerOptions WriteOptions = new() { WriteIndented = true };

    public static EditableConfig Load(string path)
    {
        var cfg = new EditableConfig();
        if (!File.Exists(path)) return cfg;
        var root = ParseObject(File.ReadAllText(path, Encoding.UTF8));
        cfg.HeadsetIp = ReadString(root, "headset_ip", cfg.HeadsetIp);
        cfg.HeadsetPort = ReadInt(root, "headset_port", cfg.HeadsetPort);
        cfg.StatusPort = ReadInt(root, "status_port", cfg.StatusPort);
        cfg.TokenHex = ReadString(root, "token_hex", cfg.TokenHex);
        cfg.SendHz = root.ContainsKey("send_hz")
            ? ReadInt(root, "send_hz", cfg.SendHz)
            : ReadInt(root, "poll_hz", cfg.SendHz);

        cfg.SteamvrSuppressHandTracking = ReadBool(root, "steamvr_suppress_hand_tracking", cfg.SteamvrSuppressHandTracking);
        cfg.SteamvrOverlayPulse = ReadBool(root, "steamvr_overlay_pulse", cfg.SteamvrOverlayPulse);
        cfg.SuppressHandTracking = ReadBool(root, "suppress_hand_tracking", cfg.SuppressHandTracking);
        cfg.AutoReleaseForHandTracking = ReadBool(root, "auto_release_for_hand_tracking", cfg.AutoReleaseForHandTracking);
        cfg.KnucklesPutdownSec = ReadDouble(root, "knuckles_putdown_sec", cfg.KnucklesPutdownSec);
        cfg.DefaultMainHandRight = ReadBool(root, "default_main_hand_right", cfg.DefaultMainHandRight);

        cfg.EnableBlePower = ReadBool(root, "enable_ble_power", cfg.EnableBlePower);
        cfg.PowerOffBodyTrackersOnSteamvrExit = ReadBool(root, "power_off_body_trackers_on_steamvr_exit", cfg.PowerOffBodyTrackersOnSteamvrExit);
        cfg.AutoPowerOffUnknownTrackersOnExit = ReadBool(root, "auto_power_off_unknown_trackers_on_exit", cfg.AutoPowerOffUnknownTrackersOnExit);
        cfg.NoPoseGraceSec = root.ContainsKey("no_pose_grace_sec")
            ? ReadInt(root, "no_pose_grace_sec", cfg.NoPoseGraceSec)
            : ReadInt(root, "hmd_no_pose_grace_sec", cfg.NoPoseGraceSec);
        cfg.BsSleepGraceSec = ReadInt(root, "bs_sleep_grace_sec", cfg.BsSleepGraceSec);
        cfg.HeadTrackerIdleOffSec = ReadInt(root, "head_tracker_idle_off_sec", cfg.HeadTrackerIdleOffSec);
        cfg.BodyTrackerIdleOffSec = ReadInt(root, "body_tracker_idle_off_sec", cfg.BodyTrackerIdleOffSec);
        cfg.ControllerIdleOffSec = ReadInt(root, "controller_idle_off_sec", cfg.ControllerIdleOffSec);
        return cfg;
    }

    public static string? Validate(EditableConfig cfg)
    {
        if (cfg.HeadsetPort is < 1 or > 65535)
            return L10n.T("头显 UDP 端口必须在 1–65535 之间。", "Headset UDP port must be between 1 and 65535.");
        if (cfg.StatusPort is < 1 or > 65535)
            return L10n.T("本机状态端口必须在 1–65535 之间（托盘面板依赖此端口）。", "Status API port must be between 1 and 65535 (required by the tray panel).");
        var token = cfg.TokenHex.Trim();
        if (token.Length != 64 || !token.All(Uri.IsHexDigit))
            return L10n.T("配对密钥必须为 64 位十六进制字符（见头显 /data/adb/pico_index_bridge/token.txt）。",
                "Auth token must be 64 hex characters (from headset /data/adb/pico_index_bridge/token.txt).");
        if (cfg.SendHz is < 30 or > 250)
            return L10n.T("发送频率必须在 30–250 Hz 之间。", "Send rate must be between 30 and 250 Hz.");
        if (!double.IsFinite(cfg.KnucklesPutdownSec) || cfg.KnucklesPutdownSec is < 0.2 or > 10.0)
            return L10n.T("放下静止判定时长必须在 0.2–10 秒之间。", "Put-down dwell must be between 0.2 and 10 seconds.");
        if (cfg.NoPoseGraceSec < 0 || cfg.BsSleepGraceSec < 0 || cfg.HeadTrackerIdleOffSec < 0 ||
            cfg.BodyTrackerIdleOffSec < 0 || cfg.ControllerIdleOffSec < 0)
            return L10n.T("电源与空闲超时时间不能为负数。", "Power and idle timeouts cannot be negative.");
        return null;
    }

    // Preserves all existing keys (mount, base_stations, aim/grip offsets, serials, etc.) untouched.
    public static void Save(string path, EditableConfig cfg)
    {
        if (Validate(cfg) is { } err) throw new ArgumentException(err);
        JsonObject root = File.Exists(path) ? ParseObject(File.ReadAllText(path, Encoding.UTF8)) : new JsonObject();

        root["headset_ip"] = cfg.HeadsetIp.Trim();
        root["headset_port"] = cfg.HeadsetPort;
        root["status_port"] = cfg.StatusPort;
        root["token_hex"] = cfg.TokenHex.Trim();
        root["send_hz"] = cfg.SendHz;

        root["steamvr_suppress_hand_tracking"] = cfg.SteamvrSuppressHandTracking;
        root["steamvr_overlay_pulse"] = cfg.SteamvrOverlayPulse;
        root["suppress_hand_tracking"] = cfg.SuppressHandTracking;
        root["auto_release_for_hand_tracking"] = cfg.AutoReleaseForHandTracking;
        root["knuckles_putdown_sec"] = Math.Round(cfg.KnucklesPutdownSec, 2);
        root["default_main_hand_right"] = cfg.DefaultMainHandRight;

        root["enable_ble_power"] = cfg.EnableBlePower;
        root["power_off_body_trackers_on_steamvr_exit"] = cfg.PowerOffBodyTrackersOnSteamvrExit;
        root["auto_power_off_unknown_trackers_on_exit"] = cfg.AutoPowerOffUnknownTrackersOnExit;
        root["no_pose_grace_sec"] = cfg.NoPoseGraceSec;
        root["bs_sleep_grace_sec"] = cfg.BsSleepGraceSec;
        root["head_tracker_idle_off_sec"] = cfg.HeadTrackerIdleOffSec;
        root["body_tracker_idle_off_sec"] = cfg.BodyTrackerIdleOffSec;
        root["controller_idle_off_sec"] = cfg.ControllerIdleOffSec;

        var dir = Path.GetDirectoryName(path);
        if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
        var tmp = path + ".tmp";
        File.WriteAllText(tmp, root.ToJsonString(WriteOptions) + Environment.NewLine, new UTF8Encoding(false));
        File.Move(tmp, path, overwrite: true);
    }

    private static JsonObject ParseObject(string text)
    {
        var clean = text.TrimStart('\uFEFF');
        var node = JsonNode.Parse(clean, documentOptions: new JsonDocumentOptions
        {
            AllowTrailingCommas = true, CommentHandling = JsonCommentHandling.Skip
        });
        return node as JsonObject ?? new JsonObject();
    }

    private static string ReadString(JsonObject obj, string key, string fallback) =>
        obj[key] is JsonValue v && v.TryGetValue<string>(out var s) ? s : fallback;

    private static bool ReadBool(JsonObject obj, string key, bool fallback) =>
        obj[key] is JsonValue v && v.TryGetValue<bool>(out var b) ? b : fallback;

    private static int ReadInt(JsonObject obj, string key, int fallback)
    {
        if (obj[key] is not JsonValue v) return fallback;
        if (v.TryGetValue<int>(out var i)) return i;
        if (v.TryGetValue<double>(out var d) && double.IsFinite(d)) return (int)Math.Round(d);
        if (v.TryGetValue<string>(out var s) && int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out i)) return i;
        return fallback;
    }

    private static double ReadDouble(JsonObject obj, string key, double fallback)
    {
        if (obj[key] is not JsonValue v) return fallback;
        if (v.TryGetValue<double>(out var d) && double.IsFinite(d)) return d;
        if (v.TryGetValue<string>(out var s) && double.TryParse(s, NumberStyles.Float, CultureInfo.InvariantCulture, out d) && double.IsFinite(d)) return d;
        return fallback;
    }
}
