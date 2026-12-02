#include "pib/steamvr_takeover.hpp"
#include <algorithm>
#include <utility>

namespace pib {
using Mode = SteamVrTakeoverMode;
constexpr uint64_t kFocusGraceMs = 1200;
constexpr uint64_t kMenuWarmupMs = 60;
constexpr uint64_t kMenuLongHoldMs = 1260;
constexpr uint64_t kMenuSingleDoneMs = kMenuWarmupMs + kMenuLongHoldMs + 40;
constexpr uint64_t kMenuWaitSecondGapMs = 240;
constexpr uint64_t kMenuDoubleWindowMs = 430;
constexpr uint64_t kClientClickGapMs = 240;
const char* TakeoverModeName(Mode mode) {
    switch (mode) {
    case Mode::Idle: return "Idle";
    case Mode::OverlayPulse: return "OverlayPulse";
    case Mode::MenuPulse: return "MenuPulse";
    case Mode::HomeHold: return "HomeHold";
    case Mode::ClientMenu: return "ClientMenu";
    case Mode::PicoMenu: return "PicoMenu";
    }
    return "Idle";
}

PibControllerHand SteamVrHandForDirective(const SteamVrTakeoverDirective& d, PibControllerHand mapped, bool right) {
    if (d.pass_through_inputs) {
        if (!d.pose_valid) mapped.tracking_valid = 0;
        if (d.neutral_buttons) {
            mapped.buttons = mapped.touches = mapped.trigger = mapped.grip = mapped.system_button = 0;
            mapped.app_virtual_key = 0;
            mapped.stick_x = mapped.stick_y = mapped.pad_x = mapped.pad_y = 128;
        }
        return mapped;
    }
    PibControllerHand hand{};
    hand.connected = (d.mode == Mode::OverlayPulse) || (!right && d.mode == Mode::MenuPulse);
    hand.battery_level = mapped.battery_level;
    hand.battery_pct_flags = mapped.battery_pct_flags;
    hand.pose_q[3] = hand.grip_q[3] = 1;
    hand.stick_x = hand.stick_y = hand.pad_x = hand.pad_y = 128;
    if (d.force_l3_r3) hand.buttons = PIB_BTN_THUMBSTICK;
    if (!right && d.force_left_menu) hand.buttons = PIB_BTN_APP;
    if (right && d.force_right_home) hand.system_button = 1;
    return hand;
}

void SteamVrTakeoverController::Enter(Mode mode, uint64_t now) {
    mode_ = mode;
    since_ = now;
    if (mode == Mode::MenuPulse) menu_press_start_ms_ = now;
    release_since_.reset();
    hand_policy_ = {};
    client_left_down_.reset();
    first_click_up_.reset();
    second_click_ = false;
    double_need_full_pair_ = false;
    menu_phase_ = MenuPhase::FirstDown;
}

void SteamVrTakeoverController::ObserveClientClick(uint64_t now, bool pressed, bool released) {
    if (first_click_up_) {
        const auto gap = now - *first_click_up_;
        if (pressed && gap <= kClientClickGapMs) {
            second_click_ = true;
            first_click_up_.reset();
        } else if (gap >= kClientClickGapMs) {
            first_click_up_.reset();
            if (client_entry_ == ClientEntry::Menu) {
                Enter(Mode::Idle, now);
                return;
            }
        }
    }
    if (pressed) client_left_down_ = now;
    if (released && client_left_down_) {
        if (now - *client_left_down_ < 400) {
            if (!second_click_) first_click_up_ = now;
            else if (client_entry_ == ClientEntry::Desktop) release_since_ = now;
            else client_entry_ = ClientEntry::Desktop;
        }
        client_left_down_.reset();
        second_click_ = false;
    }
}

SteamVrTakeoverDirective SteamVrTakeoverController::Evaluate(const SteamVrTakeoverInputs& in) {
    SteamVrTakeoverDirective d;
    if (!in.headset_reachable) {
        Reset();
        return d;
    }
    bool chord[2]{}, stick[2]{}, any = false;
    for (int i = 0; i < 2; ++i) {
        const auto& h = i ? in.right : in.left;
        if (!h || !h->connected || h->charging) {
            pad_[i] = false;
            continue;
        }
        any = true;
        pad_[i] = pad_[i] ? h->trackpad_force > 0.20f : h->trackpad_force >= 0.25f;
        chord[i] = pad_[i] && (h->trigger_click || h->trigger >= 0.70f);
        stick[i] = h->thumbstick_click;
    }
    const bool prev_left = std::exchange(prev_left_, chord[0]);
    const bool left_edge = !prev_left && chord[0];
    const bool both = stick[0] && stick[1];
    const bool sticks_edge = !std::exchange(prev_sticks_, both) && both;
    const bool prev_home = std::exchange(prev_home_, chord[1]);
    const bool home_edge = !prev_home && chord[1];
    const uint64_t now = in.now_ms;
    if (home_edge) {
        home_down_ms_ = now;
        home_started_in_menu_ = mode_ == Mode::PicoMenu;
    }
    const bool home_up = prev_home && !chord[1];
    const bool short_home = home_up && in.right && in.right->connected && now - home_down_ms_ < 700;
    const bool system_ui = in.focus_known && in.system_ui_focused;
    if (manual_exit_ms_ && ((in.focus_known && !system_ui) || now - *manual_exit_ms_ >= kFocusGraceMs))
        manual_exit_ms_.reset();
    auto enter = [&](Mode mode) { Enter(mode, now); };
    auto open_pico = [&](bool from_client) {
        return_to_client_menu_ = from_client;
        saw_system_ui_focus_ = system_ui;
        home_started_in_menu_ = false;
        enter(Mode::PicoMenu);
    };

    if (mode_ == Mode::PicoMenu) {
        saw_system_ui_focus_ |= system_ui;
        const Mode destination = return_to_client_menu_ ? Mode::ClientMenu : Mode::Idle;
        if (in.focus_known) release_since_.reset(); // Current owner supersedes a pending fallback close.
        if (in.focus_known && !system_ui && (saw_system_ui_focus_ || now - since_ >= kFocusGraceMs)) {
            enter(destination);
        } else if (release_since_ && now - *release_since_ >= 80) {
            manual_exit_ms_ = now;
            enter(destination);
        } else if (!in.focus_known && short_home && home_started_in_menu_ && !release_since_) {
            release_since_ = now;
        }
    } else if (mode_ == Mode::ClientMenu) {
        if (chord[0] && chord[1]) {
            if (system_ui) manual_exit_ms_ = now;
            enter(Mode::Idle);
            d.neutral_buttons = true;
        } else if (system_ui && !manual_exit_ms_) {
            open_pico(true);
        } else if (release_since_) {
            if (now - *release_since_ >= 80) enter(Mode::Idle);
        } else if (!in.focus_known && short_home && !home_started_in_menu_ && home_down_ms_ >= since_) {
            open_pico(true);
        } else {
            ObserveClientClick(now, left_edge, prev_left && !chord[0] && in.left && in.left->connected);
        }
    } else if (mode_ == Mode::Idle) {
        if (system_ui && any && !manual_exit_ms_) open_pico(false);
        else if (sticks_edge && in.enable_overlay_pulse) enter(Mode::OverlayPulse);
        else if (left_edge) enter(Mode::MenuPulse);
        else if (home_edge) enter(Mode::HomeHold);
    }

    const uint64_t elapsed = now - since_;
    switch (mode_) {
    case Mode::OverlayPulse:
        if (elapsed >= 270) enter(Mode::Idle);
        else d.force_l3_r3 = elapsed >= 80 && elapsed < 220;
        break;
    case Mode::MenuPulse: {
        const uint64_t press_elapsed = now - menu_press_start_ms_;
        if (menu_phase_ == MenuPhase::FirstDown) {
            if (chord[0]) {
                d.force_left_menu = press_elapsed >= kMenuWarmupMs;
            } else if (press_elapsed >= kMenuWarmupMs + kMenuLongHoldMs && in.left && in.left->connected) {
                client_entry_ = ClientEntry::Menu;
                enter(Mode::ClientMenu);
            } else if (press_elapsed < 300) {
                menu_phase_ = MenuPhase::WaitSecond;
                since_ = now;
                d.force_left_menu = press_elapsed >= kMenuWarmupMs;
            } else if (press_elapsed < 400) {
                menu_phase_ = MenuPhase::Single;
                d.force_left_menu = true;
            } else {
                menu_phase_ = MenuPhase::Release;
                since_ = now;
            }
        } else if (menu_phase_ == MenuPhase::WaitSecond) {
            if (left_edge && elapsed <= kMenuWaitSecondGapMs && press_elapsed <= kMenuDoubleWindowMs) {
                menu_phase_ = MenuPhase::Double;
                double_need_full_pair_ = press_elapsed < kMenuWarmupMs + 70;
                since_ = double_need_full_pair_ ? std::max(now, menu_press_start_ms_ + kMenuWarmupMs) : now;
            } else if (elapsed >= kMenuWaitSecondGapMs || press_elapsed >= kMenuDoubleWindowMs) {
                menu_phase_ = MenuPhase::Single;
            } else {
                d.force_left_menu = press_elapsed >= kMenuWarmupMs;
            }
        }
        if (menu_phase_ == MenuPhase::Double) {
            if (now < since_) {
                d.force_left_menu = false;
            } else {
                const auto t = now - since_;
                if (double_need_full_pair_) {
                    if (t >= 250) {
                        client_entry_ = ClientEntry::Desktop;
                        enter(Mode::ClientMenu);
                    } else d.force_left_menu = t < 70 || (t >= 120 && t < 200);
                } else {
                    if (t >= 180) {
                        client_entry_ = ClientEntry::Desktop;
                        enter(Mode::ClientMenu);
                    } else d.force_left_menu = t >= 50 && t < 130;
                }
            }
        } else if (menu_phase_ == MenuPhase::Single) {
            if (press_elapsed >= kMenuSingleDoneMs) {
                client_entry_ = ClientEntry::Menu;
                enter(Mode::ClientMenu);
            } else d.force_left_menu = press_elapsed >= kMenuWarmupMs && press_elapsed < kMenuWarmupMs + kMenuLongHoldMs;
        } else if (menu_phase_ == MenuPhase::Release && now - since_ >= 60) enter(Mode::Idle);
        break;
    }
    case Mode::HomeHold:
        if (system_ui && any) open_pico(false);
        else if (!release_since_ && !chord[1]) {
            if (short_home && !in.focus_known) open_pico(false);
            else release_since_ = now;
        } else if (release_since_ && now - *release_since_ >= 80) enter(Mode::Idle);
        else d.force_right_home = !release_since_;
        break;
    default: break;
    }

    d.mode = mode_;
    const std::array hands{ToArbitrationHand(in.left), ToArbitrationHand(in.right)};
    const auto putdown_ms = in.knuckles_putdown_sec * 1000;
    if (!in.steamvr_suppress_hand_tracking_cfg || !in.headset_hand_tracking_enabled || !any) {
        steamvr_hand_policy_ = {};
        steamvr_suppress_active_ = false;
    } else if (mode_ == Mode::Idle || mode_ == Mode::ClientMenu) {
        const auto source = steamvr_hand_policy_.Evaluate(now, hands, putdown_ms);
        if (source == ControllerSource::Knuckles) steamvr_suppress_active_ = true;
        else if (mode_ == Mode::Idle && source == ControllerSource::Hand) steamvr_suppress_active_ = false;
    }
    d.suppress_hand = steamvr_suppress_active_;
    if (mode_ == Mode::Idle) return d;
    d.reason = TakeoverModeName(mode_);
    d.stream_active = true;
    if (mode_ == Mode::HomeHold) {
        d.home_key_only = true;
        d.neutral_buttons = !d.force_right_home;
        return d;
    }
    if (mode_ != Mode::ClientMenu && mode_ != Mode::PicoMenu) {
        d.neutral_buttons = !d.force_l3_r3 && !d.force_left_menu && !d.force_right_home;
        return d;
    }
    // The mapper additionally gates each pose on alignment and device tracking.
    d.pose_valid = d.pass_through_inputs = true;
    if (mode_ == Mode::PicoMenu) d.system_ui_only = in.focus_known || saw_system_ui_focus_;
    if (mode_ == Mode::ClientMenu) d.suppress_hand |= in.suppress_hand_tracking_cfg && in.headset_hand_tracking_enabled && any;
    d.stream_active = any && in.alignment_locked;
    d.neutral_buttons = release_since_.has_value();
    if (mode_ == Mode::ClientMenu && in.auto_release_for_hand_tracking_cfg && in.headset_hand_tracking_enabled) {
        if (home_edge || left_edge || sticks_edge) hand_policy_ = {};
        else if (hand_policy_.Evaluate(now, hands, putdown_ms) == ControllerSource::Hand) {
            d.stream_active = false;
            d.suppress_hand = false;
            steamvr_suppress_active_ = false;
            steamvr_hand_policy_ = hand_policy_;
            d.reason = "knuckles_putdown";
        }
    }
    return d;
}
}
