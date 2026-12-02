using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Threading;

namespace PicoIndexBridgeGui;

internal sealed record ConfigSaveResult(string Sha256, EditableConfig Committed);

internal sealed record EditableBaseStation(
    string Name,
    string Mac,
    string IdHex,
    int Version,
    bool Managed,
    JsonObject? OriginalJson = null,
    int? DiskIndex = null,
    string? Channel = null)
{
    public bool ValueEquals(EditableBaseStation other) =>
        Name == other.Name && Mac == other.Mac && IdHex == other.IdHex &&
        Version == other.Version && Managed == other.Managed;
}

internal sealed class EditableConfig
{
    private string headsetIp = "";
    private int headsetPort = 29755;
    private int statusPort = 29756;
    private string tokenHex = "";
    private int sendHz = 120;
    private bool steamvrSuppressHandTracking = true;
    private bool steamvrOverlayPulse = false;
    private bool suppressHandTracking = false;
    private bool autoReleaseForHandTracking = true;
    private double knucklesPutdownSec = 1.0;
    private bool defaultMainHandRight = true;
    private bool enableBlePower = true;
    private bool powerOffBodyTrackersOnSteamvrExit = true;
    private bool autoPowerOffUnknownTrackersOnExit = true;
    private int noPoseGraceSec = 60;
    private int bsSleepGraceSec = 180;
    private int headTrackerIdleOffSec = 120;
    private int bodyTrackerIdleOffSec = 300;
    private int controllerIdleOffSec = 300;

    private void ClearInvalid(string key, string? alias = null)
    {
        InvalidDiskFieldErrors.Remove(key);
        InvalidDiskFieldRawTexts.Remove(key);
        if (alias is not null)
        {
            InvalidDiskFieldErrors.Remove(alias);
            InvalidDiskFieldRawTexts.Remove(alias);
        }
    }

    public string HeadsetIp { get => headsetIp; set { headsetIp = value; ClearInvalid("headset_ip"); } }
    public int HeadsetPort { get => headsetPort; set { headsetPort = value; ClearInvalid("headset_port"); } }
    public int StatusPort { get => statusPort; set { statusPort = value; ClearInvalid("status_port"); } }
    public string TokenHex { get => tokenHex; set { tokenHex = value; ClearInvalid("token_hex"); } }
    public int SendHz { get => sendHz; set { sendHz = value; ClearInvalid("send_hz", "poll_hz"); } }

    public bool SteamvrSuppressHandTracking { get => steamvrSuppressHandTracking; set { steamvrSuppressHandTracking = value; ClearInvalid("steamvr_suppress_hand_tracking"); } }
    public bool SteamvrOverlayPulse { get => steamvrOverlayPulse; set { steamvrOverlayPulse = value; ClearInvalid("steamvr_overlay_pulse"); } }
    public bool SuppressHandTracking { get => suppressHandTracking; set { suppressHandTracking = value; ClearInvalid("suppress_hand_tracking"); } }
    public bool AutoReleaseForHandTracking { get => autoReleaseForHandTracking; set { autoReleaseForHandTracking = value; ClearInvalid("auto_release_for_hand_tracking"); } }
    public double KnucklesPutdownSec { get => knucklesPutdownSec; set { knucklesPutdownSec = value; ClearInvalid("knuckles_putdown_sec"); } }
    public bool DefaultMainHandRight { get => defaultMainHandRight; set { defaultMainHandRight = value; ClearInvalid("default_main_hand_right"); } }

    public bool EnableBlePower { get => enableBlePower; set { enableBlePower = value; ClearInvalid("enable_ble_power"); } }
    public bool PowerOffBodyTrackersOnSteamvrExit { get => powerOffBodyTrackersOnSteamvrExit; set { powerOffBodyTrackersOnSteamvrExit = value; ClearInvalid("power_off_body_trackers_on_steamvr_exit"); } }
    public bool AutoPowerOffUnknownTrackersOnExit { get => autoPowerOffUnknownTrackersOnExit; set { autoPowerOffUnknownTrackersOnExit = value; ClearInvalid("auto_power_off_unknown_trackers_on_exit"); } }
    public int NoPoseGraceSec { get => noPoseGraceSec; set { noPoseGraceSec = value; ClearInvalid("no_pose_grace_sec", "hmd_no_pose_grace_sec"); } }
    public int BsSleepGraceSec { get => bsSleepGraceSec; set { bsSleepGraceSec = value; ClearInvalid("bs_sleep_grace_sec"); } }
    public int HeadTrackerIdleOffSec { get => headTrackerIdleOffSec; set { headTrackerIdleOffSec = value; ClearInvalid("head_tracker_idle_off_sec"); } }
    public int BodyTrackerIdleOffSec { get => bodyTrackerIdleOffSec; set { bodyTrackerIdleOffSec = value; ClearInvalid("body_tracker_idle_off_sec"); } }
    public int ControllerIdleOffSec { get => controllerIdleOffSec; set { controllerIdleOffSec = value; ClearInvalid("controller_idle_off_sec"); } }

    // Device roles & base station management overrides (when explicit == false, daemon auto-discovers).
    public string HeadTrackerSerial { get; set; } = "";
    public string? InitialHeadTrackerRaw { get; set; }
    public bool BodyTrackersExplicit { get; set; } = false;
    public List<string> BodyTrackerSerials { get; set; } = [];
    public string? InitialBodyTrackersRawJson { get; set; }
    public bool BaseStationsExplicit { get; set; } = false;
    public List<EditableBaseStation> BaseStations { get; set; } = [];
    public string? InitialBaseStationsRawJson { get; set; }
    public bool LoadedFromExistingFile { get; set; } = false;
    public Dictionary<string, string?> InitialDiskRawValues { get; } = new(StringComparer.Ordinal);
    public Dictionary<string, string> InvalidDiskFieldErrors { get; } = new(StringComparer.Ordinal);
    public Dictionary<string, string> InvalidDiskFieldRawTexts { get; } = new(StringComparer.Ordinal);

    internal void SetLoadedScalars(
        string ip, int hp, int sp, string tok, int hz,
        bool svSup, bool svPulse, bool natSup, bool autoRel, double kd, bool mainRight,
        bool ble, bool bodyOff, bool unkOff, int np, int bs, int ht, int bt, int ct)
    {
        headsetIp = ip;
        headsetPort = hp;
        statusPort = sp;
        tokenHex = tok;
        sendHz = hz;
        steamvrSuppressHandTracking = svSup;
        steamvrOverlayPulse = svPulse;
        suppressHandTracking = natSup;
        autoReleaseForHandTracking = autoRel;
        knucklesPutdownSec = kd;
        defaultMainHandRight = mainRight;
        enableBlePower = ble;
        powerOffBodyTrackersOnSteamvrExit = bodyOff;
        autoPowerOffUnknownTrackersOnExit = unkOff;
        noPoseGraceSec = np;
        bsSleepGraceSec = bs;
        headTrackerIdleOffSec = ht;
        bodyTrackerIdleOffSec = bt;
        controllerIdleOffSec = ct;
    }

