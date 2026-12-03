#include "pib/config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_set>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace pib {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

std::string StripUtf8Bom(const std::string& s) {
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB &&
        static_cast<unsigned char>(s[2]) == 0xBF) {
        return s.substr(3);
    }
    return s;
}

std::string ToUpperAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool ParseHex32(const std::string& s, uint32_t& out) {
    if (s.empty()) return false;
    std::string clean;
    for (char c : s) {
        if (std::isxdigit(static_cast<unsigned char>(c))) clean.push_back(c);
    }
    if (clean.empty() || clean.size() > 8) return false;
    char* end = nullptr;
    unsigned long v = std::strtoul(clean.c_str(), &end, 16);
    if (!end || *end != '\0') return false;
    out = static_cast<uint32_t>(v);
    return true;
}

// Strict hex parser for explicit pib_config.json id_hex: optional "0x"/"0X", then 1..8 hex digits only.
bool ParseStrictHex32(const std::string& s, uint32_t& out) {
    size_t start = 0, finish = s.size();
    while (start < finish && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    while (finish > start && std::isspace(static_cast<unsigned char>(s[finish - 1]))) --finish;
    std::string_view view(s.data() + start, finish - start);
    if (view.size() >= 2 && view[0] == '0' && (view[1] == 'x' || view[1] == 'X')) {
        view.remove_prefix(2);
    }
    if (view.empty() || view.size() > 8) return false;
    uint32_t acc = 0;
    for (char c : view) {
        uint32_t digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = static_cast<uint32_t>(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | digit;
    }
    out = acc;
    return true;
}

std::string ReadFileText(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void AddUnique(std::vector<std::string>& vec, const std::string& val) {
    if (val.empty()) return;
    if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(val);
    }
}

struct DuplicateKeyDetector : nlohmann::json::json_sax_t {
    std::vector<std::unordered_set<std::string>> scopes;
    bool has_duplicate = false;
    bool null() override { return true; }
    bool boolean(bool) override { return true; }
    bool number_integer(number_integer_t) override { return true; }
    bool number_unsigned(number_unsigned_t) override { return true; }
    bool number_float(number_float_t, const string_t&) override { return true; }
    bool string(string_t&) override { return true; }
    bool binary(binary_t&) override { return true; }
    bool start_object(std::size_t) override { scopes.emplace_back(); return true; }
    bool end_object() override { if (!scopes.empty()) scopes.pop_back(); return true; }
    bool start_array(std::size_t) override { return true; }
    bool end_array() override { return true; }
    bool key(string_t& val) override {
        if (!scopes.empty() && !scopes.back().insert(val).second) {
            has_duplicate = true;
            return false;
        }
        return true;
    }
    bool parse_error(std::size_t, const std::string&, const nlohmann::json::exception&) override { return false; }
};

} // namespace

bool ParseBluetoothMac(const std::string& mac_str, uint64_t& out_addr) {
    uint64_t acc = 0;
    int digits = 0;
    for (char c : mac_str) {
        if (c == ':' || c == '-' || c == ' ') continue;
        unsigned v = 0;
        if (c >= '0' && c <= '9') v = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') v = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = static_cast<unsigned>(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | v;
        ++digits;
    }
    if (digits != 12) return false;
    out_addr = acc;
    return true;
}

std::string FormatBluetoothMac(uint64_t mac_addr) {
    char buf[18]{};
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>((mac_addr >> 40) & 0xFFu),
                  static_cast<unsigned>((mac_addr >> 32) & 0xFFu),
                  static_cast<unsigned>((mac_addr >> 24) & 0xFFu),
                  static_cast<unsigned>((mac_addr >> 16) & 0xFFu),
                  static_cast<unsigned>((mac_addr >> 8) & 0xFFu),
                  static_cast<unsigned>(mac_addr & 0xFFu));
    return std::string(buf);
}

