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
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <mmsystem.h>

#include "pib/aligner.hpp"
#include "pib/ble_basestation.hpp"
#include "pib/config.hpp"
#include "pib/lighthouse_host.hpp"
#include "pib/power_manager.hpp"
#include "pib/process_monitor.hpp"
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
                   std::vector<pib::BaseStationConfig> stations)
        : ctrl_(std::move(ctrl)), stations_(std::move(stations)) {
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

    void Enqueue(pib::BaseStationPowerCommand cmd, std::string_view reason) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            pending_ = Request{cmd, reason};
        }
        cv_.notify_one();
    }

private:
    struct Request {
        pib::BaseStationPowerCommand cmd;
        std::string_view reason;
    };

    void Run() {
        const auto managed = std::count_if(stations_.begin(), stations_.end(),
                                           [](const auto& station) { return station.managed; });
        for (;;) {
            Request req{};
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [&]() { return stopping_ || pending_.has_value(); });
                if (stopping_) break;
                req = *pending_;
                pending_.reset();
            }
            if (!ctrl_ || managed == 0) continue;
            const std::string label = (req.cmd == pib::BaseStationPowerCommand::Wake) ? "WAKE" : "SLEEP";
            const std::string reason = " reason=" + std::string(req.reason);
            std::cout << (LogPrefix("[BLE]") + "Sending " + label + " to " + std::to_string(managed) +
                          " base station(s)" + reason) << std::endl;
            std::vector<std::string> logs;
            int ok = ctrl_->SendCommandAll(stations_, req.cmd, &logs);
            for (const auto& l : logs) std::cout << (LogPrefix("[BLE]") + "  " + l) << std::endl;
            std::cout << (LogPrefix("[BLE]") + label + " completed (" + std::to_string(ok) + "/" +
                          std::to_string(managed) + " succeeded)" + reason) << std::endl;
        }
    }

    std::unique_ptr<pib::IBaseStationBleController> ctrl_;
    std::vector<pib::BaseStationConfig> stations_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<Request> pending_;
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
        std::string err;
        if (!pib::SaveBridgeConfig(init_config_path, cfg, &err)) {
            std::cerr << "Failed to save config: " << err << std::endl;
            return 1;
        }
        PrintDiscoveredSummary(cfg);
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
    pib::PowerManager power(cfg);
    pib::LighthouseHost lh_host(cfg);
    AsyncBleWorker ble_worker(cfg.enable_ble_power ? pib::CreateWinRtBleController() : nullptr,
                              cfg.base_stations);
    std::cout << LogPrefix("[PWR]") << "no_pose_grace=" << cfg.hmd_no_pose_grace_sec
              << "s bs_sleep_grace=" << cfg.bs_sleep_grace_sec << "s head_tracker_idle="
              << cfg.head_tracker_idle_off_sec << "s controller_idle=" << cfg.controller_idle_off_sec << "s" << std::endl;
    const auto managed_stations = std::count_if(cfg.base_stations.begin(), cfg.base_stations.end(),
                                                [](const auto& station) { return station.managed; });
    std::cout << LogPrefix("[BLE]") << "Automatic power " << (cfg.enable_ble_power ? "enabled" : "disabled")
              << ", managed_stations=" << managed_stations << std::endl;

    pib::ReceivedHmdState hmd_state{};
    std::optional<uint64_t> tracker_origin_epoch;
    std::vector<pib::ReceivedHapticEvent> haptics;
    std::map<std::string, uint64_t> last_power_off_ms;
    pib::IndexHandInputState left_input_state, right_input_state;

    bool prev_steamvr = false;
    bool prev_bridge_active = false;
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
    uint64_t last_status_log_ms = start_ms;
    unsigned loop_count = 0;
    unsigned tx_count = 0;

    const int send_hz = std::clamp(cfg.send_hz, 30, 250);

    udp.SendDiscover();
    SendCadence cadence(send_hz);
    std::cout << "[RUN] PicoIndexBridge PC daemon started (" << send_hz << " Hz, " << cadence.mode()
              << "). Press Ctrl+C to stop." << std::endl;

    while (!g_stop.load()) {
        const uint64_t now_ms = SteadyNowMs();
        const double now_sec = SteadyNowSec();
        ++loop_count;

        // 1. Monitor SteamVR (vrserver.exe + early vrstartup.exe / vrmonitor.exe) for clean USB HID handoff
        const pib::SteamVrProcessState svr = steamvr_snapshot.load(std::memory_order_relaxed);
        const bool steamvr_any = svr.any();
        if (steamvr_any && !prev_steamvr) {
            std::cout << LogPrefix("[PWR]") << "[HANDOFF] SteamVR started ("
                      << (svr.vrserver ? "vrserver" : "vrstartup/vrmonitor")
                      << ") -> releasing USB HID & pausing headset virtual controllers. reason=steamvr_handoff" << std::endl;
            if (lh_host.IsRunning()) lh_host.Stop();
            aligner.Reset();
            tracker_origin_epoch.reset();
            last_power_off_ms.clear();
            // Send 2 back-to-back explicit inactive frames immediately so headset drops virtual controllers before VD starts
            if (udp.HasPeer()) {
                PibControllerFramePacket off_pkt{};
                off_pkt.host_time_ns = now_ms * 1000000ull;
                off_pkt.lease_ms = 0;
                off_pkt.flags = 0;
                udp.SendControllerFrame(off_pkt);
                udp.SendControllerFrame(off_pkt);
            }
        } else if (!steamvr_any && prev_steamvr) {
            std::cout << LogPrefix("[PWR]") << "[HANDOFF] SteamVR exited -> waiting " << cfg.steamvr_handoff_delay_ms
                      << " ms before reclaiming USB HID. reason=steamvr_handoff" << std::endl;
            steamvr_exit_ms = now_ms;
            last_power_off_ms.clear();
        }
        prev_steamvr = steamvr_any;

        // Start liblh whenever SteamVR is NOT running (after brief HID settle delay)
        if (!steamvr_any && !lh_host.IsRunning()) {
            if (steamvr_exit_ms == 0 || (now_ms - steamvr_exit_ms) >= static_cast<uint64_t>(cfg.steamvr_handoff_delay_ms)) {
                std::string lh_err;
                if (lh_host.Start(&lh_err)) {
                    std::cout << "[LH] OpenHouse liblh session started." << std::endl;
                } else if (now_ms - last_status_log_ms > 5000) {
                    std::cout << "[LH] Waiting for Lighthouse session: " << lh_err << std::endl;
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
                std::cout << "[HMD] Connected to " << udp.PeerIp()
                          << " (6dof=" << (hmd_state.hmd_pose_valid ? 1 : 0)
                          << ", phys=" << (hmd_state.phys_left_connected ? 1 : 0)
                          << "," << (hmd_state.phys_right_connected ? 1 : 0)
                          << ", flags=0x" << std::hex << hmd_state.status_flags << std::dec << ")" << std::endl;
            } else {
                std::cout << "[HMD] Lost connection to headset." << std::endl;
            }
        }

        // Forward haptics to Index Knuckles
        for (const auto& h : haptics) {
            if (lh_host.IsRunning()) {
                lh_host.SendHaptic(h.hand != 0, h.amplitude, h.frequency_hz, h.duration_ms);
            }
        }

        // 3. Poll Lighthouse tracking & controller input
        pib::LighthouseFrame lh_frame = lh_host.IsRunning() ? lh_host.Poll() : pib::LighthouseFrame{};

        // 4. Evaluate decoupled base-station & selective tracker power state machine
        pib::PowerInputs pin{};
        pin.now_sec = now_sec;
        pin.steamvr_running = svr.vrserver;
        pin.steamvr_launching = svr.launcher;
        pin.headset_reachable = headset_reachable;
        pin.hmd_pose_valid = hmd_state.hmd_pose_valid;
        pin.phys_pico_controllers_active = headset_reachable &&
            (hmd_state.phys_left_connected || hmd_state.phys_right_connected);
        pin.devices = lh_frame.power_devices;

        const auto old_bs = power.bs_state();
        pib::PowerActions pact = power.Evaluate(pin);
        if (old_bs != power.bs_state()) {
            std::cout << LogPrefix("[PWR]") << "Base stations " << BaseStationStateName(old_bs)
                      << " -> " << BaseStationStateName(power.bs_state()) << " reason=" << pact.bs_reason;
            if (power.bs_state() == pib::BaseStationState::GraceCountdown) {
                std::cout << " sleep_in=" << cfg.bs_sleep_grace_sec << "s";
            }
            std::cout << std::endl;
        }

        if (pact.wake_base_stations) ble_worker.Enqueue(pib::BaseStationPowerCommand::Wake, pact.bs_reason);
        for (const auto& device : pact.power_off_devices) {
            auto it = last_power_off_ms.find(device.serial);
            if ((it == last_power_off_ms.end() || now_ms - it->second >= 20000ull) && lh_host.IsRunning()) {
                last_power_off_ms[device.serial] = now_ms;
                const bool queued = lh_host.PowerOff(device.serial);
                std::cout << LogPrefix("[PWR]") << "PowerOff " << device.serial
                          << " reason=" << device.reason << " result=" << (queued ? "queued" : "rejected") << std::endl;
            }
        }
        if (pact.sleep_base_stations) ble_worker.Enqueue(pib::BaseStationPowerCommand::Sleep, pact.bs_reason);

        // 5. Keep timestamped head-tracker samples and pair each new HMD pose once.
        if (lh_host.IsRunning() && tracker_origin_epoch != lh_frame.origin_epoch) {
            // Never interpolate across an OpenHouse room-origin change.
            aligner.Reset();
            tracker_origin_epoch = lh_frame.origin_epoch;
        }
        const auto head = std::find_if(lh_frame.trackers.begin(), lh_frame.trackers.end(), [&](const auto& t) {
            return t.serial == cfg.head_tracker_serial;
        });
        if (head != lh_frame.trackers.end() && head->tracking_valid) {
            aligner.PushTrackerPose({head->pose_host_sec, head->world_from_head, head->ang_vel.norm()});
        } else {
            aligner.ClearTrackerHistory();
        }
        if (pact.want_pico_bridge_active && new_hmd) {
            const pib::Pose3 hmd_slam{pib::Quat::FromWireXYZW(hmd_state.hmd_q),
                                    {hmd_state.hmd_p[0], hmd_state.hmd_p[1], hmd_state.hmd_p[2]}};
            aligner.UpdateFromHmd(hmd_slam, hmd_state.hmd_pose_valid, hmd_state.rx_time_ms / 1000.0);
        }

        // 6. Stream controller frame to PICO headset (only once alignment is locked!)
        const bool send_active = pact.want_pico_bridge_active && aligner.IsLocked();
        const bool can_stream = send_active && udp.HasPeer();
        if (!can_stream || !lh_frame.left || !lh_frame.left->connected) left_input_state = {};
        if (!can_stream || !lh_frame.right || !lh_frame.right->connected) right_input_state = {};
        if (can_stream) {
            PibControllerFramePacket fp{};
            fp.lease_ms = static_cast<uint32_t>(cfg.lease_ms);
            fp.flags = PIB_FLAG_ACTIVE;
            if (cfg.suppress_hand_tracking) fp.flags |= PIB_FLAG_SUPPRESS_HAND;
            if (cfg.use_explicit_grip) fp.flags |= PIB_FLAG_USE_EXPLICIT_GRIP;

            // Allow whichever hand pulls trigger to dynamically become the main pointer hand
            if (lh_frame.left && lh_frame.left->trigger > 0.7f && (!lh_frame.right || lh_frame.right->trigger < 0.3f)) {
                main_hand_right = false;
            } else if (lh_frame.right && lh_frame.right->trigger > 0.7f && (!lh_frame.left || lh_frame.left->trigger < 0.3f)) {
                main_hand_right = true;
            }
            if (main_hand_right) fp.flags |= PIB_FLAG_MAIN_HAND_RIGHT;

            const double send_sec = SteadyNowSec();
            fp.host_time_ns = static_cast<uint64_t>(send_sec * 1e9);
            if (lh_frame.left && lh_frame.left->connected) {
                fp.hands[0] = pib::MapIndexToPicoHand(*lh_frame.left, false, aligner,
                                                      cfg.left_aim_offset, cfg.left_grip_offset, left_input_state);
            }
            if (lh_frame.right && lh_frame.right->connected) {
                fp.hands[1] = pib::MapIndexToPicoHand(*lh_frame.right, true, aligner,
                                                       cfg.right_aim_offset, cfg.right_grip_offset, right_input_state);
            }
            if (udp.SendControllerFrame(fp)) ++tx_count;
        } else if (prev_bridge_active && !send_active && udp.HasPeer()) {
            PibControllerFramePacket off_pkt{};
            off_pkt.host_time_ns = now_ms * 1000000ull;
            off_pkt.lease_ms = 0;
            off_pkt.flags = 0;
            udp.SendControllerFrame(off_pkt);
        }
        prev_bridge_active = send_active;

        // Keep headset HMD_POSE stream alive (headset peer_recent timeout is 5s) when not streaming controller frames.
        if ((!headset_reachable || !send_active) && (now_ms - last_discover_ms >= 1000ull)) {
            udp.SendDiscover();
            last_discover_ms = now_ms;
        }

        // 7. Periodic concise telemetry every 5 seconds
        if (now_ms - last_status_log_ms >= 5000ull) {
            const double window_sec = (now_ms - last_status_log_ms) / 1000.0;
            last_status_log_ms = now_ms;
            const auto& st = aligner.Stats();
            int htrk_conn = 0, htrk_valid = 0;
            for (const auto& t : lh_frame.trackers) {
                if (t.serial == cfg.head_tracker_serial) {
                    htrk_conn = t.connected ? 1 : 0;
                    htrk_valid = t.tracking_valid ? 1 : 0;
                    break;
                }
            }
            const int l_conn = (lh_frame.left && lh_frame.left->connected) ? 1 : 0;
            const int l_valid = (lh_frame.left && lh_frame.left->tracking_valid) ? 1 : 0;
            const int r_conn = (lh_frame.right && lh_frame.right->connected) ? 1 : 0;
            const int r_valid = (lh_frame.right && lh_frame.right->tracking_valid) ? 1 : 0;
            std::printf("[STAT] steamvr=%d/%d lh=%d hmd=%s(%s) phys=(%d,%d) ctl=(L:%d/%d,R:%d/%d) htrk=%d/%d align=%d(%.1fmm/%.2fdeg) pair=%s(%+.1fms) reject=%llu coast=%llu relocal=%llu active=%d bs=%d loop=%.1fHz tx=%.1fHz\n",
                        svr.vrserver ? 1 : 0,
                        svr.launcher ? 1 : 0,
                        lh_host.IsRunning() ? 1 : 0,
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
                        send_active ? 1 : 0,
                        static_cast<int>(power.bs_state()),
                        loop_count / window_sec, tx_count / window_sec);
            loop_count = tx_count = 0;
            std::fflush(stdout);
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
    udp.Close();
    std::cout << "[EXIT] PicoIndexBridge PC daemon stopped cleanly." << std::endl;
    return 0;
}
