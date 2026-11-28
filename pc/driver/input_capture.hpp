#pragma once
#include "pib_steamvr_input.h"
#include <shared_mutex>
#include <unordered_map>

namespace vr { class IVRDriverContext; }
namespace pib {
class InputCapture {
public:
    bool Start(vr::IVRDriverContext* context);
    void Stop();
    void RegisterBooleanComponent(uint64_t container, const char* path, uint64_t component);
    void RegisterScalarComponent(uint64_t container, const char* path, uint64_t component);
    void RecordBooleanUpdate(uint64_t component, bool value, uint64_t now);
    void RecordScalarUpdate(uint64_t component, float value, uint64_t now);
    bool ReadContainerState(uint64_t container, PibSteamVrControllerInput& out) const;
    void ClearContainerState(uint64_t container);
private:
    struct Binding { PibSteamVrControllerInput* state; unsigned index; };
    using Bindings = std::unordered_map<uint64_t, Binding>;
    void Register(Bindings& bindings, uint64_t container, uint64_t component, unsigned index);
    mutable std::shared_mutex lock_;
    std::unordered_map<uint64_t, PibSteamVrControllerInput> containers_;
    Bindings booleans_, scalars_;
};
}
