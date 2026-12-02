#pragma once
// Decoupled Base Station & Lighthouse Device Power State Machine.
//
// Core responsibilities:
//   1. Ref-counted base station power: BS stays awake while (SteamVR active) OR (PICO native active).
//   2. Wake on demand: Knuckles or the head tracker can pre-wake bases before the headset
//      is tracking. A finite grace period does not activate the PICO bridge.
//   3. SteamVR exit selective power-off:
//      - Immediately queue PowerOff() for body trackers (all connected trackers not in keep_on_serials).
//      - Keep head tracker + Knuckles ON so user seamlessly returns to PICO OS control.
//   4. Grace-period auto-sleep:
//      - Once PICO native stops needing Lighthouse and SteamVR is not running, start the
//        head-tracker and base-station timers. Sleep also powers off the remaining
//        head tracker and controllers; controller idle timers run independently.

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include "pib/ble_basestation.hpp"
#include "pib/config.hpp"

namespace pib {

enum class ControllerSource { None, Knuckles, Pico, SteamVR, Hand };
const char* ControllerSourceName(ControllerSource source);

struct HandSwitchActivity {
    bool trackpad_known = false;
    bool trackpad_touched = false;
    bool pose_known = false;
    bool moving = false;
    bool stationary = false;
    bool pickup_ready = false;
    bool putdown_ready = false;
};

struct ArbitrationHand {
    std::string_view serial;
    bool available = false;  // Connected and not charging
    bool tracking_valid = false;
    uint16_t intent_mask = 0; // Individual input thresholds and debounced motion
    HandSwitchActivity hand_switch{};
};

struct ArbitrationInputs {
    uint64_t now_ms = 0;
    bool steamvr_active = false;
    bool headset_reachable = false;
    bool alignment_locked = false;
    unsigned phys_pico_mask = 0;
    bool phys_user_active = false;
    std::array<ArbitrationHand, 2> hands{};
    bool knuckles_streaming = false;
    bool headset_hand_tracking_enabled = true;
};

class HandSwitchPolicy {
public:
    ControllerSource Evaluate(uint64_t now_ms, const std::array<ArbitrationHand, 2>& hands,
                              double putdown_ms);
private:
    struct Side {
        std::string serial;
        std::optional<uint64_t> idle_since_ms;
    };
    std::array<Side, 2> sides_{};
    ControllerSource wanted_ = ControllerSource::None;
};

struct ArbitrationDecision {
    ControllerSource source = ControllerSource::None;
    const char* reason = "none";
    bool prewake_knuckles = false;
    uint32_t ControllerFrameFlags() const;
};

class ControllerArbiter {
public:
    explicit ControllerArbiter(const BridgeConfig& cfg = {});
    void UpdateConfig(const BridgeConfig& cfg);
    ArbitrationDecision Evaluate(const ArbitrationInputs& in);

private:
    struct HandHistory {
        std::string serial;
        uint16_t intent_mask = 0;
        std::optional<uint64_t> pending_since_ms;
        bool button_intent = false;
    };
    std::array<HandHistory, 2> hands_{};
    ControllerSource source_ = ControllerSource::None;
    uint64_t pico_since_ms_ = 0;
    std::optional<uint64_t> tracking_loss_since_ms_;
    HandSwitchPolicy hand_policy_;
    bool auto_release_for_hand_tracking_;
    double knuckles_putdown_ms_;
};

struct PowerDeviceSnapshot {
    std::string serial;
    bool is_controller = false;
    bool is_tracker = false;
    bool connected = false;
    bool charging = false;
    bool tracking_valid = false;
    bool any_button_or_motion = false;
    int battery_pct = -1; // Unknown until reported by the device
    bool controller_held = false;
    bool optical_light_seen = false; // True when live lighthouse sweeps/optical tracking were recently received
};

struct PowerInputs {
    double now_sec = 0.0;
    bool steamvr_running = false;    // vrserver.exe active (arms post-exit body-tracker power-off)
    bool steamvr_launching = false;  // vrstartup.exe / vrmonitor.exe active (early HID/bridge pause, no body-off on abort)
    bool headset_reachable = false;
    bool hmd_pose_valid = false;
    bool phys_pico_controllers_active = false; // PICO owns input, not just physically connected
    std::vector<PowerDeviceSnapshot> devices;
    bool knuckles_prewake_requested = false;
    bool hand_tracking_active = false;
    bool manual_ble_wake = false;
    bool manual_ble_sleep = false;
    bool manual_ble_sleep_completed = false;
    bool ble_power_available = true; // False when no managed stations or BLE power disabled
    ObservedBaseStationPower observed_bs_power = ObservedBaseStationPower::Unknown;
};

struct PowerOffRequest {
    std::string serial;
    std::string_view reason;
    bool retry = false;
};

inline constexpr int kPowerOffRetrySec = 20;

struct PowerActions {
    bool wake_base_stations = false;
    bool sleep_base_stations = false;
    std::string_view bs_reason;
    std::vector<PowerOffRequest> power_off_devices;
    bool want_pico_bridge_active = false;
};

enum class BaseStationState { UnknownAsleep, Awake, GraceCountdown };

class PowerManager {
public:
    explicit PowerManager(const BridgeConfig& cfg);