bool ClassifyBleBaseStationName(std::string_view name, BaseStationVersion& out_version, std::string& out_v1_suffix4) {
    out_v1_suffix4.clear();
    size_t start = 0, end = name.size();
    while (start < end && std::isspace(static_cast<unsigned char>(name[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(name[end - 1]))) --end;
    if (end <= start) return false;
    const std::string upper = ToUpperAscii(std::string(name.substr(start, end - start)));
    if (upper.rfind("LHB-", 0) == 0 && upper.size() > 4) {
        out_version = BaseStationVersion::V2_VALVE;
        return true;
    }
    if (upper.rfind("HTC BS", 0) == 0) {
        out_version = BaseStationVersion::V1_HTC;
        std::string hex_tail;
        for (size_t i = 6; i < upper.size(); ++i) {
            if (std::isxdigit(static_cast<unsigned char>(upper[i]))) {
                hex_tail.push_back(upper[i]);
            }
        }
        if (hex_tail.size() >= 4) {
            out_v1_suffix4 = hex_tail.substr(hex_tail.size() - 4);
        }
        return true;
    }
    return false;
}

bool ParseSteamLighthouseDbStations(const std::string& json_text, std::vector<SteamLighthouseDbStation>& out) {
    out.clear();
    try {
        auto root = json::parse(StripUtf8Bom(json_text));
        if (!root.is_object() || !root.contains("base_stations") || !root["base_stations"].is_array()) {
            return false;
        }
        std::vector<SteamLighthouseDbStation> v1_list;
        std::vector<SteamLighthouseDbStation> other_list;
        auto push_unique = [](std::vector<SteamLighthouseDbStation>& dst, SteamLighthouseDbStation st) {
            if (st.id == 0) return;
            for (auto& existing : dst) {
                if (existing.id == st.id) {
                    if (existing.channel.empty() && !st.channel.empty()) existing.channel = std::move(st.channel);
                    return;
                }
            }
            dst.push_back(std::move(st));
        };
        for (const auto& entry : root["base_stations"]) {
            if (!entry.is_object() || !entry.contains("config") || !entry["config"].is_object()) continue;
            const auto& c = entry["config"];
            if (!c.contains("serialNumber")) continue;
            uint32_t serial = 0;
            const auto& sn = c["serialNumber"];
            if (sn.is_number_unsigned()) {
                const uint64_t raw = sn.get<uint64_t>();
                if (raw > 0 && raw <= 0xFFFFFFFFull) serial = static_cast<uint32_t>(raw);
            } else if (sn.is_number_integer()) {
                const int64_t raw = sn.get<int64_t>();
                if (raw > 0 && raw <= 0xFFFFFFFFll) serial = static_cast<uint32_t>(raw);
            } else if (sn.is_string()) {
                ParseHex32(sn.get<std::string>(), serial);
            }
            if (serial == 0) continue;
            const int model_id = (c.contains("modelId") && c["modelId"].is_number_integer()) ? c["modelId"].get<int>() : 0;

            std::string channel;
            if (entry.contains("dynamic_states") && entry["dynamic_states"].is_array() && !entry["dynamic_states"].empty()) {
                const json* latest = nullptr;
                int64_t best_seen = std::numeric_limits<int64_t>::min();
                for (const auto& ds_wrap : entry["dynamic_states"]) {
                    if (!ds_wrap.is_object()) continue;
                    int64_t seen = 0;
                    if (ds_wrap.contains("time_last_seen") && ds_wrap["time_last_seen"].is_number_integer()) {
                        seen = ds_wrap["time_last_seen"].get<int64_t>();
                    }
                    if (!latest || seen >= best_seen) {
                        best_seen = seen;
                        latest = &ds_wrap;
                    }
                }
                if (latest && latest->contains("dynamic_state") && (*latest)["dynamic_state"].is_object()) {
                    const auto& ds = (*latest)["dynamic_state"];
                    const int mode = (ds.contains("basestation_mode") && ds["basestation_mode"].is_number_integer())
                        ? ds["basestation_mode"].get<int>() : 0;
                    const bool has_sob = ds.contains("sobChannel") && ds["sobChannel"].is_number_integer();
                    const int sob = has_sob ? ds["sobChannel"].get<int>() : -1;
                    // HTC Base Station 1.0 (modelId == 9): basestation_mode 1=A, 2=B, 3=C.
                    // Valve Base Station 2.0 (modelId != 9): sobChannel 0..15 -> channel 1..16.
                    if (model_id == 9) {
                        if (mode >= 1 && mode <= 3) channel = std::string(1, "ABC"[mode - 1]);
                    } else {
                        if (sob >= 0 && sob <= 15) channel = std::to_string(sob + 1);
                        else if (mode >= 1 && mode <= 3) channel = std::string(1, "ABC"[mode - 1]);
                    }
                }
            }

            SteamLighthouseDbStation st{serial, model_id, std::move(channel)};
            if (model_id == 9) push_unique(v1_list, std::move(st));
            else push_unique(other_list, std::move(st));
        }
        out = std::move(v1_list);
        for (auto& st : other_list) push_unique(out, std::move(st));
        return !out.empty();
    } catch (...) {
        return false;
    }
}

bool ParseSteamLighthouseDbBaseIds(const std::string& json_text, std::vector<uint32_t>& out_ids) {
    out_ids.clear();
    std::vector<SteamLighthouseDbStation> stations;
    if (!ParseSteamLighthouseDbStations(json_text, stations)) return false;
    out_ids.reserve(stations.size());
    for (const auto& s : stations) out_ids.push_back(s.id);
    return !out_ids.empty();
}

void EnrichBaseStationChannels(std::vector<BaseStationConfig>& stations,
                               const std::vector<SteamLighthouseDbStation>& db_stations) {
    if (db_stations.empty()) return;
    for (auto& bs : stations) {
        if (!bs.channel.empty()) continue;
        uint32_t lookup_id = bs.id;
        if (lookup_id == 0 && bs.version == BaseStationVersion::V2_VALVE) {
            const std::string upper = ToUpperAscii(bs.name);
            if (upper.rfind("LHB-", 0) == 0 && upper.size() > 4) {
                ParseStrictHex32(upper.substr(4), lookup_id);
            }
        }
        if (lookup_id == 0) continue;
        for (const auto& db : db_stations) {
            if (db.id == lookup_id && !db.channel.empty()) {
                bs.channel = db.channel;
                break;
            }
        }
    }
}

void EnrichDiscoveredBaseStations(std::vector<BaseStationConfig>& scanned,
                                  const std::vector<BaseStationConfig>& ovr_stations,
                                  const std::vector<SteamLighthouseDbStation>& db_stations) {
    for (auto& bs : scanned) {
        uint64_t bs_mac = 0;
        const bool has_mac = ParseBluetoothMac(bs.mac, bs_mac);
        const BaseStationConfig* ovr_match = nullptr;
        if (has_mac) {
            for (const auto& o : ovr_stations) {
                uint64_t o_mac = 0;
                if (ParseBluetoothMac(o.mac, o_mac) && o_mac == bs_mac) {
                    ovr_match = &o;
                    break;
                }
            }
        }
        if (bs.version == BaseStationVersion::V2_VALVE) {
            bs.id = 0;
            if (ovr_match) {
                bs.managed = ovr_match->managed;
            } else {
                // Only auto-manage V2 stations that local SteamVR has previously seen in lighthousedb.json,
                // so neighboring VR setups' nearby LHB-* stations are listed for opt-in without being controlled.
                bool local_v2_match = false;
                const std::string upper = ToUpperAscii(bs.name);
                uint32_t v2_id = 0;
                if (upper.rfind("LHB-", 0) == 0 && upper.size() > 4 && ParseStrictHex32(upper.substr(4), v2_id) && v2_id != 0) {
                    for (const auto& db : db_stations) {
                        if (db.model_id != 9 && db.id == v2_id) {
                            local_v2_match = true;
                            break;
                        }
                    }
                }
                bs.managed = local_v2_match;
            }
            continue;
        }
        // HTC Base Station 1.0: requires full 32-bit pair ID for GATT wake/sleep.
        if (bs.id == 0 && ovr_match && ovr_match->id != 0) {
            bs.id = ovr_match->id;
            bs.managed = ovr_match->managed;
            continue;
        }
        if (bs.id == 0) {
            BaseStationVersion ver = BaseStationVersion::V1_HTC;
            std::string suffix4;
            if (ClassifyBleBaseStationName(bs.name, ver, suffix4) && suffix4.size() == 4) {
                uint32_t suffix_val = 0;
                if (ParseStrictHex32(suffix4, suffix_val)) {
                    uint32_t matched_id = 0;
                    int matches = 0;
                    for (const auto& db : db_stations) {
                        // Only match against HTC Base Station 1.0 records (modelId == 9) so V2 serials cannot collide.
                        if (db.model_id != 9) continue;
                        if ((db.id & 0xFFFFu) == (suffix_val & 0xFFFFu)) {
                            matched_id = db.id;
                            ++matches;
                        }
                    }
                    if (matches == 1 && matched_id != 0) {
                        bs.id = matched_id;
                    }
                }
            }
        }
        bs.managed = (bs.id != 0) ? (ovr_match ? ovr_match->managed : true) : false;
    }
}

bool MergeDiscoveredBaseStations(std::vector<BaseStationConfig>& current,
                                 const std::vector<BaseStationConfig>& discovered,
                                 bool apply_managed) {
    bool changed = false;
    for (const auto& d : discovered) {
        uint64_t d_mac = 0;
        const bool d_has_mac = ParseBluetoothMac(d.mac, d_mac);
        BaseStationConfig* existing = nullptr;
        for (auto& cur : current) {
            uint64_t cur_mac = 0;
            if (d_has_mac && ParseBluetoothMac(cur.mac, cur_mac)) {
                if (cur_mac == d_mac) {
                    existing = &cur;
                    break;
                }
            } else if (d.id != 0 && cur.id == d.id) {
                existing = &cur;
                break;
            }
        }
        if (!existing) {
            current.push_back(d);
            changed = true;
            continue;
        }
        if (!d.name.empty() && d.name.size() > existing->name.size()) {
            existing->name = d.name;
            changed = true;
        }
        if (existing->version != d.version) {
            existing->version = d.version;
            changed = true;
        }
        if (existing->id == 0 && d.id != 0) {
            existing->id = d.id;
            changed = true;
        }
        if (!d.channel.empty() && existing->channel != d.channel) {
            existing->channel = d.channel;
            changed = true;
        }
        // Only authoritative fresh scans (which just re-read OVR settings) update managed status,
        // and they propagate both opt-ins and opt-outs; cached merges keep fresh OVR state authoritative.
        if (apply_managed && existing->managed != d.managed) {
            existing->managed = d.managed;
            changed = true;
        }
    }
    return changed;
}

bool ParseOvrLighthouseSettingsJson(const std::string& json_text, std::vector<BaseStationConfig>& out) {
    out.clear();
    try {
        auto root = json::parse(StripUtf8Bom(json_text));
        if (!root.is_object() || !root.contains("Devices")) return false;
        json devices;
        if (root["Devices"].is_string()) {
            devices = json::parse(root["Devices"].get<std::string>());
        } else if (root["Devices"].is_array()) {
            devices = root["Devices"];
        } else {
            return false;
        }
        if (!devices.is_array()) return false;
        for (const auto& d : devices) {
            if (!d.is_object()) continue;
            BaseStationConfig bs;
            bs.name = d.value("Name", "");
            bs.mac = d.value("BluetoothAddress", "");
            bs.managed = d.value("IsManaged", true);
            std::string id_str = d.value("Id", "");
            uint32_t parsed_id = 0;
            if (ParseHex32(id_str, parsed_id)) {
                bs.id = parsed_id;
            }
            if (bs.name.rfind("LHB-", 0) == 0) {
                bs.version = BaseStationVersion::V2_VALVE;
            } else {
                bs.version = BaseStationVersion::V1_HTC;
            }
            uint64_t mac_check = 0;
            if (!bs.mac.empty() && ParseBluetoothMac(bs.mac, mac_check)) {
                out.push_back(bs);
            }
        }
        return !out.empty();
    } catch (...) {
        return false;
    }
}

const char* MountCalibrationSourceName(MountCalibrationSource src) {
    switch (src) {
        case MountCalibrationSource::Manual: return "manual";
        case MountCalibrationSource::SpaceSync: return "spacesync";
        case MountCalibrationSource::SpaceCalibrator: return "spacecalibrator";
        default: return "none";
    }
}

namespace {

bool GetJsonString(const json& obj, const char* key, std::string& out) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return false;
    out = obj[key].get<std::string>();
    return true;
}

bool GetJsonFiniteDouble(const json& obj, const char* key, double& out) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number()) return false;
    const double v = obj[key].get<double>();
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

bool ValidateRigidMount(double qw, double qx, double qy, double qz,
                        double tx, double ty, double tz,
                        Quat& out_q, Vec3& out_t, std::string* err = nullptr) {
    constexpr double kMaxSafeCoord = 1e100;
    if (!std::isfinite(qw) || !std::isfinite(qx) || !std::isfinite(qy) || !std::isfinite(qz) ||
        std::fabs(qw) > kMaxSafeCoord || std::fabs(qx) > kMaxSafeCoord ||
        std::fabs(qy) > kMaxSafeCoord || std::fabs(qz) > kMaxSafeCoord) {
        if (err) *err = "mount quaternion components must be finite numbers";
        return false;
    }
    const Quat q{qw, qx, qy, qz};
    const double q_norm = q.norm();
    if (!std::isfinite(q_norm) || q_norm < 0.25) {
        if (err) *err = "mount quaternion norm must be >= 0.25";
        return false;
    }
    if (!std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(tz) ||
        std::fabs(tx) > kMaxSafeCoord || std::fabs(ty) > kMaxSafeCoord || std::fabs(tz) > kMaxSafeCoord) {
        if (err) *err = "mount translation components must be finite numbers";
        return false;
    }
    const Vec3 t{tx, ty, tz};
    const double t_norm = t.norm();
    if (!std::isfinite(t_norm) || t_norm > 2.0) {
        if (err) *err = "mount translation magnitude must be <= 2.0 m";
        return false;
    }
    out_q = q.normalized();
    out_t = t;
    return true;
}

bool IsLighthouseTrackingSystem(const std::string& sys) {
    return ToUpperAscii(sys) == "LIGHTHOUSE";
}

bool ContainsAsciiInsensitive(const std::string& haystack, const char* needle) {
    return ToUpperAscii(haystack).find(ToUpperAscii(needle)) != std::string::npos;
}

bool LooksLikeNonHmdModel(const std::string& model) {
    if (model.empty()) return false;
    return ContainsAsciiInsensitive(model, "controller") ||
           ContainsAsciiInsensitive(model, "knuckles") ||
           ContainsAsciiInsensitive(model, "touch") ||
           ContainsAsciiInsensitive(model, "wand") ||
           ContainsAsciiInsensitive(model, "tracker") ||
           ContainsAsciiInsensitive(model, "hand");
}

bool LooksLikeControllerModel(const std::string& model) {
    if (model.empty()) return false;
    return ContainsAsciiInsensitive(model, "knuckles") ||
           ContainsAsciiInsensitive(model, "controller") ||
           ContainsAsciiInsensitive(model, "wand");
}

bool LooksLikeTrackerModel(const std::string& model) {
    if (model.empty() || LooksLikeControllerModel(model)) return false;
    return ContainsAsciiInsensitive(model, "tracker") ||
           ContainsAsciiInsensitive(model, "tundra");
}

bool LooksLikeHmdModel(const std::string& model) {
    if (model.empty() || LooksLikeNonHmdModel(model)) return false;
    static constexpr const char* kHmdTokens[] = {
        "hmd", "headset", "pico", "quest", "rift", "miramar", "oculus",
        "virtualdesktop", "virtual desktop", "alvr", "beyond", "megane",
        "pimax", "reverb", "vive", "focus", "xr elite", "play for dream",
        "vision", "galaxy xr", "varjo", "somnium", "crystal", "index", "wmr"
    };
    for (const char* tok : kHmdTokens) {
        if (ContainsAsciiInsensitive(model, tok)) return true;
    }
    return false;
}

bool TryParseSpaceSyncEntry(const json& entry, MountCalibration& out,
                            const std::string& preferred_tracker_serial) {
    if (!entry.is_object()) return false;

    // Upstream SpaceSync defaults absent validProfile to true for legacy profiles.
    bool valid_profile = true;
    if (entry.contains("validProfile")) {
        if (!entry["validProfile"].is_boolean()) return false;
        valid_profile = entry["validProfile"].get<bool>();
    }
    if (!valid_profile) return false;

    std::string tracker_serial;
    if (!GetJsonString(entry, "tracker_serial", tracker_serial) || tracker_serial.empty()) return false;
    if (!preferred_tracker_serial.empty() && tracker_serial != preferred_tracker_serial) return false;

    // SpaceSync omits rel_q*/rel_t* when validRelativeOffset is false; missing components must NOT
    // silently become an identity zero-offset mount that masks SpaceCalibrator.
    double qw = 0.0, qx = 0.0, qy = 0.0, qz = 0.0;
    double tx = 0.0, ty = 0.0, tz = 0.0;
    if (!GetJsonFiniteDouble(entry, "rel_qw", qw) ||
        !GetJsonFiniteDouble(entry, "rel_qx", qx) ||
        !GetJsonFiniteDouble(entry, "rel_qy", qy) ||
        !GetJsonFiniteDouble(entry, "rel_qz", qz) ||
        !GetJsonFiniteDouble(entry, "rel_tx", tx) ||
        !GetJsonFiniteDouble(entry, "rel_ty", ty) ||
        !GetJsonFiniteDouble(entry, "rel_tz", tz)) {
        return false;
    }

    Quat rel_q;
    Vec3 rel_t;
    if (!ValidateRigidMount(qw, qx, qy, qz, tx, ty, tz, rel_q, rel_t)) {
        return false;
    }

    double hmd_scale = 1.0;
    if (entry.contains("hmdScale")) {
        double raw_scale = 1.0;
        if (!GetJsonFiniteDouble(entry, "hmdScale", raw_scale) || raw_scale < 0.5 || raw_scale > 2.0) {
            return false;
        }
        hmd_scale = raw_scale;
    }

    std::string hmd_serial;
    GetJsonString(entry, "hmd_serial", hmd_serial);

    out = MountCalibration{};
    out.head_tracker_serial = std::move(tracker_serial);
    out.hmd_serial = std::move(hmd_serial);
    out.rel_q = rel_q;
    out.rel_t = rel_t;
    out.hmd_scale = hmd_scale;
    out.valid = true;
    out.source = MountCalibrationSource::SpaceSync;
    out.spacecal_uncalibrated_detected = false;
    return true;
}

#ifdef _WIN32
enum class RegistryReadStatus { Ok, NotFound, Error };

RegistryReadStatus ReadHkcuRegistryString(const char* subkey, const char* value_name, std::string& out) {
    out.clear();
    DWORD type = 0;
    DWORD cb = 0;
    LSTATUS st = RegGetValueA(HKEY_CURRENT_USER, subkey, value_name, RRF_RT_REG_SZ, &type, nullptr, &cb);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return RegistryReadStatus::NotFound;
    if (st != ERROR_SUCCESS) return RegistryReadStatus::Error;
    if (cb <= 1) return RegistryReadStatus::Ok;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::string buf(cb, '\0');
        DWORD actual_cb = cb;
        st = RegGetValueA(HKEY_CURRENT_USER, subkey, value_name, RRF_RT_REG_SZ, &type, buf.data(), &actual_cb);
        if (st == ERROR_SUCCESS) {
            if (actual_cb < buf.size()) buf.resize(actual_cb);
            while (!buf.empty() && buf.back() == '\0') buf.pop_back();
            out = std::move(buf);
            return RegistryReadStatus::Ok;
        }
        if (st == ERROR_MORE_DATA && actual_cb > cb && actual_cb <= 16u * 1024u * 1024u) {
            cb = actual_cb;
            continue;
        }
        if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return RegistryReadStatus::NotFound;
        return RegistryReadStatus::Error;
    }
    return RegistryReadStatus::Error;
}
#endif

} // namespace

