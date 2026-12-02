#include "virtual_state.h"
#include <algorithm>
#include <cstring>

namespace pib {

namespace {
uint32_t ClampLease(uint32_t ms) {
    if (ms < PIB_MIN_LEASE_MS) return PIB_MIN_LEASE_MS;
    if (ms > PIB_MAX_LEASE_MS) return PIB_MAX_LEASE_MS;
    return ms;
}

} // namespace

bool DetectPhysicalUserInput(const pxrControllerInputData_& raw, unsigned phys_mask) {
    const auto stick_active = [](uint8_t axis) { return axis < 88 || axis > 168; };
    return ((phys_mask & 1u) && ((raw.buttons & 0xFFFFu) || raw.left_trigger > 40 ||
                raw.left_grip > 40 || stick_active(raw.left_stick_x) || stick_active(raw.left_stick_y))) ||
           ((phys_mask & 2u) && ((raw.buttons >> 16) || raw.right_trigger > 40 ||
                raw.right_grip > 40 || stick_active(raw.right_stick_x) || stick_active(raw.right_stick_y)));
}

VirtualControllerState::VirtualControllerState() {
    for (int i = 0; i < 2; ++i) {
        std::memset(&hands_[i], 0, sizeof(hands_[i]));
        hands_[i].pose_q[3] = 1.0f;
        hands_[i].grip_q[3] = 1.0f;
        hands_[i].stick_x = 128;
        hands_[i].stick_y = 128;
        hands_[i].pad_x = 128;
        hands_[i].pad_y = 128;
        hands_[i].battery_level = 5;
    }
}

void VirtualControllerState::UpdatePhysicalState(bool phys_left, bool phys_right) {
    phys_connected_[0] = phys_left;
    phys_connected_[1] = phys_right;
}

void VirtualControllerState::SetFocusState(bool focus_known, bool system_ui_focused) {
    focus_known_ = focus_known;
    system_ui_focused_ = focus_known && system_ui_focused;
}

bool VirtualControllerState::IsRawLeaseValidLocked(uint64_t now_ms) const {
    return (frame_flags_ & PIB_FLAG_ACTIVE) != 0 && lease_deadline_ms_ > 0 && now_ms <= lease_deadline_ms_;
}

bool VirtualControllerState::IsLeaseValidLocked(uint64_t now_ms) const {
    if (!IsRawLeaseValidLocked(now_ms)) return false;
    if ((frame_flags_ & PIB_FLAG_SYSTEM_UI_ONLY) != 0 && !(focus_known_ && system_ui_focused_)) return false;
    return true;
}

bool VirtualControllerState::IsHomeKeyLeaseValidLocked(uint64_t now_ms) const {
    return home_key_lease_deadline_ms_ > 0 && now_ms <= home_key_lease_deadline_ms_;
}

bool VirtualControllerState::IsVirtualHandActiveLocked(int hand, uint64_t now_ms) const {
    if (hand < 0 || hand > 1) return false;
    if (!IsLeaseValidLocked(now_ms)) return false;
    if (phys_connected_[hand] && !PrefersVirtual(now_ms)) return false;
    return hands_[hand].connected != 0;
}

bool VirtualControllerState::PrefersVirtual(uint64_t now_ms) const {
    return (frame_flags_ & PIB_FLAG_PREFER_VIRTUAL) && IsLeaseValidLocked(now_ms) &&
           (hands_[0].connected || hands_[1].connected);
}

bool VirtualControllerState::IsPhysicalHandVisible(int hand, uint64_t now_ms) const {
    return hand >= 0 && hand < 2 && phys_connected_[hand] && !PrefersVirtual(now_ms);
}

bool VirtualControllerState::IsVirtualHandActive(int hand, uint64_t now_ms) const {
    return IsVirtualHandActiveLocked(hand, now_ms);
}

bool VirtualControllerState::IsVirtualHandTracked(int hand, uint64_t now_ms) const {
    return IsVirtualHandActiveLocked(hand, now_ms) && hands_[hand].tracking_valid != 0;
}

bool VirtualControllerState::IsAnyVirtualActive(uint64_t now_ms) const {
    return IsVirtualHandActiveLocked(0, now_ms) || IsVirtualHandActiveLocked(1, now_ms);
}

bool VirtualControllerState::ShouldSuppressHandTracking(uint64_t now_ms) const {
    return suppress_lease_deadline_ms_ > 0 && now_ms <= suppress_lease_deadline_ms_;
}

int VirtualControllerState::PreferredMainHand(uint64_t now_ms) const {
    bool l = IsVirtualHandActiveLocked(0, now_ms);
    bool r = IsVirtualHandActiveLocked(1, now_ms);
    if (l && r) return (frame_flags_ & PIB_FLAG_MAIN_HAND_RIGHT) ? 1 : 0;
    if (r) return 1;
    if (l) return 0;
    return -1;
}

StateTransitions VirtualControllerState::ApplyFrame(const PibControllerFramePacket& pkt,
                                                     uint64_t now_ms,
                                                     int64_t recv_monotonic_ns,
                                                     bool diff_home_key) {
    // Reject out-of-order packets within an active stream; allow a fresh sequence when no lease
    // is active (e.g. PC daemon restarted, where Discover uses seq=1 and first frame has seq>=2).
    if ((IsRawLeaseValidLocked(now_ms) || IsHomeKeyLeaseValidLocked(now_ms) ||
         ShouldSuppressHandTracking(now_ms) || now_ms < off_order_guard_until_ms_) &&
        pkt.hdr.seq <= last_seq_) {
        return {};
    }
    // Do not let an in-flight virtual frame undo a just-accepted pure-PICO OFF.
    // Keep the fence short so a restarted daemon can begin a fresh sequence.
    if (!(pkt.flags & (PIB_FLAG_ACTIVE | PIB_FLAG_HOME_KEY)) &&
        (PrefersVirtual(now_ms) || IsHomeKeyLeaseValidLocked(now_ms) || ShouldSuppressHandTracking(now_ms)))
        off_order_guard_until_ms_ = now_ms + 100;
    last_seq_ = pkt.hdr.seq;
    last_frame_rx_boottime_ms_ = now_ms;
    frame_flags_ = pkt.flags;
    suppress_lease_deadline_ms_ = (pkt.flags & PIB_FLAG_SUPPRESS_HAND) &&
        ((pkt.flags & PIB_FLAG_ACTIVE) || pkt.lease_ms) ? now_ms + ClampLease(pkt.lease_ms) : 0;
    if ((pkt.flags & (PIB_FLAG_ACTIVE | PIB_FLAG_HOME_KEY)) != 0) {
        home_key_lease_deadline_ms_ = now_ms + ClampLease(pkt.lease_ms);
        home_requested_[0] = pkt.hands[0].system_button != 0;
        home_requested_[1] = pkt.hands[1].system_button != 0;
    } else {
        home_key_lease_deadline_ms_ = 0;
        home_requested_[0] = false;
        home_requested_[1] = false;
    }
    if ((pkt.flags & PIB_FLAG_ACTIVE) != 0) {
        last_pose_rx_monotonic_ns_ = recv_monotonic_ns;
        lease_deadline_ms_ = now_ms + ClampLease(pkt.lease_ms);
        hands_[0] = pkt.hands[0];
        hands_[1] = pkt.hands[1];
    } else {
        // Explicit release (e.g., SteamVR started, Home-only key pulse, or user stopped).
        lease_deadline_ms_ = 0;
        hands_[0].connected = 0;
        hands_[1].connected = 0;
        hands_[0].system_button = 0;
        hands_[1].system_button = 0;
    }
    auto tr = ReconcileEdges(now_ms, diff_home_key);
    tr.frame_applied = true;
    return tr;
}

StateTransitions VirtualControllerState::Tick(uint64_t now_ms, bool diff_home_key) {
    return ReconcileEdges(now_ms, diff_home_key);
}

void VirtualControllerState::YieldToPhysical(uint64_t now_ms) {
    if (IsRawLeaseValidLocked(now_ms) || IsHomeKeyLeaseValidLocked(now_ms) || ShouldSuppressHandTracking(now_ms))
        off_order_guard_until_ms_ = now_ms + 100;
    suppress_lease_deadline_ms_ = 0;
    frame_flags_ = 0;
    lease_deadline_ms_ = 0;
    home_key_lease_deadline_ms_ = 0;
    home_requested_[0] = false;
    home_requested_[1] = false;
}

StateTransitions VirtualControllerState::ReconcileEdges(uint64_t now_ms, bool diff_home_key) {
    StateTransitions tr{};
    bool any_virtual = false;
    bool tracking_acquired = false;
    bool home[2] = {};
    const bool prefer_virtual = PrefersVirtual(now_ms);
    const bool home_lease_valid = IsHomeKeyLeaseValidLocked(now_ms);
    const bool home_independent = (frame_flags_ & PIB_FLAG_HOME_KEY) != 0;

    for (int h = 0; h < 2; ++h) {
        bool want_virtual = IsVirtualHandActiveLocked(h, now_ms);
        if (want_virtual) any_virtual = true;

        if (prefer_virtual || announced_prefer_virtual_) {
            // Match the exposed connection, not the input owner. A physical
            // hand replacing a virtual hand in the same slot is not a disconnect.
            const bool was_visible = announced_virtual_[h] || (!announced_prefer_virtual_ && phys_connected_[h]);
            const bool visible = want_virtual || IsPhysicalHandVisible(h, now_ms);
            if (was_visible != visible) {
                tr.connect_changed[h] = true;
                tr.connect_state[h] = visible ? 1 : 0;
            }
        } else if (want_virtual != announced_virtual_[h]) {
            // Only emit disconnect if physical controller isn't currently connected on this hand.
            if (want_virtual || !phys_connected_[h]) {
                tr.connect_changed[h] = true;
                tr.connect_state[h] = want_virtual ? 1 : 0;
            }
        }
        announced_virtual_[h] = want_virtual;
        const bool tracked = want_virtual && hands_[h].tracking_valid != 0;
        tracking_acquired |= tracked && !announced_tracking_valid_[h];
        announced_tracking_valid_[h] = tracked;

        home[h] = home_lease_valid && home_requested_[h] && (home_independent || want_virtual);
    }
    announced_prefer_virtual_ = prefer_virtual;

    // A shared Home key stays down until both hands have released it.
    const bool down[] = {!diff_home_key && (home[0] || home[1]),
                         diff_home_key && home[0], diff_home_key && home[1]};
    const int code[] = {PXR_VKEY_HOME, PXR_VKEY_LEFT_HOME, PXR_VKEY_RIGHT_HOME};
    for (int i = 0; i < 3; ++i) {
        if (down[i] != prev_home_keys_[i]) {
            prev_home_keys_[i] = down[i];
            tr.key_events[tr.key_event_count++] = {code[i], down[i]};
        }
    }

    if (any_virtual && (!announced_active_controller_ || tracking_acquired)) {
        announced_active_controller_ = true;
        tr.active_input_changed = true;
        tr.active_input_type = PXR_ACTIVE_INPUT_CONTROLLER;
    } else if (!any_virtual && announced_active_controller_) {
        announced_active_controller_ = false;
        tr.active_input_restore = true;
    }

    return tr;
}

void VirtualControllerState::MergeInputData(pxrControllerInputData_* out, uint64_t now_ms) const {
    if (!out) return;
    if (PrefersVirtual(now_ms)) {
        *out = {};
        out->left_stick_x = out->left_stick_y = out->left_pad_x = out->left_pad_y = 128;
        out->right_stick_x = out->right_stick_y = out->right_pad_x = out->right_pad_y = 128;
    }

    if (IsVirtualHandActiveLocked(0, now_ms)) {
        const PibControllerHand& h = hands_[0];
        out->buttons = (out->buttons & 0xFFFF0000u) | (uint32_t)(h.buttons & 0x00FFu);
        out->touches = (out->touches & 0xFFFF0000u) | (uint32_t)(h.touches & 0x001Fu);
        out->left_trigger = h.trigger;
        out->left_grip    = h.grip;
        out->left_stick_x = h.stick_x;
        out->left_stick_y = h.stick_y;
        out->left_pad_x   = h.pad_x;
        out->left_pad_y   = h.pad_y;
        out->left_battery = h.battery_level ? h.battery_level : 5;
    }

    if (IsVirtualHandActiveLocked(1, now_ms)) {
        const PibControllerHand& h = hands_[1];
        const uint32_t right_buttons = h.buttons & (0x00FFu & ~PIB_BTN_APP);
        out->buttons = (out->buttons & 0x0000FFFFu) | (right_buttons << 16);
        // Route the right controller's Menu request without changing left connectivity or pose.
        if (h.buttons & PIB_BTN_LEFT_MENU_REQUEST) out->buttons |= PIB_BTN_APP;
        out->touches = (out->touches & 0x0000FFFFu) | (((uint32_t)(h.touches & 0x001Fu)) << 16);
        out->right_trigger = h.trigger;
        out->right_grip    = h.grip;
        out->right_stick_x = h.stick_x;
        out->right_stick_y = h.stick_y;
        out->right_pad_x   = h.pad_x;
        out->right_pad_y   = h.pad_y;
        out->right_battery = h.battery_level ? h.battery_level : 5;
    }
}

bool VirtualControllerState::FillTrackingData(int hand,
                                              pxrTracking_* out,
                                              uint64_t now_ms) const {
    if (!out || !IsVirtualHandActiveLocked(hand, now_ms)) return false;

    const PibControllerHand& h = hands_[hand];
    if (!h.tracking_valid) return false;
    std::memset(out, 0, sizeof(*out));
    out->status = 1u;

    auto fill_block = [&](pxrTrackingPoseBlock& blk) {
        blk.qx = h.pose_q[0];
        blk.qy = h.pose_q[1];
        blk.qz = h.pose_q[2];
        blk.qw = h.pose_q[3];
        blk.px = h.pose_p[0];
        blk.py = h.pose_p[1];
        blk.pz = h.pose_p[2];
        blk.ang_vel_x = (double)h.ang_vel[0];
        blk.ang_vel_y = (double)h.ang_vel[1];
        blk.ang_vel_z = (double)h.ang_vel[2];
        blk.lin_vel_x = (double)h.lin_vel[0];
        blk.lin_vel_y = (double)h.lin_vel[1];
        blk.lin_vel_z = (double)h.lin_vel[2];
        blk.timestamp_ns = last_pose_rx_monotonic_ns_;
    };

    fill_block(out->local);
    fill_block(out->global);
    return true;
}

bool VirtualControllerState::FillExplicitGripPose(int hand, pxrPosef_* out_grip, uint64_t now_ms) const {
    if (!out_grip || !IsVirtualHandActiveLocked(hand, now_ms)) return false;
    if ((frame_flags_ & PIB_FLAG_USE_EXPLICIT_GRIP) == 0) return false;

    const PibControllerHand& h = hands_[hand];
    if (!h.tracking_valid) return false;
    *out_grip = {h.grip_q[0], h.grip_q[1], h.grip_q[2], h.grip_q[3],
                 h.grip_p[0], h.grip_p[1], h.grip_p[2]};
    return true;
}

void VirtualControllerState::SnapshotVirtualHands(PibControllerHand out_hands[2],
                                                  bool out_active[2],
                                                  uint64_t now_ms) const {
    for (int h = 0; h < 2; ++h) {
        const bool active = IsVirtualHandActiveLocked(h, now_ms);
        if (out_active) out_active[h] = active;
        if (out_hands) {
            if (active) {
                out_hands[h] = hands_[h];
            } else {
                std::memset(&out_hands[h], 0, sizeof(out_hands[h]));
                out_hands[h].pose_q[3] = 1.0f;
                out_hands[h].grip_q[3] = 1.0f;
            }
        }
    }
}

PibLiveState VirtualControllerState::SnapshotLiveState(uint64_t now_ms) const {
    PibControllerHand hands[2]{};
    bool active[2]{};
    SnapshotVirtualHands(hands, active, now_ms);

    PibLiveState out{};
    out.magic = PIB_LIVE_STATE_MAGIC;
    out.version = PIB_LIVE_STATE_VERSION;
    out.updated_boottime_ms = now_ms;
    out.lease_ms = PIB_DEFAULT_LEASE_MS;
    out.main_hand_right = PreferredMainHand(now_ms) == 1;
    out.input_ext_version = PIB_LIVE_INPUT_EXT_VERSION;
    out.input_rx_boottime_ms = last_frame_rx_boottime_ms_;
    out.input_frame_seq = static_cast<uint32_t>(last_seq_);
    const bool fresh_input = last_frame_rx_boottime_ms_ != 0 && now_ms >= last_frame_rx_boottime_ms_ &&
                             now_ms - last_frame_rx_boottime_ms_ <= PIB_LIVE_INPUT_MAX_AGE_MS;
    constexpr uint16_t kButtons = PIB_BTN_AX | PIB_BTN_BY | PIB_BTN_TRIGGER | PIB_BTN_GRIP |
                                  PIB_BTN_THUMBSTICK | PIB_BTN_LEFT_MENU_REQUEST;
    for (int h = 0; h < 2; ++h) {
        // The live mmap describes exposed hands. Raw physical links still go in
        // HMD_POSE via phys_left/right and can trigger a subsequent takeover.
        out.phys_connected[h] = IsPhysicalHandVisible(h, now_ms);
        out.input[h] = {0, 0, 0, 128, 128};
        if (!active[h]) continue;
        out.active_mask |= 1u << h;
        const auto& src = hands[h];
        const auto lvl = std::clamp<uint8_t>(src.battery_level, 1, 5);
        out.battery_level[h] = lvl;
        out.battery_pct[h] = pib_unpack_battery_pct(src.battery_pct_flags, lvl);
        out.charging[h] = pib_unpack_battery_charging(src.battery_pct_flags);
        if (!fresh_input) continue;
        out.input_valid_mask |= 1u << h;
        const auto buttons = static_cast<uint16_t>(src.buttons & (kButtons | (h == 0 ? PIB_BTN_APP : 0)));
        out.input[h] = {buttons, src.trigger, src.grip, src.stick_x, src.stick_y};
    }
    return out;
}

} // namespace pib
