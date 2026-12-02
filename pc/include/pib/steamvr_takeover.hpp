#pragma once
#include "pib/lighthouse_host.hpp"
#include <optional>

namespace pib {
enum class SteamVrTakeoverMode { Idle, OverlayPulse, MenuPulse, HomeHold, ClientMenu, PicoMenu };
const char* TakeoverModeName(SteamVrTakeoverMode mode);

struct SteamVrTakeoverInputs {
    uint64_t now_ms = 0;
    bool headset_reachable = false, hmd_6dof = false, alignment_locked = false;
    bool focus_known = false, system_ui_focused = false;
    std::optional<LighthouseControllerSample> left, right;
    bool suppress_hand_tracking_cfg = false, auto_release_for_hand_tracking_cfg = false;
    double knuckles_putdown_sec = 1.0;
    bool steamvr_suppress_hand_tracking_cfg = true;
    bool headset_hand_tracking_enabled = true;
    bool enable_overlay_pulse = false;
};

struct SteamVrTakeoverDirective {
    SteamVrTakeoverMode mode = SteamVrTakeoverMode::Idle;
    bool stream_active = false, pose_valid = false, suppress_hand = false, neutral_buttons = false;
    bool force_left_menu = false, force_right_home = false, force_l3_r3 = false;
    bool pass_through_inputs = false;
    bool home_key_only = false;
    bool system_ui_only = false;
    const char* reason = "idle";
};
PibControllerHand SteamVrHandForDirective(const SteamVrTakeoverDirective& d, PibControllerHand mapped, bool right);

class SteamVrTakeoverController {
public:
    SteamVrTakeoverDirective Evaluate(const SteamVrTakeoverInputs& in);
    void Reset() { *this = {}; }
private:
    enum class MenuPhase { FirstDown, WaitSecond, Single, Double, Release };
    enum class ClientEntry { Menu, Desktop };
    void Enter(SteamVrTakeoverMode mode, uint64_t now);
    void ObserveClientClick(uint64_t now, bool pressed, bool released);
    SteamVrTakeoverMode mode_ = SteamVrTakeoverMode::Idle;
    MenuPhase menu_phase_ = MenuPhase::FirstDown;
    uint64_t since_ = 0, menu_press_start_ms_ = 0, home_down_ms_ = 0;
    bool pad_[2]{}, prev_left_ = false, prev_home_ = false, prev_sticks_ = false;
    ClientEntry client_entry_ = ClientEntry::Menu;
    bool saw_system_ui_focus_ = false;
    std::optional<uint64_t> manual_exit_ms_;
    bool return_to_client_menu_ = false, second_click_ = false, double_need_full_pair_ = false;
    bool home_started_in_menu_ = false;
    std::optional<uint64_t> client_left_down_, first_click_up_;
    std::optional<uint64_t> release_since_;
    HandSwitchPolicy hand_policy_;
    HandSwitchPolicy steamvr_hand_policy_;
    bool steamvr_suppress_active_ = false;
};
}