bool ParseSpaceSyncConfigJson(const std::string& json_text, MountCalibration& out,
                              const std::string& preferred_tracker_serial) {
    out = MountCalibration{};
    if (json_text.empty()) return false;
    try {
        auto root = json::parse(StripUtf8Bom(json_text));
        if (root.is_array()) {
            // Upstream SpaceSync loads array element [0] as its active profile.
            // Inspect only [0] in auto mode so an inactive older entry never masks SpaceCalibrator;
            // scan all entries only when an explicit preferred_tracker_serial was requested.
            if (preferred_tracker_serial.empty()) {
                return !root.empty() && TryParseSpaceSyncEntry(root[0], out, preferred_tracker_serial);
            }
            for (const auto& item : root) {
                if (TryParseSpaceSyncEntry(item, out, preferred_tracker_serial)) {
                    return true;
                }
            }
            return false;
        }
        if (root.is_object()) {
            return TryParseSpaceSyncEntry(root, out, preferred_tracker_serial);
        }
        return false;
    } catch (...) {
        return false;
    }
}

bool ParseSpaceCalibratorConfigJson(const std::string& json_text, MountCalibration& out,
                                    const std::string& preferred_tracker_serial,
                                    bool* out_uncalibrated_seen) {
    out = MountCalibration{};
    if (out_uncalibrated_seen) *out_uncalibrated_seen = false;
    if (json_text.empty()) return false;
    bool saw_uncalibrated = false;
    try {
        auto root = json::parse(StripUtf8Bom(json_text));
        std::vector<const json*> profiles;
        if (root.is_array()) {
            // Upstream OpenVR-SpaceCalibrator v1.5.1 loads array element [0] as its active profile.
            // Follow upstream active-profile selection by default; scan all entries only when an
            // explicit preferred_tracker_serial was requested.
            if (preferred_tracker_serial.empty()) {
                if (!root.empty() && root[0].is_object()) {
                    profiles.push_back(&root[0]);
                }
            } else {
                for (const auto& item : root) {
                    if (item.is_object()) profiles.push_back(&item);
                }
            }
        } else if (root.is_object()) {
            profiles.push_back(&root);
        } else {
            return false;
        }

        for (const json* item_ptr : profiles) {
            const auto& item = *item_ptr;

            std::string ref_dev_sys, ref_top_sys, ref_serial, ref_model;
            if (item.contains("reference_device") && item["reference_device"].is_object()) {
                GetJsonString(item["reference_device"], "tracking_system", ref_dev_sys);
                GetJsonString(item["reference_device"], "serial", ref_serial);
                GetJsonString(item["reference_device"], "model", ref_model);
            }
            GetJsonString(item, "reference_tracking_system", ref_top_sys);
            if (!ref_dev_sys.empty() && !ref_top_sys.empty() &&
                ToUpperAscii(ref_dev_sys) != ToUpperAscii(ref_top_sys)) {
                continue;
            }
            const std::string& ref_sys = !ref_dev_sys.empty() ? ref_dev_sys : ref_top_sys;

            std::string tgt_dev_sys, tgt_top_sys, tgt_serial, tgt_model;
            if (item.contains("target_device") && item["target_device"].is_object()) {
                GetJsonString(item["target_device"], "tracking_system", tgt_dev_sys);
                GetJsonString(item["target_device"], "serial", tgt_serial);
                GetJsonString(item["target_device"], "model", tgt_model);
            }
            GetJsonString(item, "target_tracking_system", tgt_top_sys);
            if (!tgt_dev_sys.empty() && !tgt_top_sys.empty() &&
                ToUpperAscii(tgt_dev_sys) != ToUpperAscii(tgt_top_sys)) {
                continue;
            }
            const std::string& tgt_sys = !tgt_dev_sys.empty() ? tgt_dev_sys : tgt_top_sys;

            const bool ref_is_lh = IsLighthouseTrackingSystem(ref_sys);
            const bool tgt_is_lh = IsLighthouseTrackingSystem(tgt_sys);
            if (ref_is_lh == tgt_is_lh) continue;

            const bool invert_rel = tgt_is_lh;
            const std::string& hmd_sys = invert_rel ? ref_sys : tgt_sys;
            if (hmd_sys.empty()) continue;

            const std::string& tracker_serial = invert_rel ? tgt_serial : ref_serial;
            const std::string& tracker_model = invert_rel ? tgt_model : ref_model;
            const std::string& hmd_serial = invert_rel ? ref_serial : tgt_serial;
            const std::string& hmd_model = invert_rel ? ref_model : tgt_model;

            // Validate device identity & role metadata before classifying calibration state:
            // require non-empty serials and positive HMD/tracker model evidence in auto mode so
            // handheld controller calibrations or ambiguous empty-model pairs never become a head mount.
            if (tracker_serial.empty() || hmd_serial.empty()) continue;
            if (!LooksLikeHmdModel(hmd_model) || LooksLikeControllerModel(tracker_model)) {
                continue;
            }
            if (preferred_tracker_serial.empty() && !LooksLikeTrackerModel(tracker_model)) {
                continue;
            }

            if (!preferred_tracker_serial.empty() && tracker_serial != preferred_tracker_serial) {
                continue;
            }

            // Only hyblocker v1.5.x profiles carry an explicit boolean relative_pos_calibrated field.
            // Older pushrax/bdunderscore profiles omit it and never persist relative_transform; do NOT
            // report those as fixable by disabling "Lock relative transform".
            if (!item.contains("relative_pos_calibrated") || !item["relative_pos_calibrated"].is_boolean()) {
                continue;
            }
            if (!item["relative_pos_calibrated"].get<bool>()) {
                saw_uncalibrated = true;
                continue;
            }

            if (!item.contains("relative_transform") || !item["relative_transform"].is_object()) {
                continue;
            }
            const auto& rt = item["relative_transform"];
            double tx = 0.0, ty = 0.0, tz = 0.0;
            double roll = 0.0, yaw = 0.0, pitch = 0.0;
            if (!GetJsonFiniteDouble(rt, "x", tx) ||
                !GetJsonFiniteDouble(rt, "y", ty) ||
                !GetJsonFiniteDouble(rt, "z", tz) ||
                !GetJsonFiniteDouble(rt, "roll", roll) ||
                !GetJsonFiniteDouble(rt, "yaw", yaw) ||
                !GetJsonFiniteDouble(rt, "pitch", pitch)) {
                continue;
            }

            const Vec3 t_s{tx, ty, tz};
            if (!std::isfinite(t_s.norm()) || t_s.norm() > 2.0) continue;

            // OpenVR-SpaceCalibrator (hyblocker v1.5.x Configuration.cpp / CalibrationCalc.cpp):
            //   S = refToTargetPose = R^-1 * C * T
            //   rotationMatrix = AngleAxisd(roll, UnitX) * AngleAxisd(yaw, UnitY) * AngleAxisd(pitch, UnitZ) (radians)
            //   translation    = (x, y, z) in meters.
            // When target == lighthouse (R = HMD, T = head tracker): T_HMD_in_Tracker = S^-1.
            // When reference == lighthouse (R = head tracker, T = HMD): T_HMD_in_Tracker = S.
            const Quat q_s = (Quat::FromAxisAngle({1.0, 0.0, 0.0}, roll) *
                              Quat::FromAxisAngle({0.0, 1.0, 0.0}, yaw) *
                              Quat::FromAxisAngle({0.0, 0.0, 1.0}, pitch)).normalized();
            const Pose3 s_pose{q_s, t_s};
            const Pose3 rel_pose = invert_rel ? s_pose.inverse() : s_pose;

            double hmd_scale = 1.0;
            if (item.contains("scale")) {
                double raw_scale = 1.0;
                if (!GetJsonFiniteDouble(item, "scale", raw_scale) || raw_scale < 0.5 || raw_scale > 2.0) {
                    continue;
                }
                const double mapped = invert_rel ? (1.0 / raw_scale) : raw_scale;
                if (!std::isfinite(mapped) || mapped < 0.5 || mapped > 2.0) {
                    continue;
                }
                hmd_scale = mapped;
            }

            out.head_tracker_serial = tracker_serial;
            out.hmd_serial = hmd_serial;
            out.rel_q = rel_pose.q.normalized();
            out.rel_t = rel_pose.p;
            out.hmd_scale = hmd_scale;
            out.source = MountCalibrationSource::SpaceCalibrator;
            out.spacecal_uncalibrated_detected = false;
            out.valid = true;
            if (out_uncalibrated_seen) *out_uncalibrated_seen = false;
            return true;
        }
    } catch (...) {
        return false;
    }

    out.spacecal_uncalibrated_detected = saw_uncalibrated;
    if (out_uncalibrated_seen) *out_uncalibrated_seen = saw_uncalibrated;
    return false;
}

