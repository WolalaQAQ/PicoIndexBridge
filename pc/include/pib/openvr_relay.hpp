#pragma once
#include "pib/lighthouse_host.hpp"
#include "pib_steamvr_input.h"

namespace pib {
bool ApplySteamVrObserverInput(const PibSteamVrInputSnapshot& snap, uint64_t now_tick_ms,
                               LighthouseControllerSample& sample);
Pose3 Pose3FromOpenVrMatrix34(const float m[3][4]);

class SteamVrHmdFreshness {
public:
    bool PushReference(FollowSlamAligner& aligner, uint64_t now_ms, const std::optional<OpenVrHmdSample>& hmd,
                       const Pose3& slam, bool slam_valid, bool system_ui);
private:
    bool CanPair(uint64_t now_ms, const Pose3& standing, const Pose3& slam, bool system_ui);
    std::optional<Pose3> last_standing_;
    Pose3 slam_at_change_{};
    uint64_t last_change_ms_ = 0;
    bool frozen_ = false;
};

class OpenVrRelay {
public:
    explicit OpenVrRelay(const BridgeConfig& cfg);
    ~OpenVrRelay();
    void UpdateConfig(const BridgeConfig& cfg) { cfg_ = cfg; }
    bool Start(std::string* err = nullptr);
    bool IsRunning() const;
    bool ObserverActive() const;
    void Stop();
    LighthouseFrame Poll(double now_sec);
    bool SendHaptic(bool is_right, float amplitude, float frequency_hz, uint32_t duration_ms);
private:
    struct Runtime;
    BridgeConfig cfg_;
    std::unique_ptr<Runtime> runtime_;
};
}