    public bool HasInvalidField(string key, string? alias = null) =>
        InvalidDiskFieldErrors.ContainsKey(key) || (alias is not null && InvalidDiskFieldErrors.ContainsKey(alias));

    public string? GetInitialRaw(string key) =>
        InitialDiskRawValues.TryGetValue(key, out var raw) ? raw : null;

    public bool HeadTrackerEquals(EditableConfig o) =>
        HeadTrackerSerial.Trim() == o.HeadTrackerSerial.Trim();

    public bool BodyTrackersEqual(EditableConfig o) =>
        BodyTrackersExplicit == o.BodyTrackersExplicit &&
        (!BodyTrackersExplicit || new HashSet<string>(NormalizeSerials(BodyTrackerSerials, HeadTrackerSerial), StringComparer.Ordinal)
            .SetEquals(NormalizeSerials(o.BodyTrackerSerials, o.HeadTrackerSerial)));

    public bool BaseStationsEqual(EditableConfig o) =>
        BaseStationsExplicit == o.BaseStationsExplicit &&
        (!BaseStationsExplicit || (BaseStations.Count == o.BaseStations.Count &&
            BaseStations.Zip(o.BaseStations).All(pair => pair.First.ValueEquals(pair.Second))));

    public bool RequiresRestartComparedTo(EditableConfig o) =>
        HeadsetIp.Trim() != o.HeadsetIp.Trim() ||
        HeadsetPort != o.HeadsetPort ||
        StatusPort != o.StatusPort ||
        TokenHex.Trim() != o.TokenHex.Trim();

    public bool ValueEquals(EditableConfig o) =>
        InvalidDiskFieldErrors.Count == o.InvalidDiskFieldErrors.Count &&
        InvalidDiskFieldErrors.Keys.All(o.InvalidDiskFieldErrors.ContainsKey) &&
        !RequiresRestartComparedTo(o) &&
        SendHz == o.SendHz &&
        SteamvrSuppressHandTracking == o.SteamvrSuppressHandTracking &&
        SteamvrOverlayPulse == o.SteamvrOverlayPulse &&
        SuppressHandTracking == o.SuppressHandTracking &&
        AutoReleaseForHandTracking == o.AutoReleaseForHandTracking &&
        Math.Abs(KnucklesPutdownSec - o.KnucklesPutdownSec) < 1e-9 &&
        DefaultMainHandRight == o.DefaultMainHandRight &&
        EnableBlePower == o.EnableBlePower &&
        PowerOffBodyTrackersOnSteamvrExit == o.PowerOffBodyTrackersOnSteamvrExit &&
        AutoPowerOffUnknownTrackersOnExit == o.AutoPowerOffUnknownTrackersOnExit &&
        NoPoseGraceSec == o.NoPoseGraceSec &&
        BsSleepGraceSec == o.BsSleepGraceSec &&
        HeadTrackerIdleOffSec == o.HeadTrackerIdleOffSec &&
        BodyTrackerIdleOffSec == o.BodyTrackerIdleOffSec &&
        ControllerIdleOffSec == o.ControllerIdleOffSec &&
        HeadTrackerEquals(o) &&
        BodyTrackersEqual(o) &&
        BaseStationsEqual(o);

    internal static List<string> NormalizeSerials(IEnumerable<string> serials, string? excludeHead = null)
    {
        var head = excludeHead?.Trim() ?? "";
        var seen = new HashSet<string>(StringComparer.Ordinal);
        var list = new List<string>();
        foreach (var raw in serials)
        {
            var s = raw?.Trim() ?? "";
            if (s.Length == 0 || (head.Length > 0 && s == head)) continue;
            if (seen.Add(s)) list.Add(s);
        }
        return list;
    }
}

internal static class ConfigEditor
{
    private static readonly JsonSerializerOptions WriteOptions = new() { WriteIndented = true };

    private static readonly string[] TrackedScalarKeys =
    [
        "headset_ip", "headset_port", "status_port", "token_hex", "send_hz", "poll_hz",
        "steamvr_suppress_hand_tracking", "steamvr_overlay_pulse", "suppress_hand_tracking",
        "auto_release_for_hand_tracking", "knuckles_putdown_sec", "default_main_hand_right",
        "enable_ble_power", "power_off_body_trackers_on_steamvr_exit",
        "auto_power_off_unknown_trackers_on_exit", "no_pose_grace_sec", "hmd_no_pose_grace_sec",
        "bs_sleep_grace_sec", "head_tracker_idle_off_sec", "body_tracker_idle_off_sec",
        "controller_idle_off_sec"
    ];

    // Distinguishes absent property (null), explicit JSON null ("null"), and any present value (string/number/bool/array/object).
    private static string? RawJsonOf(JsonObject root, string key) =>
        !root.ContainsKey(key) ? null : (root[key] is null ? "null" : root[key]!.ToJsonString());

    public static EditableConfig Load(string path)
    {
        if (!File.Exists(path)) return new EditableConfig();
        var root = ParseObject(File.ReadAllText(path, Encoding.UTF8));
        return ParseFromObject(root, loadedFromExistingFile: true);
    }

