using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.Encodings.Web;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace PicoIndexBridgeGui;

internal sealed class DiagnosticsInput
{
    public string AppDirectory { get; init; } = "";
    public string ConfigPath { get; init; } = "";
    public bool ConfigBindingVerified { get; init; } = false;
    public string? ConfigOmissionReason { get; init; }
    public string GuiLogPath { get; init; } = "";
    public string? VrServerLogPath { get; init; }
    public string? RawStatusJson { get; init; }
    public BridgeStatus? Snapshot { get; init; }
    public string? UserProfileOverride { get; init; }
    public string? UserNameOverride { get; init; }
}

internal sealed class DiagnosticsSanitizer
{
    private static readonly JsonSerializerOptions PrettyOptions = new()
    {
        WriteIndented = true,
        Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping
    };

    // Known config and status schema property names are preserved verbatim so short user identifiers
    // (such as a station named "A") can never corrupt the diagnostic JSON schema.
    private static readonly HashSet<string> KnownSchemaKeys = new(StringComparer.OrdinalIgnoreCase)
    {
        // Config keys
        "headset_ip", "headset_port", "status_port", "token_hex", "send_hz", "poll_hz",
        "head_tracker_serial", "keep_on_serials", "body_tracker_serials",
        "auto_power_off_unknown_trackers_on_exit", "enable_ble_power",
        "no_pose_grace_sec", "hmd_no_pose_grace_sec", "bs_sleep_grace_sec",
        "head_tracker_idle_off_sec", "body_tracker_idle_off_sec", "controller_idle_off_sec",
        "power_off_body_trackers_on_steamvr_exit", "steamvr_handoff_delay_ms", "lease_ms",
        "suppress_hand_tracking", "steamvr_suppress_hand_tracking", "steamvr_overlay_pulse",
        "auto_release_for_hand_tracking", "knuckles_putdown_sec", "default_main_hand_right",
        "use_explicit_grip", "room_map_path", "steam_db_path", "steam_config_dir",
        "mount", "override_spacesync", "discovered_hmd_serial",
        "rel_qw", "rel_qx", "rel_qy", "rel_qz", "rel_tx", "rel_ty", "rel_tz", "hmd_scale",
        "left_aim_offset", "right_aim_offset", "left_grip_offset", "right_grip_offset",
        "pos_m", "yaw_deg", "pitch_deg", "roll_deg",
        // Status & shared nested keys
        "service", "base_stations", "name", "mac", "id_hex", "version", "channel", "managed", "awake", "last_ok",
        "pid", "no_ble", "uptime_sec", "loop_hz", "tx_hz",
        "steamvr_running", "vrserver_running", "vrmonitor_running", "lh_active",
        "openvr_active", "observer_active", "hand_suppressed", "focus_state", "steamvr_takeover",
        "hmd_reachable", "hmd_6dof", "virtual_active", "active_mask", "phys_pico_mask", "active_source",
        "align", "locked", "pos_err_mm", "rot_err_deg", "mount_valid", "mount_source", "mount_spacecal_uncalibrated", "pair_mode", "pair_dt_ms",
        "reject_count", "relocal_count",
        "power", "bs_state", "bs_state_code", "no_pose_sec", "bs_grace_remaining_sec", "last_reason",
        "devices", "role", "serial", "connected", "tracking", "battery_pct", "charging", "logs"
    };

