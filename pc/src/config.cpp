#include "pib/config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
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

bool ParseSpaceSyncConfigJson(const std::string& json_text, MountCalibration& out) {
    out = MountCalibration{};
    try {
        auto root = json::parse(StripUtf8Bom(json_text));
        json entry;
        if (root.is_array()) {
            for (const auto& item : root) {
                if (item.is_object() && item.value("validProfile", false)) {
                    entry = item;
                    break;
                }
            }
            if (entry.is_null() && !root.empty() && root[0].is_object()) {
                entry = root[0];
            }
        } else if (root.is_object()) {
            entry = root;
        }
        if (!entry.is_object()) return false;

        out.head_tracker_serial = entry.value("tracker_serial", "");
        out.hmd_serial = entry.value("hmd_serial", "");
        out.hmd_scale = entry.value("hmdScale", 1.0);
        if (out.hmd_scale < 0.5 || out.hmd_scale > 2.0) out.hmd_scale = 1.0;

        Quat q{
            entry.value("rel_qw", 1.0),
            entry.value("rel_qx", 0.0),
            entry.value("rel_qy", 0.0),
            entry.value("rel_qz", 0.0)
        };
        if (q.norm() < 0.25) q = Quat::Identity();
        out.rel_q = q.normalized();
        out.rel_t = {
            entry.value("rel_tx", 0.0),
            entry.value("rel_ty", 0.0),
            entry.value("rel_tz", 0.0)
        };
        out.valid = !out.head_tracker_serial.empty() && entry.value("validProfile", true);
        return out.valid;
    } catch (...) {
        return false;
    }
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

bool DiscoverSpaceSyncMount(MountCalibration& out) {
#ifdef _WIN32
    DWORD type = 0;
    DWORD cb = 0;
    const char* subkey = "Software\\Classes\\Local Settings\\Software\\SpaceSync";
    if (RegGetValueA(HKEY_CURRENT_USER, subkey, "Config", RRF_RT_REG_SZ, &type, nullptr, &cb) != ERROR_SUCCESS || cb <= 1) {
        return false;
    }
    std::string buf(cb, '\0');
    if (RegGetValueA(HKEY_CURRENT_USER, subkey, "Config", RRF_RT_REG_SZ, &type, buf.data(), &cb) != ERROR_SUCCESS) {
        return false;
    }
    while (!buf.empty() && buf.back() == '\0') buf.pop_back();
    return ParseSpaceSyncConfigJson(buf, out);
#else
    (void)out;
    return false;
#endif
}

void DiscoverSteamLighthouseRoles(std::string& head_tracker,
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
    DWORD type = 0, cb = 0;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath",
                     RRF_RT_REG_SZ, &type, nullptr, &cb) == ERROR_SUCCESS && cb > 1) {
        std::string steam_path(cb, '\0');
        if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath",
                         RRF_RT_REG_SZ, &type, steam_path.data(), &cb) == ERROR_SUCCESS) {
            while (!steam_path.empty() && steam_path.back() == '\0') steam_path.pop_back();
            if (!steam_path.empty()) {
                candidates.push_back(fs::path(steam_path) / "config" / "lighthouse");
            }
        }
    }
    candidates.push_back(R"(C:\Program Files (x86)\Steam\config\lighthouse)");
    candidates.push_back(R"(C:\Program Files\Steam\config\lighthouse)");
    for (const auto& dir : candidates) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (const auto& ent : fs::directory_iterator(dir, ec)) {
            if (!ent.is_directory()) continue;
            std::string folder = ToUpperAscii(ent.path().filename().string());
            if (folder.rfind("LHR-", 0) != 0) continue;
            std::string cfg_txt = ReadFileText(ent.path() / "config.json");
            if (cfg_txt.empty()) continue;
            try {
                auto j = json::parse(cfg_txt);
                std::string serial = j.value("device_serial_number", folder);
                std::string cls = j.value("device_class", "");
                if (cls == "controller") {
                    AddUnique(controllers, serial);
                    const auto role = j.value("tracked_controller_role", "");
                    if (role == "left_hand") left_controller = serial;
                    if (role == "right_hand") right_controller = serial;
                } else if (cls == "generic_tracker") {
                    if (serial != head_tracker) {
                        AddUnique(trackers, serial);
                    }
                }
            } catch (...) {}
        }
        if (!controllers.empty() || !trackers.empty()) break;
    }
#else
    (void)head_tracker;
#endif
}