    private static EditableConfig ParseFromObject(JsonObject root, bool loadedFromExistingFile)
    {
        var cfg = new EditableConfig { LoadedFromExistingFile = loadedFromExistingFile };
        foreach (var k in TrackedScalarKeys)
            cfg.InitialDiskRawValues[k] = RawJsonOf(root, k);
        string ip = ReadStrictString(root, "headset_ip", cfg.HeadsetIp, cfg);
        int hp = ReadStrictInt(root, "headset_port", cfg.HeadsetPort, cfg, minValue: 1, maxValue: 65535);
        int sp = ReadStrictInt(root, "status_port", cfg.StatusPort, cfg, minValue: 1, maxValue: 65535);
        string tok = ReadStrictString(root, "token_hex", cfg.TokenHex, cfg);
        int hz = root.ContainsKey("send_hz")
            ? ReadStrictInt(root, "send_hz", cfg.SendHz, cfg, minValue: 30, maxValue: 250)
            : ReadStrictInt(root, "poll_hz", cfg.SendHz, cfg, minValue: 30, maxValue: 250);

        bool svSup = ReadStrictBool(root, "steamvr_suppress_hand_tracking", cfg.SteamvrSuppressHandTracking, cfg);
        bool svPulse = ReadStrictBool(root, "steamvr_overlay_pulse", cfg.SteamvrOverlayPulse, cfg);
        bool natSup = ReadStrictBool(root, "suppress_hand_tracking", cfg.SuppressHandTracking, cfg);
        bool autoRel = ReadStrictBool(root, "auto_release_for_hand_tracking", cfg.AutoReleaseForHandTracking, cfg);
        double kd = ReadStrictDouble(root, "knuckles_putdown_sec", cfg.KnucklesPutdownSec, cfg, minValue: 0.2, maxValue: 10.0);
        bool mainRight = ReadStrictBool(root, "default_main_hand_right", cfg.DefaultMainHandRight, cfg);

        bool ble = ReadStrictBool(root, "enable_ble_power", cfg.EnableBlePower, cfg);
        bool bodyOff = ReadStrictBool(root, "power_off_body_trackers_on_steamvr_exit", cfg.PowerOffBodyTrackersOnSteamvrExit, cfg);
        bool unkOff = ReadStrictBool(root, "auto_power_off_unknown_trackers_on_exit", cfg.AutoPowerOffUnknownTrackersOnExit, cfg);
        int np = root.ContainsKey("no_pose_grace_sec")
            ? ReadStrictInt(root, "no_pose_grace_sec", cfg.NoPoseGraceSec, cfg, minValue: 0)
            : ReadStrictInt(root, "hmd_no_pose_grace_sec", cfg.NoPoseGraceSec, cfg, minValue: 0);
        int bs = ReadStrictInt(root, "bs_sleep_grace_sec", cfg.BsSleepGraceSec, cfg, minValue: 0);
        int ht = ReadStrictInt(root, "head_tracker_idle_off_sec", cfg.HeadTrackerIdleOffSec, cfg, minValue: 0);
        int bt = ReadStrictInt(root, "body_tracker_idle_off_sec", cfg.BodyTrackerIdleOffSec, cfg, minValue: 0);
        int ct = ReadStrictInt(root, "controller_idle_off_sec", cfg.ControllerIdleOffSec, cfg, minValue: 0);
        cfg.SetLoadedScalars(ip, hp, sp, tok, hz, svSup, svPulse, natSup, autoRel, kd, mainRight, ble, bodyOff, unkOff, np, bs, ht, bt, ct);
        // Validate other recognized native daemon fields (non-UI) so malformed values cannot pass merged validation.
        _ = ReadStrictInt(root, "steamvr_handoff_delay_ms", 1500, cfg, minValue: 0);
        _ = ReadStrictInt(root, "lease_ms", 2000, cfg, minValue: 0);
        _ = ReadStrictBool(root, "use_explicit_grip", false, cfg);
        _ = ReadStrictString(root, "room_map_path", "", cfg);
        _ = ReadStrictString(root, "steam_db_path", "", cfg);
        _ = ReadStrictString(root, "steam_config_dir", "", cfg);
        ValidateOptionalStringArray(root, "keep_on_serials", cfg);
        ValidateOptionalStringArray(root, "body_tracker_serials", cfg);
        ValidateOptionalOffsetObject(root, "left_aim_offset", cfg);
        ValidateOptionalOffsetObject(root, "right_aim_offset", cfg);
        ValidateOptionalOffsetObject(root, "left_grip_offset", cfg);
        ValidateOptionalOffsetObject(root, "right_grip_offset", cfg);
        ValidateOptionalMountObject(root, "mount", cfg);

        if (root.ContainsKey("head_tracker_serial") && root["head_tracker_serial"] is not null &&
            !(root["head_tracker_serial"] is JsonValue htv && htv.TryGetValue<string>(out _)))
        {
            cfg.InvalidDiskFieldErrors["head_tracker_serial"] = L10n.T(
                "配置项 head_tracker_serial 必须为字符串。", "Config field 'head_tracker_serial' must be a string.");
        }
        cfg.HeadTrackerSerial = ReadString(root, "head_tracker_serial", "").Trim();
        cfg.InitialHeadTrackerRaw = RawJsonOf(root, "head_tracker_serial");
        cfg.InitialBodyTrackersRawJson = RawJsonOf(root, "body_tracker_serials");
        if (root["body_tracker_serials"] is JsonArray bodyArr)
        {
            cfg.BodyTrackersExplicit = true;
            var list = new List<string>();
            foreach (var item in bodyArr)
            {
                if (item is JsonValue v && v.TryGetValue<string>(out var s) && !string.IsNullOrWhiteSpace(s))
                    list.Add(s.Trim());
            }
            cfg.BodyTrackerSerials = EditableConfig.NormalizeSerials(list, cfg.HeadTrackerSerial);
        }
        cfg.InitialBaseStationsRawJson = RawJsonOf(root, "base_stations");
        if (root.ContainsKey("base_stations") && root["base_stations"] is not null && root["base_stations"] is not JsonArray)
        {
            cfg.InvalidDiskFieldErrors["base_stations"] = L10n.T(
                "配置项 base_stations 必须为数组。", "Config field 'base_stations' must be a JSON array.");
        }
        if (root["base_stations"] is JsonArray bsArr && bsArr.Count > 0)
        {
            cfg.BaseStationsExplicit = true;
            var list = new List<EditableBaseStation>();
            for (int bsIdx = 0; bsIdx < bsArr.Count; ++bsIdx)
            {
                if (bsArr[bsIdx] is not JsonObject obj)
                {
                    cfg.InvalidDiskFieldErrors[$"base_stations[{bsIdx}]"] = L10n.T(
                        $"base_stations[{bsIdx}] 必须为 JSON 对象。", $"base_stations[{bsIdx}] must be a JSON object.");
                    continue;
                }
                // Match native config.cpp: absent name/mac/managed use defaults, while explicit JSON null
                // or wrong types fail nlohmann::json::value() validation.
                if (obj.ContainsKey("name") && !(obj["name"] is JsonValue nv && nv.TryGetValue<string>(out _)))
                    cfg.InvalidDiskFieldErrors[$"base_stations[{bsIdx}].name"] = $"base_stations[{bsIdx}].name must be a string (not null or non-string).";
                if (obj.ContainsKey("mac") && !(obj["mac"] is JsonValue mv && mv.TryGetValue<string>(out _)))
                    cfg.InvalidDiskFieldErrors[$"base_stations[{bsIdx}].mac"] = $"base_stations[{bsIdx}].mac must be a string (not null or non-string).";
                if (obj.ContainsKey("id_hex") && obj["id_hex"] is not null && !(obj["id_hex"] is JsonValue iv && iv.TryGetValue<string>(out _)))
                    cfg.InvalidDiskFieldErrors[$"base_stations[{bsIdx}].id_hex"] = $"base_stations[{bsIdx}].id_hex must be a string.";
                if (obj.ContainsKey("managed") && !(obj["managed"] is JsonValue mgv && mgv.TryGetValue<bool>(out _)))
                    cfg.InvalidDiskFieldErrors[$"base_stations[{bsIdx}].managed"] = $"base_stations[{bsIdx}].managed must be a boolean (not null or non-boolean).";
                var name = ReadString(obj, "name", "");
                var mac = ReadString(obj, "mac", "");
                var idHex = ReadString(obj, "id_hex", "00000000");
                int ver = 1;
                if (obj.ContainsKey("version") && obj["version"] is not null)
                {
                    string vRaw = obj["version"]!.ToJsonString();
                    ver = !vRaw.Contains('.') && !vRaw.Contains('e') && !vRaw.Contains('E') &&
                          obj["version"] is JsonValue vv && vv.TryGetValue<int>(out var parsedVer) ? parsedVer : -1;
                }
                bool managed = ReadBool(obj, "managed", true);
                list.Add(new EditableBaseStation(name, mac, idHex, ver, managed, obj.DeepClone().AsObject(), DiskIndex: bsIdx));
            }
            if (list.Count > 0) cfg.BaseStations = list;
            else cfg.BaseStationsExplicit = false;
        }
        return cfg;
    }

