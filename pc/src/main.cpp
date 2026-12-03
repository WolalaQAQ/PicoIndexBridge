// PicoIndexBridge PC Daemon (Windows x64)
//
// Bridges Valve Index Knuckles (+ head-mounted Lighthouse tracker) via OpenHouse liblh
// directly to a PICO 4 Pro headset running the PicoIndexBridge Layer-2 Zygisk hook.
//
// Features:
//   - Independent SpaceSync-compatible Follow-SLAM alignment (no SteamVR needed)
//   - Seamless HID & virtual-controller handoff with SteamVR (vrserver.exe)
//   - Decoupled WinRT BLE power management for HTC Base Station 1.0 / LH 2.0
//   - Selective body-tracker PowerOff() on SteamVR exit (keeps head tracker + Knuckles on)
//   - Authenticated LAN UDP streaming + haptic forwarding

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <mmsystem.h>

#include "pib/aligner.hpp"
#include "pib/ble_basestation.hpp"
#include "pib/ble_worker.hpp"
#include "pib/config.hpp"
#include "pib/lighthouse_host.hpp"
#include "pib/openvr_relay.hpp"
#include "pib/steamvr_takeover.hpp"
#include "pib/power_manager.hpp"
#include "pib/process_monitor.hpp"
#include "pib/status_api.hpp"
#include "pib/udp_bridge.hpp"

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int) {
    g_stop.store(true);
}

uint64_t SteadyNowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

double SteadyNowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

class SendCadence {
public:
    explicit SendCadence(int hz)
        : period_(std::chrono::nanoseconds(1000000000ll / hz)), next_(Clock::now()) {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (timer_) {
            mode_ = "high-res waitable timer";
        } else {
            period_1ms_ = timeBeginPeriod(1) == TIMERR_NOERROR;
            timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            mode_ = timer_ ? (period_1ms_ ? "1ms + waitable timer" : "standard waitable timer") : "sleep_until";
        }
    }

    ~SendCadence() {
        if (timer_) CloseHandle(timer_);
        if (period_1ms_) timeEndPeriod(1);
    }

    const char* mode() const { return mode_; }

    void SetHz(int hz) {
        const int clamped = std::clamp(hz, 30, 250);
        period_ = std::chrono::nanoseconds(1000000000ll / clamped);
        next_ = Clock::now();
    }

    void WaitNext() {
        next_ += period_;
        auto now = Clock::now();
        if (next_ <= now) {
            // Skip missed slots instead of bursting or moving the phase to now.
            next_ += ((now - next_) / period_ + 1) * period_;
        }
        for (; now < next_; now = Clock::now()) {
            // Windows takes relative 100 ns ticks; recompute them from the
            // absolute steady-clock deadline, not a fresh full-period sleep.
            using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
            LARGE_INTEGER due{};
            due.QuadPart = -std::chrono::ceil<Ticks>(next_ - now).count();
            if (!timer_ || !SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer_, INFINITE) != WAIT_OBJECT_0) {
                std::this_thread::sleep_until(next_);
            }
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    Clock::duration period_;
    Clock::time_point next_;
    HANDLE timer_ = nullptr;
    bool period_1ms_ = false;
    const char* mode_ = nullptr;
};

std::string LogPrefix(const char* tag) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char buf[9];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &local);
    return std::string(buf) + " " + tag + " ";
}

const char* BaseStationStateName(pib::BaseStationState state) {
    switch (state) {
        case pib::BaseStationState::UnknownAsleep: return "unknown_asleep";
        case pib::BaseStationState::Awake: return "awake";
        case pib::BaseStationState::GraceCountdown: return "grace";
    }
    return "unknown";
}

const char* TrackerPairName(pib::TrackerPairMode mode) {
    switch (mode) {
        case pib::TrackerPairMode::Exact: return "exact";
        case pib::TrackerPairMode::Interpolated: return "interp";
        case pib::TrackerPairMode::Nearest: return "nearest";
        case pib::TrackerPairMode::Missing: return "none";
    }
    return "none";
}

bool ReadFileBytes(const std::string& path, std::string& out_bytes) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    std::string buf;
    char chunk[4096];
    while (ifs) {
        ifs.read(chunk, sizeof(chunk));
        const auto got = ifs.gcount();
        if (got > 0) buf.append(chunk, static_cast<size_t>(got));
    }
    if (!ifs.eof() && ifs.fail()) return false;
    out_bytes = std::move(buf);
    return true;
}

std::string ComputeSha256Hex(std::string_view data) {
    PibSha256Ctx ctx;
    pib_sha256_init(&ctx);
    if (!data.empty()) pib_sha256_update(&ctx, data.data(), data.size());
    uint8_t digest[32]{};
    pib_sha256_final(&ctx, digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out_hex(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out_hex[i * 2] = kHex[digest[i] >> 4];
        out_hex[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out_hex;
}

bool HexEqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool ConfigRequiresRestart(const pib::BridgeConfig& a, const pib::BridgeConfig& b) {
    return a.status_port != b.status_port ||
           a.headset_port != b.headset_port ||
           a.token_hex != b.token_hex ||
           a.headset_ip != b.headset_ip ||
           a.room_map_path != b.room_map_path ||
           a.steam_db_path != b.steam_db_path ||
           a.steam_config_dir != b.steam_config_dir;
}

bool MountEqual(const pib::MountCalibration& a, const pib::MountCalibration& b) {
    return a.valid == b.valid &&
           a.head_tracker_serial == b.head_tracker_serial &&
           a.hmd_scale == b.hmd_scale &&
           a.rel_q.w == b.rel_q.w && a.rel_q.x == b.rel_q.x &&
           a.rel_q.y == b.rel_q.y && a.rel_q.z == b.rel_q.z &&
           a.rel_t.x == b.rel_t.x && a.rel_t.y == b.rel_t.y && a.rel_t.z == b.rel_t.z;
}

class ReloadCoordinator {
public:
    pib::ReloadResult Request(pib::BridgeConfig next,
                              std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
        std::lock_guard<std::mutex> serial(call_mtx_);
        std::unique_lock<std::mutex> lk(mtx_);
        if (closed_) return {false, false, false, false, "daemon shutting down"};
        const uint64_t my_id = ++active_id_;
        pending_ = std::move(next);
        pending_id_ = my_id;
        cv_.notify_one();
        if (!cv_.wait_for(lk, timeout, [&] { return completed_id_ == my_id || closed_; })) {
            if (claimed_id_ != my_id) {
                if (pending_id_ == my_id) pending_.reset();
                return {false, false, false, false, "reload timed out before main loop accepted it"};
            }
            // Request was already claimed by the main loop: give it a brief grace window to finish,
            // and never falsely report it as rejected if it may already be active.
            if (!cv_.wait_for(lk, std::chrono::milliseconds(1000), [&] { return completed_id_ == my_id || closed_; })) {
                return {false, false, false, true, "reload already claimed by main loop; state indeterminate"};
            }
        }
        if (completed_id_ != my_id) return {false, false, false, false, "daemon shutting down"};
        return result_;
    }

    bool TryTake(pib::BridgeConfig& out, uint64_t& id_out) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!pending_) return false;
        out = std::move(*pending_);
        pending_.reset();
        claimed_id_ = pending_id_;
        id_out = pending_id_;
        return true;
    }

    void Complete(uint64_t id, pib::ReloadResult result) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            result_ = std::move(result);
            completed_id_ = id;
        }
        cv_.notify_all();
    }

    void Close() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            closed_ = true;
            pending_.reset();
        }
        cv_.notify_all();
    }

private:
    std::mutex call_mtx_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<pib::BridgeConfig> pending_;
    uint64_t active_id_ = 0;
    uint64_t pending_id_ = 0;
    uint64_t claimed_id_ = 0;
    uint64_t completed_id_ = 0;
    pib::ReloadResult result_{};
    bool closed_ = false;
};

