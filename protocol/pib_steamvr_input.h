#pragma once
#include <stdint.h>

#define PIB_SVR_INPUT_SECTION L"Local\\PicoIndexBridge.SteamVrInput.v1"
#define PIB_SVR_INPUT_MAGIC 0x50494253u
#define PIB_SVR_INPUT_VERSION 1u
#define PIB_SVR_MAX_CONTROLLERS 8u

enum PibSteamVrBool {
    PIB_SVR_A_CLICK, PIB_SVR_A_TOUCH, PIB_SVR_B_CLICK, PIB_SVR_B_TOUCH,
    PIB_SVR_SYSTEM_CLICK, PIB_SVR_SYSTEM_TOUCH, PIB_SVR_TRIGGER_CLICK, PIB_SVR_TRIGGER_TOUCH,
    PIB_SVR_THUMBSTICK_CLICK, PIB_SVR_THUMBSTICK_TOUCH, PIB_SVR_TRACKPAD_TOUCH,
    PIB_SVR_TRACKPAD_CLICK, PIB_SVR_GRIP_TOUCH, PIB_SVR_BOOL_COUNT
};
enum PibSteamVrScalar {
    PIB_SVR_TRIGGER, PIB_SVR_TRACKPAD_FORCE, PIB_SVR_TRACKPAD_X, PIB_SVR_TRACKPAD_Y,
    PIB_SVR_THUMBSTICK_X, PIB_SVR_THUMBSTICK_Y, PIB_SVR_GRIP_VALUE, PIB_SVR_GRIP_FORCE,
    PIB_SVR_FINGER_INDEX, PIB_SVR_FINGER_MIDDLE, PIB_SVR_FINGER_RING, PIB_SVR_FINGER_PINKY,
    PIB_SVR_SCALAR_COUNT
};

typedef struct PibSteamVrControllerInput {
    char serial[64];
    uint32_t tracked_device_index;
    int32_t role_hint;
    uint32_t connected, bool_values, bool_known, scalar_known;
    uint64_t last_input_ms;
    float scalars[PIB_SVR_SCALAR_COUNT];
} PibSteamVrControllerInput;

typedef struct PibSteamVrInputSnapshot {
    uint32_t magic, version, seq, vrserver_pid;
    uint64_t heartbeat_ms;
    uint32_t controller_count, reserved;
    PibSteamVrControllerInput controllers[PIB_SVR_MAX_CONTROLLERS];
} PibSteamVrInputSnapshot;

#ifdef __cplusplus
#include <atomic>
#include <cstddef>
static_assert(sizeof(PibSteamVrControllerInput) == 144 && sizeof(PibSteamVrInputSnapshot) == 1184);
static_assert(offsetof(PibSteamVrInputSnapshot, controllers) == 32);

namespace pib {
namespace detail {
// Visit the payload identically in both directions, without ever copying seq.
template<class Dest, class Src, class Copy>
inline void CopySteamVrPayload(Dest& d, Src& s, Copy copy) {
    copy(d.magic, s.magic);
    copy(d.version, s.version);
    copy(d.vrserver_pid, s.vrserver_pid);
    copy(d.heartbeat_ms, s.heartbeat_ms);
    copy(d.controller_count, s.controller_count);
    copy(d.reserved, s.reserved);
    for (unsigned i = 0; i < PIB_SVR_MAX_CONTROLLERS; ++i) {
        auto& a = d.controllers[i];
        auto& b = s.controllers[i];
        for (unsigned j = 0; j < sizeof(a.serial); ++j) copy(a.serial[j], b.serial[j]);
        copy(a.tracked_device_index, b.tracked_device_index);
        copy(a.role_hint, b.role_hint);
        copy(a.connected, b.connected);
        copy(a.bool_values, b.bool_values);
        copy(a.bool_known, b.bool_known);
        copy(a.scalar_known, b.scalar_known);
        copy(a.last_input_ms, b.last_input_ms);
        for (unsigned j = 0; j < PIB_SVR_SCALAR_COUNT; ++j) copy(a.scalars[j], b.scalars[j]);
    }
}
}

// Single writer. A replacement vrserver can recover an abandoned odd sequence.
inline void WriteSteamVrSnapshot(PibSteamVrInputSnapshot& shared, const PibSteamVrInputSnapshot& src) {
    std::atomic_ref seq(shared.seq);
    const auto busy = seq.load(std::memory_order_relaxed) | 1u;
    seq.store(busy, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    detail::CopySteamVrPayload(shared, src, []<class T>(T& dest, T value) {
        static_assert(std::atomic_ref<T>::is_always_lock_free);
        std::atomic_ref(dest).store(value, std::memory_order_relaxed);
    });
    seq.store(busy + 1, std::memory_order_release);
}

inline bool ReadSteamVrSnapshot(const PibSteamVrInputSnapshot& shared, PibSteamVrInputSnapshot& out) {
    std::atomic_ref seq(shared.seq);
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto start = seq.load(std::memory_order_acquire);
        if (start & 1u) continue;
        detail::CopySteamVrPayload(out, shared, [](auto& dest, const auto& src) {
            dest = std::atomic_ref(src).load(std::memory_order_relaxed);
        });
        std::atomic_thread_fence(std::memory_order_acquire);
        if (start == seq.load(std::memory_order_relaxed)) {
            out.seq = start;
            return true;
        }
    }
    return false;
}
}
#endif