    public static string StationKey(string mac, string idHex, string name)
    {
        if (!string.IsNullOrWhiteSpace(mac))
        {
            var hex = new string(mac.Where(Uri.IsHexDigit).ToArray()).ToUpperInvariant();
            if (hex.Length == 12) return "MAC:" + hex;
        }
        if (!string.IsNullOrWhiteSpace(idHex))
        {
            var id = new string(idHex.Where(Uri.IsHexDigit).ToArray()).ToUpperInvariant();
            if (id.Length > 0 && !id.All(c => c == '0')) return "ID:" + id;
        }
        return "NAME:" + name.Trim().ToUpperInvariant();
    }

    public static string ComputeBytesSha256(byte[] bytes) =>
        Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();

    public static bool IsValidMac(string mac)
    {
        int hex = 0;
        foreach (char c in mac)
        {
            if (c is ':' or '-' or ' ') continue;
            if (!Uri.IsHexDigit(c)) return false;
            ++hex;
        }
        return hex == 12;
    }

    public static string? Validate(EditableConfig cfg)
    {
        if (cfg.InvalidDiskFieldErrors.Count > 0)
            return cfg.InvalidDiskFieldErrors.Values.First();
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
        if (cfg.BaseStationsExplicit && cfg.BaseStations.Count > 0)
        {
            var seenMacs = new HashSet<string>(StringComparer.Ordinal);
            foreach (var bs in cfg.BaseStations)
            {
                if (string.IsNullOrWhiteSpace(bs.Mac) || !IsValidMac(bs.Mac))
                    return L10n.T($"基站 {bs.Name} 缺少有效的蓝牙 MAC 地址，无法保存为自定义基站列表。",
                                  $"Base station {bs.Name} is missing a valid Bluetooth MAC address and cannot be saved.");
                var normMac = new string(bs.Mac.Where(Uri.IsHexDigit).ToArray()).ToUpperInvariant();
                if (!seenMacs.Add(normMac))
                    return L10n.T($"基站 {bs.Name} 与列表中的其他项具有重复的蓝牙 MAC 地址。",
                                  $"Base station {bs.Name} duplicates a Bluetooth MAC address already in the list.");
                if (bs.Version is not (1 or 2))
                    return L10n.T($"基站 {bs.Name} 的协议版本无效（仅支持 v1 或 v2）。",
                                  $"Base station {bs.Name} has an invalid protocol version (expected v1 or v2).");
                uint parsedId = 0;
                bool hasId = !string.IsNullOrWhiteSpace(bs.IdHex);
                if (hasId && !TryParseStrictHex32(bs.IdHex, out parsedId))
                    return L10n.T($"基站 {bs.Name} 的 id_hex 格式无效（应为 1–8 位十六进制，可带 0x 前缀）。",
                                  $"Base station {bs.Name} has an invalid id_hex (expected 1-8 hex digits, optional 0x prefix).");
                if (bs.Managed && bs.Version == 1 && (!hasId || parsedId == 0))
                    return L10n.T($"托管的 HTC 1.0 基站 {bs.Name} 必须提供非零 32 位 id_hex 才能执行休眠。",
                                  $"Managed HTC v1 base station {bs.Name} requires a non-zero 32-bit id_hex for Sleep.");
            }
        }
        return null;
    }

    public static bool TryParseStrictHex32(string? idHex, out uint value)
    {
        value = 0;
        if (string.IsNullOrWhiteSpace(idHex)) return false;
        var clean = idHex.Trim();
        if (clean.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) clean = clean[2..];
        if (clean.Length is < 1 or > 8) return false;
        foreach (char c in clean)
        {
            if (!Uri.IsHexDigit(c)) return false;
        }
        return uint.TryParse(clean, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out value);
    }

    public static string Save(string path, EditableConfig cfg,
                              bool updateBaseStations = true,
                              string? expectedDiskBaseStationsRawJson = null,
                              bool checkStationConflict = false,
                              bool updateHeadTracker = true,
                              string? expectedDiskHeadTrackerRaw = null,
                              bool checkHeadConflict = false,
                              bool updateBodyTrackers = true,
                              string? expectedDiskBodyTrackersRawJson = null,
                              bool checkBodyConflict = false,
                              EditableConfig? baseline = null) =>
        SaveCommitted(path, cfg, updateBaseStations, expectedDiskBaseStationsRawJson, checkStationConflict,
            updateHeadTracker, expectedDiskHeadTrackerRaw, checkHeadConflict,
            updateBodyTrackers, expectedDiskBodyTrackersRawJson, checkBodyConflict, baseline).Sha256;

