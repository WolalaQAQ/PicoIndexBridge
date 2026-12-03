#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include "pib/ble_basestation.hpp"
#include "pib/power_manager.hpp"
#include "pib/process_monitor.hpp"

namespace pib {

struct StatusDevice {
    std::string role;
    std::string serial;
    bool connected = false;
    bool tracking = false;
    int battery_pct = -1;
    bool charging = false;
};

struct StatusSnapshot {
    uint32_t pid = 0;
    double uptime_sec = 0, loop_hz = 0, tx_hz = 0;
    SteamVrProcessState steamvr;
    bool openvr_active = false, observer_active = false, hand_suppressed = false;
    std::string focus_state = "unknown", steamvr_takeover = "Idle";
    bool lh_active = false, hmd_reachable = false, hmd_6dof = false, virtual_active = false;
    std::string headset_ip;
    unsigned active_mask = 0, phys_pico_mask = 0;
    ControllerSource active_source = ControllerSource::None;
    bool align_locked = false, mount_valid = false;
    std::string mount_source = "none";
    bool mount_spacecal_uncalibrated = false;
    double pos_err_mm = 0, rot_err_deg = 0, hmd_scale = 1, pair_dt_ms = 0;
    std::string_view pair_mode = "none";
    uint64_t reject_count = 0, relocal_count = 0;
    BaseStationState bs_state = BaseStationState::UnknownAsleep;
    double no_pose_sec = 0, bs_grace_remaining_sec = 0;
    int no_pose_grace_sec = 60, bs_sleep_grace_sec = 180;
    std::string last_reason;
    std::vector<StatusDevice> devices;
};

struct ReloadResult {
    bool ok = false;
    bool restart_required = false;
    bool config_mismatch = false;
    bool indeterminate = false;
    std::string message;
};

// Main producer never waits on the HTTP reader. JSON, Winsock and BLE callbacks
// run off the tracking loop. BLE results are separate from the desired power state.
class StatusApi {
public:
    using BleRequest = std::function<bool(BaseStationPowerCommand)>;
    using ReloadRequest = std::function<ReloadResult(std::string_view expected_config_sha256)>;
    using BleScanRequest = std::function<bool(std::vector<BaseStationConfig>&, std::string&)>;
    explicit StatusApi(const std::vector<BaseStationConfig>& stations,
                       bool no_ble_override = false,
                       std::string config_path = {},
                       bool config_explicit = false);
    ~StatusApi();

    // An ephemeral port (0) is used by tests; the daemon skips Start if disabled.
    bool Start(uint16_t port, BleRequest request, std::string& error,
               ReloadRequest reload_request = {}, BleScanRequest ble_scan_request = {});
    void Stop();
    uint16_t port() const { return port_; }
    const std::string& instance_id() const { return instance_id_; }
    bool shutdown_requested() const { return shutdown_requested_.load(std::memory_order_relaxed); }
    const std::atomic<bool>& scan_cancel_flag() const { return scan_cancel_; }
    void CancelBleScan() { scan_cancel_.store(true, std::memory_order_relaxed); }

    // Called only by the main producer.
    void MainLog(std::string line);
    void Publish(StatusSnapshot snapshot);
    void UpdateBaseStations(const std::vector<BaseStationConfig>& stations);

    // Called by the BLE worker only.
    void BleLog(std::string line);
    void BleResult(size_t index, BaseStationPowerCommand cmd, bool ok);
    void BleResultByStation(const BaseStationConfig& target, BaseStationPowerCommand cmd, bool ok);
    void BleObserved(size_t index, ObservedBaseStationPower state);
    void BleObservedByStation(const BaseStationConfig& target, ObservedBaseStationPower state);
    void SyncOpticalBaseStations(const std::vector<uint32_t>& seen_ids, bool mark_all_asleep);
    void SyncOpticalBaseStationChannels(const std::vector<std::pair<uint32_t, std::string>>& channels);
    std::string StatusJson();

private:
    struct LogEntry {
        std::chrono::steady_clock::time_point when;
        std::string line;
    };
    using LogRing = std::deque<LogEntry>;
    struct Published {
        StatusSnapshot data;
        std::shared_ptr<const LogRing> logs;
    };
    struct Station {
        BaseStationConfig config;
        bool awake = false;
        std::optional<bool> last_ok;
        std::chrono::steady_clock::time_point last_sleep_ok{};
    };

    static void Append(LogRing& ring, std::string line);
    void Run(std::stop_token stop);
    // Returns true if socket ownership was transferred to an async handler thread.
    bool Serve(uintptr_t socket);

    LogRing main_logs_;
    bool main_logs_dirty_ = true;
    std::shared_ptr<const LogRing> main_logs_snapshot_;
    std::mutex snapshot_mutex_;
    std::shared_ptr<const Published> snapshot_;

    std::mutex ble_mutex_;
    LogRing ble_logs_;
    std::vector<Station> stations_;
    BleRequest ble_request_;
    ReloadRequest reload_request_;
    BleScanRequest ble_scan_request_;
    std::atomic<bool> shutdown_requested_{false};
    std::string instance_id_;
    bool no_ble_override_ = false;
    std::string config_path_;
    bool config_explicit_ = false;
    bool winsock_ = false;
    uintptr_t listener_ = static_cast<uintptr_t>(-1);
    uint16_t port_ = 0;
    std::jthread worker_;
    std::atomic<bool> scan_active_{false};
    std::atomic<bool> scan_cancel_{false};
    std::mutex scan_thread_mutex_;
    std::thread scan_thread_;
};

} // namespace pib