bool SelectAutoMountCalibration(const std::string& spacesync_json,
                                const std::string& spacecal_json,
                                MountCalibration& out,
                                const std::string& preferred_tracker_serial) {
    out = MountCalibration{};
    if (!spacesync_json.empty() && ParseSpaceSyncConfigJson(spacesync_json, out, preferred_tracker_serial)) {
        return true;
    }
    bool spacecal_uncal = false;
    if (!spacecal_json.empty() &&
        ParseSpaceCalibratorConfigJson(spacecal_json, out, preferred_tracker_serial, &spacecal_uncal)) {
        return true;
    }
    out = MountCalibration{};
    out.spacecal_uncalibrated_detected = spacecal_uncal;
    return false;
}

bool DiscoverOvrBaseStations(std::vector<BaseStationConfig>& out) {
#ifdef _WIN32
    const char* local_app = std::getenv("LOCALAPPDATA");
    if (!local_app || !local_app[0]) return false;
    fs::path p = fs::path(local_app) / "OVRLighthouseManager" / "ApplicationData" / "LocalSettings.json";
    std::string text = ReadFileText(p);
    if (text.empty()) return false;
    return ParseOvrLighthouseSettingsJson(text, out);
#else
    (void)out;
    return false;
#endif
}

bool DiscoverSteamLighthouseDbStations(std::vector<SteamLighthouseDbStation>& out,
                                       const std::string& extra_steam_db_path,
                                       const std::string& extra_steam_config_dir) {
    out.clear();
#ifdef _WIN32
    std::vector<fs::path> candidates;
    if (!extra_steam_db_path.empty()) {
        candidates.push_back(fs::path(extra_steam_db_path));
    }
    if (!extra_steam_config_dir.empty()) {
        candidates.push_back(fs::path(extra_steam_config_dir) / "lighthouse" / "lighthousedb.json");
    }
    DWORD type = 0, cb = 0;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath",
                     RRF_RT_REG_SZ, &type, nullptr, &cb) == ERROR_SUCCESS && cb > 1) {
        std::string steam_path(cb, '\0');
        if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath",
                         RRF_RT_REG_SZ, &type, steam_path.data(), &cb) == ERROR_SUCCESS) {
            while (!steam_path.empty() && steam_path.back() == '\0') steam_path.pop_back();
            if (!steam_path.empty()) {
                candidates.push_back(fs::path(steam_path) / "config" / "lighthouse" / "lighthousedb.json");
            }
        }
    }
    candidates.push_back(R"(C:\Program Files (x86)\Steam\config\lighthouse\lighthousedb.json)");
    candidates.push_back(R"(C:\Program Files\Steam\config\lighthouse\lighthousedb.json)");
    for (const auto& p : candidates) {
        std::string text = ReadFileText(p);
        if (!text.empty() && ParseSteamLighthouseDbStations(text, out)) {
            return true;
        }
    }