    // Preserves all existing keys (mount, aim/grip offsets, keep_on_serials, etc.) untouched.
    // Serializes cooperating writers via a per-path mutex, verifies destination bytes did not change
    // between read and commit, and returns both the exact committed SHA-256 and committed EditableConfig.
    public static ConfigSaveResult SaveCommitted(string path, EditableConfig cfg,
                              bool updateBaseStations = true,
                              string? expectedDiskBaseStationsRawJson = null,
                              bool checkStationConflict = false,
                              bool updateHeadTracker = true,
                              string? expectedDiskHeadTrackerRaw = null,
                              bool checkHeadConflict = false,
                              bool updateBodyTrackers = true,
                              string? expectedDiskBodyTrackersRawJson = null,
                              bool checkBodyConflict = false,
                              EditableConfig? baseline = null,
                              Action? beforeCommitHook = null,
                              Action? beforeReplaceHook = null,
                              Action? afterReplaceHook = null)
    {
        if (Validate(cfg) is { } err) throw new ArgumentException(err);
        string fullPath = Path.GetFullPath(path);
        string mutexName = @"Local\PicoIndexBridge.Cfg." + ComputeBytesSha256(Encoding.UTF8.GetBytes(fullPath.ToLowerInvariant()))[..32];
        using var mutex = new Mutex(false, mutexName);
        bool acquired = false;
        try
        {
            try { acquired = mutex.WaitOne(TimeSpan.FromSeconds(5)); }
            catch (AbandonedMutexException) { acquired = true; }
            if (!acquired)
                throw new IOException(L10n.T("等待配置文件写入锁超时，请稍后重试。", "Timed out waiting for config file lock; please retry."));

            bool fileExists = File.Exists(fullPath);
            if (baseline is not null && !baseline.LoadedFromExistingFile && fileExists)
                throw new IOException(L10n.T(
                    "检测到配置文件在打开设置期间被外部新建，请重新打开设置后再保存。",
                    "pib_config.json was created on disk while Settings was open; reopen Settings before saving."));
            if (baseline is not null && baseline.LoadedFromExistingFile && !fileExists)
                throw new IOException(L10n.T(
                    "检测到配置文件在打开设置期间被外部删除，已取消保存以避免写入不完整的副本，请重新打开设置。",
                    "pib_config.json was deleted on disk while Settings was open; save cancelled to avoid writing an incomplete copy."));

            byte[]? preReadBytes = fileExists ? File.ReadAllBytes(fullPath) : null;
            string? preReadSha256 = preReadBytes is not null ? ComputeBytesSha256(preReadBytes) : null;
            JsonObject root = preReadBytes is not null ? ParseObject(Encoding.UTF8.GetString(preReadBytes)) : new JsonObject();
            bool diffMode = baseline is not null && baseline.LoadedFromExistingFile && fileExists;

        void ApplyScalar(string key, bool changed, JsonNode value, string? legacyAlias = null)
        {
            bool fixingInvalidBaseline = diffMode && baseline!.HasInvalidField(key, legacyAlias) && !cfg.HasInvalidField(key, legacyAlias);
            if (diffMode)
            {
                if (!changed && !fixingInvalidBaseline) return;
                if (!string.Equals(RawJsonOf(root, key), baseline!.GetInitialRaw(key), StringComparison.Ordinal) ||
                    (legacyAlias is not null &&
                     !string.Equals(RawJsonOf(root, legacyAlias), baseline.GetInitialRaw(legacyAlias), StringComparison.Ordinal)))
                {
                    throw new IOException(L10n.T(
                        $"检测到配置项 {key} 在打开设置期间被外部修改，请重新打开设置后再修改。",
                        $"Config field '{key}' was modified on disk while Settings was open; reopen Settings before editing it."));
                }
            }
            root[key] = value;
            if (legacyAlias is not null) root.Remove(legacyAlias);
        }

        ApplyScalar("headset_ip", baseline is null || cfg.HeadsetIp.Trim() != baseline.HeadsetIp.Trim(), cfg.HeadsetIp.Trim());
        ApplyScalar("headset_port", baseline is null || cfg.HeadsetPort != baseline.HeadsetPort, cfg.HeadsetPort);
        ApplyScalar("status_port", baseline is null || cfg.StatusPort != baseline.StatusPort, cfg.StatusPort);
        ApplyScalar("token_hex", baseline is null || cfg.TokenHex.Trim() != baseline.TokenHex.Trim(), cfg.TokenHex.Trim());
        ApplyScalar("send_hz", baseline is null || cfg.SendHz != baseline.SendHz, cfg.SendHz, legacyAlias: "poll_hz");

        ApplyScalar("steamvr_suppress_hand_tracking", baseline is null || cfg.SteamvrSuppressHandTracking != baseline.SteamvrSuppressHandTracking, cfg.SteamvrSuppressHandTracking);
        ApplyScalar("steamvr_overlay_pulse", baseline is null || cfg.SteamvrOverlayPulse != baseline.SteamvrOverlayPulse, cfg.SteamvrOverlayPulse);
        ApplyScalar("suppress_hand_tracking", baseline is null || cfg.SuppressHandTracking != baseline.SuppressHandTracking, cfg.SuppressHandTracking);
        ApplyScalar("auto_release_for_hand_tracking", baseline is null || cfg.AutoReleaseForHandTracking != baseline.AutoReleaseForHandTracking, cfg.AutoReleaseForHandTracking);
        ApplyScalar("knuckles_putdown_sec", baseline is null || Math.Abs(cfg.KnucklesPutdownSec - baseline.KnucklesPutdownSec) >= 1e-9, cfg.KnucklesPutdownSec);
        ApplyScalar("default_main_hand_right", baseline is null || cfg.DefaultMainHandRight != baseline.DefaultMainHandRight, cfg.DefaultMainHandRight);

        ApplyScalar("enable_ble_power", baseline is null || cfg.EnableBlePower != baseline.EnableBlePower, cfg.EnableBlePower);
        ApplyScalar("power_off_body_trackers_on_steamvr_exit", baseline is null || cfg.PowerOffBodyTrackersOnSteamvrExit != baseline.PowerOffBodyTrackersOnSteamvrExit, cfg.PowerOffBodyTrackersOnSteamvrExit);
        ApplyScalar("auto_power_off_unknown_trackers_on_exit", baseline is null || cfg.AutoPowerOffUnknownTrackersOnExit != baseline.AutoPowerOffUnknownTrackersOnExit, cfg.AutoPowerOffUnknownTrackersOnExit);
        ApplyScalar("no_pose_grace_sec", baseline is null || cfg.NoPoseGraceSec != baseline.NoPoseGraceSec, cfg.NoPoseGraceSec, legacyAlias: "hmd_no_pose_grace_sec");
        ApplyScalar("bs_sleep_grace_sec", baseline is null || cfg.BsSleepGraceSec != baseline.BsSleepGraceSec, cfg.BsSleepGraceSec);
        ApplyScalar("head_tracker_idle_off_sec", baseline is null || cfg.HeadTrackerIdleOffSec != baseline.HeadTrackerIdleOffSec, cfg.HeadTrackerIdleOffSec);
        ApplyScalar("body_tracker_idle_off_sec", baseline is null || cfg.BodyTrackerIdleOffSec != baseline.BodyTrackerIdleOffSec, cfg.BodyTrackerIdleOffSec);
        ApplyScalar("controller_idle_off_sec", baseline is null || cfg.ControllerIdleOffSec != baseline.ControllerIdleOffSec, cfg.ControllerIdleOffSec);

        if (diffMode)
        {
            bool fixingHead = baseline!.HasInvalidField("head_tracker_serial") && !cfg.HasInvalidField("head_tracker_serial");
            bool fixingBody = baseline.HasInvalidField("body_tracker_serials") && !cfg.HasInvalidField("body_tracker_serials");
            bool fixingStations = baseline.InvalidDiskFieldErrors.Keys.Any(k => k.StartsWith("base_stations", StringComparison.Ordinal)) &&
                                  !cfg.InvalidDiskFieldErrors.Keys.Any(k => k.StartsWith("base_stations", StringComparison.Ordinal));
            updateHeadTracker = !cfg.HeadTrackerEquals(baseline) || fixingHead;
            checkHeadConflict = updateHeadTracker;
            expectedDiskHeadTrackerRaw = baseline.InitialHeadTrackerRaw;
            updateBodyTrackers = !cfg.BodyTrackersEqual(baseline) || fixingBody;
            checkBodyConflict = updateBodyTrackers;
            expectedDiskBodyTrackersRawJson = baseline.InitialBodyTrackersRawJson;
            updateBaseStations = !cfg.BaseStationsEqual(baseline) || fixingStations;
            checkStationConflict = updateBaseStations;
            expectedDiskBaseStationsRawJson = baseline.InitialBaseStationsRawJson;
        }

        var headSerial = cfg.HeadTrackerSerial.Trim();
        if (updateHeadTracker)
        {
            if (checkHeadConflict)
            {
                string? currentHeadRaw = RawJsonOf(root, "head_tracker_serial");
                if (!string.Equals(currentHeadRaw, expectedDiskHeadTrackerRaw, StringComparison.Ordinal))
                    throw new IOException(L10n.T(
                        "检测到配置文件中的头戴定位器在打开设置期间被外部修改，请重新打开设置后再修改。",
                        "head_tracker_serial was modified on disk while Settings was open; reopen Settings before editing it."));
            }
            if (headSerial.Length == 0) root.Remove("head_tracker_serial");
            else root["head_tracker_serial"] = headSerial;
        }

        if (updateBodyTrackers)
        {
            if (checkBodyConflict)
            {
                string? currentBodyRaw = RawJsonOf(root, "body_tracker_serials");
                if (!string.Equals(currentBodyRaw, expectedDiskBodyTrackersRawJson, StringComparison.Ordinal))
                    throw new IOException(L10n.T(
                        "检测到配置文件中的身体定位器列表在打开设置期间被外部修改，请重新打开设置后再修改。",
                        "body_tracker_serials was modified on disk while Settings was open; reopen Settings before editing it."));
            }
            if (!cfg.BodyTrackersExplicit)
            {
                root.Remove("body_tracker_serials");
            }
            else
            {
                var effectiveHead = updateHeadTracker ? headSerial : ReadString(root, "head_tracker_serial", "").Trim();
                var arr = new JsonArray();
                foreach (var s in EditableConfig.NormalizeSerials(cfg.BodyTrackerSerials, effectiveHead))
                    arr.Add(s);
                root["body_tracker_serials"] = arr;
            }
        }

        if (updateBaseStations)
        {
            if (checkStationConflict)
            {
                string? currentDiskRaw = RawJsonOf(root, "base_stations");
                if (!string.Equals(currentDiskRaw, expectedDiskBaseStationsRawJson, StringComparison.Ordinal))
                    throw new IOException(L10n.T(
                        "检测到配置文件中的基站列表在打开设置期间被外部修改，请重新打开设置后再修改基站项。",
                        "base_stations was modified on disk while Settings was open; reopen Settings before editing stations."));
            }
            if (!cfg.BaseStationsExplicit || cfg.BaseStations.Count == 0)
            {
                root.Remove("base_stations");
            }
            else
            {
                var latestByKey = new Dictionary<string, JsonObject>(StringComparer.Ordinal);
                if (root["base_stations"] is JsonArray existingArr)
                {
                    foreach (var item in existingArr)
                    {
                        if (item is not JsonObject existingObj) continue;
                        var key = StationKey(
                            ReadString(existingObj, "mac", ""),
                            ReadString(existingObj, "id_hex", ""),
                            ReadString(existingObj, "name", ""));
                        latestByKey.TryAdd(key, existingObj);
                    }
                }
                var arr = new JsonArray();
                foreach (var bs in cfg.BaseStations)
                {
                    var key = StationKey(bs.Mac, bs.IdHex, bs.Name);
                    JsonObject obj = latestByKey.TryGetValue(key, out var fresh)
                        ? fresh.DeepClone().AsObject()
                        : (bs.OriginalJson?.DeepClone().AsObject() ?? new JsonObject());
                    obj["name"] = bs.Name;
                    obj["mac"] = bs.Mac.Trim();
                    obj["id_hex"] = bs.IdHex.Trim();
                    obj["version"] = bs.Version;
                    obj["managed"] = bs.Managed;
                    arr.Add(obj);
                }
                root["base_stations"] = arr;
            }
        }

            // Validate the ENTIRE merged document before writing to disk so no invalid on-disk field
            // (such as a fractional integer like send_hz: 120.9) can survive a diff-mode save.
            var mergedCheck = ParseFromObject(ParseObject(root.ToJsonString(WriteOptions)), loadedFromExistingFile: true);
            if (Validate(mergedCheck) is { } mergedErr)
                throw new ArgumentException(mergedErr);

            var dir = Path.GetDirectoryName(fullPath) ?? Environment.CurrentDirectory;
            Directory.CreateDirectory(dir);
            byte[] bytes = new UTF8Encoding(false).GetBytes(root.ToJsonString(WriteOptions) + Environment.NewLine);
            string committedSha = ComputeBytesSha256(bytes);
            EditableConfig committedCfg = ParseFromObject(ParseObject(Encoding.UTF8.GetString(bytes)), loadedFromExistingFile: true);
            string tmp = Path.Combine(dir, $".{Path.GetFileName(fullPath)}.{Guid.NewGuid():N}.tmp");
            string backup = Path.Combine(dir, $".{Path.GetFileName(fullPath)}.{Guid.NewGuid():N}.bak");
            bool createdTmp = false;
            try
            {
                using (var fs = new FileStream(tmp, FileMode.CreateNew, FileAccess.Write, FileShare.None))
                {
                    createdTmp = true;
                    fs.Write(bytes, 0, bytes.Length);
                    fs.Flush(true);
                }
                beforeCommitHook?.Invoke();
                if (!fileExists)
                {
                    // Kernel-atomic non-overwriting create: fails with IOException if an external writer created fullPath.
                    File.Move(tmp, fullPath, overwrite: false);
                    createdTmp = false;
                }
                else
                {
                    // Fast pre-check avoids touching fullPath on common concurrent writes.
                    if (!File.Exists(fullPath) ||
                        !string.Equals(ComputeBytesSha256(File.ReadAllBytes(fullPath)), preReadSha256, StringComparison.Ordinal))
                    {
                        throw new IOException(L10n.T(
                            "检测到配置文件在保存写入过程中被外部修改，已取消覆盖以保护外部修改，请重试。",
                            "pib_config.json changed on disk during save; commit aborted to avoid overwriting the external edit."));
                    }
                    beforeReplaceHook?.Invoke();
                    // Atomic ReplaceFileW captures the exact displaced bytes into backup.
                    // Never delete backup until its SHA-256 is verified equal to preReadSha256; on mismatch or
                    // verification failure, preserve backup on disk and report its path rather than blindly
                    // overwriting fullPath (which may already contain an even newer external edit).
                    File.Replace(tmp, fullPath, backup, ignoreMetadataErrors: true);
                    createdTmp = false;
                    afterReplaceHook?.Invoke();
                    string displacedSha;
                    try
                    {
                        displacedSha = ComputeBytesSha256(File.ReadAllBytes(backup));
                    }
                    catch (Exception ex)
                    {
                        throw new IOException(L10n.T(
                            $"配置文件已替换，但校验被替换原件失败，原件已保留在 {Path.GetFileName(backup)} 中，请检查。",
                            $"pib_config.json was replaced, but verifying the displaced file failed; previous file preserved in {Path.GetFileName(backup)}."), ex);
                    }
                    if (!string.Equals(displacedSha, preReadSha256, StringComparison.Ordinal))
                    {
                        throw new IOException(L10n.T(
                            $"检测到配置文件在替换瞬间被外部修改，被替换的外部版本已完整保留在 {Path.GetFileName(backup)} 中（未盲目覆盖当前文件），请核对合并。",
                            $"pib_config.json changed during replacement; displaced external edit preserved in {Path.GetFileName(backup)} without overwriting current file."));
                    }
                    try { File.Delete(backup); } catch { }
                }
            }
            finally
            {
                if (createdTmp)
                {
                    try { File.Delete(tmp); } catch { }
                }
            }
            return new ConfigSaveResult(committedSha, committedCfg);
        }
        finally
        {
            if (acquired) mutex.ReleaseMutex();
        }
    }

