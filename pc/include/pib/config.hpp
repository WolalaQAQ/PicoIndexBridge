#pragma once
// Configuration model and read-only auto-discovery from:
//   - %LOCALAPPDATA%\OVRLighthouseManager\ApplicationData\LocalSettings.json
//   - HKCU\Software\Classes\Local Settings\Software\SpaceSync (value "Config")
//   - HKCU\Software\Classes\Local Settings\Software\OpenVR-SpaceCalibrator (value "Config")
//   - Steam\config\lighthouse\lhr-*\config.json

#include <cstdint>
#include <string>
#include <vector>
#include "pib/math_utils.hpp"

namespace pib {

enum class BaseStationVersion { V1_HTC = 1, V2_VALVE = 2 };

struct BaseStationConfig {
    std::string name;
    std::string mac; // "02:00:00:00:00:01"
    uint32_t    id = 0; // 32-bit ID for HTC 1.0 (e.g. 0x12345678)
    BaseStationVersion version = BaseStationVersion::V1_HTC;
    bool managed = true;
    std::string channel; // Runtime/discovered channel ("A"/"B"/"C" for V1, "1".."16" for V2)
};

struct SteamLighthouseDbStation {
    uint32_t id = 0;
    int model_id = 0;
    std::string channel;
};

enum class MountCalibrationSource {
    None = 0,
    Manual,
    SpaceSync,
    SpaceCalibrator,
};

const char* MountCalibrationSourceName(MountCalibrationSource src);

struct MountCalibration {
    MountCalibrationSource source = MountCalibrationSource::None;
    bool   spacecal_uncalibrated_detected = false;
    bool   valid = false;
    std::string head_tracker_serial;
    std::string hmd_serial;
    Quat   rel_q = Quat::Identity(); // T_HMD_in_Tracker rotation
    Vec3   rel_t{};                  // T_HMD_in_Tracker translation (meters)
    double hmd_scale = 1.0;          // SLAM scale factor (e.g. 1.0125)
};

struct HandOffsetConfig {
    Vec3   pos_m{};       // local translation offset in Index controller frame
    double yaw_deg   = 0.0;
    double pitch_deg = 0.0;
    double roll_deg  = 0.0;

    Pose3 toPose() const {
        return {Quat::FromEulerDegYXZ(yaw_deg, pitch_deg, roll_deg), pos_m};
    }
};

struct BridgeConfig {
    // Networking & auth
    std::string headset_ip; // Empty = auto-discover via LAN broadcast
    uint16_t    headset_port = 29755;
    uint16_t    status_port = 29756; // Loopback HTTP; 0 disables the listener
    std::string token_hex;  // 64-hex shared PSK matching headset /data/adb/pico_index_bridge/token.txt

    // Devices & roles
    std::string head_tracker_serial;
    bool        head_tracker_explicit = false;
    bool        keep_on_explicit = false;
    bool        body_trackers_explicit = false;
    std::vector<std::string> configured_body_tracker_serials;
    std::string left_controller_serial;  // Discovered from cached Steam Lighthouse roles
    std::string right_controller_serial;
    std::vector<std::string> keep_on_serials;          // Never powered off on SteamVR exit (head tracker + controllers)
    std::vector<std::string> body_tracker_serials;     // Explicitly powered off on SteamVR exit (plus any non-allowlisted tracker)
    bool auto_power_off_unknown_trackers_on_exit = true;

    // Spatial alignment
    // Exact T_knu_to_aim = T_knu_tip * T_xrshell_case6^-1 (0.000 mm / 0.000 deg laser alignment
    // + 0.000 mm 1:1 passthrough match with PIB_Knuckles 3D mesh baked with T_knu_to_aim^-1).
    MountCalibration mount;
    HandOffsetConfig left_aim_offset{{+0.015177, +0.009339, +0.063121}, +4.2177, -29.6786, -4.5939};
    HandOffsetConfig right_aim_offset{{-0.015177, +0.009339, +0.063121}, -4.2177, -29.6786, +4.5939};
    // Valve official OpenXR Knuckles grip pose (from valve_controller_knu_1_0_{left,right}.json)
    HandOffsetConfig left_grip_offset{{0.0, -0.015, +0.130}, -1.988, +15.403, +0.314};
    HandOffsetConfig right_grip_offset{{0.0, -0.015, +0.130}, +1.988, +15.403, -0.314};
    bool use_explicit_grip = true;

