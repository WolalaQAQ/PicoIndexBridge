using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Text.Json;

namespace PicoIndexBridgeGui;

internal sealed record Alignment(bool? Locked, double? PosError, double? RotError, double? HmdScale,
    bool? MountValid, string? PairMode, double? PairTime, long? Rejects, long? Relocations,
    string? MountSource = null, bool? SpaceCalUncalibrated = null);

internal sealed record PowerState(string? State, int? StateCode, double? NoPose, double? NoPoseGrace,
    double? SleepRemaining, double? SleepGrace, string? Reason);

internal sealed record BaseStation(string? Name, string? Id, bool? Managed, bool? Awake, bool? LastOk,
    string? Mac = null, int? Version = null, string? Channel = null);

internal sealed record Device(string? Role, string? Serial, bool? Connected, bool? Tracking,
    int? Battery, bool? Charging);

internal sealed record BridgeStatus(int? Pid, double? Uptime, double? LoopHz, double? TxHz,
    bool? SteamVr, bool? VrServer, bool? VrMonitor, bool? Lighthouse, bool? OpenVrActive,
    bool? ObserverActive, bool? HandSuppressed, string? FocusState, string? SteamVrTakeover,
    bool? HmdReachable, bool? Hmd6Dof, string? HeadsetIp, bool? VirtualActive, int? ActiveMask,
    int? PhysicalMask, Alignment Align, PowerState Power, BaseStation[] Stations, Device[] Devices, string[] Logs,
    string? InstanceId = null, bool NoBleOverride = false, string? ConfigPath = null, bool? ConfigExplicit = null)
{
    public static bool LooksLikePibStatus(JsonElement root)
    {
        if (root.ValueKind != JsonValueKind.Object) return false;
        if (root.Int("pid") is not > 0) return false;
        if (root.Number("uptime_sec") is not >= 0) return false;

        var align = root.Field("align");
        var power = root.Field("power");
        bool hasTypedAlign = align.ValueKind == JsonValueKind.Object &&
                             align.Bool("locked").HasValue &&
                             align.Bool("mount_valid").HasValue;
        bool hasTypedPower = power.ValueKind == JsonValueKind.Object &&
                             !string.IsNullOrEmpty(power.Text("bs_state")) &&
                             power.Number("no_pose_sec").HasValue;

        // Modern PIB daemons emit an explicit service discriminator + instance_id alongside align/power.
        if (root.TryGetProperty("service", out var svc))
        {
            return svc.ValueKind == JsonValueKind.String &&
                   string.Equals(svc.GetString(), "pico_index_bridge", StringComparison.Ordinal) &&
                   !string.IsNullOrWhiteSpace(root.Text("instance_id")) &&
                   hasTypedAlign && hasTypedPower;
        }

        // Legacy PIB v1.0.x daemons lack "service"/"instance_id" but always emit the full typed PIB schema.
        return root.Bool("steamvr_running").HasValue &&
               root.Bool("lh_active").HasValue &&
               root.Bool("hmd_reachable").HasValue &&
               hasTypedAlign &&
               hasTypedPower &&
               root.Field("base_stations").ValueKind == JsonValueKind.Array &&
               root.Field("devices").ValueKind == JsonValueKind.Array;
    }

    public static BridgeStatus Parse(JsonElement root)
    {
        if (root.ValueKind != JsonValueKind.Object)
            throw new JsonException(L10n.T("状态响应必须是 JSON 对象。", "Status response must be a JSON object."));
        var align = root.Field("align");
        var power = root.Field("power");
        return new(
            root.Int("pid") is > 0 and var pid ? pid : null,
            root.Number("uptime_sec"), root.Number("loop_hz"), root.Number("tx_hz"),
            root.Bool("steamvr_running"), root.Bool("vrserver_running"), root.Bool("vrmonitor_running"),
            root.Bool("lh_active"), root.Bool("openvr_active"), root.Bool("observer_active"),
            root.Bool("hand_suppressed"), root.Text("focus_state"), root.Text("steamvr_takeover"),
            root.Bool("hmd_reachable"), root.Bool("hmd_6dof"), root.Text("headset_ip"),
            root.Bool("virtual_active"), root.Int("active_mask"), root.Int("phys_pico_mask"),
            new(align.Bool("locked"), align.Number("pos_err_mm"), align.Number("rot_err_deg"),
                align.Number("hmd_scale"), align.Bool("mount_valid"), align.Text("pair_mode"),
                align.Number("pair_dt_ms"), align.Long("reject_count"), align.Long("relocal_count"),
                align.Text("mount_source"), align.Bool("mount_spacecal_uncalibrated")),
            new(power.Text("bs_state"), power.Int("bs_state_code"), power.Number("no_pose_sec"),
                power.Number("no_pose_grace_sec"), power.Number("bs_grace_remaining_sec"),
                power.Number("bs_sleep_grace_sec"), power.Text("last_reason")),
            root.Array("base_stations").Where(IsObject).Select(x => new BaseStation(x.Text("name"),
                x.Text("id_hex"), x.Bool("managed"), x.Bool("awake"), x.Bool("last_ok"),
                x.Text("mac"), x.Int("version"), x.Text("channel"))).ToArray(),
            root.Array("devices").Where(IsObject).Select(x => new Device(x.Text("role"), x.Text("serial"),
                x.Bool("connected"), x.Bool("tracking"), x.Int("battery_pct") is >= 0 and <= 100 and var n ? n : null,
                x.Bool("charging"))).ToArray(),
            root.Array("logs").Select(x => x.Text()).OfType<string>().TakeLast(80).ToArray(),
            root.Text("instance_id"),
            root.Bool("no_ble") == true,
            root.Text("config_path"),
            root.Bool("config_explicit"));
    }

    private static bool IsObject(JsonElement x) => x.ValueKind == JsonValueKind.Object;
}