    private static void AssertNoDuplicateJsonKeys(string jsonText)
    {
        var utf8 = Encoding.UTF8.GetBytes(jsonText);
        var reader = new Utf8JsonReader(utf8, new JsonReaderOptions
        {
            AllowTrailingCommas = true,
            CommentHandling = JsonCommentHandling.Skip
        });
        var stack = new Stack<HashSet<string>?>();
        while (reader.Read())
        {
            switch (reader.TokenType)
            {
                case JsonTokenType.StartObject:
                    stack.Push(new HashSet<string>(StringComparer.Ordinal));
                    break;
                case JsonTokenType.StartArray:
                    stack.Push(null);
                    break;
                case JsonTokenType.EndObject:
                case JsonTokenType.EndArray:
                    if (stack.Count > 0) stack.Pop();
                    break;
                case JsonTokenType.PropertyName:
                    if (stack.Count > 0 && stack.Peek() is { } keys)
                    {
                        string prop = reader.GetString() ?? "";
                        if (!keys.Add(prop))
                            throw new ArgumentException(L10n.T(
                                $"配置文件包含重复属性 \"{prop}\"（守护进程会拒绝加载），请先在 JSON 中修正后再保存。",
                                $"Config JSON contains duplicate property '{prop}' (rejected by daemon); fix it in JSON before saving."));
                    }
                    break;
            }
        }
    }

