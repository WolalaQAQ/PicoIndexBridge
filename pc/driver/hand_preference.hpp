#pragma once
#include <openvr_driver.h>
#include <cstdint>
#include <mutex>

namespace pib {
class HandPreference {
public:
    void Update(vr::IVRProperties& properties, bool enabled);
private:
    struct Saved {
        vr::PropertyContainerHandle_t container = 0;
        int side = 0;
        int32_t baseline = 0;
        bool absent = false;
    };
    Saved saved_[vr::k_unMaxTrackedDeviceCount]{};
};

// Valve's driver_oculus skips TrackedDevicePoseUpdated when m_bConnected flips false,
// leaving disconnected Oculus Touch streaming controllers frozen at bDeviceIsConnected=true.
// vrserver rejects cross-driver TrackedDevicePoseUpdated calls, so PoseObserver hooks
// vrserver's IVRServerDriverHost::TrackedDevicePoseUpdated to capture each device's owning
// host pointer and update generation, allowing StaleControllerCleaner to emit the missing
// disconnect pose atomically against real driver updates once updates stop.
class StaleControllerCleaner {
public:
    using PoseUpdateFn = void(*)(void* host, uint32_t device_index,
                                 const vr::DriverPose_t& pose, uint32_t pose_size);
    struct ObservedPose {
        void* host = nullptr;
        PoseUpdateFn original = nullptr;
        uint32_t pose_size = 0;
        uint64_t last_update_ms = 0;
        uint64_t generation = 0;
    };
    using LookupFn = bool(*)(void* ctx, uint32_t device_index, ObservedPose& out);
    using InvalidateFn = void(*)(void* ctx, uint32_t device_index);
    using DisconnectIfStaleFn = bool(*)(void* ctx, uint32_t device_index, void* own_host,
                                        uint64_t expected_generation, uint64_t now_ms,
                                        uint64_t min_stale_ms, const vr::DriverPose_t& pose);
    using OnClearedFn = void(*)(void* ctx, uint32_t device_index);

    static constexpr uint64_t kStalePoseMs = 500;
    static constexpr uint64_t kMaxKnucklesGapMs = 250;
    static constexpr uint64_t kRetryDisconnectMs = 500;
    static constexpr uint8_t kMaxDisconnectAttempts = 3;

    void Update(vr::IVRProperties& properties,
                const vr::TrackedDevicePose_t (&poses)[vr::k_unMaxTrackedDeviceCount],
                bool knuckles_connected, uint64_t knuckles_last_update_ms,
                uint64_t now_ms, void* own_host,
                LookupFn lookup, InvalidateFn invalidate,
                DisconnectIfStaleFn disconnect_if_stale, OnClearedFn on_cleared, void* ctx);
private:
    enum class Eligibility : uint8_t { Unknown, Eligible, Ineligible };
    struct Slot {
        vr::PropertyContainerHandle_t container = 0;
        Eligibility eligibility = Eligibility::Unknown;
        bool was_connected = false;
        uint64_t observed_generation = 0;
        uint64_t knuckles_advancing_since_ms = 0;
        uint64_t last_knuckles_update_ms = 0;
        uint64_t last_disconnect_ms = 0;
        uint8_t attempts = 0;
    };
    Slot slots_[vr::k_unMaxTrackedDeviceCount]{};
};

class PoseObserver {
public:
    bool Start(vr::IVRDriverContext* context);
    void Stop();
    void Record(uint32_t device_index, void* host, StaleControllerCleaner::PoseUpdateFn original,
                uint32_t pose_size, uint64_t now_ms);
    bool Lookup(uint32_t device_index, StaleControllerCleaner::ObservedPose& out) const;
    void Invalidate(uint32_t device_index);
    bool DisconnectIfStale(uint32_t device_index, void* own_host, uint64_t expected_generation,
                           uint64_t now_ms, uint64_t min_stale_ms, const vr::DriverPose_t& pose);
    void ForwardAndRecord(uint32_t device_index, void* host, StaleControllerCleaner::PoseUpdateFn original,
                          const vr::DriverPose_t& pose, uint32_t pose_size);
private:
    mutable std::recursive_mutex device_locks_[vr::k_unMaxTrackedDeviceCount]{};
    StaleControllerCleaner::ObservedPose devices_[vr::k_unMaxTrackedDeviceCount]{};
};
}