#else
    (void)extra_steam_db_path;
    (void)extra_steam_config_dir;
#endif
    return false;
}

bool DiscoverSteamLighthouseBaseIds(std::vector<uint32_t>& out_ids,
                                    const std::string& extra_steam_db_path,
                                    const std::string& extra_steam_config_dir) {
    out_ids.clear();
    std::vector<SteamLighthouseDbStation> stations;
    if (!DiscoverSteamLighthouseDbStations(stations, extra_steam_db_path, extra_steam_config_dir)) {
        return false;
    }
    out_ids.reserve(stations.size());
    for (const auto& s : stations) out_ids.push_back(s.id);
    return !out_ids.empty();
}

bool DiscoverSpaceSyncMount(MountCalibration& out, const std::string& preferred_tracker_serial) {
    out = MountCalibration{};
#ifdef _WIN32
    std::string buf;
    if (ReadHkcuRegistryString("Software\\Classes\\Local Settings\\Software\\SpaceSync", "Config", buf) !=
            RegistryReadStatus::Ok ||
        buf.empty()) {
        return false;
    }
    return ParseSpaceSyncConfigJson(buf, out, preferred_tracker_serial);
#else
    (void)preferred_tracker_serial;
    return false;
#endif
}

bool DiscoverSpaceCalibratorMount(MountCalibration& out, const std::string& preferred_tracker_serial,
                                  bool* out_uncalibrated_seen) {
    out = MountCalibration{};
    if (out_uncalibrated_seen) *out_uncalibrated_seen = false;
#ifdef _WIN32
    std::string buf;
    if (ReadHkcuRegistryString("Software\\Classes\\Local Settings\\Software\\OpenVR-SpaceCalibrator", "Config", buf) !=
            RegistryReadStatus::Ok ||
        buf.empty()) {
        return false;
    }
    return ParseSpaceCalibratorConfigJson(buf, out, preferred_tracker_serial, out_uncalibrated_seen);
#else
    (void)preferred_tracker_serial;
    return false;
#endif
}

bool DiscoverMountCalibration(MountCalibration& out, const std::string& preferred_tracker_serial,
                              bool* out_transient_error) {
    out = MountCalibration{};
    if (out_transient_error) *out_transient_error = false;
#ifdef _WIN32
    std::string ss_buf;
    const auto ss_st = ReadHkcuRegistryString("Software\\Classes\\Local Settings\\Software\\SpaceSync", "Config", ss_buf);
    const bool ss_err = (ss_st == RegistryReadStatus::Error);
    if (ss_st == RegistryReadStatus::Ok && !ss_buf.empty() &&
        ParseSpaceSyncConfigJson(ss_buf, out, preferred_tracker_serial)) {
        return true;
    }

    std::string sc_buf;
    const auto sc_st =
        ReadHkcuRegistryString("Software\\Classes\\Local Settings\\Software\\OpenVR-SpaceCalibrator", "Config", sc_buf);
    const bool sc_err = (sc_st == RegistryReadStatus::Error);
    if (out_transient_error) *out_transient_error = (ss_err || sc_err);
    bool spacecal_uncal = false;
    if (sc_st == RegistryReadStatus::Ok && !sc_buf.empty() &&
        ParseSpaceCalibratorConfigJson(sc_buf, out, preferred_tracker_serial, &spacecal_uncal)) {
        return true;
    }
    out = MountCalibration{};
    out.spacecal_uncalibrated_detected = spacecal_uncal;
    return false;
#else
    (void)preferred_tracker_serial;
    return false;
#endif
}

bool DiscoverSteamLighthouseRoles(std::string& head_tracker,
                                  std::vector<std::string>& controllers,
                                  std::vector<std::string>& trackers,
                                  std::string& left_controller, std::string& right_controller,
                                  const std::string& extra_steam_config_dir) {
    controllers.clear();
    trackers.clear();
    left_controller.clear();
    right_controller.clear();
#ifdef _WIN32
    std::vector<fs::path> candidates;
    if (!extra_steam_config_dir.empty()) {
        candidates.push_back(fs::path(extra_steam_config_dir) / "lighthouse");
    }
    std::string steam_path;
    if (ReadHkcuRegistryString("Software\\Valve\\Steam", "SteamPath", steam_path) == RegistryReadStatus::Ok &&
        !steam_path.empty()) {
        candidates.push_back(fs::path(steam_path) / "config" / "lighthouse");
    }
    candidates.push_back(R"(C:\Program Files (x86)\Steam\config\lighthouse)");
    candidates.push_back(R"(C:\Program Files\Steam\config\lighthouse)");
    bool scanned_any = false;
    for (const auto& dir : candidates) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec) || ec) continue;
        fs::directory_iterator it(dir, ec);
        if (ec) continue;
        std::vector<std::string> dir_controllers;
        std::vector<std::string> dir_trackers;
        std::string dir_left;
        std::string dir_right;
        bool dir_ok = true;
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) {
                dir_ok = false;
                break;
            }
            const auto& ent = *it;
            std::error_code dir_ec;
            if (!ent.is_directory(dir_ec) || dir_ec) continue;
            std::string folder = ToUpperAscii(ent.path().filename().string());
            if (folder.rfind("LHR-", 0) != 0) continue;
            std::string cfg_txt = ReadFileText(ent.path() / "config.json");
            if (cfg_txt.empty()) continue;
            try {
                auto j = json::parse(cfg_txt);
                std::string serial = j.value("device_serial_number", folder);
                std::string cls = j.value("device_class", "");
                if (cls == "controller") {
                    AddUnique(dir_controllers, serial);
                    const auto role = j.value("tracked_controller_role", "");
                    if (role == "left_hand") dir_left = serial;
                    if (role == "right_hand") dir_right = serial;
                } else if (cls == "generic_tracker") {
                    if (serial != head_tracker) {
                        AddUnique(dir_trackers, serial);
                    }
                }
            } catch (...) {}
        }
        if (ec || !dir_ok) continue;
        scanned_any = true;
        if (!dir_controllers.empty() || !dir_trackers.empty()) {
            controllers = std::move(dir_controllers);
            trackers = std::move(dir_trackers);
            left_controller = std::move(dir_left);
            right_controller = std::move(dir_right);
            return true;
        }
    }
    return scanned_any;
