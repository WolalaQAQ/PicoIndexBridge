#pragma once
// OpenHouse liblh session wrapper + Valve Index Knuckles -> PICO 4 Pro input mapping.

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "pib/aligner.hpp"
#include "pib/config.hpp"
#include "pib/power_manager.hpp"
#include "pib_protocol.h"

namespace lh {
class Session;
struct ControllerInput;
} // namespace lh

namespace pib {

struct LighthouseControllerSample {
    std::string serial;
    bool  connected = false;
    bool  charging = false;
    bool  tracking_valid = false;
    bool  optical_tracking_valid = false;
    uint16_t user_intent_mask = 0;
    HandSwitchActivity hand_switch{};
    int   battery_percent = 100;
    Pose3 world_from_head;
    Vec3  imu_to_head_world;
    Vec3  lin_vel; // IMU origin, Lighthouse world m/s
    Vec3  ang_vel; // Lighthouse world rad/s
    // Decoded Index buttons/axes
    bool  system_click = false;
    bool  a_click = false;
    bool  b_click = false;
    bool  trigger_click = false;
    bool  thumbstick_click = false;
    bool  trackpad_touch = false;
    bool  trackpad_click = false;
    bool  trackpad_touch_known = false;
    bool  grip_touch = false;
    bool  a_touch = false;
    bool  b_touch = false;
    bool  trigger_touch = false;
    bool  thumbstick_touch = false;
    bool  system_touch = false;
    bool  input_known = false;
    std::array<float, 4> finger_curl{};
    float trigger = 0.0f;
    float grip_force = 0.0f;
    float grip_value = 0.0f;
    float trackpad_force = 0.0f;
    float stick_x = 0.0f;
    float stick_y = 0.0f;
    float pad_x = 0.0f;
    float pad_y = 0.0f;
};

ArbitrationHand ToArbitrationHand(const std::optional<LighthouseControllerSample>& hand);

struct IndexHandInputState {
    enum class SystemPhase { WaitRelease, Idle, FirstDown, WaitSecond, SecondDown };

    std::string serial;
    SystemPhase system_phase = SystemPhase::WaitRelease;
    uint64_t system_edge_ms = 0;
    bool single_pending = false;
    uint64_t menu_until_ms = 0;
    uint64_t home_until_ms = 0;
    bool grip_pressed = false;
    bool trackpad_pressed = false;

    void Reset() { *this = {}; }
};

// Power activity uses optical pose samples, not the PC's faster polling cadence.
class ControllerPowerActivity {
public:
    uint16_t Update(const LighthouseControllerSample& sample, double pose_sec, bool optical_tracking);
    HandSwitchActivity UpdateHandSwitch(const LighthouseControllerSample& sample, double pose_sec, bool optical_tracking);

private:
    std::optional<double> motion_since_sec_;
    double last_pose_sec_ = 0.0;
};

#ifdef PIB_WITH_LIBLH
void CopyIndexInput(const lh::ControllerInput& in, LighthouseControllerSample& out);
#endif

struct LighthouseTrackerSample {
    std::string serial;
    bool  connected = false;
    bool  charging = false;
    bool  tracking_valid = false;
    double pose_host_sec = 0.0; // OpenHouse device sample time on the PC steady clock
    Pose3 world_from_head;
    Vec3  ang_vel;
};

struct OpenVrHmdSample {
    bool connected = false;
    bool tracking_valid = false;
    double pose_host_sec = 0.0;
    Pose3 world_from_head{};
    Vec3 ang_vel{};
};

struct LighthouseFrame {
    double host_time_sec = 0.0;
    uint64_t origin_epoch = 0;
    std::optional<LighthouseControllerSample> left;
    std::optional<LighthouseControllerSample> right;
    std::optional<OpenVrHmdSample> steamvr_hmd;
    std::vector<LighthouseTrackerSample> trackers;
    std::vector<PowerDeviceSnapshot> power_devices;
    std::vector<uint32_t> observed_base_ids;
    std::vector<std::pair<uint32_t, std::string>> observed_base_channels;
};

// Keep one input state per streamed hand; Reset it when not streaming that hand.
struct MapIndexOptions { bool steamvr_mode = false; };

PibControllerHand MapIndexToPicoHand(const LighthouseControllerSample& src,
                                     bool is_right,
                                     const FollowSlamAligner& aligner,
                                     const HandOffsetConfig& aim_off,
                                     const HandOffsetConfig& grip_off,
                                      IndexHandInputState& input_state,
                                      uint64_t now_ms, MapIndexOptions opts = {});

// Live liblh session host (compiled with PIB_WITH_LIBLH=1 when openhouse liblh is linked)
class LighthouseHost {
public:
    explicit LighthouseHost(const BridgeConfig& cfg);
    ~LighthouseHost();

    bool Start(std::string* err = nullptr);
    void Stop();
    bool IsRunning() const;

    LighthouseFrame Poll();
    bool SendHaptic(bool is_right, float amplitude, float frequency_hz, uint32_t duration_ms);
    bool PowerOff(const std::string& serial);

private:
    BridgeConfig cfg_;
#ifdef PIB_WITH_LIBLH
    std::unique_ptr<lh::Session> session_;
#endif
    std::string left_serial_;
    std::string right_serial_;
    std::map<std::string, ControllerPowerActivity> controller_power_activity_;
};

} // namespace pib
