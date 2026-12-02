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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <ctime>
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
    const Clock::duration period_;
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

// Asynchronous BLE command worker so 1-3s GATT connects never stall the tracking loop.
class AsyncBleWorker {
public:
    AsyncBleWorker(std::unique_ptr<pib::IBaseStationBleController> ctrl,
                   std::vector<pib::BaseStationConfig> stations, pib::StatusApi& status)
        : ctrl_(std::move(ctrl)), stations_(std::move(stations)), status_(status),
          managed_(std::count_if(stations_.begin(), stations_.end(), [](const auto& s) { return s.managed; })),
          has_v2_(std::any_of(stations_.begin(), stations_.end(),
                              [](const auto& s) { return s.managed && s.version == pib::BaseStationVersion::V2_VALVE; })) {
        worker_ = std::thread([this]() { Run(); });
    }

    ~AsyncBleWorker() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void Enqueue(pib::BaseStationPowerCommand cmd, std::string_view reason, uint64_t expected_manual_gen) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (expected_manual_gen != manual_gen_) return;
            pending_ = Request{cmd, reason, false, expected_manual_gen};
        }
        cv_.notify_one();
    }

    bool EnqueueManual(pib::BaseStationPowerCommand cmd) {
        if (!ctrl_ || managed_ == 0) return false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            const uint64_t gen = ++manual_gen_;
            pending_manual_ = Request{cmd, "manual", true, gen};
            pending_.reset();
            accepted_manual_cmd_ = cmd;
            manual_sleep_completed_ = false;
        }
        cv_.notify_one();
        return true;
    }

    void ConsumeManualEvent(bool& wake, bool& sleep, bool& sleep_completed, uint64_t& manual_gen) {
        std::lock_guard<std::mutex> lk(mtx_);
        manual_gen = manual_gen_;
        wake = accepted_manual_cmd_.has_value() && *accepted_manual_cmd_ == pib::BaseStationPowerCommand::Wake;
        sleep = accepted_manual_cmd_.has_value() && *accepted_manual_cmd_ == pib::BaseStationPowerCommand::Sleep;
        accepted_manual_cmd_.reset();
        sleep_completed = std::exchange(manual_sleep_completed_, false);
    }

    void SetSteamVrActive(bool active) {
        steamvr_active_hint_.store(active, std::memory_order_relaxed);
    }

    pib::ObservedBaseStationPower ConsumeObservedPower() {
        return static_cast<pib::ObservedBaseStationPower>(observed_v2_power_.exchange(0, std::memory_order_acq_rel));
    }

private:
    struct Request {
        pib::BaseStationPowerCommand cmd;
        std::string_view reason;
        bool is_manual = false;
        uint64_t manual_gen = 0;
    };

    void Log(std::string message) {
        auto line = LogPrefix("[BLE]") + message;
        status_.BleLog(line);
        std::cout << line << std::endl;
    }

    void PollV2PowerStatesOnce() {
        if (!ctrl_ || !has_v2_ || steamvr_active_hint_.load(std::memory_order_relaxed)) return;
        bool any_awake = false;
        bool any_asleep = false;
        for (size_t i = 0; i < stations_.size(); ++i) {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (stopping_) return;
            }
            const auto& station = stations_[i];
            if (!station.managed || station.version != pib::BaseStationVersion::V2_VALVE) continue;
            const auto st = ctrl_->QueryPowerState(station);
            status_.BleObserved(i, st);
            if (st == pib::ObservedBaseStationPower::Awake) any_awake = true;
            else if (st == pib::ObservedBaseStationPower::Asleep) any_asleep = true;
        }
        if (any_awake) observed_v2_power_.store(static_cast<int>(pib::ObservedBaseStationPower::Awake), std::memory_order_release);
        else if (any_asleep) observed_v2_power_.store(static_cast<int>(pib::ObservedBaseStationPower::Asleep), std::memory_order_release);
        else observed_v2_power_.store(static_cast<int>(pib::ObservedBaseStationPower::Unknown), std::memory_order_release);
    }

    void Run() {
        bool did_startup_poll = false;
        for (;;) {
            Request req{};
            bool do_poll = false;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait_for(lk, std::chrono::milliseconds(100),
                             [&]() { return stopping_ || pending_.has_value() || pending_manual_.has_value(); });
                if (stopping_) break;
                if (pending_manual_) {
                    req = *pending_manual_;
                    pending_manual_.reset();
                } else if (pending_) {
                    req = *pending_;
                    pending_.reset();
                } else if (has_v2_ && !did_startup_poll && !steamvr_active_hint_.load(std::memory_order_relaxed)) {
                    did_startup_poll = true;
                    do_poll = true;
                } else {
                    continue;
                }
            }
            if (!ctrl_ || managed_ == 0) continue;
            if (do_poll) {
                PollV2PowerStatesOnce();
                continue;
            }
            const std::string label = (req.cmd == pib::BaseStationPowerCommand::Wake) ? "WAKE" : "SLEEP";
            const std::string reason = " reason=" + std::string(req.reason);
            Log("Sending " + label + " to " + std::to_string(managed_) + " base station(s)" + reason);
            int ok_count = 0;
            bool superseded = false;
            for (size_t i = 0; i < stations_.size(); ++i) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (stopping_ || req.manual_gen != manual_gen_) {
                        superseded = true;
                        break;
                    }
                }
                const auto& station = stations_[i];
                if (!station.managed) continue;
                std::string err;
                const bool ok = ctrl_->SendCommand(station, req.cmd, &err);
                status_.BleResult(i, req.cmd, ok);
                ok_count += ok;
                Log(std::string(ok ? "  BLE OK: " : "  BLE FAIL: ") + station.name +
                    " (" + station.mac + ")" + (ok ? "" : ": " + err));
            }
            if (req.is_manual && !superseded && req.cmd == pib::BaseStationPowerCommand::Sleep) {
                std::lock_guard<std::mutex> lk(mtx_);
                if (req.manual_gen == manual_gen_) manual_sleep_completed_ = true;
            }
            Log(label + (superseded ? " superseded (" : " completed (") + std::to_string(ok_count) + "/" +
                std::to_string(managed_) + " succeeded)" + reason);
        }
    }

    std::unique_ptr<pib::IBaseStationBleController> ctrl_;
    std::vector<pib::BaseStationConfig> stations_;
    pib::StatusApi& status_;
    size_t managed_;
    bool has_v2_ = false;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<Request> pending_;
    std::optional<Request> pending_manual_;
    uint64_t manual_gen_ = 0;
    std::optional<pib::BaseStationPowerCommand> accepted_manual_cmd_;
    bool manual_sleep_completed_ = false;
    std::atomic<int> observed_v2_power_{0};
    std::atomic<bool> steamvr_active_hint_{false};
    bool stopping_ = false;
    std::thread worker_;
};