    private static JsonObject ParseObject(string text)
    {
        var clean = text.TrimStart('\uFEFF');
        AssertNoDuplicateJsonKeys(clean);
        var node = JsonNode.Parse(clean, documentOptions: new JsonDocumentOptions
        {
            AllowTrailingCommas = true, CommentHandling = JsonCommentHandling.Skip
        });
        if (node is not JsonObject obj)
            throw new IOException(L10n.T(
                "配置文件根节点必须是 JSON 对象（{ ... }），已取消读取或保存以保护原文件内容。",
                "Config root must be a JSON object ({ ... }); refused to read or overwrite a non-object file."));
        return obj;
    }

    private static string ReadString(JsonObject obj, string key, string fallback) =>
        obj[key] is JsonValue v && v.TryGetValue<string>(out var s) ? s : fallback;

    private static bool ReadBool(JsonObject obj, string key, bool fallback) =>
        obj[key] is JsonValue v && v.TryGetValue<bool>(out var b) ? b : fallback;

    private static string ReadStrictString(JsonObject obj, string key, string fallback, EditableConfig cfg)
    {
        if (!obj.ContainsKey(key)) return fallback;
        var node = obj[key];
        if (node is JsonValue v && v.TryGetValue<string>(out var s)) return s;
        string raw = node?.ToJsonString() ?? "null";
        cfg.InvalidDiskFieldRawTexts[key] = raw;
        cfg.InvalidDiskFieldErrors[key] = L10n.T(
            $"配置项 {key} 必须为字符串（当前磁盘值为 {raw}），请手动修正后再保存。",
            $"Config field '{key}' must be a string (found {raw} on disk); correct it explicitly before saving.");
        return fallback;
    }

    private static bool ReadStrictBool(JsonObject obj, string key, bool fallback, EditableConfig cfg)
    {
        if (!obj.ContainsKey(key)) return fallback;
        var node = obj[key];
        if (node is JsonValue v && v.TryGetValue<bool>(out var b)) return b;
        string raw = node?.ToJsonString() ?? "null";
        cfg.InvalidDiskFieldRawTexts[key] = raw;
        cfg.InvalidDiskFieldErrors[key] = L10n.T(
            $"配置项 {key} 必须为布尔值 true/false（当前磁盘值为 {raw}），请手动修正后再保存。",
            $"Config field '{key}' must be a JSON boolean true/false (found {raw} on disk); correct it explicitly before saving.");
        return fallback;
    }

    private static void ValidateOptionalStringArray(JsonObject obj, string key, EditableConfig cfg)
    {
        if (!obj.ContainsKey(key) || obj[key] is null) return;
        if (obj[key] is JsonArray arr && arr.All(item => item is JsonValue v && v.TryGetValue<string>(out _)))
            return;
        cfg.InvalidDiskFieldErrors[key] = L10n.T(
            $"配置项 {key} 必须为字符串数组（当前磁盘值类型无效），请手动修正后再保存。",
            $"Config field '{key}' must be an array of strings (invalid JSON type on disk); correct it explicitly before saving.");
    }