void PrintDiscoveredSummary(const pib::BridgeConfig& cfg) {
    std::cout << "=== PicoIndexBridge Auto-Discovery Summary ===" << std::endl;
    std::cout << "  Head tracker : " << (cfg.head_tracker_serial.empty() ? "(none)" : cfg.head_tracker_serial) << std::endl;
    std::cout << "  Mount valid  : " << (cfg.mount.valid ? "yes" : "no")
              << " (source=" << pib::MountCalibrationSourceName(cfg.mount.source)
              << ", hmdScale=" << cfg.mount.hmd_scale << ", rel_t=["
              << cfg.mount.rel_t.x << ", " << cfg.mount.rel_t.y << ", " << cfg.mount.rel_t.z << "])";
    if (!cfg.mount.valid && cfg.mount.spacecal_uncalibrated_detected) {
        std::cout << " [OpenVR-SpaceCalibrator profile found without relative_pos_calibrated=true]";
    }
    std::cout << std::endl;
    std::cout << "  Keep-on list : ";
    for (const auto& s : cfg.keep_on_serials) std::cout << s << " ";
    std::cout << std::endl;
    std::cout << "  Body trackers: ";
    for (const auto& s : cfg.body_tracker_serials) std::cout << s << " ";
    std::cout << std::endl;
    std::cout << "  Base stations: " << cfg.base_stations.size() << std::endl;
    for (const auto& bs : cfg.base_stations) {
        std::printf("    - %s | MAC=%s | ID=%08X | v%d | managed=%s\n",
                    bs.name.c_str(), bs.mac.c_str(), bs.id,
                    bs.version == pib::BaseStationVersion::V2_VALVE ? 2 : 1,
                    bs.managed ? "yes" : "no");
    }
    std::cout << "  SteamVR now  : " << (pib::IsSteamVrRunning() ? "RUNNING (vrserver.exe)" : "stopped") << std::endl;
}

void PrintUsage() {
    std::cout
        << "Usage: pib_daemon [options]\n"
        << "  --config <path>       Load JSON config (default: pib_config.json)\n"
        << "  --init-config <path>  Generate config from read-only auto-discovery and exit\n"
        << "  --status-only         Print read-only auto-discovery status and exit\n"
        << "  --validate-config     Validate config JSON + startup token_hex and exit\n"
        << "  --no-ble              Disable BLE base station wake/sleep control\n"
        << "  --ble-wake            Send BLE wake to configured base stations and exit\n"
        << "  --ble-sleep           Send BLE sleep to configured base stations and exit\n"
        << "  --scan-ble            Scan nearby Lighthouse base stations via BLE and exit\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string config_path = "pib_config.json";
    bool config_explicit = false;
    std::string init_config_path;
    bool status_only = false;
    bool validate_config = false;
    bool config_from_stdin = false;
    bool no_ble = false;
    bool ble_wake_once = false;
    bool ble_sleep_once = false;
    bool scan_ble_once = false;

    auto take_path_arg = [&](const char* opt_name, std::string& dst, std::string_view arg, int& idx) -> bool {
        const std::string prefix = std::string(opt_name) + "=";
        if (arg.rfind(prefix, 0) == 0) {
            const auto val = arg.substr(prefix.size());
            if (val.empty() || val.starts_with('-')) {
                std::cerr << "[ERR] " << opt_name << " requires a non-empty file path." << std::endl;
                return false;
            }
            dst = std::string(val);
            return true;
        }
        if (idx + 1 >= argc || std::string_view(argv[idx + 1]).empty() || std::string_view(argv[idx + 1]).starts_with('-')) {
            std::cerr << "[ERR] " << opt_name << " requires a file path." << std::endl;
            return false;
        }
        dst = argv[++idx];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" || arg.rfind("--config=", 0) == 0) {
            if (!take_path_arg("--config", config_path, arg, i)) return 2;
            config_explicit = true;
        } else if (arg == "--init-config" || arg.rfind("--init-config=", 0) == 0) {
            if (!take_path_arg("--init-config", init_config_path, arg, i)) return 2;
        } else if (arg == "--status-only") {
            status_only = true;
        } else if (arg == "--validate-config") {
            validate_config = true;
        } else if (arg == "--config-from-stdin") {
            config_from_stdin = true;
        } else if (arg == "--no-ble") {
            no_ble = true;
        } else if (arg == "--ble-wake") {
            ble_wake_once = true;
        } else if (arg == "--ble-sleep") {
            ble_sleep_once = true;
        } else if (arg == "--scan-ble") {
            scan_ble_once = true;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        } else {
            std::cerr << "[ERR] Unknown argument: " << arg << std::endl;
            PrintUsage();
            return 2;
        }
    }

    // Reject conflicting operation modes BEFORE any file write or hardware BLE action.
    // Note: --validate-config paired with --status-only is explicitly allowed so the GUI can safely
    // probe legacy binaries (which ignore --validate-config and exit read-only via --status-only).
    const int active_modes =
        (!init_config_path.empty() ? 1 : 0) +
        ((validate_config || status_only) ? 1 : 0) +
        (ble_wake_once ? 1 : 0) +
        (ble_sleep_once ? 1 : 0) +
        (scan_ble_once ? 1 : 0);
    if (active_modes > 1 || (!init_config_path.empty() && config_from_stdin)) {
        std::cerr << "[ERR] Conflicting mode flags (--init-config, --validate-config/--status-only, --ble-wake, --ble-sleep, --scan-ble cannot be combined)." << std::endl;
        return 2;
    }

    if (!init_config_path.empty()) {
        auto cfg = pib::BuildAutoDiscoveredConfig();
        PrintDiscoveredSummary(cfg);
        // Leave auto-discovered hardware lists empty in the initial template so future
        // SpaceSync calibrations, Steam tracker changes, and OVRLighthouseManager stations stay live-synced.
        cfg.head_tracker_serial.clear();
        cfg.keep_on_serials.clear();
        cfg.body_tracker_serials.clear();
        cfg.base_stations.clear();
        std::string err;
        if (!pib::SaveBridgeConfig(init_config_path, cfg, &err)) {
            std::cerr << "Failed to save config: " << err << std::endl;
            return 1;
        }
        std::cout << "Saved config template to: " << init_config_path << std::endl;
        std::cout << "Next: paste the 64-hex token from headset /data/adb/pico_index_bridge/token.txt into token_hex." << std::endl;
        return 0;
    }

    pib::BridgeConfig cfg;
    std::string cfg_err;
    std::error_code cfg_ec;
    // Skip probing config_path on disk when config bytes are supplied via stdin.
    const bool config_exists = !config_from_stdin && std::filesystem::exists(config_path, cfg_ec);
    if (config_from_stdin) {
#ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1) {
            std::cerr << "[ERR] Failed to switch stdin to binary mode." << std::endl;
            return 2;
        }