void PrintDiscoveredSummary(const pib::BridgeConfig& cfg) {
    std::cout << "=== PicoIndexBridge Auto-Discovery Summary ===" << std::endl;
    std::cout << "  Head tracker : " << (cfg.head_tracker_serial.empty() ? "(none)" : cfg.head_tracker_serial) << std::endl;
    std::cout << "  Mount valid  : " << (cfg.mount.valid ? "yes" : "no")
              << " (hmdScale=" << cfg.mount.hmd_scale << ", rel_t=["
              << cfg.mount.rel_t.x << ", " << cfg.mount.rel_t.y << ", " << cfg.mount.rel_t.z << "])" << std::endl;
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
        << "  --no-ble              Disable BLE base station wake/sleep control\n"
        << "  --ble-wake            Send BLE wake to configured base stations and exit\n"
        << "  --ble-sleep           Send BLE sleep to configured base stations and exit\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string config_path = "pib_config.json";
    std::string init_config_path;
    bool status_only = false;
    bool no_ble = false;
    bool ble_wake_once = false;
    bool ble_sleep_once = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--init-config" && i + 1 < argc) {
            init_config_path = argv[++i];
        } else if (arg == "--status-only") {
            status_only = true;
        } else if (arg == "--no-ble") {
            no_ble = true;
        } else if (arg == "--ble-wake") {
            ble_wake_once = true;
        } else if (arg == "--ble-sleep") {
            ble_sleep_once = true;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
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
    if (!pib::LoadBridgeConfig(config_path, cfg, &cfg_err)) {
        cfg = pib::BuildAutoDiscoveredConfig();
        if (!status_only && !ble_wake_once && !ble_sleep_once) {
            std::cout << "[CFG] " << cfg_err << " -> using auto-discovered defaults." << std::endl;
        }
    }
    if (no_ble) cfg.enable_ble_power = false;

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

    if (cfg.token_hex.size() != 64) {
        std::cerr << "[ERR] token_hex in " << config_path
                  << " must be a 64-char hex key matching headset /data/adb/pico_index_bridge/token.txt." << std::endl;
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
    const auto managed_stations = std::count_if(cfg.base_stations.begin(), cfg.base_stations.end(),
                                                [](const auto& station) { return station.managed; });
    pib::StatusApi status_api(cfg.base_stations);
    AsyncBleWorker ble_worker(managed_stations > 0 ? pib::CreateWinRtBleController() : nullptr,
                              cfg.base_stations, status_api);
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

    pib::ReceivedHmdState hmd_state{};
    std::optional<uint64_t> tracker_origin_epoch;
    std::vector<pib::ReceivedHapticEvent> haptics;
    std::map<std::string, double> last_power_off_sec;
    pib::IndexHandInputState left_input_state, right_input_state;

    bool prev_steamvr = false;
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
        api_enabled = status_api.Start(cfg.status_port, [&](auto cmd) { return ble_worker.EnqueueManual(cmd); }, err);
        log("[HTTP]", api_enabled ? "Listening on 127.0.0.1:" + std::to_string(status_api.port()) : err);
    }

    while (!g_stop.load() && !status_api.shutdown_requested()) {
        const uint64_t now_ms = SteadyNowMs();
        const double now_sec = SteadyNowSec();
        ++loop_count;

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

    // Graceful shutdown: explicitly release virtual controllers on headset & stop liblh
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