    private static bool IsFiniteJsonNumber(JsonNode? node)
    {
        if (node is not JsonValue) return false;
        try
        {
            using var doc = JsonDocument.Parse(node.ToJsonString());
            return doc.RootElement.ValueKind == JsonValueKind.Number &&
                   doc.RootElement.TryGetDouble(out double d) &&
                   double.IsFinite(d);
        }
        catch (JsonException) { return false; }
    }

    private static void ValidateOptionalOffsetObject(JsonObject obj, string key, EditableConfig cfg)
    {
        if (!obj.ContainsKey(key) || obj[key] is not JsonObject o) return;
        if (o.ContainsKey("pos_m") && o["pos_m"] is JsonArray arr && arr.Count == 3)
        {
            if (!arr.All(IsFiniteJsonNumber))
                cfg.InvalidDiskFieldErrors[$"{key}.pos_m"] = $"{key}.pos_m must contain 3 finite numbers.";
        }
        foreach (var angleKey in new[] { "yaw_deg", "pitch_deg", "roll_deg" })
        {
            if (o.ContainsKey(angleKey) && !IsFiniteJsonNumber(o[angleKey]))
                cfg.InvalidDiskFieldErrors[$"{key}.{angleKey}"] = $"{key}.{angleKey} must be a finite number.";
        }
    }

    private static void ValidateOptionalMountObject(JsonObject obj, string key, EditableConfig cfg)
    {
        if (!obj.ContainsKey(key) || obj[key] is not JsonObject m) return;
        bool overrideSs = false;
        if (m.ContainsKey("override_spacesync"))
        {
            if (m["override_spacesync"] is JsonValue ov && ov.TryGetValue<bool>(out var b))
                overrideSs = b;
            else
                cfg.InvalidDiskFieldErrors[$"{key}.override_spacesync"] = $"{key}.override_spacesync must be a boolean.";
        }
        if (overrideSs)
        {
            foreach (var numKey in new[] { "rel_qw", "rel_qx", "rel_qy", "rel_qz", "rel_tx", "rel_ty", "rel_tz", "hmd_scale" })
            {
                if (m.ContainsKey(numKey) && !IsFiniteJsonNumber(m[numKey]))
                    cfg.InvalidDiskFieldErrors[$"{key}.{numKey}"] = $"{key}.{numKey} must be a finite number.";
            }
        }
    }

    private static int ReadStrictInt(JsonObject obj, string key, int fallback, EditableConfig cfg, int? minValue = null, int? maxValue = null)
    {
        if (!obj.ContainsKey(key)) return fallback;
        var node = obj[key];
        if (node is null)
        {
            cfg.InvalidDiskFieldRawTexts[key] = "null";
            cfg.InvalidDiskFieldErrors[key] = L10n.T(
                $"配置项 {key} 的值无效（null），请输入有效整数。",
                $"Config field '{key}' has invalid non-integer value (null); enter a valid integer.");
            return fallback;
        }
        string raw = node.ToJsonString();
        try
        {
            using var doc = JsonDocument.Parse(raw);
            var el = doc.RootElement;
            if (el.ValueKind == JsonValueKind.Number &&
                !raw.Contains('.') && !raw.Contains('e') && !raw.Contains('E') &&
                el.TryGetInt32(out int val))
            {
                if ((minValue.HasValue && val < minValue.Value) || (maxValue.HasValue && val > maxValue.Value))
                {
                    cfg.InvalidDiskFieldRawTexts[key] = raw;
                    string rangeDesc = maxValue.HasValue ? $"{minValue}..{maxValue}" : $">= {minValue}";
                    cfg.InvalidDiskFieldErrors[key] = L10n.T(
                        $"配置项 {key} 超出允许范围 {rangeDesc}（当前为 {raw}），请手动修正后再保存。",
                        $"Config field '{key}' is outside allowed range {rangeDesc} (found {raw}); correct it explicitly before saving.");
                    return val;
                }
                return val;
            }
        }
        catch (JsonException) { }
        // Preserve EXACT raw JSON representation (including quotes for strings like "121") so the UI never
        // strips quotes and silently treats an untouched invalid string as a valid integer correction.
        cfg.InvalidDiskFieldRawTexts[key] = raw;
        cfg.InvalidDiskFieldErrors[key] = L10n.T(
            $"配置项 {key} 必须为整数（当前磁盘值为 {raw}），请手动修正后再保存。",
            $"Config field '{key}' must be an integer (found {raw} on disk); correct it explicitly before saving.");
        return fallback;
    }

    private static double ReadStrictDouble(JsonObject obj, string key, double fallback, EditableConfig cfg, double? minValue = null, double? maxValue = null)
    {
        if (!obj.ContainsKey(key)) return fallback;
        var node = obj[key];
        if (node is null)
        {
            cfg.InvalidDiskFieldRawTexts[key] = "null";
            cfg.InvalidDiskFieldErrors[key] = L10n.T(
                $"配置项 {key} 的值无效（null），请输入有效数字。",
                $"Config field '{key}' has invalid numeric value (null); enter a valid number.");
            return fallback;
        }
        string raw = node.ToJsonString();
        try
        {
            using var doc = JsonDocument.Parse(raw);
            var el = doc.RootElement;
            if (el.ValueKind == JsonValueKind.Number && el.TryGetDouble(out double d) && double.IsFinite(d))
            {
                if ((minValue.HasValue && d < minValue.Value) || (maxValue.HasValue && d > maxValue.Value))
                {
                    cfg.InvalidDiskFieldRawTexts[key] = raw;
                    cfg.InvalidDiskFieldErrors[key] = L10n.T(
                        $"配置项 {key} 超出允许范围 {minValue}..{maxValue}（当前为 {raw}），请手动修正后再保存。",
                        $"Config field '{key}' is outside allowed range {minValue}..{maxValue} (found {raw}); correct it explicitly before saving.");
                }
                return d;
            }
        }
        catch (JsonException) { }
        cfg.InvalidDiskFieldRawTexts[key] = raw;
        cfg.InvalidDiskFieldErrors[key] = L10n.T(
            $"配置项 {key} 必须为有效数字（当前磁盘值为 {raw}），请手动修正后再保存。",
            $"Config field '{key}' must be a valid finite number (found {raw} on disk); correct it explicitly before saving.");
        return fallback;
    }

    private static int ReadInt(JsonObject obj, string key, int fallback)
    {
        if (obj[key] is not JsonValue v) return fallback;
        string raw = v.ToJsonString();
        if (!raw.Contains('.') && !raw.Contains('e') && !raw.Contains('E') && v.TryGetValue<int>(out var i)) return i;
        return fallback;
    }
}