#else
    (void)head_tracker;
    (void)extra_steam_config_dir;
    return false;
#endif
}

namespace {

BridgeConfig BuildAutoDiscoveredConfigImpl(bool enrich_channels) {
    BridgeConfig cfg;
    DiscoverOvrBaseStations(cfg.base_stations);
    if (enrich_channels && !cfg.base_stations.empty()) {
        std::vector<SteamLighthouseDbStation> db_stations;
        if (DiscoverSteamLighthouseDbStations(db_stations)) {
            EnrichBaseStationChannels(cfg.base_stations, db_stations);
        }
    }
    DiscoverMountCalibration(cfg.mount);
    cfg.head_tracker_serial = cfg.mount.head_tracker_serial;

    std::vector<std::string> controllers;
    std::vector<std::string> body_trackers;
    DiscoverSteamLighthouseRoles(cfg.head_tracker_serial, controllers, body_trackers,
                                 cfg.left_controller_serial, cfg.right_controller_serial);

    AddUnique(cfg.keep_on_serials, cfg.head_tracker_serial);
    for (const auto& c : controllers) AddUnique(cfg.keep_on_serials, c);
    for (const auto& t : body_trackers) AddUnique(cfg.body_tracker_serials, t);
    return cfg;
}

} // namespace

BridgeConfig BuildAutoDiscoveredConfig() {
    return BuildAutoDiscoveredConfigImpl(true);
}

