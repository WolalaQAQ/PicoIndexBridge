#pragma once
// Pure state machine for headset-side virtual Index controller injection.
// Compiled into both libpib_hook.so (Android ARM64) and PC host unit tests!

#include <stdint.h>
#include <stdbool.h>
#include "../../../protocol/pib_protocol.h"
#include "../../../protocol/pib_live_state.h"
#include "pico_abi.h"

namespace pib {

// Pass the raw original getter result, before MergeInputData, and the raw
// connected-hand mask (bit 0 left, bit 1 right) to ignore offline slots.
bool DetectPhysicalUserInput(const pxrControllerInputData_& raw, unsigned phys_mask = 3);

struct VirtualKeyEvent {
    int keycode;
    int is_down;
};

struct StateTransitions {
    bool frame_applied = false;
    bool connect_changed[2] = {false, false};
    int  connect_state[2]   = {0, 0};
    bool active_input_changed = false;
    bool active_input_restore = false;
    pxrActiveInputDeviceType active_input_type = PXR_ACTIVE_INPUT_CONTROLLER;
    int  key_event_count = 0;
    VirtualKeyEvent key_events[4] = {};
};

class VirtualControllerState {
public:
    VirtualControllerState();

    // Update physical PICO controller connection state observed from orig_GetPhyControllerConnectState.
    void UpdatePhysicalState(bool phys_left, bool phys_right);

    // Update authoritative XR focus state so PIB_FLAG_SYSTEM_UI_ONLY gates visibility synchronously.
    void SetFocusState(bool focus_known, bool system_ui_focused);

    // BOOTTIME for the lease and shared-state age; MONOTONIC for PICO pose timestamps.
    // Returns any connect/disconnect/active-device/virtual-key edge events to dispatch.
    StateTransitions ApplyFrame(const PibControllerFramePacket& pkt, uint64_t recv_boottime_ms,
                                 int64_t recv_monotonic_ns, bool diff_home_key);

    // Periodic tick (e.g. every 50 ms) to enforce 2 s lease expiry fail-safe.
    StateTransitions Tick(uint64_t now_ms, bool diff_home_key);

    // Cut the local lease on deliberate native input; the worker dispatches the edges.
    void YieldToPhysical(uint64_t now_ms);
    uint64_t lease_deadline_ms() const { return lease_deadline_ms_; }

    // Query whether virtual controller should override hand (0=left, 1=right) at `now_ms`.
    // In legacy frames a connected physical controller still owns its hand.
    bool IsVirtualHandActive(int hand, uint64_t now_ms) const;
    bool IsVirtualHandTracked(int hand, uint64_t now_ms) const;
    // These visibility queries are for hook consumers; phys_left/right stay raw.
    bool PrefersVirtual(uint64_t now_ms) const;
    bool IsPhysicalHandVisible(int hand, uint64_t now_ms) const;
    bool IsAnyVirtualActive(uint64_t now_ms) const;
    bool ShouldSuppressHandTracking(uint64_t now_ms) const;
    int  PreferredMainHand(uint64_t now_ms) const;

    // In pure virtual mode drop raw physical input for both hands before merging.
    void MergeInputData(pxrControllerInputData_* out, uint64_t now_ms) const;
    bool FillTrackingData(int hand, pxrTracking_* out, uint64_t now_ms) const;
    bool FillExplicitGripPose(int hand, pxrPosef_* out_grip, uint64_t now_ms) const;
    void SnapshotVirtualHands(PibControllerHand out_hands[2], bool out_active[2], uint64_t now_ms) const;
    PibLiveState SnapshotLiveState(uint64_t now_ms) const;

    uint64_t last_seq() const { return last_seq_; }
    bool phys_left() const { return phys_connected_[0]; }
    bool phys_right() const { return phys_connected_[1]; }

private:
    StateTransitions ReconcileEdges(uint64_t now_ms, bool diff_home_key);
    bool IsRawLeaseValidLocked(uint64_t now_ms) const;
    bool IsLeaseValidLocked(uint64_t now_ms) const;
    bool IsHomeKeyLeaseValidLocked(uint64_t now_ms) const;
    bool IsVirtualHandActiveLocked(int hand, uint64_t now_ms) const;

    uint64_t last_seq_ = 0;
    uint64_t last_frame_rx_boottime_ms_ = 0;
    int64_t last_pose_rx_monotonic_ns_ = 0;
    uint64_t lease_deadline_ms_ = 0;
    uint64_t home_key_lease_deadline_ms_ = 0;
    uint64_t suppress_lease_deadline_ms_ = 0;
    uint64_t off_order_guard_until_ms_ = 0;
    uint32_t frame_flags_ = 0;
    PibControllerHand hands_[2]{};
    bool home_requested_[2] = {false, false};
    bool focus_known_ = false;
    bool system_ui_focused_ = false;

    bool phys_connected_[2] = {false, false};
    bool announced_virtual_[2] = {false, false};
    bool announced_prefer_virtual_ = false;
    bool announced_active_controller_ = false;
    bool announced_tracking_valid_[2]{};
    bool prev_home_keys_[3] = {}; // shared Home, left Home, right Home
};

} // namespace pib
