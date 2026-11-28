#pragma once
#include "pib/lighthouse_host.hpp"

namespace pib {
Pose3 Pose3FromOpenVrMatrix34(const float m[3][4]);

class OpenVrRelay {
public:
    explicit OpenVrRelay(const BridgeConfig& cfg);
    ~OpenVrRelay();
    bool Start(std::string* err = nullptr);
    bool IsRunning() const;
    void Stop();
    LighthouseFrame Poll(double now_sec);
    bool SendHaptic(bool is_right, float amplitude, float frequency_hz, uint32_t duration_ms);
private:
    struct Runtime;
    BridgeConfig cfg_;
    std::unique_ptr<Runtime> runtime_;
};
}