#endif
        constexpr size_t kMaxStdinCfgBytes = 2u * 1024u * 1024u;
        std::string stdin_json;
        char buf[8192];
        while (true) {
            const size_t n = std::fread(buf, 1, sizeof(buf), stdin);
            if (n > 0) {
                if (stdin_json.size() + n > kMaxStdinCfgBytes) {
                    std::cerr << "[ERR] Stdin config exceeds 2 MiB limit." << std::endl;
                    return 2;
                }
                stdin_json.append(buf, n);
            }
            if (std::ferror(stdin)) {
                std::cerr << "[ERR] Error reading config from stdin." << std::endl;
                return 2;
            }
            if (std::feof(stdin)) break;
        }
        if (stdin_json.empty()) {
            std::cerr << "[ERR] Stdin config is empty." << std::endl;
            return 2;
        }
        if (!pib::LoadBridgeConfigFromJson(stdin_json, cfg, &cfg_err)) {
            std::cerr << "[ERR] Failed to load config from stdin: " << cfg_err << std::endl;
            return 2;
        }
    } else if (config_explicit || config_exists || cfg_ec) {
        if (!pib::LoadBridgeConfig(config_path, cfg, &cfg_err)) {
            std::cerr << "[ERR] Failed to load config (" << config_path << "): " << cfg_err << std::endl;
            return 2;
        }
    } else {
        cfg = pib::BuildAutoDiscoveredConfig();
        if (!status_only && !ble_wake_once && !ble_sleep_once && !scan_ble_once) {
            std::cout << "[CFG] " << config_path << " not found -> using auto-discovered defaults." << std::endl;
        }
    }
    if (no_ble) cfg.enable_ble_power = false;

    if (scan_ble_once) {
        std::vector<pib::BaseStationConfig> found;
        std::string scan_err;
        if (!pib::DiscoverBleBaseStations(4000, cfg.steam_db_path, cfg.steam_config_dir, found, &scan_err)) {
            std::cerr << "[ERR] BLE scan failed: " << scan_err << std::endl;
            return 2;
        }
        std::cout << "Discovered " << found.size() << " nearby Lighthouse base station(s):" << std::endl;
        for (const auto& bs : found) {
            char id[9];
            std::snprintf(id, sizeof(id), "%08X", static_cast<unsigned>(bs.id));
            std::cout << "  - " << bs.name << " (" << bs.mac << ") v"
                      << (bs.version == pib::BaseStationVersion::V2_VALVE ? 2 : 1)
                      << (bs.channel.empty() ? "" : (" ch=" + bs.channel))
                      << " id=0x" << id
                      << " managed=" << (bs.managed ? "yes" : "no") << std::endl;
        }
        return 0;
    }

    if (validate_config) {
        if (!config_from_stdin && !config_explicit && !config_exists && !cfg_ec) {
            std::cerr << "[ERR] Config file not found: " << config_path << std::endl;
            return 2;
        }
        uint8_t validate_key[32]{};
        if (!pib_parse_hex_key(cfg.token_hex.c_str(), validate_key)) {
            std::cerr << "[ERR] token_hex in " << config_path
                      << " must be a valid 64-char hex key matching headset /data/adb/pico_index_bridge/token.txt." << std::endl;
            return 2;
        }
        std::cout << "{\"ok\":true,\"status_port\":" << cfg.status_port << "}" << std::endl;
        return 0;
    }

    if (status_only) {
        PrintDiscoveredSummary(cfg);
        return 0;
    }

    if (ble_wake_once || ble_sleep_once) {
        auto ble = pib::CreateWinRtBleController();
        std::vector<std::string> logs;
        auto cmd = ble_wake_once ? pib::BaseStationPowerCommand::Wake : pib::BaseStationPowerCommand::Sleep;
        int ok = ble->SendCommandAll(cfg.base_stations, cmd, &logs);
        for (const auto& l : logs) std::cout << (LogPrefix("[BLE]") + l) << std::endl;
        const auto managed = std::count_if(cfg.base_stations.begin(), cfg.base_stations.end(),
                                           [](const auto& station) { return station.managed; });
        std::cout << LogPrefix("[BLE]") << (ble_wake_once ? "WAKE" : "SLEEP") << " completed ("
                  << ok << "/" << managed << " succeeded) reason=manual" << std::endl;
        return managed > 0 && ok == managed ? 0 : 1;
    }

    PrintDiscoveredSummary(cfg);

    uint8_t startup_key_check[32]{};
    if (!pib_parse_hex_key(cfg.token_hex.c_str(), startup_key_check)) {
        std::cerr << "[ERR] token_hex in " << config_path
                  << " must be a valid 64-char hex key matching headset /data/adb/pico_index_bridge/token.txt." << std::endl;
        return 2;
    }

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    pib::UdpBridge udp;
    std::string udp_err;
    if (!udp.Open(cfg.token_hex, cfg.headset_ip, cfg.headset_port, 0, &udp_err)) {
        std::cerr << "[ERR] UDP open failed: " << udp_err << std::endl;
        return 1;
    }
    std::cout << "[UDP] Listening on local port " << udp.LocalPort()
              << ", targeting " << (cfg.headset_ip.empty() ? "LAN broadcast" : cfg.headset_ip)
              << ":" << cfg.headset_port << std::endl;

    pib::FollowSlamAligner aligner(cfg.mount);
    pib::SteamVrHmdFreshness hmd_freshness;
    const auto reset_alignment = [&](const pib::MountCalibration& mount) {
        aligner.SetCalibration(mount);
        aligner.Reset();
        hmd_freshness = {};
    };
    const pib::MountCalibration identity_mount{.valid = true};
    pib::PowerManager power(cfg);
    pib::ControllerArbiter arbiter(cfg);
    pib::LighthouseHost lh_host(cfg);
    pib::OpenVrRelay openvr_relay(cfg);
    pib::SteamVrTakeoverController steamvr_takeover;
    auto count_managed_stations = [](const std::vector<pib::BaseStationConfig>& list) {
        return static_cast<size_t>(std::count_if(list.begin(), list.end(),
                                                 [](const auto& station) { return station.managed; }));
    };
    size_t managed_stations = count_managed_stations(cfg.base_stations);
    std::error_code abs_cfg_ec;
    const auto abs_cfg = std::filesystem::absolute(config_path, abs_cfg_ec);
    auto u8_to_str = [](const std::u8string& u8) { return std::string(reinterpret_cast<const char*>(u8.data()), u8.size()); };
    const std::string reported_config_path = abs_cfg_ec ? config_path : u8_to_str(abs_cfg.lexically_normal().u8string());
    pib::StatusApi status_api(cfg.base_stations, no_ble, reported_config_path, config_explicit);
    const bool initial_steamvr_active = pib::QuerySteamVrProcesses().any();
    pib::AsyncBleWorker ble_worker(pib::CreateWinRtBleController(), cfg.base_stations, cfg.enable_ble_power, status_api,
                                   [&status_api](std::string msg) {
                                       auto line = LogPrefix("[BLE]") + std::move(msg);
                                       status_api.BleLog(line);
                                       std::cout << line << std::endl;
                                   },
                                   initial_steamvr_active);
    ReloadCoordinator reload_coord;
    std::mutex ble_discover_mtx;
    std::vector<pib::BaseStationConfig> last_ble_discovered_stations;
    std::optional<std::vector<pib::BaseStationConfig>> pending_ble_discovered;
    std::atomic<bool> ble_scan_in_progress{false};
    std::jthread ble_auto_discover_thread;
    const auto log = [&](const char* tag, std::string message, bool stamp_console = true) {
        auto line = LogPrefix(tag) + message;
        if (cfg.status_port) status_api.MainLog(line);
        if (!stamp_console) line.erase(0, 9);
        std::cout << (line + '\n') << std::flush;
    };
    log("[PWR]", "no_pose_grace=" + std::to_string(cfg.no_pose_grace_sec) +
        "s bs_sleep_grace=" + std::to_string(cfg.bs_sleep_grace_sec) + "s head_tracker_idle=" +
        std::to_string(cfg.head_tracker_idle_off_sec) + "s body_tracker_idle=" +
        std::to_string(cfg.body_tracker_idle_off_sec) + "s controller_idle=" +
        std::to_string(cfg.controller_idle_off_sec) + "s");
    log("[BLE]", std::string("Automatic power ") + (cfg.enable_ble_power ? "enabled" : "disabled") +
        ", managed_stations=" + std::to_string(managed_stations));

    // Helper to launch a non-blocking background BLE scan on startup or when reloading into auto mode.
    auto launch_auto_ble_scan = [&](const std::string& db_path, const std::string& steam_dir) {
        if (no_ble || !cfg.enable_ble_power) return;
        bool expected = false;
        if (!ble_scan_in_progress.compare_exchange_strong(expected, true)) return;
        if (ble_auto_discover_thread.joinable()) ble_auto_discover_thread.join();
        log("[BLE]", "No preconfigured base stations found; scanning nearby Lighthouse base stations via Bluetooth...");
        ble_auto_discover_thread = std::jthread([&, db_path, steam_dir](std::stop_token) {
            struct Guard {
                std::atomic<bool>& flag;
                ~Guard() { flag.store(false, std::memory_order_relaxed); }
            } guard{ble_scan_in_progress};
            std::vector<pib::BaseStationConfig> found;
            std::string scan_err;
            const bool ok = pib::DiscoverBleBaseStations(4000, db_path, steam_dir, found, &scan_err, &status_api.scan_cancel_flag());
            if (!ok) {
                status_api.BleLog(LogPrefix("[BLE]") + "Auto-discovery scan failed: " + scan_err);
                return;
            }
            if (found.empty()) {
                status_api.BleLog(LogPrefix("[BLE]") + "Auto-discovery finished: no nearby Lighthouse base stations found.");
                return;
            }
            std::lock_guard<std::mutex> lk(ble_discover_mtx);
            pib::MergeDiscoveredBaseStations(last_ble_discovered_stations, found, true);
            if (!pending_ble_discovered) pending_ble_discovered = std::move(found);
            else pib::MergeDiscoveredBaseStations(*pending_ble_discovered, found, true);
        });
    };

    // When no explicit base_stations are configured and OVRLighthouseManager is not installed/empty,
    // automatically scan nearby Lighthouse 1.0/2.0 base stations via Windows BLE in the background.
    if (!no_ble && cfg.enable_ble_power && !cfg.base_stations_explicit && cfg.base_stations.empty()) {
        launch_auto_ble_scan(cfg.steam_db_path, cfg.steam_config_dir);
    }

    pib::ReceivedHmdState hmd_state{};
    std::optional<uint64_t> tracker_origin_epoch;
    std::vector<pib::ReceivedHapticEvent> haptics;
    std::map<std::string, double> last_power_off_sec;
    pib::IndexHandInputState left_input_state, right_input_state;

    bool prev_steamvr = false;
    auto prev_bs_state = power.bs_state();
    bool prev_manual_sleep_hold = power.manual_sleep_hold();
    uint64_t next_openvr_attempt = 0;
    uint64_t next_lh_attempt_ms = 0;
    bool quit_acknowledged = false;
    std::string last_openvr_error;
    std::string last_lh_error;
    auto prev_mode = pib::SteamVrTakeoverMode::Idle;
    std::string_view prev_focus = "unknown";
    bool prev_bridge_active = false;
    bool prev_suppress_only = false;
    uint64_t last_suppress_only_tx_ms = 0;
    auto send_off = [&](uint64_t now_ms) {
        PibControllerFramePacket off{};
        off.host_time_ns = now_ms * 1000000ull;
        udp.SendControllerFrame(off);
        udp.SendControllerFrame(off);
    };
    pib::ControllerSource prev_source = pib::ControllerSource::None;
    bool prev_headset_reachable = false;
    bool main_hand_right = cfg.default_main_hand_right;
    uint64_t steamvr_exit_ms = 0;
    std::atomic<pib::SteamVrProcessState> steamvr_snapshot{pib::QuerySteamVrProcesses()};
    std::jthread process_monitor([&steamvr_snapshot](std::stop_token stop) {
        using namespace std::chrono_literals;
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(250ms);
            if (!stop.stop_requested()) {
                steamvr_snapshot.store(pib::QuerySteamVrProcesses(), std::memory_order_relaxed);
            }
        }
    });
    const uint64_t start_ms = SteadyNowMs();
    uint64_t last_discover_ms = start_ms;
    uint32_t unreachable_discover_count = 0;
    std::string last_peer_ip = cfg.headset_ip;
    uint64_t last_status_log_ms = start_ms;
    uint64_t last_api_ms = 0;
    unsigned loop_count = 0;
    unsigned tx_count = 0;
    double loop_hz = 0, tx_hz = 0;
    std::string left_serial = cfg.left_controller_serial, right_serial = cfg.right_controller_serial;
    std::string_view last_power_reason;

    const int send_hz = std::clamp(cfg.send_hz, 30, 250);

    udp.SendDiscover();
    SendCadence cadence(send_hz);
    log("[RUN]", "PicoIndexBridge PC daemon started (" + std::to_string(send_hz) + " Hz, " +
        cadence.mode() + "). Press Ctrl+C to stop.");
    bool api_enabled = false;
    if (cfg.status_port != 0) {
        std::string err;
        auto on_reload = [&](std::string_view expected_sha256) -> pib::ReloadResult {
            try {
                std::string raw_bytes;
                if (!ReadFileBytes(config_path, raw_bytes)) {
                    if (!expected_sha256.empty()) {
                        return {false, false, true, false, "daemon cannot read its config file"};
                    }
                    return {false, false, false, false, "failed to read config file: " + config_path};
                }
                if (!expected_sha256.empty()) {
                    const std::string actual_sha256 = ComputeSha256Hex(raw_bytes);
                    if (!HexEqualsIgnoreCase(expected_sha256, actual_sha256)) {
                        return {false, false, true, false, "daemon is using a different config file"};
                    }
                }
                pib::BridgeConfig next;
                std::string load_err;
                if (!pib::LoadBridgeConfigFromJson(raw_bytes, next, &load_err)) {
                    return {false, false, false, false, load_err};
                }
                if (no_ble) next.enable_ble_power = false;
                uint8_t reload_key_check[32]{};
                if (!pib_parse_hex_key(next.token_hex.c_str(), reload_key_check)) {
                    return {false, false, false, false, "token_hex must be a valid 64-char hex key"};
                }
                if (next.send_hz < 30 || next.send_hz > 250) {
                    return {false, false, false, false, "send_hz must be between 30 and 250"};
                }
                if (next.knuckles_putdown_sec < 0.2 || next.knuckles_putdown_sec > 10.0) {
                    return {false, false, false, false, "knuckles_putdown_sec must be between 0.2 and 10.0"};
                }
                if (next.no_pose_grace_sec < 0 || next.bs_sleep_grace_sec < 0 ||
                    next.head_tracker_idle_off_sec < 0 || next.body_tracker_idle_off_sec < 0 ||
                    next.controller_idle_off_sec < 0) {
                    return {false, false, false, false, "timeouts must be non-negative"};
                }
                return reload_coord.Request(std::move(next));
            } catch (const std::exception& e) {
                return {false, false, false, false, e.what()};
            }
        };
        const std::string scan_steam_db = cfg.steam_db_path;
        const std::string scan_steam_dir = cfg.steam_config_dir;
        auto on_ble_scan = [&, scan_steam_db, scan_steam_dir](std::vector<pib::BaseStationConfig>& found, std::string& scan_err) -> bool {
            if (no_ble) {
                scan_err = "BLE power management disabled (--no-ble)";
                return false;
            }
            bool expected = false;
            if (!ble_scan_in_progress.compare_exchange_strong(expected, true)) {
                scan_err = "A Bluetooth scan is already in progress";
                return false;
            }
            struct Guard {
                std::atomic<bool>& flag;
                ~Guard() { flag.store(false, std::memory_order_relaxed); }
            } guard{ble_scan_in_progress};
            const bool ok = pib::DiscoverBleBaseStations(3500, scan_steam_db, scan_steam_dir, found, &scan_err, &status_api.scan_cancel_flag());
            if (ok && !found.empty()) {
                std::lock_guard<std::mutex> lk(ble_discover_mtx);
                pib::MergeDiscoveredBaseStations(last_ble_discovered_stations, found, true);
                if (!pending_ble_discovered) pending_ble_discovered = found;
                else pib::MergeDiscoveredBaseStations(*pending_ble_discovered, found, true);
            }
            return ok;
        };
        api_enabled = status_api.Start(cfg.status_port, [&](auto cmd) { return ble_worker.EnqueueManual(cmd); }, err, on_reload, on_ble_scan);
        log("[HTTP]", api_enabled ? "Listening on 127.0.0.1:" + std::to_string(status_api.port()) : err);
    }

    while (!g_stop.load() && !status_api.shutdown_requested()) {
        const uint64_t now_ms = SteadyNowMs();
        const double now_sec = SteadyNowSec();
        ++loop_count;

        // 0a. Merge background / on-demand BLE auto-discovered base stations when running in auto-discovery mode
        {
            std::optional<std::vector<pib::BaseStationConfig>> auto_found;
            {
                std::lock_guard<std::mutex> lk(ble_discover_mtx);
                if (pending_ble_discovered) {
                    auto_found = std::move(pending_ble_discovered);
                    pending_ble_discovered.reset();
                }
            }
            if (auto_found && !cfg.base_stations_explicit && !auto_found->empty()) {
                if (pib::MergeDiscoveredBaseStations(cfg.base_stations, *auto_found, true)) {
                    managed_stations = count_managed_stations(cfg.base_stations);
                    status_api.UpdateBaseStations(cfg.base_stations);
                    ble_worker.UpdateConfig(cfg.base_stations, cfg.enable_ble_power, power.bs_state(), power.manual_sleep_hold());
                    const size_t missing_v1_id = static_cast<size_t>(std::count_if(
                        cfg.base_stations.begin(), cfg.base_stations.end(),
                        [](const auto& s) { return s.version == pib::BaseStationVersion::V1_HTC && s.id == 0; }));
                    log("[BLE]", "Auto-discovered " + std::to_string(cfg.base_stations.size()) +
                        " nearby base station(s) via Bluetooth (managed=" + std::to_string(managed_stations) +
                        (missing_v1_id > 0 ? ", v1_needs_id=" + std::to_string(missing_v1_id) : "") + ").");
                }
            }
        }

        // 0b. Apply any pending hot-reloaded configuration on the main thread
        pib::BridgeConfig reloaded_cfg;
        uint64_t reload_id = 0;
        if (reload_coord.TryTake(reloaded_cfg, reload_id)) {
            if (ConfigRequiresRestart(cfg, reloaded_cfg)) {
                reload_coord.Complete(reload_id, {false, true, false, false, "network, port, or database paths changed; restart required"});
            } else {
                const bool mount_or_head_changed =
                    cfg.head_tracker_serial != reloaded_cfg.head_tracker_serial || !MountEqual(cfg.mount, reloaded_cfg.mount);
                const bool default_hand_changed = cfg.default_main_hand_right != reloaded_cfg.default_main_hand_right;
                const int prev_hz = std::clamp(cfg.send_hz, 30, 250);
                const int next_hz = std::clamp(reloaded_cfg.send_hz, 30, 250);
                if (!reloaded_cfg.base_stations_explicit) {
                    std::lock_guard<std::mutex> lk(ble_discover_mtx);
                    if (!last_ble_discovered_stations.empty()) {
                        pib::MergeDiscoveredBaseStations(reloaded_cfg.base_stations, last_ble_discovered_stations);
                    }
                }
                cfg = std::move(reloaded_cfg);
                managed_stations = count_managed_stations(cfg.base_stations);
                power.UpdateConfig(cfg);
                arbiter.UpdateConfig(cfg);
                openvr_relay.UpdateConfig(cfg);
                if (default_hand_changed) main_hand_right = cfg.default_main_hand_right;
                if (next_hz != prev_hz) cadence.SetHz(next_hz);
                if (mount_or_head_changed && !prev_steamvr) reset_alignment(cfg.mount);
                status_api.UpdateBaseStations(cfg.base_stations);
                ble_worker.UpdateConfig(cfg.base_stations, cfg.enable_ble_power, power.bs_state(), power.manual_sleep_hold());
                if (!cfg.base_stations_explicit && cfg.base_stations.empty() && !no_ble && cfg.enable_ble_power) {
                    launch_auto_ble_scan(cfg.steam_db_path, cfg.steam_config_dir);
                }
                log("[CFG]", "Hot-reloaded configuration (" + std::to_string(next_hz) +
                    " Hz, managed_stations=" + std::to_string(managed_stations) +
                    ", head=" + (cfg.head_tracker_serial.empty() ? "auto" : cfg.head_tracker_serial) + ")");
                reload_coord.Complete(reload_id, {true, false, false, false, ""});
            }
        }

        // 1. Monitor SteamVR (vrserver.exe + early vrstartup.exe / vrmonitor.exe) for clean USB HID handoff
        const pib::SteamVrProcessState svr = steamvr_snapshot.load(std::memory_order_relaxed);
        const bool steamvr_any = svr.any();
        ble_worker.SetSteamVrActive(steamvr_any);
        if (steamvr_any && !prev_steamvr) {
            log("[HANDOFF]", std::string("SteamVR started (") + (svr.vrserver ? "vrserver" : "vrstartup/vrmonitor") +
                ") -> releasing USB HID & pausing headset virtual controllers. reason=steamvr_handoff");
            if (lh_host.IsRunning()) lh_host.Stop();
            steamvr_takeover.Reset();
            left_input_state.Reset();
            right_input_state.Reset();
            reset_alignment(identity_mount);
            tracker_origin_epoch.reset();
            last_power_off_sec.clear();
            // Release virtual controllers before handing off to SteamVR.
            if (udp.HasPeer()) send_off(now_ms);
            prev_bridge_active = false;
            prev_suppress_only = false;
        } else if (!steamvr_any && prev_steamvr) {
            log("[HANDOFF]", "SteamVR exited -> waiting " + std::to_string(cfg.steamvr_handoff_delay_ms) +
                " ms before reclaiming USB HID. reason=steamvr_handoff");
            steamvr_exit_ms = now_ms;
            if ((prev_bridge_active || prev_suppress_only) && udp.HasPeer()) send_off(now_ms);
            prev_bridge_active = prev_suppress_only = false;
            openvr_relay.Stop();
            steamvr_takeover.Reset();
            const auto prev_head_before_exit = cfg.head_tracker_serial;
            if (cfg.mount.source != pib::MountCalibrationSource::Manual) {
                pib::MountCalibration refreshed{};
                bool transient_err = false;
                const std::string preferred = cfg.head_tracker_explicit ? cfg.head_tracker_serial : std::string{};
                pib::DiscoverMountCalibration(refreshed, preferred, &transient_err);
                if (transient_err && cfg.mount.valid) {
                    log("[ALIGN]", "Skipped mount calibration refresh on SteamVR exit due to transient registry read error; keeping existing mount.");
                } else {
                    if (cfg.head_tracker_explicit && !refreshed.valid) {
                        refreshed.head_tracker_serial = cfg.head_tracker_serial;
                    }
                    const bool mount_changed = !MountEqual(cfg.mount, refreshed) ||
                                               cfg.mount.source != refreshed.source ||
                                               cfg.mount.spacecal_uncalibrated_detected != refreshed.spacecal_uncalibrated_detected;
                    if (mount_changed) {
                        cfg.mount = refreshed;
                        if (!cfg.head_tracker_explicit) {
                            cfg.head_tracker_serial = cfg.mount.valid ? cfg.mount.head_tracker_serial : std::string{};
                        }
                        log("[ALIGN]", std::string("Refreshed mount calibration on SteamVR exit: valid=") +
                            (cfg.mount.valid ? "1" : "0") + " source=" + pib::MountCalibrationSourceName(cfg.mount.source) +
                            " head=" + (cfg.head_tracker_serial.empty() ? "none" : cfg.head_tracker_serial));
                    }
                }
            }
            {
                // Refresh SteamVR-discovered controller & body-tracker roles independently of mount changes.
                // Only replace cached roles when at least one Steam Lighthouse cache directory was scanned successfully.
                const auto prev_left = cfg.left_controller_serial;
                const auto prev_right = cfg.right_controller_serial;
                const auto prev_body = cfg.body_tracker_serials;
                const auto prev_keep = cfg.keep_on_serials;

                std::vector<std::string> controllers;
                std::vector<std::string> discovered_body;
                std::string left_ctrl, right_ctrl;
                const bool roles_scanned = pib::DiscoverSteamLighthouseRoles(
                    cfg.head_tracker_serial, controllers, discovered_body,
                    left_ctrl, right_ctrl, cfg.steam_config_dir);
                if (roles_scanned) {
                    cfg.left_controller_serial = left_ctrl;
                    cfg.right_controller_serial = right_ctrl;

                    if (cfg.body_trackers_explicit) {
                        cfg.body_tracker_serials = cfg.configured_body_tracker_serials;
                    } else {
                        cfg.body_tracker_serials = std::move(discovered_body);
                    }
                    if (!cfg.head_tracker_serial.empty()) {
                        std::erase(cfg.body_tracker_serials, cfg.head_tracker_serial);
                    }
                    if (!cfg.left_controller_serial.empty()) std::erase(cfg.body_tracker_serials, cfg.left_controller_serial);
                    if (!cfg.right_controller_serial.empty()) std::erase(cfg.body_tracker_serials, cfg.right_controller_serial);

                    if (!cfg.keep_on_explicit) {
                        cfg.keep_on_serials.clear();
                        auto add_unique = [](std::vector<std::string>& v, const std::string& s) {
                            if (!s.empty() && std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
                        };
                        add_unique(cfg.keep_on_serials, cfg.head_tracker_serial);
                        for (const auto& c : controllers) add_unique(cfg.keep_on_serials, c);
                        add_unique(cfg.keep_on_serials, cfg.left_controller_serial);
                        add_unique(cfg.keep_on_serials, cfg.right_controller_serial);
                        for (const auto& b : cfg.body_tracker_serials) {
                            if (b != cfg.left_controller_serial && b != cfg.right_controller_serial) {
                                std::erase(cfg.keep_on_serials, b);
                            }
                        }
                    }
                } else if (cfg.head_tracker_serial != prev_head_before_exit) {
                    // Cache scan failed; keep last known controllers/body trackers, only reflect the new head tracker.
                    if (cfg.body_trackers_explicit) {
                        cfg.body_tracker_serials = cfg.configured_body_tracker_serials;
                        if (!cfg.left_controller_serial.empty()) std::erase(cfg.body_tracker_serials, cfg.left_controller_serial);
                        if (!cfg.right_controller_serial.empty()) std::erase(cfg.body_tracker_serials, cfg.right_controller_serial);
                    }
                    if (!cfg.head_tracker_serial.empty()) {
                        std::erase(cfg.body_tracker_serials, cfg.head_tracker_serial);
                    }
                    if (!cfg.keep_on_explicit) {
                        if (!prev_head_before_exit.empty() && prev_head_before_exit != cfg.head_tracker_serial &&
                            prev_head_before_exit != cfg.left_controller_serial &&
                            prev_head_before_exit != cfg.right_controller_serial) {
                            std::erase(cfg.keep_on_serials, prev_head_before_exit);
                        }
                        if (!cfg.head_tracker_serial.empty() &&
                            std::find(cfg.keep_on_serials.begin(), cfg.keep_on_serials.end(),
                                      cfg.head_tracker_serial) == cfg.keep_on_serials.end()) {
                            cfg.keep_on_serials.push_back(cfg.head_tracker_serial);
                        }
                    }
                }
                if (cfg.head_tracker_serial != prev_head_before_exit ||
                    cfg.left_controller_serial != prev_left || cfg.right_controller_serial != prev_right ||
                    cfg.body_tracker_serials != prev_body || cfg.keep_on_serials != prev_keep) {
                    power.UpdateConfig(cfg);
                    arbiter.UpdateConfig(cfg);
                }
            }
            reset_alignment(cfg.mount);
            tracker_origin_epoch.reset();
            left_input_state.Reset();
            right_input_state.Reset();
            next_openvr_attempt = 0;
            last_openvr_error.clear();
            last_power_off_sec.clear();
        }
        prev_steamvr = steamvr_any;

        // Start liblh whenever SteamVR is NOT running (after brief HID settle delay)
        if (!steamvr_any && !lh_host.IsRunning() && now_ms >= next_lh_attempt_ms) {
            if (steamvr_exit_ms == 0 || (now_ms - steamvr_exit_ms) >= static_cast<uint64_t>(cfg.steamvr_handoff_delay_ms)) {
                std::string lh_err;
                if (lh_host.Start(&lh_err)) {
                    last_lh_error.clear();
                    log("[LH]", "OpenHouse liblh session started.");
                } else {
                    next_lh_attempt_ms = now_ms + 1000ull;
                    if (lh_err != last_lh_error) {
                        last_lh_error = lh_err;
                        log("[LH]", "Waiting for Lighthouse session: " + lh_err);
                    }
                }
            }
        }

        // 2. Poll incoming headset UDP packets (HMD SLAM pose + haptics)
        haptics.clear();
        const auto prev_hmd_seq = hmd_state.seq;
        const auto prev_hmd_time = hmd_state.headset_time_ns;
        const bool had_hmd = hmd_state.valid;
        udp.PollIncoming(now_ms, hmd_state, haptics);
        const bool new_hmd = hmd_state.valid && (!had_hmd || hmd_state.seq != prev_hmd_seq ||
                                                hmd_state.headset_time_ns != prev_hmd_time);
        const bool headset_reachable = hmd_state.valid && (now_ms - hmd_state.rx_time_ms < 2500ull);
        if (headset_reachable != prev_headset_reachable) {
            prev_headset_reachable = headset_reachable;
            if (headset_reachable) {
                std::ostringstream message;
                message << "Connected to " << udp.PeerIp()
                        << " (6dof=" << hmd_state.hmd_pose_valid << ", phys=" << hmd_state.phys_left_connected
                        << "," << hmd_state.phys_right_connected << ", flags=0x" << std::hex << hmd_state.status_flags << ")";
                log("[HMD]", message.str());
            } else {
                reset_alignment(steamvr_any ? identity_mount : cfg.mount);
                log("[HMD]", "Lost connection to headset.");
            }
        }

        // 3. Poll Lighthouse tracking & controller input
        if (!svr.vrserver) quit_acknowledged = false;
        if (svr.vrserver && !quit_acknowledged && !openvr_relay.IsRunning() && now_ms >= next_openvr_attempt) {
            std::string error;
            next_openvr_attempt = now_ms + 500;
            if (openvr_relay.Start(&error)) {
                reset_alignment(identity_mount);
                last_openvr_error.clear();
                log("[OPENVR]", "Attached read-only OpenVR relay observer=0");
            } else if (error != last_openvr_error) {
                last_openvr_error = error;
                log("[OPENVR]", error);
            }
        }
        const bool was_attached = openvr_relay.IsRunning();
        const bool was_observing = openvr_relay.ObserverActive();
        pib::LighthouseFrame lh_frame = steamvr_any ? openvr_relay.Poll(now_sec) : lh_host.Poll();
        if (was_observing != openvr_relay.ObserverActive())
            log("[OPENVR]", openvr_relay.ObserverActive() ? "observer=1" : "observer=0");
        if (was_attached && !openvr_relay.IsRunning()) {
            quit_acknowledged = true;
            steamvr_takeover.Reset();
            aligner.Reset();
        }
        const bool focus_known = headset_reachable && (hmd_state.status_flags & PIB_STATUS_FOCUS_KNOWN) != 0;
        const bool system_ui = headset_reachable && (hmd_state.status_flags & PIB_STATUS_SYSTEM_UI_FOCUSED) != 0;
        const char* focus_name = !focus_known ? "unknown" : (system_ui ? "system_ui" : "app");

        // Pair samples even in pure PICO mode. Reacquiring alignment must not
        // require the Knuckles lease we are about to decide whether to grant.
        if (lh_host.IsRunning() && tracker_origin_epoch != lh_frame.origin_epoch) {
            aligner.Reset();
            tracker_origin_epoch = lh_frame.origin_epoch;
        }
        const auto head = std::find_if(lh_frame.trackers.begin(), lh_frame.trackers.end(), [&](const auto& t) {
            return t.serial == cfg.head_tracker_serial || (steamvr_any && cfg.head_tracker_serial.empty());
        });
        const pib::Pose3 hmd_slam{pib::Quat::FromWireXYZW(hmd_state.hmd_q),
                                  {hmd_state.hmd_p[0], hmd_state.hmd_p[1], hmd_state.hmd_p[2]}};
        const auto& vr_hmd = lh_frame.steamvr_hmd;
        if (steamvr_any) {
            hmd_freshness.PushReference(aligner, now_ms, vr_hmd, hmd_slam, headset_reachable && hmd_state.hmd_pose_valid,
                                        focus_known && system_ui);
        } else if (cfg.mount.valid && head != lh_frame.trackers.end() && head->tracking_valid) {
            aligner.PushTrackerPose({head->pose_host_sec, head->world_from_head, head->ang_vel.norm()});
        } else {
            aligner.ClearTrackerHistory();
        }
        if ((lh_host.IsRunning() || openvr_relay.IsRunning()) && new_hmd && (hmd_state.hmd_pose_valid || prev_bridge_active)) {
            aligner.UpdateFromHmd(hmd_slam, hmd_state.hmd_pose_valid, hmd_state.rx_time_ms / 1000.0);
        }

        const unsigned phys_pico_mask = headset_reachable ?
            (hmd_state.phys_left_connected ? 1u : 0u) | (hmd_state.phys_right_connected ? 2u : 0u) : 0u;
        const bool hand_tracking_known = headset_reachable && (hmd_state.status_flags & PIB_STATUS_HAND_TRACKING_KNOWN) != 0;
        // Fail closed for putdown when headset hand-tracking state is unknown so users on
        // other PICO OS versions are never dropped into head-gaze mode while hand tracking is off.
        const bool hand_tracking_enabled = hand_tracking_known && (hmd_state.status_flags & PIB_STATUS_HAND_TRACKING_ENABLED) != 0;
        const bool hand_tracking_may_be_on = !hand_tracking_known || hand_tracking_enabled;
        const auto choice = arbiter.Evaluate({now_ms, steamvr_any, headset_reachable, aligner.IsLocked(),
            phys_pico_mask, (hmd_state.status_flags & PIB_STATUS_PHYS_USER_ACTIVE) != 0,
            {pib::ToArbitrationHand(lh_frame.left), pib::ToArbitrationHand(lh_frame.right)},
            prev_bridge_active, hand_tracking_enabled});
        pib::SteamVrTakeoverDirective directive;
        if (steamvr_any && openvr_relay.IsRunning()) {
            directive = steamvr_takeover.Evaluate({now_ms, headset_reachable, hmd_state.hmd_pose_valid,
                aligner.IsLocked(), focus_known, system_ui, lh_frame.left, lh_frame.right, cfg.suppress_hand_tracking,
                cfg.auto_release_for_hand_tracking, cfg.knuckles_putdown_sec, cfg.steamvr_suppress_hand_tracking,
                hand_tracking_enabled, cfg.steamvr_overlay_pulse});
        }
        const char* mode_name = pib::TakeoverModeName(directive.mode);
        if (prev_mode != directive.mode || prev_focus != focus_name) {
            log("[STEAMVR]", std::string("focus_state=") + focus_name + " takeover=" + mode_name);
            prev_mode = directive.mode;
            prev_focus = focus_name;
        }

        // 4. Evaluate decoupled base-station & selective tracker power state machine
        pib::PowerInputs pin{};
        pin.now_sec = now_sec;
        pin.steamvr_running = svr.vrserver;
        pin.steamvr_launching = svr.launcher;
        pin.headset_reachable = headset_reachable;
        pin.hmd_pose_valid = hmd_state.hmd_pose_valid;
        pin.phys_pico_controllers_active = choice.source == pib::ControllerSource::Pico;
        pin.hand_tracking_active = choice.source == pib::ControllerSource::Hand;
        pin.knuckles_prewake_requested = choice.prewake_knuckles;
        pin.devices = lh_frame.power_devices;
        uint64_t ble_manual_gen = 0;
        ble_worker.ConsumeManualEvent(pin.manual_ble_wake, pin.manual_ble_sleep, pin.manual_ble_sleep_completed, ble_manual_gen);
        pin.ble_power_available = (managed_stations > 0);
        pin.observed_bs_power = ble_worker.ConsumeObservedPower();

        const auto old_bs = power.bs_state();
        pib::PowerActions pact = power.Evaluate(pin);
        if (!pact.bs_reason.empty()) last_power_reason = pact.bs_reason;
        if (old_bs != power.bs_state()) {
            auto message = std::string("Base stations ") + BaseStationStateName(old_bs) +
                           " -> " + BaseStationStateName(power.bs_state()) + " reason=" + std::string(pact.bs_reason);
            if (power.bs_state() == pib::BaseStationState::GraceCountdown) {
                message += " sleep_in=" + std::to_string(cfg.bs_sleep_grace_sec) + "s";
            }
            log("[PWR]", std::move(message));
        }
        if (!lh_frame.observed_base_ids.empty()) {
            status_api.SyncOpticalBaseStations(lh_frame.observed_base_ids, false);
        }
        if (!lh_frame.observed_base_channels.empty()) {
            status_api.SyncOpticalBaseStationChannels(lh_frame.observed_base_channels);
        }

        if (pact.wake_base_stations) ble_worker.Enqueue(pib::BaseStationPowerCommand::Wake, pact.bs_reason, ble_manual_gen);
        for (const auto& device : pact.power_off_devices) {
            // Only steamvr_handoff re-emits on every tick during its 25s window and relies on
            // this local throttle; all other power-off reasons are rate-limited per serial inside PowerManager.
            auto it = last_power_off_sec.find(device.serial);
            if (device.reason == "steamvr_handoff" &&
                it != last_power_off_sec.end() && now_sec - it->second < pib::kPowerOffRetrySec) continue;
            if (!lh_host.IsRunning()) {
                power.ReportPowerOffRejected(device.serial, now_sec);
                continue;
            }
            const bool queued = lh_host.PowerOff(device.serial);
            if (!queued) power.ReportPowerOffRejected(device.serial, now_sec);
            last_power_off_sec[device.serial] = queued ? now_sec : (now_sec - pib::kPowerOffRetrySec + 2.0);
            log("[PWR]", "PowerOff " + device.serial + " reason=" + std::string(device.reason) +
                " result=" + (queued ? "queued" : "rejected") + (device.retry ? " retry=1" : ""));
        }
        if (pact.sleep_base_stations) ble_worker.Enqueue(pib::BaseStationPowerCommand::Sleep, pact.bs_reason, ble_manual_gen);
        const auto cur_bs_state = power.bs_state();
        const bool cur_manual_hold = power.manual_sleep_hold();
        if (cur_bs_state != prev_bs_state || cur_manual_hold != prev_manual_sleep_hold) {
            ble_worker.OnPowerState(cur_bs_state, cur_manual_hold);
            prev_bs_state = cur_bs_state;
            prev_manual_sleep_hold = cur_manual_hold;
        }

        // 5. Grant the virtual lease only to the selected source. Old haptics
        // from the other source do not cross the handoff.
        const bool can_stream = udp.HasPeer() && (steamvr_any ? directive.stream_active && headset_reachable :
            pact.want_pico_bridge_active && choice.ControllerFrameFlags());
        const auto active_source = can_stream ? pib::ControllerSource::Knuckles :
            (choice.source == pib::ControllerSource::SteamVR || choice.source == pib::ControllerSource::Hand ? choice.source :
             (phys_pico_mask ? pib::ControllerSource::Pico : pib::ControllerSource::None));
        if (active_source != prev_source) {
            const char* label = active_source == pib::ControllerSource::Knuckles ? "PURE_KNUCKLES" :
                active_source == pib::ControllerSource::Pico ? "PURE_PICO" :
                active_source == pib::ControllerSource::Hand ? "HAND_TRACKING" :
                active_source == pib::ControllerSource::SteamVR ? "STEAMVR" : "NONE";
            const char* reason = steamvr_any && can_stream ? directive.reason :
                (active_source == choice.source ? choice.reason : "bridge_unavailable");
            log("[ARB]", std::string("Hot-switch -> ") + label + " (" + reason + ")");
            prev_source = active_source;
        }
        if (can_stream && prev_bridge_active) {
            for (const auto& h : haptics) {
                if (!steamvr_any) lh_host.SendHaptic(h.hand != 0, h.amplitude, h.frequency_hz, h.duration_ms);
                else if (directive.pass_through_inputs && directive.pose_valid)
                    openvr_relay.SendHaptic(h.hand != 0, h.amplitude, h.frequency_hz, h.duration_ms);
            }
        }
        unsigned active_mask = 0;
        // During SteamVR keep the input latches current even between leases: a
        // pad at 0.22 on desktop entry must retain its preceding press/release.
        PibControllerHand mapped[2]{};
        for (int i = 0; i < 2; ++i) {
            const auto& sample = i ? lh_frame.right : lh_frame.left;
            auto& state = i ? right_input_state : left_input_state;
            if ((can_stream || (steamvr_any && headset_reachable)) && sample && sample->connected && !sample->charging) {
                mapped[i] = pib::MapIndexToPicoHand(*sample, i != 0, aligner,
                    i ? cfg.right_aim_offset : cfg.left_aim_offset, i ? cfg.right_grip_offset : cfg.left_grip_offset,
                    state, now_ms, {.steamvr_mode = steamvr_any});
            } else state.Reset();
        }
        if (can_stream) {
            prev_suppress_only = false;
            PibControllerFramePacket fp{};
            fp.lease_ms = static_cast<uint32_t>(cfg.lease_ms);
            const bool headset_home_key_cap = (hmd_state.status_flags & PIB_STATUS_CAP_HOME_KEY) != 0;
            if (steamvr_any && directive.home_key_only && headset_home_key_cap) {
                fp.flags = PIB_FLAG_HOME_KEY;
                if (directive.suppress_hand) fp.flags |= PIB_FLAG_SUPPRESS_HAND;
            } else {
                fp.flags = steamvr_any ? PIB_FLAG_ACTIVE | PIB_FLAG_PREFER_VIRTUAL : choice.ControllerFrameFlags();
                if (steamvr_any && directive.system_ui_only) fp.flags |= PIB_FLAG_SYSTEM_UI_ONLY;
                if (steamvr_any ? directive.suppress_hand : (cfg.suppress_hand_tracking && hand_tracking_may_be_on)) {
                    fp.flags |= PIB_FLAG_SUPPRESS_HAND;
                }
                if (cfg.use_explicit_grip) fp.flags |= PIB_FLAG_USE_EXPLICIT_GRIP;
            }

            // Only a mapped pointer trigger can switch hands; shortcut chords consume it.
            if (!steamvr_any || directive.pass_through_inputs) {
                if (mapped[0].trigger > 180 && mapped[1].trigger < 76) {
                    main_hand_right = false;
                } else if (mapped[1].trigger > 180 && mapped[0].trigger < 76) {
                    main_hand_right = true;
                }
            }
            if (main_hand_right) fp.flags |= PIB_FLAG_MAIN_HAND_RIGHT;

            const double send_sec = SteadyNowSec();
            fp.host_time_ns = static_cast<uint64_t>(send_sec * 1e9);
            for (int i = 0; i < 2; ++i) {
                fp.hands[i] = steamvr_any ? pib::SteamVrHandForDirective(directive, mapped[i], i != 0) : mapped[i];
            }
            if (steamvr_any && directive.home_key_only && !headset_home_key_cap) {
                // Legacy v1.0.1 headset receivers require a connected right virtual hand to emit Home on PIB_FLAG_ACTIVE.
                fp.hands[1].connected = 1;
            }
            active_mask = (fp.hands[0].connected ? 1u : 0u) | (fp.hands[1].connected ? 2u : 0u);
            if (udp.SendControllerFrame(fp)) ++tx_count;
        } else if (steamvr_any && udp.HasPeer() && headset_reachable && directive.suppress_hand) {
            if (!prev_suppress_only || now_ms - last_suppress_only_tx_ms >= 250) {
                PibControllerFramePacket fp{};
                fp.host_time_ns = now_ms * 1000000ull;
                fp.flags = PIB_FLAG_SUPPRESS_HAND;
                fp.lease_ms = cfg.lease_ms;
                for (auto& hand : fp.hands) hand.pose_q[3] = hand.grip_q[3] = 1;
                if (udp.SendControllerFrame(fp)) {
                    if (prev_bridge_active) udp.SendControllerFrame(fp); // Guard transition against single UDP drop.
                    ++tx_count;
                    last_suppress_only_tx_ms = now_ms;
                    prev_suppress_only = true;
                }
            }
        } else if ((prev_bridge_active || prev_suppress_only) && udp.HasPeer()) {
            send_off(now_ms);
            prev_suppress_only = false;
        }
        prev_bridge_active = can_stream;

        // Keep headset HMD_POSE stream alive (headset peer_recent timeout is 5s) when not streaming controller frames.
        // If a configured fixed IP stays unreachable for >= 5s (e.g. router DHCP reassignment), fall back to LAN broadcast.
        if (headset_reachable) {
            unreachable_discover_count = 0;
            if (udp.HasPeer() && udp.PeerIp() != last_peer_ip) {
                if (!last_peer_ip.empty()) {
                    log("[HMD]", "Headset IP updated: " + last_peer_ip + " -> " + udp.PeerIp());
                }
                last_peer_ip = udp.PeerIp();
            }
        }
        if ((!headset_reachable || !can_stream) && (now_ms - last_discover_ms >= 1000ull)) {
            bool broadcast_fallback = false;
            if (!headset_reachable) {
                ++unreachable_discover_count;
                broadcast_fallback = unreachable_discover_count >= 5 && (unreachable_discover_count % 3 == 2);
            }
            udp.SendDiscover(broadcast_fallback);
            last_discover_ms = now_ms;
        }

        // 7. Periodic concise telemetry every 5 seconds
        if (now_ms - last_status_log_ms >= 5000ull) {
            const double window_sec = (now_ms - last_status_log_ms) / 1000.0;
            last_status_log_ms = now_ms;
            loop_hz = loop_count / window_sec;
            tx_hz = tx_count / window_sec;
            const auto& st = aligner.Stats();
            const int htrk_conn = steamvr_any ? vr_hmd && vr_hmd->connected : head != lh_frame.trackers.end() && head->connected;
            const int htrk_valid = steamvr_any ? vr_hmd && vr_hmd->tracking_valid : head != lh_frame.trackers.end() && head->tracking_valid;
            const int l_conn = (lh_frame.left && lh_frame.left->connected) ? 1 : 0;
            const int l_valid = (lh_frame.left && lh_frame.left->tracking_valid) ? 1 : 0;
            const int r_conn = (lh_frame.right && lh_frame.right->connected) ? 1 : 0;
            const int r_valid = (lh_frame.right && lh_frame.right->tracking_valid) ? 1 : 0;
            char message[512];
            std::snprintf(message, sizeof(message),
                        "steamvr=%d/%d lh=%d openvr_active=%d observer=%d hand_sup=%d focus_state=%s steamvr_takeover=%s hmd=%s(%s) phys=(%d,%d) ctl=(L:%d/%d,R:%d/%d) htrk=%d/%d align=%d(%.1fmm/%.2fdeg) pair=%s(%+.1fms) reject=%llu coast=%llu relocal=%llu active=%d bs=%d loop=%.1fHz tx=%.1fHz",
                        svr.vrserver ? 1 : 0,
                        svr.launcher ? 1 : 0,
                        lh_host.IsRunning() ? 1 : 0,
                        openvr_relay.IsRunning(), openvr_relay.ObserverActive(),
                        steamvr_any ? directive.suppress_hand : can_stream && cfg.suppress_hand_tracking, focus_name, mode_name,
                        headset_reachable ? udp.PeerIp().c_str() : "offline",
                        hmd_state.hmd_pose_valid ? "6dof" : "no-pose",
                        hmd_state.phys_left_connected ? 1 : 0,
                        hmd_state.phys_right_connected ? 1 : 0,
                        l_conn, l_valid, r_conn, r_valid,
                        htrk_conn, htrk_valid,
                        st.locked ? 1 : 0,
                        st.last_pos_residual_mm,
                        st.last_rot_residual_deg,
                        TrackerPairName(st.pair_mode),
                        st.pair_skew_ms,
                        (unsigned long long)st.outliers_rejected,
                        (unsigned long long)st.coast_frames,
                        (unsigned long long)st.relocalizations,
                        can_stream ? 1 : 0,
                        static_cast<int>(power.bs_state()),
                        loop_hz, tx_hz);
            log("[STAT]", message, false);
            loop_count = tx_count = 0;
        }

        if (api_enabled && now_ms - last_api_ms >= 200) {
            last_api_ms = now_ms;
            pib::StatusSnapshot s{};
            s.pid = GetCurrentProcessId();
            s.uptime_sec = (now_ms - start_ms) / 1000.0;
            s.loop_hz = loop_hz;
            s.tx_hz = tx_hz;
            s.steamvr = svr;
            s.lh_active = lh_host.IsRunning();
            s.openvr_active = openvr_relay.IsRunning();
            s.observer_active = openvr_relay.ObserverActive();
            s.hand_suppressed = steamvr_any ? directive.suppress_hand : can_stream && cfg.suppress_hand_tracking;
            s.focus_state = focus_name;
            s.steamvr_takeover = mode_name;
            s.hmd_reachable = headset_reachable;
            s.hmd_6dof = headset_reachable && hmd_state.hmd_pose_valid;
            s.headset_ip = udp.HasPeer() ? udp.PeerIp() : cfg.headset_ip;
            s.active_mask = active_mask;
            s.virtual_active = active_mask != 0;
            s.phys_pico_mask = phys_pico_mask;
            s.active_source = active_source;
            const auto& st = aligner.Stats();
            s.align_locked = st.locked;
            s.pos_err_mm = st.last_pos_residual_mm;
            s.rot_err_deg = st.last_rot_residual_deg;
            s.hmd_scale = cfg.mount.hmd_scale;
            s.mount_valid = cfg.mount.valid;
            s.mount_source = pib::MountCalibrationSourceName(cfg.mount.source);
            s.mount_spacecal_uncalibrated = cfg.mount.spacecal_uncalibrated_detected;
            s.pair_mode = TrackerPairName(st.pair_mode);
            s.pair_dt_ms = st.pair_skew_ms;
            s.reject_count = st.outliers_rejected;
            s.relocal_count = st.relocalizations;
            s.bs_state = power.bs_state();
            s.no_pose_sec = power.NoPoseSeconds(now_sec);
            s.no_pose_grace_sec = cfg.no_pose_grace_sec;
            s.bs_grace_remaining_sec = power.BaseStationGraceRemaining(now_sec);
            s.bs_sleep_grace_sec = cfg.bs_sleep_grace_sec;
            s.last_reason = last_power_reason;
            if (lh_frame.left) left_serial = lh_frame.left->serial;
            if (lh_frame.right) right_serial = lh_frame.right->serial;
            const auto add_device = [&](const char* role, const std::string& serial) {
                if (serial.empty()) return;
                if (std::any_of(s.devices.begin(), s.devices.end(), [&](const auto& e) { return e.serial == serial; })) return;
                const auto it = std::find_if(lh_frame.power_devices.begin(), lh_frame.power_devices.end(),
                    [&](const auto& d) { return d.serial == serial; });
                pib::StatusDevice d{role, serial};
                if (it != lh_frame.power_devices.end() && it->connected) {
                    d.connected = true;
                    d.tracking = it->tracking_valid;
                    d.battery_pct = it->battery_pct;
                    d.charging = it->charging;
                }
                s.devices.push_back(std::move(d));
            };
            add_device("head", head == lh_frame.trackers.end() ? cfg.head_tracker_serial : head->serial);
            add_device("left", left_serial);
            add_device("right", right_serial);
            for (const auto& serial : cfg.body_tracker_serials) add_device("body", serial);
            for (const auto& pd : lh_frame.power_devices) {
                if (pd.connected && pd.is_tracker && !pd.is_controller) add_device("body", pd.serial);
            }
            status_api.Publish(std::move(s));
        }

        cadence.WaitNext();
    }

    // Graceful shutdown: cancel any in-flight BLE scan, unblock reload, release virtual controllers & stop liblh
    status_api.CancelBleScan();
    reload_coord.Close();
    if (ble_auto_discover_thread.joinable()) ble_auto_discover_thread.join();
    if (udp.HasPeer()) {
        PibControllerFramePacket off_pkt{};
        off_pkt.flags = 0;
        udp.SendControllerFrame(off_pkt);
    }
    lh_host.Stop();
    status_api.Stop();
    udp.Close();
    std::cout << "[EXIT] PicoIndexBridge PC daemon stopped cleanly." << std::endl;
    return 0;
}