BridgeConfig BuildAutoDiscoveredConfig() {
    BridgeConfig cfg;
    DiscoverOvrBaseStations(cfg.base_stations);
    DiscoverSpaceSyncMount(cfg.mount);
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

bool LoadBridgeConfig(const std::string& path, BridgeConfig& out, std::string* err) {
    out = BuildAutoDiscoveredConfig();
    std::string text = ReadFileText(path);
    if (text.empty()) {
        if (err) *err = "failed to read config file: " + path;
        return false;
    }
    try {
        auto j = json::parse(StripUtf8Bom(text));
        if (j.contains("headset_ip")) out.headset_ip = j["headset_ip"].get<std::string>();
        if (j.contains("headset_port")) out.headset_port = j["headset_port"].get<uint16_t>();
        const int status_port = j.value("status_port", static_cast<int>(out.status_port));
        if (status_port < 0 || status_port > 65535) {
            if (err) *err = "status_port must be between 0 and 65535";
            return false;
        }
        out.status_port = static_cast<uint16_t>(status_port);
        if (j.contains("token_hex")) out.token_hex = j["token_hex"].get<std::string>();
        if (j.contains("head_tracker_serial") && !j["head_tracker_serial"].get<std::string>().empty()) {
            out.head_tracker_serial = j["head_tracker_serial"].get<std::string>();
            out.mount.head_tracker_serial = out.head_tracker_serial;
        }
        if (j.contains("keep_on_serials") && j["keep_on_serials"].is_array() && !j["keep_on_serials"].empty()) {
            out.keep_on_serials = j["keep_on_serials"].get<std::vector<std::string>>();
        }
        if (j.contains("body_tracker_serials") && j["body_tracker_serials"].is_array()) {
            out.body_tracker_serials = j["body_tracker_serials"].get<std::vector<std::string>>();
        }
        if (!out.head_tracker_serial.empty()) {
            std::erase(out.body_tracker_serials, out.head_tracker_serial);
        }
        out.auto_power_off_unknown_trackers_on_exit = j.value("auto_power_off_unknown_trackers_on_exit", out.auto_power_off_unknown_trackers_on_exit);
        out.enable_ble_power = j.value("enable_ble_power", out.enable_ble_power);
        out.no_pose_grace_sec = j.contains("no_pose_grace_sec") ? j.at("no_pose_grace_sec").get<int>()
            : j.value("hmd_no_pose_grace_sec", out.no_pose_grace_sec);
        out.bs_sleep_grace_sec = j.value("bs_sleep_grace_sec", out.bs_sleep_grace_sec);
        out.head_tracker_idle_off_sec = j.value("head_tracker_idle_off_sec", out.head_tracker_idle_off_sec);
        out.body_tracker_idle_off_sec = j.value("body_tracker_idle_off_sec", out.body_tracker_idle_off_sec);
        out.controller_idle_off_sec = j.value("controller_idle_off_sec", out.controller_idle_off_sec);
        out.power_off_body_trackers_on_steamvr_exit = j.value("power_off_body_trackers_on_steamvr_exit", out.power_off_body_trackers_on_steamvr_exit);
        out.steamvr_handoff_delay_ms = j.value("steamvr_handoff_delay_ms", out.steamvr_handoff_delay_ms);
        out.lease_ms = j.value("lease_ms", out.lease_ms);
        out.suppress_hand_tracking = j.value("suppress_hand_tracking", out.suppress_hand_tracking);
        out.steamvr_suppress_hand_tracking = j.value("steamvr_suppress_hand_tracking", out.steamvr_suppress_hand_tracking);
        out.steamvr_overlay_pulse = j.value("steamvr_overlay_pulse", out.steamvr_overlay_pulse);
        out.auto_release_for_hand_tracking = j.value("auto_release_for_hand_tracking", out.auto_release_for_hand_tracking);
        out.knuckles_putdown_sec = j.value("knuckles_putdown_sec", out.knuckles_putdown_sec);
        out.default_main_hand_right = j.value("default_main_hand_right", out.default_main_hand_right);
        out.use_explicit_grip = j.value("use_explicit_grip", out.use_explicit_grip);
        out.send_hz = j.contains("send_hz") ? j.at("send_hz").get<int>() : j.value("poll_hz", out.send_hz);
        out.room_map_path = j.value("room_map_path", out.room_map_path);
        out.steam_db_path = j.value("steam_db_path", out.steam_db_path);
        out.steam_config_dir = j.value("steam_config_dir", out.steam_config_dir);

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
        load_offset("left_aim_offset", out.left_aim_offset);
        load_offset("right_aim_offset", out.right_aim_offset);
        load_offset("left_grip_offset", out.left_grip_offset);
        load_offset("right_grip_offset", out.right_grip_offset);

        if (j.contains("mount") && j["mount"].is_object()) {
            const auto& m = j["mount"];
            if (m.value("override_spacesync", false)) {
                out.mount.rel_q = Quat{m.value("rel_qw", 1.0), m.value("rel_qx", 0.0),
                                       m.value("rel_qy", 0.0), m.value("rel_qz", 0.0)}.normalized();
                out.mount.rel_t = {m.value("rel_tx", 0.0), m.value("rel_ty", 0.0), m.value("rel_tz", 0.0)};
                out.mount.hmd_scale = m.value("hmd_scale", 1.0);
                out.mount.valid = true;
            }
        }

        if (j.contains("base_stations") && j["base_stations"].is_array() && !j["base_stations"].empty()) {
            out.base_stations.clear();
            for (const auto& b : j["base_stations"]) {
                BaseStationConfig bs;
                bs.name = b.value("name", "");
                bs.mac = b.value("mac", "");
                bs.managed = b.value("managed", true);
                bs.version = (b.value("version", 1) == 2) ? BaseStationVersion::V2_VALVE : BaseStationVersion::V1_HTC;
                if (b.contains("id_hex")) {
                    ParseHex32(b["id_hex"].get<std::string>(), bs.id);
                }
                out.base_stations.push_back(bs);
            }
        }
        if (!out.steam_config_dir.empty() && out.left_controller_serial.empty() && out.right_controller_serial.empty()) {
            std::vector<std::string> controllers, body_trackers;
            DiscoverSteamLighthouseRoles(out.head_tracker_serial, controllers, body_trackers,
                                         out.left_controller_serial, out.right_controller_serial, out.steam_config_dir);
            if (!j.contains("keep_on_serials")) {
                for (const auto& c : controllers) AddUnique(out.keep_on_serials, c);
            }
            if (!j.contains("body_tracker_serials")) {
                for (const auto& t : body_trackers) AddUnique(out.body_tracker_serials, t);
            }
        }
        return true;
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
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
            {"override_spacesync", false},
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