bool LoadBridgeConfigFromJson(const std::string& json_text, BridgeConfig& out, std::string* err) {
    try {
        BridgeConfig candidate = BuildAutoDiscoveredConfigImpl(false);
        if (json_text.empty()) {
            if (err) *err = "config json is empty";
            return false;
        }
        const std::string stripped = StripUtf8Bom(json_text);
        DuplicateKeyDetector dup_check;
        json::sax_parse(stripped, &dup_check);
        if (dup_check.has_duplicate) {
            if (err) *err = "config json contains duplicate property";
            return false;
        }
        auto j = json::parse(stripped);
        if (!j.is_object()) {
            if (err) *err = "config json root must be an object";
            return false;
        }
        if (j.contains("headset_ip")) candidate.headset_ip = j["headset_ip"].get<std::string>();
        auto parse_port = [&](const char* key, uint16_t& dst) -> bool {
            if (!j.contains(key) || j[key].is_null()) return true;
            const auto& v = j[key];
            if (v.is_number_unsigned()) {
                const uint64_t raw = v.get<uint64_t>();
                if (raw > 65535ull) {
                    if (err) *err = std::string(key) + " must be between 0 and 65535";
                    return false;
                }
                dst = static_cast<uint16_t>(raw);
                return true;
            }
            if (v.is_number_integer()) {
                const int64_t raw = v.get<int64_t>();
                if (raw < 0 || raw > 65535) {
                    if (err) *err = std::string(key) + " must be between 0 and 65535";
                    return false;
                }
                dst = static_cast<uint16_t>(raw);
                return true;
            }
            if (err) *err = std::string(key) + " must be an integer between 0 and 65535";
            return false;
        };
        if (!parse_port("headset_port", candidate.headset_port)) return false;
        if (!parse_port("status_port", candidate.status_port)) return false;
        if (j.contains("token_hex")) candidate.token_hex = j["token_hex"].get<std::string>();
        const std::string auto_head = candidate.head_tracker_serial;
        const std::string auto_left = candidate.left_controller_serial;
        const std::string auto_right = candidate.right_controller_serial;
        const bool explicit_keep_on = j.contains("keep_on_serials") && j["keep_on_serials"].is_array() && !j["keep_on_serials"].empty();
        candidate.keep_on_explicit = explicit_keep_on;
        if (j.contains("head_tracker_serial") && j["head_tracker_serial"].is_string() && !j["head_tracker_serial"].get<std::string>().empty()) {
            const std::string chosen_head = j["head_tracker_serial"].get<std::string>();
            candidate.head_tracker_explicit = true;
            candidate.head_tracker_serial = chosen_head;
            // Always re-run preferred-serial discovery for an explicitly configured head tracker so
            // startup and SteamVR-exit refresh apply identical precedence (SpaceSync preferred -> SpaceCalibrator preferred)
            // and never reuse another tracker's mount transform.
            MountCalibration matched_mount;
            if (DiscoverMountCalibration(matched_mount, chosen_head) &&
                matched_mount.valid && matched_mount.head_tracker_serial == chosen_head) {
                candidate.mount = std::move(matched_mount);
            } else {
                const bool spacecal_uncal = matched_mount.spacecal_uncalibrated_detected;
                candidate.mount = MountCalibration{};
                candidate.mount.head_tracker_serial = chosen_head;
                candidate.mount.spacecal_uncalibrated_detected = spacecal_uncal;
            }
            if (!explicit_keep_on) {
                if (!auto_head.empty() && auto_head != candidate.head_tracker_serial &&
                    auto_head != auto_left && auto_head != auto_right) {
                    std::erase(candidate.keep_on_serials, auto_head);
                }
                AddUnique(candidate.keep_on_serials, candidate.head_tracker_serial);
            }
        }
        if (explicit_keep_on) {
            candidate.keep_on_serials = j["keep_on_serials"].get<std::vector<std::string>>();
        }
        if (j.contains("body_tracker_serials") && j["body_tracker_serials"].is_array()) {
            candidate.body_trackers_explicit = true;
            candidate.configured_body_tracker_serials = j["body_tracker_serials"].get<std::vector<std::string>>();
            candidate.body_tracker_serials = candidate.configured_body_tracker_serials;
        }
        if (!candidate.head_tracker_serial.empty()) {
            std::erase(candidate.body_tracker_serials, candidate.head_tracker_serial);
        }
        if (!auto_left.empty()) std::erase(candidate.body_tracker_serials, auto_left);
        if (!auto_right.empty()) std::erase(candidate.body_tracker_serials, auto_right);
        if (!explicit_keep_on) {
            for (const auto& body : candidate.body_tracker_serials) {
                if (body == auto_left || body == auto_right) continue;
                std::erase(candidate.keep_on_serials, body);
            }
        }
        auto parse_int_range = [&](const char* key, int& dst, int64_t min_v, int64_t max_v) -> bool {
            if (!j.contains(key)) return true;
            const auto& v = j.at(key);
            if (v.is_number_unsigned()) {
                const uint64_t raw = v.get<uint64_t>();
                if (raw > static_cast<uint64_t>(max_v) || static_cast<int64_t>(raw) < min_v) {
                    if (err) *err = std::string(key) + " must be an integer between " + std::to_string(min_v) + " and " + std::to_string(max_v);
                    return false;
                }
                dst = static_cast<int>(raw);
                return true;
            }
            if (v.is_number_integer()) {
                const int64_t raw = v.get<int64_t>();
                if (raw < min_v || raw > max_v) {
                    if (err) *err = std::string(key) + " must be an integer between " + std::to_string(min_v) + " and " + std::to_string(max_v);
                    return false;
                }
                dst = static_cast<int>(raw);
                return true;
            }
            if (err) *err = std::string(key) + " must be an integer between " + std::to_string(min_v) + " and " + std::to_string(max_v);
            return false;
        };
        constexpr int64_t kMaxInt = std::numeric_limits<int>::max();
        candidate.auto_power_off_unknown_trackers_on_exit = j.value("auto_power_off_unknown_trackers_on_exit", candidate.auto_power_off_unknown_trackers_on_exit);
        candidate.enable_ble_power = j.value("enable_ble_power", candidate.enable_ble_power);
        if (j.contains("no_pose_grace_sec")) {
            if (!parse_int_range("no_pose_grace_sec", candidate.no_pose_grace_sec, 0, kMaxInt)) return false;
        } else {
            if (!parse_int_range("hmd_no_pose_grace_sec", candidate.no_pose_grace_sec, 0, kMaxInt)) return false;
        }
        if (!parse_int_range("bs_sleep_grace_sec", candidate.bs_sleep_grace_sec, 0, kMaxInt)) return false;
        if (!parse_int_range("head_tracker_idle_off_sec", candidate.head_tracker_idle_off_sec, 0, kMaxInt)) return false;
        if (!parse_int_range("body_tracker_idle_off_sec", candidate.body_tracker_idle_off_sec, 0, kMaxInt)) return false;
        if (!parse_int_range("controller_idle_off_sec", candidate.controller_idle_off_sec, 0, kMaxInt)) return false;
        candidate.power_off_body_trackers_on_steamvr_exit = j.value("power_off_body_trackers_on_steamvr_exit", candidate.power_off_body_trackers_on_steamvr_exit);
        if (!parse_int_range("steamvr_handoff_delay_ms", candidate.steamvr_handoff_delay_ms, 0, kMaxInt)) return false;
        if (!parse_int_range("lease_ms", candidate.lease_ms, 0, kMaxInt)) return false;
        candidate.suppress_hand_tracking = j.value("suppress_hand_tracking", candidate.suppress_hand_tracking);
        candidate.steamvr_suppress_hand_tracking = j.value("steamvr_suppress_hand_tracking", candidate.steamvr_suppress_hand_tracking);
        candidate.steamvr_overlay_pulse = j.value("steamvr_overlay_pulse", candidate.steamvr_overlay_pulse);
        candidate.auto_release_for_hand_tracking = j.value("auto_release_for_hand_tracking", candidate.auto_release_for_hand_tracking);
        if (j.contains("knuckles_putdown_sec")) {
            const auto& v = j.at("knuckles_putdown_sec");
            if (!v.is_number()) {
                if (err) *err = "knuckles_putdown_sec must be a finite number between 0.2 and 10.0";
                return false;
            }
            const double val = v.get<double>();
            if (!std::isfinite(val) || val < 0.2 || val > 10.0) {
                if (err) *err = "knuckles_putdown_sec must be a finite number between 0.2 and 10.0";
                return false;
            }
            candidate.knuckles_putdown_sec = val;
        }
        candidate.default_main_hand_right = j.value("default_main_hand_right", candidate.default_main_hand_right);
        candidate.use_explicit_grip = j.value("use_explicit_grip", candidate.use_explicit_grip);
        if (j.contains("send_hz")) {
            if (!parse_int_range("send_hz", candidate.send_hz, 30, 250)) return false;
        } else {
            if (!parse_int_range("poll_hz", candidate.send_hz, 30, 250)) return false;
        }
        candidate.room_map_path = j.value("room_map_path", candidate.room_map_path);
        candidate.steam_db_path = j.value("steam_db_path", candidate.steam_db_path);
        candidate.steam_config_dir = j.value("steam_config_dir", candidate.steam_config_dir);

        auto load_offset = [&](const char* key, HandOffsetConfig& dst) {
            if (!j.contains(key) || !j[key].is_object()) return;
            const auto& o = j[key];
            if (o.contains("pos_m") && o["pos_m"].is_array() && o["pos_m"].size() == 3) {
                dst.pos_m = {o["pos_m"][0].get<double>(), o["pos_m"][1].get<double>(), o["pos_m"][2].get<double>()};
            }
            dst.yaw_deg = o.value("yaw_deg", dst.yaw_deg);
            dst.pitch_deg = o.value("pitch_deg", dst.pitch_deg);
            dst.roll_deg = o.value("roll_deg", dst.roll_deg);
        };
        load_offset("left_aim_offset", candidate.left_aim_offset);
        load_offset("right_aim_offset", candidate.right_aim_offset);
        load_offset("left_grip_offset", candidate.left_grip_offset);
        load_offset("right_grip_offset", candidate.right_grip_offset);

        if (j.contains("mount") && j["mount"].is_object()) {
            const auto& m = j["mount"];
            bool override_mount = false;
            if (m.contains("override_spacesync")) {
                if (!m["override_spacesync"].is_boolean()) {
                    if (err) *err = "mount.override_spacesync must be a boolean";
                    return false;
                }
                override_mount = m["override_spacesync"].get<bool>();
            }
            if (override_mount) {
                auto read_mount_num = [&](const char* field, double default_val, double& dst) -> bool {
                    if (!m.contains(field)) {
                        dst = default_val;
                        return true;
                    }
                    if (!GetJsonFiniteDouble(m, field, dst)) {
                        if (err) *err = std::string("mount.") + field + " must be a finite number";
                        return false;
                    }
                    return true;
                };
                double qw = 1.0, qx = 0.0, qy = 0.0, qz = 0.0;
                double tx = 0.0, ty = 0.0, tz = 0.0;
                double scale = 1.0;
                if (!read_mount_num("rel_qw", 1.0, qw) ||
                    !read_mount_num("rel_qx", 0.0, qx) ||
                    !read_mount_num("rel_qy", 0.0, qy) ||
                    !read_mount_num("rel_qz", 0.0, qz) ||
                    !read_mount_num("rel_tx", 0.0, tx) ||
                    !read_mount_num("rel_ty", 0.0, ty) ||
                    !read_mount_num("rel_tz", 0.0, tz) ||
                    !read_mount_num("hmd_scale", 1.0, scale)) {
                    return false;
                }
                if (scale < 0.5 || scale > 2.0) {
                    if (err) *err = "mount.hmd_scale must be between 0.5 and 2.0";
                    return false;
                }
                Quat validated_q;
                Vec3 validated_t;
                if (!ValidateRigidMount(qw, qx, qy, qz, tx, ty, tz, validated_q, validated_t, err)) {
                    return false;
                }
                candidate.mount.rel_q = validated_q;
                candidate.mount.rel_t = validated_t;
                candidate.mount.hmd_scale = scale;
                candidate.mount.source = MountCalibrationSource::Manual;
                candidate.mount.spacecal_uncalibrated_detected = false;
                candidate.mount.valid = true;
            }
        }

        if (j.contains("base_stations") && !j["base_stations"].is_null()) {
            if (!j["base_stations"].is_array()) {
                if (err) *err = "base_stations must be an array";
                return false;
            }
            if (!j["base_stations"].empty()) {
                candidate.base_stations_explicit = true;
                candidate.base_stations.clear();
                std::unordered_set<uint64_t> seen_macs;
                for (size_t idx = 0; idx < j["base_stations"].size(); ++idx) {
                    const auto& b = j["base_stations"][idx];
                    if (!b.is_object()) {
                        if (err) *err = "base_stations[" + std::to_string(idx) + "] must be an object";
                        return false;
                    }
                    BaseStationConfig bs;
                    bs.name = b.value("name", "");
                    bs.mac = b.value("mac", "");
                    bs.managed = b.value("managed", true);
                    uint64_t parsed_mac = 0;
                    if (!ParseBluetoothMac(bs.mac, parsed_mac)) {
                        if (err) *err = "base_stations[" + std::to_string(idx) + "] has invalid Bluetooth MAC";
                        return false;
                    }
                    if (!seen_macs.insert(parsed_mac).second) {
                        if (err) *err = "base_stations[" + std::to_string(idx) + "] duplicates Bluetooth MAC";
                        return false;
                    }
                    int ver = 1;
                    if (b.contains("version") && !b["version"].is_null()) {
                        if (b["version"].is_number_unsigned()) {
                            const uint64_t raw_ver = b["version"].get<uint64_t>();
                            if (raw_ver != 1 && raw_ver != 2) {
                                if (err) *err = "base_stations[" + std::to_string(idx) + "] unsupported version (expected 1 or 2)";
                                return false;
                            }
                            ver = static_cast<int>(raw_ver);
                        } else if (b["version"].is_number_integer()) {
                            const int64_t raw_ver = b["version"].get<int64_t>();
                            if (raw_ver != 1 && raw_ver != 2) {
                                if (err) *err = "base_stations[" + std::to_string(idx) + "] unsupported version (expected 1 or 2)";
                                return false;
                            }
                            ver = static_cast<int>(raw_ver);
                        } else {
                            if (err) *err = "base_stations[" + std::to_string(idx) + "] version must be 1 or 2";
                            return false;
                        }
                    }
                    bs.version = (ver == 2) ? BaseStationVersion::V2_VALVE : BaseStationVersion::V1_HTC;
                    if (b.contains("id_hex") && !b["id_hex"].is_null()) {
                        if (!b["id_hex"].is_string()) {
                            if (err) *err = "base_stations[" + std::to_string(idx) + "] id_hex must be a string";
                            return false;
                        }
                        std::string id_str = b["id_hex"].get<std::string>();
                        const size_t first = id_str.find_first_not_of(" \t\r\n");
                        if (first != std::string::npos) {
                            const size_t last = id_str.find_last_not_of(" \t\r\n");
                            id_str = id_str.substr(first, last - first + 1);
                            if (!ParseStrictHex32(id_str, bs.id)) {
                                if (err) *err = "base_stations[" + std::to_string(idx) + "] has invalid id_hex";
                                return false;
                            }
                        }
                    }
                    if (bs.managed && bs.version == BaseStationVersion::V1_HTC && bs.id == 0) {
                        if (err) *err = "base_stations[" + std::to_string(idx) + "] managed HTC V1 station requires non-zero id_hex";
                        return false;
                    }
                    candidate.base_stations.push_back(bs);
                }
            }
        }
        if (!candidate.steam_config_dir.empty() && candidate.left_controller_serial.empty() && candidate.right_controller_serial.empty()) {
            std::vector<std::string> controllers, body_trackers;
            DiscoverSteamLighthouseRoles(candidate.head_tracker_serial, controllers, body_trackers,
                                         candidate.left_controller_serial, candidate.right_controller_serial, candidate.steam_config_dir);
            for (const auto& c : controllers) std::erase(candidate.body_tracker_serials, c);
            if (!explicit_keep_on) {
                for (const auto& c : controllers) AddUnique(candidate.keep_on_serials, c);
            }
            if (!j.contains("body_tracker_serials")) {
                for (const auto& t : body_trackers) AddUnique(candidate.body_tracker_serials, t);
            }
        }
        if (!candidate.base_stations.empty()) {
            std::vector<SteamLighthouseDbStation> db_stations;
            if (DiscoverSteamLighthouseDbStations(db_stations, candidate.steam_db_path, candidate.steam_config_dir)) {
                EnrichBaseStationChannels(candidate.base_stations, db_stations);
            }
        }
        out = std::move(candidate);
        return true;
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
}

bool LoadBridgeConfig(const std::string& path, BridgeConfig& out, std::string* err) {
    std::string text = ReadFileText(path);
    if (text.empty()) {
        if (err) *err = "failed to read config file: " + path;
        return false;
    }
    return LoadBridgeConfigFromJson(text, out, err);
}

bool SaveBridgeConfig(const std::string& path, const BridgeConfig& cfg, std::string* err) {
    try {
        json j;
        j["headset_ip"] = cfg.headset_ip;
        j["headset_port"] = cfg.headset_port;
        j["status_port"] = cfg.status_port;
        j["token_hex"] = cfg.token_hex;
        if (!cfg.head_tracker_serial.empty()) j["head_tracker_serial"] = cfg.head_tracker_serial;
        if (!cfg.keep_on_serials.empty()) j["keep_on_serials"] = cfg.keep_on_serials;
        if (!cfg.body_tracker_serials.empty()) j["body_tracker_serials"] = cfg.body_tracker_serials;
        j["auto_power_off_unknown_trackers_on_exit"] = cfg.auto_power_off_unknown_trackers_on_exit;
        j["enable_ble_power"] = cfg.enable_ble_power;
        j["no_pose_grace_sec"] = cfg.no_pose_grace_sec;
        j["bs_sleep_grace_sec"] = cfg.bs_sleep_grace_sec;
        j["head_tracker_idle_off_sec"] = cfg.head_tracker_idle_off_sec;
        j["body_tracker_idle_off_sec"] = cfg.body_tracker_idle_off_sec;
        j["controller_idle_off_sec"] = cfg.controller_idle_off_sec;
        j["power_off_body_trackers_on_steamvr_exit"] = cfg.power_off_body_trackers_on_steamvr_exit;
        j["steamvr_handoff_delay_ms"] = cfg.steamvr_handoff_delay_ms;
        j["lease_ms"] = cfg.lease_ms;
        j["suppress_hand_tracking"] = cfg.suppress_hand_tracking;
        j["steamvr_suppress_hand_tracking"] = cfg.steamvr_suppress_hand_tracking;
        j["steamvr_overlay_pulse"] = cfg.steamvr_overlay_pulse;
        j["auto_release_for_hand_tracking"] = cfg.auto_release_for_hand_tracking;
        j["knuckles_putdown_sec"] = cfg.knuckles_putdown_sec;
        j["default_main_hand_right"] = cfg.default_main_hand_right;
        j["use_explicit_grip"] = cfg.use_explicit_grip;
        j["send_hz"] = cfg.send_hz;
        if (!cfg.room_map_path.empty()) j["room_map_path"] = cfg.room_map_path;
        if (!cfg.steam_db_path.empty()) j["steam_db_path"] = cfg.steam_db_path;
        if (!cfg.steam_config_dir.empty()) j["steam_config_dir"] = cfg.steam_config_dir;

        auto dump_offset = [](const HandOffsetConfig& o) {
            return json{
                {"pos_m", {o.pos_m.x, o.pos_m.y, o.pos_m.z}},
                {"yaw_deg", o.yaw_deg},
                {"pitch_deg", o.pitch_deg},
                {"roll_deg", o.roll_deg}
            };
        };
        j["left_aim_offset"] = dump_offset(cfg.left_aim_offset);
        j["right_aim_offset"] = dump_offset(cfg.right_aim_offset);
        j["left_grip_offset"] = dump_offset(cfg.left_grip_offset);
        j["right_grip_offset"] = dump_offset(cfg.right_grip_offset);

        j["mount"] = {
            {"override_spacesync", cfg.mount.source == MountCalibrationSource::Manual},
            {"discovered_hmd_serial", cfg.mount.hmd_serial},
            {"hmd_scale", cfg.mount.hmd_scale},
            {"rel_qw", cfg.mount.rel_q.w},
            {"rel_qx", cfg.mount.rel_q.x},
            {"rel_qy", cfg.mount.rel_q.y},
            {"rel_qz", cfg.mount.rel_q.z},
            {"rel_tx", cfg.mount.rel_t.x},
            {"rel_ty", cfg.mount.rel_t.y},
            {"rel_tz", cfg.mount.rel_t.z}
        };

        if (!cfg.base_stations.empty()) {
            json bs_arr = json::array();
            for (const auto& bs : cfg.base_stations) {
                char hex_id[16];
                std::snprintf(hex_id, sizeof(hex_id), "%08X", bs.id);
                bs_arr.push_back({
                    {"name", bs.name},
                    {"mac", bs.mac},
                    {"id_hex", std::string(hex_id)},
                    {"version", bs.version == BaseStationVersion::V2_VALVE ? 2 : 1},
                    {"managed", bs.managed}
                });
            }
            j["base_stations"] = bs_arr;
        }

        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err) *err = "cannot write " + path + " (" + std::strerror(errno) + ")";
            return false;
        }
        ofs << j.dump(2) << "\n";
        return ofs.good();
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
}

} // namespace pib