internal static class JsonFields
{
    private static readonly CultureInfo Invariant = CultureInfo.InvariantCulture;

    public static JsonElement Field(this JsonElement x, string field) =>
        x.ValueKind == JsonValueKind.Object && x.TryGetProperty(field, out var value) ? value : default;

    public static string? Text(this JsonElement x) =>
        x.ValueKind == JsonValueKind.String && x.GetString() is { } v && !string.IsNullOrWhiteSpace(v) ? v : null;

    public static string? Text(this JsonElement x, string field) => x.Field(field).Text();

    public static bool? Bool(this JsonElement x, string field)
    {
        var v = x.Field(field);
        return v.ValueKind switch
        {
            JsonValueKind.True => true,
            JsonValueKind.False => false,
            JsonValueKind.Number when v.TryGetInt32(out var i) && i is 0 or 1 => i == 1,
            JsonValueKind.String when bool.TryParse(v.GetString(), out var b) => b,
            _ => null
        };
    }

    public static long? Long(this JsonElement x, string field)
    {
        var v = x.Field(field);
        if (v.ValueKind == JsonValueKind.Number && v.TryGetInt64(out var n)) return n;
        return long.TryParse(v.Text(), NumberStyles.Integer, Invariant, out n) ? n : null;
    }

    public static int? Int(this JsonElement x, string field) =>
        x.Long(field) is >= int.MinValue and <= int.MaxValue and var n ? (int)n : null;

    public static double? Number(this JsonElement x, string field)
    {
        var v = x.Field(field);
        return ((v.ValueKind == JsonValueKind.Number && v.TryGetDouble(out var n)) ||
            double.TryParse(v.Text(), NumberStyles.Float, Invariant, out n)) && double.IsFinite(n) ? n : null;
    }

    public static IEnumerable<JsonElement> Array(this JsonElement x, string field)
    {
        var v = x.Field(field);
        if (v.ValueKind == JsonValueKind.Array)
            foreach (var item in v.EnumerateArray()) yield return item;
    }
}