    // Power management & timing
    std::vector<BaseStationConfig> base_stations;
    bool     base_stations_explicit = false;    // True when pib_config.json explicitly specified non-empty base_stations
    bool     enable_ble_power = true;
    int      no_pose_grace_sec = 60;            // Allow a temporary loss of SLAM while heartbeat continues
    int      bs_sleep_grace_sec = 180;          // Wait before sleeping base stations after all consumers end
    int      head_tracker_idle_off_sec = 120;   // Power off head tracker after PICO native ends/goes idle
    int      body_tracker_idle_off_sec = 300;   // Power off body trackers when idle outside SteamVR (0 = disabled)
    int      controller_idle_off_sec = 300;     // Optional idle auto-off for controllers (0 = disabled)
    bool     power_off_body_trackers_on_steamvr_exit = true;
    int      steamvr_handoff_delay_ms = 400;    // Wait after vrserver.exe exits before opening HID
    int      lease_ms = 2000;
    bool     suppress_hand_tracking = false;
    bool     steamvr_suppress_hand_tracking = true;
    bool     steamvr_overlay_pulse = false;     // Opt-in L3+R3 OpenXR pulse under SteamVR (Virtual Desktop performance overlay; stale PICO controllers are auto-cleared)
    bool     auto_release_for_hand_tracking = true;
    double   knuckles_putdown_sec = 1.0;
    bool     default_main_hand_right = true;
    int      send_hz = 120;

    // OpenHouse paths (optional; empty = OpenHouse defaults)
    std::string room_map_path;
    std::string steam_db_path;
    std::string steam_config_dir;
};

// Pure JSON parsers (exposed for unit tests)
bool ParseOvrLighthouseSettingsJson(const std::string& json_text, std::vector<BaseStationConfig>& out);
bool ParseSteamLighthouseDbStations(const std::string& json_text, std::vector<SteamLighthouseDbStation>& out);
bool ParseSteamLighthouseDbBaseIds(const std::string& json_text, std::vector<uint32_t>& out_ids);
bool ParseSpaceSyncConfigJson(const std::string& json_text, MountCalibration& out,
                              const std::string& preferred_tracker_serial = {});
bool ParseSpaceCalibratorConfigJson(const std::string& json_text, MountCalibration& out,
                                    const std::string& preferred_tracker_serial = {},
                                    bool* out_uncalibrated_seen = nullptr);
bool SelectAutoMountCalibration(const std::string& spacesync_json,
                                const std::string& spacecal_json,
                                MountCalibration& out,
                                const std::string& preferred_tracker_serial = {});

// Pure BLE base-station name classification & ID/channel enrichment (exposed for unit tests)
bool ClassifyBleBaseStationName(std::string_view name, BaseStationVersion& out_version, std::string& out_v1_suffix4);
void EnrichBaseStationChannels(std::vector<BaseStationConfig>& stations,
                               const std::vector<SteamLighthouseDbStation>& db_stations);
void EnrichDiscoveredBaseStations(std::vector<BaseStationConfig>& scanned,
                                  const std::vector<BaseStationConfig>& ovr_stations,
                                  const std::vector<SteamLighthouseDbStation>& db_stations);
bool MergeDiscoveredBaseStations(std::vector<BaseStationConfig>& current,
                                 const std::vector<BaseStationConfig>& discovered,
                                 bool apply_managed = false);

// Live Windows read-only discovery (never writes to SteamVR/SpaceSync/OVRLighthouseManager)
bool DiscoverOvrBaseStations(std::vector<BaseStationConfig>& out);
bool DiscoverSteamLighthouseDbStations(std::vector<SteamLighthouseDbStation>& out,
                                       const std::string& extra_steam_db_path = {},
                                       const std::string& extra_steam_config_dir = {});
bool DiscoverSteamLighthouseBaseIds(std::vector<uint32_t>& out_ids,
                                    const std::string& extra_steam_db_path = {},
                                    const std::string& extra_steam_config_dir = {});
bool DiscoverSpaceSyncMount(MountCalibration& out, const std::string& preferred_tracker_serial = {});
bool DiscoverSpaceCalibratorMount(MountCalibration& out, const std::string& preferred_tracker_serial = {},
                                  bool* out_uncalibrated_seen = nullptr);
bool DiscoverMountCalibration(MountCalibration& out, const std::string& preferred_tracker_serial = {},
                              bool* out_transient_error = nullptr);
bool DiscoverSteamLighthouseRoles(std::string& head_tracker,
                                  std::vector<std::string>& controllers,
                                  std::vector<std::string>& trackers,
                                  std::string& left_controller, std::string& right_controller,
                                  const std::string& extra_steam_config_dir = {});

// Build default config populated from live read-only discovery
BridgeConfig BuildAutoDiscoveredConfig();

// Load/save pib_config.json (auto-merges discovered values if fields are omitted)
bool LoadBridgeConfigFromJson(const std::string& json_text, BridgeConfig& out, std::string* err = nullptr);
bool LoadBridgeConfig(const std::string& path, BridgeConfig& out, std::string* err = nullptr);
bool SaveBridgeConfig(const std::string& path, const BridgeConfig& cfg, std::string* err = nullptr);

// Utility: parse/format 48-bit Bluetooth MAC ("02:00:00:00:00:01")
bool ParseBluetoothMac(const std::string& mac_str, uint64_t& out_addr);
std::string FormatBluetoothMac(uint64_t mac_addr);

} // namespace pib