    void UpdateConfig(const BridgeConfig& cfg);
    PowerActions Evaluate(const PowerInputs& in);
    void ReportPowerOffRejected(const std::string& serial, double now_sec);

    BaseStationState bs_state() const { return bs_state_; }
    bool manual_sleep_hold() const { return manual_sleep_hold_; }
    double NoPoseSeconds(double now_sec) const;
    double BaseStationGraceRemaining(double now_sec) const;
    bool steamvr_was_running() const { return prev_steamvr_running_; }

private:
    bool IsKeepOnSerial(const std::string& serial) const;
    bool IsExplicitBodyTracker(const std::string& serial) const;

    struct SleepTarget {
        double next_retry_sec = 0.0;
        double retry_sent_sec = 0.0;
        bool retry_sent = false;
        int rejected = 0;
    };
    struct SleepSync {
        std::map<std::string, SleepTarget> targets;
        std::string_view reason = "bs_sleep_sync";
    };
    struct IdleOffState {
        double last_sent_sec = -1e9;
        int attempts = 0;
        int rejected = 0;
    };

    BridgeConfig cfg_;
    std::set<std::string> keep_on_set_;
    std::set<std::string> body_tracker_set_;

    BaseStationState bs_state_ = BaseStationState::UnknownAsleep;
    bool   prev_steamvr_running_ = false;
    bool   seen_real_steamvr_session_ = false;
    bool   pending_post_steamvr_body_off_ = false;
    double post_steamvr_body_off_deadline_ = 0.0;
    std::optional<double> no_pose_since_sec_;
    bool hmd_session_has_pose_ = false;
    std::optional<double> grace_start_sec_;
    std::optional<SleepSync> sleep_sync_;
    std::string_view grace_reason_;
    std::map<std::string, double> controller_activity_sec_;
    std::map<std::string, IdleOffState> controller_idle_off_state_;
    std::map<std::string, double> tracker_activity_sec_;
    std::map<std::string, IdleOffState> tracker_idle_off_state_;
    std::map<std::string, double> last_charging_sec_;
    std::set<std::string> post_charge_idle_serials_;
    std::map<std::string, bool> previous_wake_activity_;
    double last_wake_send_sec_ = -1e9;
    double last_sleep_send_sec_ = -1e9;
    bool   manual_sleep_hold_ = false;
    bool   manual_sleep_ble_pending_ = false;
    std::optional<double> optical_light_since_sec_;
    std::optional<double> pico_needs_lh_since_sec_;
};

} // namespace pib