    private static readonly Regex TokenJsonRegex = new(
        @"""token_hex""\s*:\s*""[^""]*""",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex Hex64Regex = new(
        @"(?<![0-9a-fA-F])[0-9a-fA-F]{64}(?![0-9a-fA-F])",
        RegexOptions.Compiled);
    private static readonly Regex UserPathRegex = new(
        @"(?i)([A-Z]:(?:\\\\|\\|/)Users(?:\\\\|\\|/))([^\\/\r\n""']+?)(?=(?:\\\\|\\|/|$|""|'))",
        RegexOptions.Compiled);
    private static readonly Regex PrivateIpRegex = new(
        @"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|192\.168\.\d{1,3}\.\d{1,3}|169\.254\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[0-1])\.\d{1,3}\.\d{1,3})\b",
        RegexOptions.Compiled);
    private static readonly Regex MacRegex = new(
        @"(?<![0-9A-Fa-f])(?:(?:[0-9A-Fa-f]{2}[:\- ]){5}[0-9A-Fa-f]{2}|(?:[0-9A-Fa-f]{4}[:\-]){2}[0-9A-Fa-f]{4})(?![0-9A-Fa-f])",
        RegexOptions.Compiled);
    // Daemon BLE per-station log lines:
    //   "BLE OK: <station name> (<mac>)"
    //   "BLE FAIL: <station name> (<mac>): <err>"
    // Parsed in a single pass per event, including continuation lines from any legacy multiline station name.
    // BLE OK always uses the terminal "(<mac>)" slot; BLE FAIL matches a 12-hex-digit MAC slot before ": "
    // or EOL; any remaining ambiguous BLE event is redacted in full.
    private static readonly Regex BleSingleEntryRegex = new(
        @"(?<prefix>BLE\s+(?<kind>OK|FAIL):\s*)(?<rest>[\s\S]+)$",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex BleLinePrefixRegex = new(
        @"^(?<before>.*?)(?<prefix>BLE\s+(?<kind>OK|FAIL):\s*)(?<rest>.*)$",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex BleOkRestRegex = new(
        @"^([\s\S]+)\s*\(([^()]*)\)\s*$",
        RegexOptions.Compiled);
    private static readonly Regex BleOkMacRestRegex = new(
        @"^([\s\S]+)\s*\(((?:[0-9A-Fa-f][:\- ]*){11}[0-9A-Fa-f])\)\s*$",
        RegexOptions.Compiled);
    private static readonly Regex BleFailMacRestRegex = new(
        @"^([\s\S]+)\s*\(((?:[0-9A-Fa-f][:\- ]*){11}[0-9A-Fa-f])\)(?=$|:\s)([\s\S]*)$",
        RegexOptions.Compiled);
    private static readonly Regex BleClosingMacContinuationRegex = new(
        @"\(((?:[0-9A-Fa-f][:\- ]*){11}[0-9A-Fa-f])\)(?=\s*$|\s*:\s)",
        RegexOptions.Compiled);
    private static readonly Regex ParenthesizedCompactMacRegex = new(
        @"\([0-9A-Fa-f]{12}\)",
        RegexOptions.Compiled);
    private static readonly Regex InvalidMacLogRegex = new(
        @"(?i)(invalid Bluetooth MAC:\s*)([^\s,;]+)",
        RegexOptions.Compiled);
    private static readonly Regex PrefixedCompactMacRegex = new(
        @"(?i)(?<=\b(?:mac|addr|address|dev)[=:_ ])[0-9a-f]{12}(?![0-9a-f])",
        RegexOptions.Compiled);
    private static readonly Regex LhrSerialRegex = new(
        @"\bLHR-(?!ANON-\d+\b)[0-9A-Za-z]{4,16}\b",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex LhbNameRegex = new(
        @"\bLHB-[0-9A-Za-z]{4,16}\b",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex HtcBsNameRegex = new(
        @"\bHTC\s+BS\s+[0-9A-Fa-f]{4,12}\b",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex PicoSerialRegex = new(
        @"\bPA[0-9A-Z]{10,20}\b",
        RegexOptions.Compiled);

    private readonly string? userProfile;
    private readonly string? userName;
    private readonly Dictionary<string, string> serialMap = new(StringComparer.OrdinalIgnoreCase);
    private readonly HashSet<string> generatedSerialAliases = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, string> stationIdMap = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, string> stationNameMap = new(StringComparer.OrdinalIgnoreCase);
    private readonly HashSet<string> generatedStationAliases = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, Regex> knownMacRegexes = new(StringComparer.OrdinalIgnoreCase);
    private readonly HashSet<string> knownSecrets = new(StringComparer.OrdinalIgnoreCase);
    private readonly HashSet<string> knownHmdSerials = new(StringComparer.OrdinalIgnoreCase);

    public DiagnosticsSanitizer(string? userProfile = null, string? userName = null)
    {
        this.userProfile = string.IsNullOrWhiteSpace(userProfile)
            ? Environment.GetFolderPath(Environment.SpecialFolder.UserProfile)
            : userProfile;
        this.userName = string.IsNullOrWhiteSpace(userName)
            ? Environment.UserName
            : userName;
    }

    public bool TryRegisterJsonNode(JsonNode? node)
    {
        if (node is null) return false;
        RegisterFromNode(node);
        return true;
    }

    public static bool TryParseStrictJsonObject(string? rawJson, out JsonObject? obj, out string? errorReason,
                                                Func<JsonElement, bool>? rootValidator = null,
                                                string? validationFailureReason = null)
    {
        obj = null;
        errorReason = null;
        if (string.IsNullOrWhiteSpace(rawJson))
        {
            errorReason = "empty JSON";
            return false;
        }
        try
        {
            using var doc = JsonDocument.Parse(rawJson.TrimStart('\uFEFF'), new JsonDocumentOptions
            {
                AllowTrailingCommas = true,
                CommentHandling = JsonCommentHandling.Skip
            });
            if (doc.RootElement.ValueKind != JsonValueKind.Object)
            {
                errorReason = "top-level JSON value is not an object";
                return false;
            }
            if (rootValidator is not null && !rootValidator(doc.RootElement))
            {
                errorReason = validationFailureReason ?? "schema validation failed";
                return false;
            }
            if (!TryConvertUnique(doc.RootElement, out var converted, out bool hadDuplicate) || converted is not JsonObject rootObj)
            {
                // Keep errorReason completely content-free so rejected keys can never leak into summary.txt.
                errorReason = hadDuplicate ? "duplicate JSON property" : "malformed JSON";
                return false;
            }
            obj = rootObj;
            return true;
        }
        catch (Exception e) when (e is JsonException or InvalidOperationException)
        {
            errorReason = "malformed JSON";
            return false;
        }
    }

    private static bool TryConvertUnique(JsonElement el, out JsonNode? node, out bool hadDuplicate)
    {
        hadDuplicate = false;
        switch (el.ValueKind)
        {
            case JsonValueKind.Object:
            {
                var obj = new JsonObject();
                var seen = new HashSet<string>(StringComparer.Ordinal);
                foreach (var prop in el.EnumerateObject())
                {
                    if (!seen.Add(prop.Name))
                    {
                        node = null;
                        hadDuplicate = true;
                        return false;
                    }
                    if (!TryConvertUnique(prop.Value, out var child, out hadDuplicate))
                    {
                        node = null;
                        return false;
                    }
                    obj[prop.Name] = child;
                }
                node = obj;
                return true;
            }
            case JsonValueKind.Array:
            {
                var arr = new JsonArray();
                foreach (var item in el.EnumerateArray())
                {
                    if (!TryConvertUnique(item, out var child, out hadDuplicate))
                    {
                        node = null;
                        return false;
                    }
                    arr.Add(child);
                }
                node = arr;
                return true;
            }
            case JsonValueKind.String:
                node = JsonValue.Create(el.GetString());
                return true;
            case JsonValueKind.True:
                node = JsonValue.Create(true);
                return true;
            case JsonValueKind.False:
                node = JsonValue.Create(false);
                return true;
            case JsonValueKind.Null:
            case JsonValueKind.Undefined:
                node = null;
                return true;
            case JsonValueKind.Number:
                node = JsonNode.Parse(el.GetRawText());
                return true;
            default:
                node = null;
                return false;
        }
    }

    public void RegisterFromSnapshot(BridgeStatus? snapshot)
    {
        if (snapshot is null) return;
        foreach (var d in snapshot.Devices)
        {
            if (!string.IsNullOrWhiteSpace(d.Serial)) MapDeviceSerial(d.Serial.Trim());
        }
        foreach (var s in snapshot.Stations)
        {
            if (!string.IsNullOrWhiteSpace(s.Mac)) RegisterMac(s.Mac);
            if (!string.IsNullOrWhiteSpace(s.Id)) MapStationId(s.Id);
            if (!string.IsNullOrWhiteSpace(s.Name)) MapStationName(s.Name);
        }
    }

    private void RegisterFromNode(JsonNode node)
    {
        if (node is JsonObject obj)
        {
            if (TryGetString(obj, "token_hex", out var tok) && tok.Length >= 8)
            {
                knownSecrets.Add(tok);
            }
            else if (obj["token_hex"] is JsonValue rawTok)
            {
                var raw = rawTok.ToJsonString().Trim('"');
                if (raw.Length >= 8) knownSecrets.Add(raw);
            }
            if (TryGetString(obj, "discovered_hmd_serial", out var hmd) && hmd.Length >= 4) knownHmdSerials.Add(hmd);
            if (TryGetString(obj, "head_tracker_serial", out var head)) MapDeviceSerial(head);
            RegisterSerialArray(obj["keep_on_serials"] as JsonArray);
            RegisterSerialArray(obj["body_tracker_serials"] as JsonArray);

            if (obj["devices"] is JsonArray devices)
            {
                foreach (var item in devices)
                {
                    if (item is JsonObject d && TryGetString(d, "serial", out var ser))
                        MapDeviceSerial(ser);
                }
            }
            if (obj["base_stations"] is JsonArray stations)
            {
                foreach (var item in stations)
                {
                    if (item is not JsonObject st) continue;
                    if (TryGetString(st, "mac", out var mac)) RegisterMac(mac);
                    if (TryGetString(st, "id_hex", out var id)) MapStationId(id);
                    if (TryGetString(st, "name", out var name)) MapStationName(name);
                }
            }
            foreach (var kv in obj)
            {
                if (kv.Value is JsonObject or JsonArray) RegisterFromNode(kv.Value);
            }
        }
        else if (node is JsonArray arr)
        {
            foreach (var item in arr)
            {
                if (item is JsonObject or JsonArray) RegisterFromNode(item);
            }
        }
    }

    private void RegisterSerialArray(JsonArray? arr)
    {
        if (arr is null) return;
        foreach (var item in arr)
        {
            if (item is JsonValue v && v.TryGetValue<string>(out var s) && !string.IsNullOrWhiteSpace(s))
                MapDeviceSerial(s.Trim());
        }
    }

    private void RegisterMac(string mac)
    {
        var hex = new string(mac.Where(Uri.IsHexDigit).ToArray()).ToUpperInvariant();
        if (hex.Length != 12 || knownMacRegexes.ContainsKey(hex)) return;
        var pattern = "(?i)(?<![0-9a-f])" + string.Join(@"[:\- ]*", hex.Select(c => c.ToString())) + "(?![0-9a-f])";
        knownMacRegexes[hex] = new Regex(pattern, RegexOptions.Compiled);
    }

    public string SanitizeLogEntry(string entry) => SanitizeTextCore(entry, singleLogEntry: true);

    public string SanitizeText(string text) => SanitizeTextCore(text, singleLogEntry: false);

    // Processes one line through the stateful multiline BLE redactor (Step 2) so large log files can be
    // streamed from offset 0 with exact multiline state while retaining only the last N sanitized lines.
    public string SanitizeStreamingBleStep(string line, ref bool inIncompleteBle)
    {
        if (string.IsNullOrEmpty(line)) return line;
        string s = RedactUserPaths(line);
        if (inIncompleteBle)
        {
            var closeMac = BleClosingMacContinuationRegex.Match(s);
            if (closeMac.Success)
            {
                RegisterMac(closeMac.Groups[1].Value);
                inIncompleteBle = false;
            }
            return "<ble-continuation-redacted>";
        }
        if (s.Contains("BLE ", StringComparison.OrdinalIgnoreCase))
        {
            var m = BleLinePrefixRegex.Match(s);
            if (m.Success)
            {
                var before = m.Groups["before"].Value;
                var prefix = m.Groups["prefix"].Value;
                var kind = m.Groups["kind"].Value;
                var rest = m.Groups["rest"].Value;
                bool complete = string.Equals(kind, "OK", StringComparison.OrdinalIgnoreCase)
                    ? BleOkMacRestRegex.IsMatch(rest)
                    : BleFailMacRestRegex.IsMatch(rest);
                inIncompleteBle = !complete;
                return InvalidMacLogRegex.Replace(before + RedactSingleBleEvent(prefix, kind, rest, allowNonMacOk: false), "$1<mac-redacted>");
            }
        }
        return InvalidMacLogRegex.Replace(s, "$1<mac-redacted>");
    }

    public string SanitizeTextPostBle(string text)
    {
        if (string.IsNullOrEmpty(text)) return text;
        string s = RedactUserPaths(text);
        s = InvalidMacLogRegex.Replace(s, "$1<mac-redacted>");
        return ApplyPostBleRedactions(s);
    }

    private string RedactUserPaths(string s)
    {
        if (!string.IsNullOrWhiteSpace(userProfile))
        {
            s = ReplaceOrdinalIgnoreCase(s, userProfile, @"C:\Users\<user>");
            s = ReplaceOrdinalIgnoreCase(s, userProfile.Replace('\\', '/'), "C:/Users/<user>");
            s = ReplaceOrdinalIgnoreCase(s, userProfile.Replace("\\", @"\\"), @"C:\\Users\\<user>");
        }
        if (!string.IsNullOrWhiteSpace(userName) && userName.Length >= 2)
        {
            s = Regex.Replace(s, $@"(?i)([A-Z]:(?:\\\\|\\|/)Users(?:\\\\|\\|/)){Regex.Escape(userName)}(?=(?:\\\\|\\|/|$|""|'|\s))",
                "$1<user>");
            s = Regex.Replace(s, $@"(?i)(?<=[\\/]){Regex.Escape(userName)}(?=[\\/""']|$)", "<user>");
        }
        return UserPathRegex.Replace(s, "$1<user>");
    }

    private string SanitizeTextCore(string text, bool singleLogEntry)
    {
        if (string.IsNullOrEmpty(text)) return text;
        string s = RedactUserPaths(text);

        // 2. Redact BLE per-station log events (including any embedded newlines) even if the station was later removed.
        if (singleLogEntry)
        {
            s = BleSingleEntryRegex.Replace(s, m => RedactSingleBleEvent(
                m.Groups["prefix"].Value, m.Groups["kind"].Value, m.Groups["rest"].Value, allowNonMacOk: true));
        }
        else if (s.Contains("BLE ", StringComparison.OrdinalIgnoreCase))
        {
            s = RedactFlatBleLines(s);
        }
        s = InvalidMacLogRegex.Replace(s, "$1<mac-redacted>");
        return ApplyPostBleRedactions(s);
    }

    private string ApplyPostBleRedactions(string s)
    {

        // 3. Redact known secrets and hardware identifiers across all accepted spellings.
        //    Skip unrestricted free-text substring replacement for very short (<4 char) station/device names
        //    so a station named "A" never corrupts prose; structured fields, BLE log slots, and unambiguous
        //    prefixed/padded/labeled station ID forms are always redacted regardless of length.
        foreach (var secret in knownSecrets)
            s = ReplaceOrdinalIgnoreCase(s, secret, "<redacted-token>");
        foreach (var hmd in knownHmdSerials)
            s = ReplaceOrdinalIgnoreCase(s, hmd, "<hmd-serial-redacted>");
        foreach (var rx in knownMacRegexes.Values)
            s = rx.Replace(s, "<mac-redacted>");
        foreach (var kv in stationNameMap.Where(k => k.Key.Length >= 4).OrderByDescending(k => k.Key.Length))
            s = ReplaceOrdinalIgnoreCase(s, kv.Key, kv.Value);
        foreach (var kv in stationIdMap)
        {
            var canonical = kv.Key;
            var minimal = canonical.TrimStart('0');
            if (minimal.Length == 0) continue;
            s = Regex.Replace(s, $@"(?i)(?<![0-9a-f])0x0*{Regex.Escape(minimal)}(?![0-9a-f])", kv.Value);
            if (canonical.Length == 8)
                s = Regex.Replace(s, $@"(?i)(?<![0-9a-f]){Regex.Escape(canonical)}(?![0-9a-f])", kv.Value);
            s = Regex.Replace(s, $@"(?i)(?<=\b(?:id|id_hex|station_id|bs_id)\s*[=:]\s*)0*{Regex.Escape(minimal)}(?![0-9a-f])", kv.Value);
            if (minimal.Length >= 4)
                s = Regex.Replace(s, $@"(?i)(?<![0-9a-f])0*{Regex.Escape(minimal)}(?![0-9a-f])", kv.Value);
        }
        foreach (var kv in serialMap.Where(k => k.Key.Length >= 4).OrderByDescending(k => k.Key.Length))
            s = ReplaceOrdinalIgnoreCase(s, kv.Key, kv.Value);

        // 4. Generic fallback patterns for unregistered tokens, LAN IPs, MACs, and hardware IDs.
        s = TokenJsonRegex.Replace(s, @"""token_hex"": ""<redacted-token>""");
        s = Hex64Regex.Replace(s, "<redacted-hex64>");
        s = PrivateIpRegex.Replace(s, "<lan-ip>");
        s = MacRegex.Replace(s, "<mac-redacted>");
        s = PrefixedCompactMacRegex.Replace(s, "<mac-redacted>");
        s = ParenthesizedCompactMacRegex.Replace(s, "(<mac-redacted>)");
        s = PicoSerialRegex.Replace(s, "<hmd-serial-redacted>");
        s = LhbNameRegex.Replace(s, m => MapStationName(m.Value));
        s = HtcBsNameRegex.Replace(s, m => MapStationName(m.Value));
        s = LhrSerialRegex.Replace(s, m => MapDeviceSerial(m.Value));
        return s;
    }

    private string RedactSingleBleEvent(string prefix, string kind, string rest, bool allowNonMacOk)
    {
        if (string.Equals(kind, "OK", StringComparison.OrdinalIgnoreCase))
        {
            var okMatch = (allowNonMacOk ? BleOkRestRegex : BleOkMacRestRegex).Match(rest);
            if (okMatch.Success)
            {
                var stName = okMatch.Groups[1].Value.Trim();
                var rawMac = okMatch.Groups[2].Value.Trim();
                if (rawMac.Length > 0) RegisterMac(rawMac);
                return $"{prefix}{MapStationName(stName)} (<mac-redacted>)";
            }
            return $"{prefix}<station-redacted> (<mac-redacted>)";
        }
        var failMatch = BleFailMacRestRegex.Match(rest);
        if (failMatch.Success)
        {
            var stName = failMatch.Groups[1].Value.Trim();
            var rawMac = failMatch.Groups[2].Value.Trim();
            var tail = failMatch.Groups[3].Value.Replace("\r", " ").Replace("\n", " ");
            if (rawMac.Length > 0) RegisterMac(rawMac);
            return $"{prefix}{MapStationName(stName)} (<mac-redacted>){tail}";
        }
        return $"{prefix}<station-redacted> (<mac-redacted>)";
    }

    private string RedactFlatBleLines(string text)
    {
        var lines = Regex.Split(text, @"\r\n|\r|\n");
        var outLines = new List<string>(lines.Length);
        bool inIncompleteBle = false;
        foreach (var line in lines)
        {
            // Always resolve an outstanding multiline BLE continuation BEFORE inspecting for a new BLE prefix,
            // so continuation text like "PrivateOffice BLE OK: label (443322110099)" can never emit "PrivateOffice".
            if (inIncompleteBle)
            {
                var closeMac = BleClosingMacContinuationRegex.Match(line);
                if (closeMac.Success)
                {
                    RegisterMac(closeMac.Groups[1].Value);
                    outLines.Add("<ble-continuation-redacted>");
                    inIncompleteBle = false;
                }
                else
                {
                    outLines.Add("<ble-continuation-redacted>");
                }
                continue;
            }
            var m = BleLinePrefixRegex.Match(line);
            if (m.Success)
            {
                var before = m.Groups["before"].Value;
                var prefix = m.Groups["prefix"].Value;
                var kind = m.Groups["kind"].Value;
                var rest = m.Groups["rest"].Value;
                bool complete = string.Equals(kind, "OK", StringComparison.OrdinalIgnoreCase)
                    ? BleOkMacRestRegex.IsMatch(rest)
                    : BleFailMacRestRegex.IsMatch(rest);
                outLines.Add(before + RedactSingleBleEvent(prefix, kind, rest, allowNonMacOk: false));
                inIncompleteBle = !complete;
                continue;
            }
            outLines.Add(line);
        }
        return string.Join(Environment.NewLine, outLines);
    }

    public string SanitizeJsonNode(JsonNode node)
    {
        var clone = node.DeepClone();
        SanitizeNodeInPlace(clone, parentKey: null);
        return clone.ToJsonString(PrettyOptions) + Environment.NewLine;
    }

    private void SanitizeNodeInPlace(JsonNode node, string? parentKey)
    {
        if (node is JsonObject obj)
        {
            bool inStation = string.Equals(parentKey, "base_stations", StringComparison.OrdinalIgnoreCase);
            bool inDevice = string.Equals(parentKey, "devices", StringComparison.OrdinalIgnoreCase);

            var entries = obj.Select(kv => (kv.Key, kv.Value)).ToList();
            obj.Clear();
            foreach (var (origKey, child) in entries)
            {
                JsonNode? sanitizedVal = SanitizeJsonFieldValue(origKey, child, inStation, inDevice);
                string cleanKey = KnownSchemaKeys.Contains(origKey) ? origKey : SanitizeText(origKey);
                if (obj.ContainsKey(cleanKey))
                {
                    int suffix = 2;
                    while (obj.ContainsKey($"{cleanKey}#{suffix}")) ++suffix;
                    cleanKey = $"{cleanKey}#{suffix}";
                }
                obj[cleanKey] = sanitizedVal;
            }
        }
        else if (node is JsonArray arr)
        {
            bool isSerialArray = string.Equals(parentKey, "keep_on_serials", StringComparison.OrdinalIgnoreCase) ||
                                 string.Equals(parentKey, "body_tracker_serials", StringComparison.OrdinalIgnoreCase);
            bool isLogArray = string.Equals(parentKey, "logs", StringComparison.OrdinalIgnoreCase);
            for (int i = 0; i < arr.Count; ++i)
            {
                var item = arr[i];
                if (item is null) continue;
                if (item is JsonValue val)
                {
                    if (val.TryGetValue<string>(out var str))
                        arr[i] = isSerialArray ? MapDeviceSerial(str) : (isLogArray ? SanitizeLogEntry(str) : SanitizeText(str));
                    else if (IsSensitiveRawValue(val))
                        arr[i] = "<redacted>";
                }
                else if (item is JsonObject or JsonArray)
                {
                    SanitizeNodeInPlace(item, parentKey);
                }
            }
        }
    }

    private JsonNode? SanitizeJsonFieldValue(string key, JsonNode? child, bool inStation, bool inDevice)
    {
        // Redact recognized sensitive keys BEFORE branching on value type (catches numeric/object misconfigurations).
        if (string.Equals(key, "token_hex", StringComparison.OrdinalIgnoreCase))
            return JsonValue.Create("<redacted-token>");
        if (string.Equals(key, "headset_ip", StringComparison.OrdinalIgnoreCase))
        {
            if (child is null) return null;
            if (child is JsonValue v && v.TryGetValue<string>(out var ip) && string.IsNullOrWhiteSpace(ip))
                return JsonValue.Create("");
            return JsonValue.Create("<lan-ip>");
        }
        if (string.Equals(key, "discovered_hmd_serial", StringComparison.OrdinalIgnoreCase))
        {
            if (child is null) return null;
            if (child is JsonValue v && v.TryGetValue<string>(out var hmd) && string.IsNullOrWhiteSpace(hmd))
                return JsonValue.Create("");
            return JsonValue.Create("<hmd-serial-redacted>");
        }
        if (string.Equals(key, "head_tracker_serial", StringComparison.OrdinalIgnoreCase) ||
            (inDevice && string.Equals(key, "serial", StringComparison.OrdinalIgnoreCase)))
        {
            if (child is null) return null;
            if (child is JsonValue v && v.TryGetValue<string>(out var ser))
                return JsonValue.Create(string.IsNullOrWhiteSpace(ser) ? "" : MapDeviceSerial(ser));
            return JsonValue.Create("<serial-redacted>");
        }
        if (inStation)
        {
            if (string.Equals(key, "mac", StringComparison.OrdinalIgnoreCase))
            {
                if (child is null) return null;
                if (child is JsonValue v && v.TryGetValue<string>(out var mac) && string.IsNullOrWhiteSpace(mac))
                    return JsonValue.Create("");
                return JsonValue.Create("<mac-redacted>");
            }
            if (string.Equals(key, "id_hex", StringComparison.OrdinalIgnoreCase))
            {
                if (child is null) return null;
                if (child is JsonValue v && v.TryGetValue<string>(out var id))
                    return JsonValue.Create(MapStationId(id));
                return JsonValue.Create("<bs-id-redacted>");
            }
            if (string.Equals(key, "name", StringComparison.OrdinalIgnoreCase))
            {
                if (child is null) return null;
                if (child is JsonValue v && v.TryGetValue<string>(out var name))
                    return JsonValue.Create(MapStationName(name));
                return JsonValue.Create("<bs-name-redacted>");
            }
        }

        if (child is null) return null;
        if (child is JsonValue val)
        {
            if (val.TryGetValue<string>(out var str))
                return JsonValue.Create(SanitizeText(str));
            if (IsSensitiveRawValue(val))
                return JsonValue.Create("<redacted>");
            return val.DeepClone();
        }
        var nested = child.DeepClone();
        SanitizeNodeInPlace(nested, key);
        return nested;
    }

    private bool IsSensitiveRawValue(JsonValue val)
    {
        var raw = val.ToJsonString();
        if (Hex64Regex.IsMatch(raw)) return true;
        foreach (var secret in knownSecrets)
        {
            if (raw.Contains(secret, StringComparison.OrdinalIgnoreCase)) return true;
        }
        return false;
    }

    private string MapDeviceSerial(string serial)
    {
        var trimmed = serial.Trim();
        if (trimmed.Length == 0) return "";
        if (serialMap.TryGetValue(trimmed, out var existing)) return existing;
        if (generatedSerialAliases.Contains(trimmed)) return trimmed;
        string prefix = trimmed.StartsWith("LHR-", StringComparison.OrdinalIgnoreCase) ? "LHR-ANON" : "DEV-ANON";
        string alias = $"{prefix}-{serialMap.Count + 1:D2}";
        serialMap[trimmed] = alias;
        generatedSerialAliases.Add(alias);
        return alias;
    }

    private string MapStationId(string idHex)
    {
        var trimmed = idHex.Trim();
        if (trimmed.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) trimmed = trimmed[2..];
        var clean = new string(trimmed.Where(Uri.IsHexDigit).ToArray()).ToUpperInvariant();
        if (clean.Length == 0 || clean.All(c => c == '0')) return "00000000";
        string canonical = clean;
        if (clean.Length <= 8 && uint.TryParse(clean, System.Globalization.NumberStyles.HexNumber,
                System.Globalization.CultureInfo.InvariantCulture, out uint parsed))
        {
            if (parsed == 0) return "00000000";
            canonical = parsed.ToString("X8", System.Globalization.CultureInfo.InvariantCulture);
        }
        if (!stationIdMap.TryGetValue(canonical, out var alias))
        {
            alias = $"BS-ID-{stationIdMap.Count + 1:D2}";
            stationIdMap[canonical] = alias;
        }
        return alias;
    }

    private string MapStationName(string name)
    {
        var trimmed = name.Trim();
        if (trimmed.Length == 0) return "";
        if (stationNameMap.TryGetValue(trimmed, out var existing)) return existing;
        // Only treat exact aliases generated by this sanitizer as idempotent; user names like "BaseStation-Bedroom"
        // are always aliased.
        if (generatedStationAliases.Contains(trimmed)) return trimmed;
        string alias = $"BaseStation-ANON-{stationNameMap.Count + 1:D2}";
        stationNameMap[trimmed] = alias;
        generatedStationAliases.Add(alias);
        return alias;
    }

    private static bool TryGetString(JsonObject obj, string key, out string value)
    {
        if (obj[key] is JsonValue v && v.TryGetValue<string>(out var s) && !string.IsNullOrWhiteSpace(s))
        {
            value = s.Trim();
            return true;
        }
        value = "";
        return false;
    }

    private static string ReplaceOrdinalIgnoreCase(string input, string search, string replacement)
    {
        if (string.IsNullOrEmpty(search)) return input;
        int idx = input.IndexOf(search, StringComparison.OrdinalIgnoreCase);
        if (idx < 0) return input;
        var sb = new StringBuilder(input.Length);
        int pos = 0;
        while (idx >= 0)
        {
            sb.Append(input, pos, idx - pos);
            sb.Append(replacement);
            pos = idx + search.Length;
            idx = input.IndexOf(search, pos, StringComparison.OrdinalIgnoreCase);
        }
        sb.Append(input, pos, input.Length - pos);
        return sb.ToString();
    }
}

internal static class DiagnosticsExporter
{
    private const int MaxStructuredJsonBytes = 2 * 1024 * 1024;

    private static readonly string[] AllowedConfigScalarKeys =
    [
        "headset_ip", "headset_port", "status_port", "token_hex", "send_hz", "poll_hz",
        "head_tracker_serial", "auto_power_off_unknown_trackers_on_exit", "enable_ble_power",
        "no_pose_grace_sec", "hmd_no_pose_grace_sec", "bs_sleep_grace_sec",
        "head_tracker_idle_off_sec", "body_tracker_idle_off_sec", "controller_idle_off_sec",
        "power_off_body_trackers_on_steamvr_exit", "steamvr_handoff_delay_ms", "lease_ms",
        "suppress_hand_tracking", "steamvr_suppress_hand_tracking", "steamvr_overlay_pulse",
        "auto_release_for_hand_tracking", "knuckles_putdown_sec", "default_main_hand_right",
        "use_explicit_grip", "room_map_path", "steam_db_path", "steam_config_dir"
    ];
    private static readonly string[] AllowedMountKeys =
        ["override_spacesync", "discovered_hmd_serial", "rel_qw", "rel_qx", "rel_qy", "rel_qz", "rel_tx", "rel_ty", "rel_tz", "hmd_scale"];
    private static readonly string[] AllowedOffsetScalarKeys =
        ["yaw_deg", "pitch_deg", "roll_deg"];
    private static readonly string[] AllowedOffsetAllKeys =
        ["pos_m", "yaw_deg", "pitch_deg", "roll_deg"];
    private static readonly string[] AllowedOffsetKeys =
        ["left_aim_offset", "right_aim_offset", "left_grip_offset", "right_grip_offset"];
    private static readonly string[] AllowedConfigStationKeys =
        ["name", "mac", "id_hex", "version", "managed"];
    private static readonly HashSet<string> AllowedConfigTopLevelKeys = new(
        AllowedConfigScalarKeys.Concat(["keep_on_serials", "body_tracker_serials", "mount", "base_stations"]).Concat(AllowedOffsetKeys),
        StringComparer.OrdinalIgnoreCase);

    private static readonly string[] AllowedStatusScalarKeys =
    [
        "service", "pid", "no_ble", "uptime_sec", "loop_hz", "tx_hz",
        "steamvr_running", "vrserver_running", "vrmonitor_running", "lh_active",
        "openvr_active", "observer_active", "hand_suppressed", "focus_state", "steamvr_takeover",
        "hmd_reachable", "hmd_6dof", "headset_ip",
        "virtual_active", "active_mask", "phys_pico_mask", "active_source"
    ];
    private static readonly string[] AllowedAlignKeys =
        ["locked", "pos_err_mm", "rot_err_deg", "hmd_scale", "mount_valid", "mount_source", "mount_spacecal_uncalibrated", "pair_mode", "pair_dt_ms", "reject_count", "relocal_count"];
    private static readonly string[] AllowedPowerKeys =
        ["bs_state", "bs_state_code", "no_pose_sec", "no_pose_grace_sec", "bs_grace_remaining_sec", "bs_sleep_grace_sec", "last_reason"];
    private static readonly string[] AllowedStationKeys =
        ["name", "mac", "id_hex", "version", "channel", "managed", "awake", "last_ok"];
    private static readonly string[] AllowedDeviceKeys =
        ["role", "serial", "connected", "tracking", "battery_pct", "charging"];

    private static readonly Regex VrServerFilterRegex = new(
        @"pib_observer|PicoIndexBridge|oculus_touch|driver_oculus|knuckles|HANDL|HANDR|TrackedDevice|vrserver|Activated|Disconnect",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);

    public static string? FindVrServerLogPath()
    {
        var candidates = new List<string>();
        try
        {
            using var key = Registry.CurrentUser.OpenSubKey(@"Software\Valve\Steam", writable: false);
            if (key?.GetValue("SteamPath") is string steamPath && !string.IsNullOrWhiteSpace(steamPath))
                candidates.Add(Path.Combine(steamPath.Replace('/', '\\'), "logs", "vrserver.txt"));
        }
        catch { }
        candidates.Add(@"C:\Program Files (x86)\Steam\logs\vrserver.txt");
        candidates.Add(@"C:\Program Files\Steam\logs\vrserver.txt");
        return candidates.FirstOrDefault(File.Exists);
    }

    public static string FilterVrServerLog(string content, DiagnosticsSanitizer sanitizer, int maxLines = 500)
    {
        var sanitized = sanitizer.SanitizeText(content);
        var matched = new Queue<string>(Math.Min(maxLines + 1, 512));
        using var reader = new StringReader(sanitized);
        string? line;
        while ((line = reader.ReadLine()) is not null)
        {
            if (!VrServerFilterRegex.IsMatch(line)) continue;
            if (matched.Count == maxLines) matched.Dequeue();
            matched.Enqueue(line);
        }
        return string.Join(Environment.NewLine, matched);
    }

    public static void ExportZip(string outputZipPath, DiagnosticsInput input)
    {
        var sanitizer = new DiagnosticsSanitizer(input.UserProfileOverride, input.UserNameOverride);
        var notes = new List<string>();

        // 1. Validate live status response FIRST using the exact same PIB validator as polling so we know
        //    the running daemon's verified config_path binding before deciding which config file to package.
        JsonObject? rawValidatedStatus = null;
        JsonObject? statusNode = null;
        bool rawStatusRejected = false;
        if (!string.IsNullOrWhiteSpace(input.RawStatusJson))
        {
            if (Encoding.UTF8.GetByteCount(input.RawStatusJson) > MaxStructuredJsonBytes)
            {
                rawStatusRejected = true;
                notes.Add("status.sanitized.json: live status JSON exceeded 2 MiB limit.");
            }
            else if (!DiagnosticsSanitizer.TryParseStrictJsonObject(
                         input.RawStatusJson, out rawValidatedStatus, out var stReason,
                         BridgeStatus.LooksLikePibStatus,
                         "endpoint response did not match PicoIndexBridge status schema"))
            {
                rawStatusRejected = true;
                notes.Add($"status.sanitized.json: omitted ({stReason}).");
            }
            else
            {
                statusNode = ProjectPibStatus(rawValidatedStatus!);
            }
        }
        bool snapshotValid = input.Snapshot is
        {
            Pid: > 0,
            Uptime: >= 0,
            Align.Locked: not null,
            Align.MountValid: not null,
            Power.State.Length: > 0,
            Power.NoPose: not null
        } && (input.Snapshot.InstanceId is { Length: > 0 } ||
              (input.Snapshot.SteamVr.HasValue && input.Snapshot.Lighthouse.HasValue && input.Snapshot.HmdReachable.HasValue));
        if (statusNode is null && !rawStatusRejected && snapshotValid)
        {
            statusNode = BuildStatusObjectFromSnapshot(input.Snapshot!);
        }

        // 2. Enforce identical config binding rules for BOTH live status and cached snapshots, and NEVER open
        //    an unverified config_path reported over HTTP unless the caller explicitly verified daemon ownership.
        string? effectiveConfigPath = input.ConfigPath;
        if (!string.IsNullOrWhiteSpace(input.ConfigOmissionReason))
        {
            effectiveConfigPath = null;
            notes.Add($"pib_config.sanitized.json: omitted ({input.ConfigOmissionReason}).");
        }
        else if (statusNode is not null && !input.ConfigBindingVerified)
        {
            if (!string.IsNullOrWhiteSpace(input.ConfigPath))
                notes.Add("pib_config.sanitized.json: omitted (running daemon ownership or config binding could not be verified).");
            effectiveConfigPath = null;
        }

        // 3. Open the resolved config ONCE through a verified local file handle (pinning parent directories
        //    and opening the leaf with FILE_FLAG_OPEN_REPARSE_POINT) and read directly from that handle.
        JsonObject? configNode = null;
        if (!string.IsNullOrWhiteSpace(effectiveConfigPath))
        {
            if (!DaemonFiles.TryOpenSafeLocalReadStream(effectiveConfigPath, out var cfgStream, out var openReason))
            {
                if (!string.Equals(openReason, "config file does not exist on disk", StringComparison.Ordinal) || statusNode is not null)
                    notes.Add($"pib_config.sanitized.json: omitted ({openReason ?? "config path is not a verified local file"}).");
            }
            else
            {
                using (cfgStream!)
                {
                    var rawConfig = ReadCompleteTextWithLimit(cfgStream!, MaxStructuredJsonBytes, out bool configOversized);
                    if (configOversized)
                        notes.Add("pib_config.sanitized.json: omitted (config file exceeds 2 MiB size limit; cannot guarantee full redaction).");
                    else if (!DiagnosticsSanitizer.TryParseStrictJsonObject(rawConfig, out var parsedConfig, out var cfgReason))
                        notes.Add($"pib_config.sanitized.json: omitted ({cfgReason}; omitted to avoid leaking unparsed hardware identifiers).");
                    else
                    {
                        configNode = ProjectPibConfig(parsedConfig!, out int omittedConfigKeys);
                        sanitizer.TryRegisterJsonNode(configNode);
                        if (omittedConfigKeys > 0)
                            notes.Add($"pib_config.sanitized.json: omitted {omittedConfigKeys} unrecognized extension/unknown field(s).");
                    }
                }
            }
        }
        sanitizer.TryRegisterJsonNode(statusNode);
        if (!rawStatusRejected && snapshotValid)
            sanitizer.RegisterFromSnapshot(input.Snapshot);

        var dir = Path.GetDirectoryName(Path.GetFullPath(outputZipPath)) ?? Environment.CurrentDirectory;
        Directory.CreateDirectory(dir);
        string tmpPath = Path.Combine(dir, $".{Path.GetFileName(outputZipPath)}.{Guid.NewGuid():N}.tmp");
        bool createdTmp = false;

        try
        {
            using (var fs = new FileStream(tmpPath, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None))
            {
                createdTmp = true;
                using var zip = new ZipArchive(fs, ZipArchiveMode.Create, leaveOpen: false);

                // 1. Environment, binary checksums, and any redaction/omission notes
                WriteEntry(zip, "summary.txt", BuildSummary(input, sanitizer, notes));

                // 2. Sanitized projected status snapshot (omitted if an unrecognized service replied)
                if (statusNode is not null)
                    WriteEntry(zip, "status.sanitized.json", sanitizer.SanitizeJsonNode(statusNode));
                else if (!rawStatusRejected)
                    WriteEntry(zip, "status.sanitized.json", "{\"status\":\"daemon_unreachable\"}\n");

                // 3. Sanitized pib_config.json (only when completely read and strictly parsed)
                if (configNode is not null)
                    WriteEntry(zip, "pib_config.sanitized.json", sanitizer.SanitizeJsonNode(configNode));

                // 4. Daemon logs ONLY from validated PIB status (never from rejected foreign endpoints)
                if (statusNode?["logs"] is JsonArray validatedLogs && validatedLogs.Count > 0)
                {
                    var lines = new List<string>(validatedLogs.Count);
                    foreach (var item in validatedLogs)
                    {
                        if (item is JsonValue lv && lv.TryGetValue<string>(out var line))
                            lines.Add(sanitizer.SanitizeLogEntry(line));
                    }
                    if (lines.Count > 0)
                        WriteEntry(zip, "daemon_logs.txt", string.Join(Environment.NewLine, lines) + Environment.NewLine);
                }

                // 5. GUI log tail: stream from offset 0 (known record boundary) within read budget so multiline
                //    BLE sanitizer state is exact before cutting the last 400 lines; if oversized, fall back
                //    to bounded tail with DropTruncatedLeadingFragment.
                if (!string.IsNullOrWhiteSpace(input.GuiLogPath) && File.Exists(input.GuiLogPath))
                {
                    var guiTail = ReadAndSanitizeLogTail(
                        input.GuiLogPath,
                        maxStreamBytes: 16 * 1024 * 1024,
                        fallbackTailBytes: 512 * 1024,
                        maxLines: 400,
                        isVrServerLog: false,
                        sanitizer);
                    WriteEntry(zip, "pib_gui.log", guiTail + Environment.NewLine);
                }

                // 6. Filtered SteamVR vrserver.txt: stream from offset 0 within read budget so sanitizer state
                //    is established before cutting the last 500 matching lines.
                var vrPath = input.VrServerLogPath ?? FindVrServerLogPath();
                if (!string.IsNullOrWhiteSpace(vrPath) && File.Exists(vrPath))
                {
                    var filtered = ReadAndSanitizeLogTail(
                        vrPath,
                        maxStreamBytes: 32 * 1024 * 1024,
                        fallbackTailBytes: 4 * 1024 * 1024,
                        maxLines: 500,
                        isVrServerLog: true,
                        sanitizer);
                    WriteEntry(zip, "vrserver_pib.txt", filtered + Environment.NewLine);
                }
            }
            File.Move(tmpPath, outputZipPath, overwrite: true);
            createdTmp = false;
        }
        finally
        {
            if (createdTmp)
            {
                try { File.Delete(tmpPath); } catch { }
            }
        }
    }

    private static JsonObject ProjectPibConfig(JsonObject raw, out int omittedCount)
    {
        omittedCount = 0;
        var dst = new JsonObject();
        foreach (var kv in raw)
        {
            if (!AllowedConfigTopLevelKeys.Contains(kv.Key)) ++omittedCount;
        }
        foreach (var k in AllowedConfigScalarKeys)
        {
            if (!raw.ContainsKey(k)) continue;
            var node = raw[k];
            if (node is null) dst[k] = null;
            else if (node is JsonValue v) dst[k] = v.DeepClone();
            else if (string.Equals(k, "token_hex", StringComparison.OrdinalIgnoreCase)) dst[k] = "<redacted-token>";
        }
        foreach (var arrKey in new[] { "keep_on_serials", "body_tracker_serials" })
        {
            if (raw[arrKey] is JsonArray srcArr)
            {
                var outArr = new JsonArray();
                foreach (var item in srcArr)
                {
                    if (item is JsonValue lv && lv.TryGetValue<string>(out var s)) outArr.Add(s);
                }
                dst[arrKey] = outArr;
            }
        }
        if (raw["mount"] is JsonObject mountObj)
        {
            omittedCount += CountUnknownKeys(mountObj, AllowedMountKeys);
            dst["mount"] = ProjectObject(mountObj, AllowedMountKeys);
        }
        foreach (var offKey in AllowedOffsetKeys)
        {
            if (raw[offKey] is not JsonObject offObj) continue;
            omittedCount += CountUnknownKeys(offObj, AllowedOffsetAllKeys);
            var outOff = ProjectObject(offObj, AllowedOffsetScalarKeys);
            if (offObj["pos_m"] is JsonArray posArr)
            {
                var outPos = new JsonArray();
                foreach (var p in posArr)
                {
                    if (p is JsonValue pv && (pv.TryGetValue<double>(out _) || pv.TryGetValue<long>(out _)))
                        outPos.Add(pv.DeepClone());
                }
                outOff["pos_m"] = outPos;
            }
            dst[offKey] = outOff;
        }
        if (raw["base_stations"] is JsonArray stArr)
        {
            var outArr = new JsonArray();
            foreach (var item in stArr)
            {
                if (item is not JsonObject stObj) continue;
                omittedCount += CountUnknownKeys(stObj, AllowedConfigStationKeys);
                outArr.Add(ProjectObject(stObj, AllowedConfigStationKeys));
            }
            dst["base_stations"] = outArr;
        }
        return dst;
    }

    private static int CountUnknownKeys(JsonObject obj, string[] allowedKeys)
    {
        int count = 0;
        foreach (var kv in obj)
        {
            if (!allowedKeys.Contains(kv.Key, StringComparer.OrdinalIgnoreCase)) ++count;
        }
        return count;
    }

    private static string? NormalizeMountSource(string? source) => source?.ToLowerInvariant() switch
    {
        "none" => "none",
        "manual" => "manual",
        "spacesync" => "spacesync",
        "spacecalibrator" => "spacecalibrator",
        _ => null
    };

    private static JsonObject ProjectAlignObject(JsonObject src)
    {
        var dst = new JsonObject();
        foreach (var k in AllowedAlignKeys)
        {
            if (!src.ContainsKey(k) || src[k] is not JsonValue v) continue;
            if (string.Equals(k, "mount_source", StringComparison.OrdinalIgnoreCase))
            {
                if (v.TryGetValue<string>(out var rawSrc) && NormalizeMountSource(rawSrc) is { } norm)
                    dst[k] = norm;
            }
            else if (string.Equals(k, "mount_spacecal_uncalibrated", StringComparison.OrdinalIgnoreCase))
            {
                if (v.TryGetValue<bool>(out var flag))
                    dst[k] = flag;
            }
            else
            {
                dst[k] = v.DeepClone();
            }
        }
        return dst;
    }

    private static JsonObject ProjectPibStatus(JsonObject raw)
    {
        var dst = new JsonObject();
        foreach (var k in AllowedStatusScalarKeys)
        {
            if (raw.ContainsKey(k) && raw[k] is JsonValue v) dst[k] = v.DeepClone();
        }
        if (raw["align"] is JsonObject alignObj) dst["align"] = ProjectAlignObject(alignObj);
        if (raw["power"] is JsonObject powerObj) dst["power"] = ProjectObject(powerObj, AllowedPowerKeys);
        if (raw["base_stations"] is JsonArray stArr)
        {
            var outArr = new JsonArray();
            foreach (var item in stArr)
            {
                if (item is JsonObject stObj) outArr.Add(ProjectStationObject(stObj));
            }
            dst["base_stations"] = outArr;
        }
        if (raw["devices"] is JsonArray devArr)
        {
            var outArr = new JsonArray();
            foreach (var item in devArr)
            {
                if (item is JsonObject devObj) outArr.Add(ProjectObject(devObj, AllowedDeviceKeys));
            }
            dst["devices"] = outArr;
        }
        if (raw["logs"] is JsonArray logArr)
        {
            var outLogs = new JsonArray();
            foreach (var item in logArr)
            {
                if (item is JsonValue lv && lv.TryGetValue<string>(out var line))
                    outLogs.Add(line);
            }
            dst["logs"] = outLogs;
        }
        return dst;
    }

    private static JsonObject ProjectObject(JsonObject src, string[] allowedKeys)
    {
        var dst = new JsonObject();
        foreach (var k in allowedKeys)
        {
            if (!src.ContainsKey(k)) continue;
            var node = src[k];
            if (node is null) dst[k] = null;
            else if (node is JsonValue v) dst[k] = v.DeepClone();
        }
        return dst;
    }

    private static string? SanitizeStationChannel(string? channel, int? version)
    {
        if (string.IsNullOrWhiteSpace(channel)) return null;
        string trimmed = channel.Trim().ToUpperInvariant();
        bool isV1Ch = trimmed is "A" or "B" or "C";
        bool isV2Ch = int.TryParse(trimmed, NumberStyles.None, CultureInfo.InvariantCulture, out int num) && num >= 1 && num <= 16;
        if (version == 1) return isV1Ch ? trimmed : null;
        if (version == 2) return isV2Ch ? num.ToString(CultureInfo.InvariantCulture) : null;
        if (isV1Ch) return trimmed;
        if (isV2Ch) return num.ToString(CultureInfo.InvariantCulture);
        return null;
    }

    private static JsonObject ProjectStationObject(JsonObject src)
    {
        int? version = null;
        if (src.TryGetPropertyValue("version", out var vNode) && vNode is JsonValue vVal &&
            vVal.TryGetValue<int>(out int parsedVer))
        {
            version = parsedVer;
        }
        var dst = new JsonObject();
        foreach (var k in AllowedStationKeys)
        {
            if (!src.ContainsKey(k)) continue;
            var node = src[k];
            if (string.Equals(k, "channel", StringComparison.Ordinal))
            {
                string? rawChannel = node is JsonValue cv && cv.TryGetValue<string>(out var s) ? s : null;
                dst[k] = SanitizeStationChannel(rawChannel, version);
                continue;
            }
            if (node is null) dst[k] = null;
            else if (node is JsonValue v) dst[k] = v.DeepClone();
        }
        return dst;
    }

    private static JsonObject BuildStatusObjectFromSnapshot(BridgeStatus s)
    {
        var stations = new JsonArray();
        foreach (var st in s.Stations)
        {
            stations.Add(new JsonObject
            {
                ["name"] = st.Name,
                ["mac"] = st.Mac,
                ["id_hex"] = st.Id,
                ["version"] = st.Version,
                ["channel"] = SanitizeStationChannel(st.Channel, st.Version),
                ["managed"] = st.Managed,
                ["awake"] = st.Awake,
                ["last_ok"] = st.LastOk
            });
        }
        var devices = new JsonArray();
        foreach (var d in s.Devices)
        {
            devices.Add(new JsonObject
            {
                ["role"] = d.Role,
                ["serial"] = d.Serial,
                ["connected"] = d.Connected,
                ["tracking"] = d.Tracking,
                ["battery_pct"] = d.Battery,
                ["charging"] = d.Charging
            });
        }
        var logs = new JsonArray();
        foreach (var line in s.Logs) logs.Add(line);

        return new JsonObject
        {
            ["pid"] = s.Pid,
            ["uptime_sec"] = s.Uptime,
            ["loop_hz"] = s.LoopHz,
            ["tx_hz"] = s.TxHz,
            ["steamvr_running"] = s.SteamVr,
            ["vrserver_running"] = s.VrServer,
            ["vrmonitor_running"] = s.VrMonitor,
            ["lh_active"] = s.Lighthouse,
            ["openvr_active"] = s.OpenVrActive,
            ["observer_active"] = s.ObserverActive,
            ["hand_suppressed"] = s.HandSuppressed,
            ["focus_state"] = s.FocusState,
            ["steamvr_takeover"] = s.SteamVrTakeover,
            ["hmd_reachable"] = s.HmdReachable,
            ["hmd_6dof"] = s.Hmd6Dof,
            ["headset_ip"] = s.HeadsetIp,
            ["virtual_active"] = s.VirtualActive,
            ["active_mask"] = s.ActiveMask,
            ["phys_pico_mask"] = s.PhysicalMask,
            ["align"] = BuildAlignObject(s.Align),
            ["power"] = new JsonObject
            {
                ["bs_state"] = s.Power.State,
                ["bs_state_code"] = s.Power.StateCode,
                ["no_pose_sec"] = s.Power.NoPose,
                ["no_pose_grace_sec"] = s.Power.NoPoseGrace,
                ["bs_grace_remaining_sec"] = s.Power.SleepRemaining,
                ["bs_sleep_grace_sec"] = s.Power.SleepGrace,
                ["last_reason"] = s.Power.Reason
            },
            ["base_stations"] = stations,
            ["devices"] = devices,
            ["logs"] = logs
        };
    }

    private static JsonObject BuildAlignObject(Alignment a)
    {
        var obj = new JsonObject
        {
            ["locked"] = a.Locked,
            ["pos_err_mm"] = a.PosError,
            ["rot_err_deg"] = a.RotError,
            ["hmd_scale"] = a.HmdScale,
            ["mount_valid"] = a.MountValid,
            ["pair_mode"] = a.PairMode,
            ["pair_dt_ms"] = a.PairTime,
            ["reject_count"] = a.Rejects,
            ["relocal_count"] = a.Relocations
        };
        if (NormalizeMountSource(a.MountSource) is { } src)
            obj["mount_source"] = src;
        if (a.SpaceCalUncalibrated is { } scUncal)
            obj["mount_spacecal_uncalibrated"] = scUncal;
        return obj;
    }

    private static string BuildSummary(DiagnosticsInput input, DiagnosticsSanitizer sanitizer, List<string> notes)
    {
        var sb = new StringBuilder();
        sb.AppendLine("PicoIndexBridge Sanitized Diagnostics Bundle");
        sb.AppendLine($"Generated (UTC): {DateTimeOffset.UtcNow:yyyy-MM-dd HH:mm:ss}Z");
        sb.AppendLine($"GUI Version: {UpdateChecker.FormatVersion(UpdateChecker.CurrentVersion())}");
        sb.AppendLine($"OS: {Environment.OSVersion}");
        sb.AppendLine($".NET Runtime: {Environment.Version}");
        sb.AppendLine($"App Dir: {sanitizer.SanitizeText(input.AppDirectory)}");
        sb.AppendLine("Note: auth tokens, private LAN IPs, Bluetooth MACs, station IDs/names, user paths, and hardware serials are redacted.");
        if (notes.Count > 0)
        {
            sb.AppendLine();
            sb.AppendLine("Redaction / omission notes:");
            foreach (var n in notes) sb.AppendLine("  - " + n);
        }
        sb.AppendLine();
        sb.AppendLine("Installed binaries:");
        if (!string.IsNullOrWhiteSpace(input.AppDirectory) && Directory.Exists(input.AppDirectory))
        {
            foreach (var name in new[] { "pib_daemon.exe", "lh.dll", "pib_gui.exe" })
            {
                var p = Path.Combine(input.AppDirectory, name);
                sb.AppendLine(File.Exists(p)
                    ? $"  {name}: {new FileInfo(p).Length} bytes, sha256={ComputeSha256(p)}"
                    : $"  {name}: (missing)");
            }
            var driverPath = Path.GetFullPath(Path.Combine(input.AppDirectory, "..", "driver_pib_observer", "bin", "win64", "driver_pib_observer.dll"));
            sb.AppendLine(File.Exists(driverPath)
                ? $"  driver_pib_observer.dll: {new FileInfo(driverPath).Length} bytes, sha256={ComputeSha256(driverPath)}"
                : "  driver_pib_observer.dll: (not found next to app dir)");
        }
        return sb.ToString();
    }

    private static string ComputeSha256(string path)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return "unreadable";
        }
    }

    private static string? ReadCompleteTextWithLimit(FileStream fs, int maxBytes, out bool oversized)
    {
        oversized = false;
        if (fs.Length > maxBytes)
        {
            oversized = true;
            return null;
        }
        using var ms = new MemoryStream();
        var buf = new byte[16384];
        int total = 0;
        int read;
        while ((read = fs.Read(buf, 0, buf.Length)) > 0)
        {
            total += read;
            if (total > maxBytes)
            {
                oversized = true;
                return null;
            }
            ms.Write(buf, 0, read);
        }
        ms.Position = 0;
        using var reader = new StreamReader(ms, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
        return reader.ReadToEnd();
    }

    // Strict writer-specific record headers:
    // - TrayLog.Write writes: "<ISO-8601 DateTimeOffset:O> gui_pid=<digits> <msg>"
    // - SteamVR vrserver.txt writes: "<Dow> <Mon> <Day> <YYYY> <HH:mm:ss.ffffff> ..."
    private static readonly Regex TrayLogStrictHeaderRegex = new(
        @"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})\s+gui_pid=\d+\s+",
        RegexOptions.Compiled);
    private static readonly Regex VrServerStrictHeaderRegex = new(
        @"^[A-Z][a-z]{2}\s+[A-Z][a-z]{2}\s+\d{1,2}\s+\d{4}\s+\d{2}:\d{2}:\d{2}\.\d{3,6}\s+",
        RegexOptions.Compiled);
    // An anchored BLE record ONLY starts at the exact payload position right after a genuine writer header
    // (never with arbitrary text like "2026-12-02 22:05:00 PrivateName BLE OK:" or
    // "Wed Dec 02 2026 22:00:01.123456 - [Info] PicoIndexBridge PrivateOffice BLE OK:").
    private static readonly Regex AnchoredBleRecordHeaderRegex = new(
        @"^(?:\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})\s+gui_pid=\d+\s+|\[\d{2}:\d{2}:\d{2}\]\s+\[BLE\]\s+)BLE\s+(?:OK|FAIL):\s*",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex VrServerAnchoredBleHeaderRegex = new(
        @"^[A-Z][a-z]{2}\s+[A-Z][a-z]{2}\s+\d{1,2}\s+\d{4}\s+\d{2}:\d{2}:\d{2}\.\d{3,6}\s+(?:-\s+)?(?:\[(?:Info|Warn|Warning|Error|Debug|BLE|PicoIndexBridge)\]\s+)*(?:(?:PicoIndexBridge|pib_observer|pib_daemon):?\s+)?(?:\[BLE\]\s+)?BLE\s+(?:OK|FAIL):\s*",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex AnyBleSubstringRegex = new(
        @"BLE\s+(?:OK|FAIL):\s*",
        RegexOptions.IgnoreCase | RegexOptions.Compiled);
    private static readonly Regex TruncatedBleCloseMacRegex = new(
        @"\((?:[0-9A-Fa-f][:\- ]*){11}[0-9A-Fa-f]\)(?=\s*$|\s*:\s)",
        RegexOptions.Compiled);

    // Streams a log file from offset 0 (known record boundary) when within maxStreamBytes, maintaining
    // exact multiline BLE sanitizer state while retaining only the last maxLines records in memory.
    // Falls back to bounded tail reading + DropTruncatedLeadingFragment only for files exceeding maxStreamBytes.
    internal static string ReadAndSanitizeLogTail(
        string path,
        long maxStreamBytes,
        int fallbackTailBytes,
        int maxLines,
        bool isVrServerLog,
        DiagnosticsSanitizer sanitizer)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        if (fs.Length <= maxStreamBytes)
        {
            using var reader = new StreamReader(fs, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
            var tail = new Queue<string>(Math.Min(maxLines + 1, 512));
            bool inIncompleteBle = false;
            string? line;
            while ((line = reader.ReadLine()) is not null)
            {
                string bleRedacted = sanitizer.SanitizeStreamingBleStep(line, ref inIncompleteBle);
                if (isVrServerLog && !VrServerFilterRegex.IsMatch(bleRedacted))
                    continue;
                if (tail.Count == maxLines) tail.Dequeue();
                tail.Enqueue(bleRedacted);
            }
            var finalLines = new List<string>(tail.Count);
            foreach (var l in tail)
                finalLines.Add(sanitizer.SanitizeTextPostBle(l));
            return string.Join(Environment.NewLine, finalLines);
        }
        fs.Seek(-fallbackTailBytes, SeekOrigin.End);
        using var tailReader = new StreamReader(fs, Encoding.UTF8, detectEncodingFromByteOrderMarks: true);
        string rawTail = tailReader.ReadToEnd();
        string cleanTail = DropTruncatedLeadingFragment(rawTail, truncatedByBytes: true, isVrServerLog);
        if (isVrServerLog)
            return FilterVrServerLog(cleanTail, sanitizer, maxLines);
        return SelectTailLines(sanitizer.SanitizeText(cleanTail), maxLines).TrimEnd('\r', '\n');
    }

    // When a byte cap starts reading mid-file, discard EVERY leading line up through any orphan closing MAC
    // or unanchored BLE line (even across multiple consecutive timestamp-shaped continuation lines) before
    // selecting the first confirmed writer-specific record boundary.
    internal static string DropTruncatedLeadingFragment(string text, bool truncatedByBytes, bool isVrServerLog = false)
    {
        if (!truncatedByBytes) return text;
        var lines = Regex.Split(text, @"\r\n|\r|\n");
        if (lines.Length <= 1) return "[leading truncated log fragment omitted]";

        bool IsAnchoredBleHeader(string ln) => isVrServerLog
            ? VrServerAnchoredBleHeaderRegex.IsMatch(ln)
            : AnchoredBleRecordHeaderRegex.IsMatch(ln);
        bool IsConfirmedBoundary(string ln) => isVrServerLog
            ? VrServerStrictHeaderRegex.IsMatch(ln)
            : (TrayLogStrictHeaderRegex.IsMatch(ln) || AnchoredBleRecordHeaderRegex.IsMatch(ln));

        // Pass 1: find the end of any ambiguous truncated prefix. Any line with an unanchored BLE prefix or
        // an orphan closing MAC (not opened by an anchored BLE header inside this buffer) proves all prior
        // lines in the truncated window could belong to that truncated multiline BLE event.
        int minStart = 1;
        bool inAnchoredBle = false;
        for (int i = 1; i < lines.Length; ++i)
        {
            var line = lines[i];
            if (inAnchoredBle)
            {
                if (TruncatedBleCloseMacRegex.IsMatch(line))
                    inAnchoredBle = false;
                continue;
            }
            if (IsAnchoredBleHeader(line))
            {
                if (!TruncatedBleCloseMacRegex.IsMatch(line))
                    inAnchoredBle = true;
                continue;
            }
            if (AnyBleSubstringRegex.IsMatch(line) || TruncatedBleCloseMacRegex.IsMatch(line))
            {
                minStart = i + 1;
            }
        }

        // Pass 2: starting at or after minStart, find the first confirmed writer-specific record header.
        int start = lines.Length;
        for (int i = minStart; i < lines.Length; ++i)
        {
            if (IsConfirmedBoundary(lines[i]))
            {
                start = i;
                break;
            }
        }
        if (start >= lines.Length)
            return "[leading truncated log fragment omitted]";
        return "[leading truncated log fragment omitted]" + Environment.NewLine +
               string.Join(Environment.NewLine, lines.Skip(start));
    }

    private static string SelectTailLines(string text, int maxLines)
    {
        var queue = new Queue<string>(maxLines + 1);
        using var reader = new StringReader(text);
        string? line;
        while ((line = reader.ReadLine()) is not null)
        {
            if (queue.Count == maxLines) queue.Dequeue();
            queue.Enqueue(line);
        }
        return string.Join(Environment.NewLine, queue) + Environment.NewLine;
    }

    private static void WriteEntry(ZipArchive zip, string entryName, string content)
    {
        var entry = zip.CreateEntry(entryName, CompressionLevel.Optimal);
        using var writer = new StreamWriter(entry.Open(), new UTF8Encoding(false));
        writer.Write(content);
    }
}
