#include "pib/power_manager.hpp"

#include <algorithm>
#include "pib_protocol.h"

namespace pib {

const char* ControllerSourceName(ControllerSource source) {
    switch (source) {
        case ControllerSource::Knuckles: return "knuckles";
        case ControllerSource::Pico: return "pico";
        case ControllerSource::SteamVR: return "steamvr";
        case ControllerSource::Hand: return "hand";
        default: return "none";
    }
}

uint32_t ArbitrationDecision::ControllerFrameFlags() const {
    return source == ControllerSource::Knuckles ? PIB_FLAG_ACTIVE | PIB_FLAG_PREFER_VIRTUAL : 0u;
}

ControllerSource HandSwitchPolicy::Evaluate(uint64_t now_ms, const std::array<ArbitrationHand, 2>& hands,
                                            double putdown_ms) {
    bool present = false, pickup = false, all_released = true;
    for (size_t i = 0; i < hands.size(); ++i) {
        const auto& hand = hands[i];
        auto& side = sides_[i];
        if (!hand.available) {
            side = {};
            continue;
        }
        present = true;
        if (side.serial != hand.serial) {
            side.serial = hand.serial;
            side.idle_since_ms.reset();
        }
        pickup |= hand.hand_switch.pickup_ready;
        if (!hand.hand_switch.putdown_ready) side.idle_since_ms.reset();
        else if (!side.idle_since_ms || now_ms < *side.idle_since_ms) side.idle_since_ms = now_ms;
        all_released &= side.idle_since_ms && now_ms - *side.idle_since_ms >= putdown_ms;
    }
    if (!present) wanted_ = ControllerSource::None;
    else if (pickup) wanted_ = ControllerSource::Knuckles;
    else if (all_released) wanted_ = ControllerSource::Hand;
    return wanted_;
}

ControllerArbiter::ControllerArbiter(const BridgeConfig& cfg)
    : auto_release_for_hand_tracking_(cfg.auto_release_for_hand_tracking),
      knuckles_putdown_ms_(cfg.knuckles_putdown_sec * 1000.0) {}

ArbitrationDecision ControllerArbiter::Evaluate(const ArbitrationInputs& in) {
    constexpr uint64_t kTrackingLossGraceMs = 300;
    constexpr uint64_t kPendingIntentMs = 10'000; // Bounded wait for optics/alignment after a prewake.
    constexpr uint64_t kHandPickupPendingMs = 30'000; // Allow a cold base station to spin up.
    const auto choose = [&](ControllerSource next, const char* reason, bool prewake = false) {
        if (next != source_) {
            if (next == ControllerSource::Pico) pico_since_ms_ = in.now_ms;
            for (auto& h : hands_) h.pending_since_ms.reset();
            tracking_loss_since_ms_.reset();
            if (next != ControllerSource::Knuckles && next != ControllerSource::Hand) hand_policy_ = {};
            source_ = next;
        }
        return ArbitrationDecision{source_, reason, prewake};
    };

    if (in.steamvr_active || !in.headset_reachable) {
        hands_ = {};
        return in.steamvr_active ? choose(ControllerSource::SteamVR, "steamvr_handoff")
                                 : choose(ControllerSource::None, "headset_offline");
    }

    const bool pico_online = in.phys_pico_mask != 0;
    const bool pico_busy = pico_online && in.phys_user_active;
    const bool waiting_in_hands = source_ == ControllerSource::Hand;
    bool available = false, tracked = false, ready_intent = false, prewake = false;
    for (size_t i = 0; i < hands_.size(); ++i) {
        const auto& sample = in.hands[i];
        auto& history = hands_[i];
        if (!sample.available) {
            history = {};
            continue;
        }
        if (history.serial != sample.serial) {
            history = {std::string(sample.serial)};
        }
        const bool intent_edge = (sample.intent_mask & ~history.intent_mask) != 0;
        history.intent_mask = sample.intent_mask;
        available = true;
        tracked |= sample.tracking_valid;
        if (pico_busy) {
            history.pending_since_ms.reset();
        } else if ((waiting_in_hands && sample.hand_switch.pickup_ready) ||
                   (pico_online && source_ == ControllerSource::Pico && in.now_ms > pico_since_ms_ && intent_edge)) {
            history.pending_since_ms = in.now_ms;
            prewake = true;
        }
        // Contact alone wakes optics, but never grants a lease.
        if (waiting_in_hands && sample.hand_switch.trackpad_touched) prewake = true;
        const auto pending_ms = waiting_in_hands ? kHandPickupPendingMs : kPendingIntentMs;
        if (history.pending_since_ms && in.now_ms - *history.pending_since_ms >= pending_ms)
            history.pending_since_ms.reset();
        ready_intent |= sample.tracking_valid && history.pending_since_ms.has_value();
    }

    if (pico_busy) return choose(ControllerSource::Pico, "phys_user_active");
    if (waiting_in_hands) {
        const auto wanted = hand_policy_.Evaluate(in.now_ms, in.hands, knuckles_putdown_ms_);
        if (wanted != ControllerSource::Knuckles) {
            for (auto& hand : hands_) hand.pending_since_ms.reset();
        } else if (in.alignment_locked && ready_intent) {
            return choose(ControllerSource::Knuckles, "knuckles_pickup");
        }
        return choose(ControllerSource::Hand, "knuckles_putdown", prewake);
    }

    const auto fallback = pico_online ? ControllerSource::Pico : ControllerSource::None;
    if (!available) return choose(fallback, "knuckles_offline");
    if (!in.alignment_locked) return choose(fallback, "alignment_unavailable", prewake);
    if (source_ == ControllerSource::Knuckles && auto_release_for_hand_tracking_) {
        if (!in.knuckles_streaming) hand_policy_ = {};
        else if (hand_policy_.Evaluate(in.now_ms, in.hands, knuckles_putdown_ms_) == ControllerSource::Hand)
            return choose(ControllerSource::Hand, "knuckles_putdown");
    }
    if (tracked) {
        tracking_loss_since_ms_.reset();
        if (source_ == ControllerSource::Knuckles) {
            return choose(source_, "knuckles_tracking");
        }
        if (!pico_online) return choose(ControllerSource::Knuckles, "no_physical_controller");
        if (ready_intent) return choose(ControllerSource::Knuckles, "knuckles_intent");
    } else if (source_ == ControllerSource::Knuckles) {
        if (!tracking_loss_since_ms_) tracking_loss_since_ms_ = in.now_ms;
        if (in.now_ms - *tracking_loss_since_ms_ < kTrackingLossGraceMs)
            return choose(source_, "tracking_grace");
        return choose(fallback, "knuckles_tracking_lost");
    }
    return choose(fallback, pico_online ? "await_knuckles_intent" : "await_knuckles_tracking", prewake);
}

PowerManager::PowerManager(const BridgeConfig& cfg) {
    UpdateConfig(cfg);
}

void PowerManager::UpdateConfig(const BridgeConfig& cfg) {
    cfg_ = cfg;
    keep_on_set_.clear();
    body_tracker_set_.clear();
    if (!cfg_.head_tracker_serial.empty()) keep_on_set_.insert(cfg_.head_tracker_serial);
    for (const auto& s : cfg_.keep_on_serials) keep_on_set_.insert(s);
    for (const auto& s : cfg_.body_tracker_serials) body_tracker_set_.insert(s);
}

bool PowerManager::IsKeepOnSerial(const std::string& serial) const {
    return keep_on_set_.count(serial) > 0;
}

bool PowerManager::IsExplicitBodyTracker(const std::string& serial) const {
    return body_tracker_set_.count(serial) > 0;
}

double PowerManager::NoPoseSeconds(double now_sec) const {
    return no_pose_since_sec_ ? now_sec - *no_pose_since_sec_ : 0.0;
}

double PowerManager::BaseStationGraceRemaining(double now_sec) const {
    return bs_state_ == BaseStationState::GraceCountdown && grace_start_sec_
        ? std::max(0.0, cfg_.bs_sleep_grace_sec - (now_sec - *grace_start_sec_)) : 0.0;
}

PowerActions PowerManager::Evaluate(const PowerInputs& in) {
    PowerActions act{};

    if (!in.headset_reachable || in.hmd_pose_valid) {
        no_pose_since_sec_.reset();
    } else if (!no_pose_since_sec_) {
        no_pose_since_sec_ = in.now_sec;
    }
    const bool sustained_no_pose = no_pose_since_sec_ &&
        NoPoseSeconds(in.now_sec) >= cfg_.no_pose_grace_sec;
    if (!in.headset_reachable || sustained_no_pose) hmd_session_has_pose_ = false;
    else if (in.hmd_pose_valid) hmd_session_has_pose_ = true;
    // In a worn hands session, let the bases sleep but keep input and the HMD
    // reference tracker available for touch-to-wake and reacquisition.
    const bool keep_pickup_devices = in.hand_tracking_active && hmd_session_has_pose_;

    const bool steamvr_active = in.steamvr_running || in.steamvr_launching;
    if (in.steamvr_running) {
        seen_real_steamvr_session_ = true;
    }

    // Detect SteamVR full exit transition: arm selective body-tracker power-off window ONLY
    // if a real vrserver.exe session actually ran (never on a transient vrstartup.exe abort!).
    if (prev_steamvr_running_ && !steamvr_active) {
        if (seen_real_steamvr_session_ && cfg_.power_off_body_trackers_on_steamvr_exit) {
            pending_post_steamvr_body_off_ = true;
            post_steamvr_body_off_deadline_ = in.now_sec + 15.0;
        }
        seen_real_steamvr_session_ = false;
    }
    prev_steamvr_running_ = steamvr_active;

    // 1. While SteamVR (or its launcher/monitor) is running:
    //    - Pause native virtual controllers to avoid duplicate SteamVR inputs.
    //    - Hold base-station ref-count awake!
    if (steamvr_active) {
        pending_post_steamvr_body_off_ = false;
        head_tracker_powered_off_for_sleep_ = false;
        grace_start_sec_.reset();
        sleep_sync_.reset();
        controller_activity_sec_.clear();
        previous_wake_activity_.clear();
        act.want_pico_bridge_active = false;
        act.bs_reason = "steamvr_handoff";
        if (bs_state_ == BaseStationState::UnknownAsleep) {
            if (cfg_.enable_ble_power && (in.now_sec - last_wake_send_sec_ >= 15.0)) {
                act.wake_base_stations = true;
                last_wake_send_sec_ = in.now_sec;
            }
            bs_state_ = BaseStationState::Awake;
        } else {
            bs_state_ = BaseStationState::Awake;
        }
        return act;
    }

    // 2. Post-SteamVR-exit selective body-tracker PowerOff:
    //    Power off all connected body trackers (non-allowlisted trackers) while keeping
    //    the head tracker + Knuckles ON so user seamlessly resumes PICO OS control.
    if (pending_post_steamvr_body_off_) {
        if (in.now_sec > post_steamvr_body_off_deadline_) {
            pending_post_steamvr_body_off_ = false;
        } else {
            for (const auto& d : in.devices) {
                if (!d.connected || d.charging) continue;
                if (IsKeepOnSerial(d.serial)) continue;
                bool is_body = IsExplicitBodyTracker(d.serial) ||
                               (cfg_.auto_power_off_unknown_trackers_on_exit && d.is_tracker && !d.is_controller);
                if (is_body) {
                    act.power_off_devices.push_back({d.serial, "steamvr_handoff"});
                }
            }
        }
    }

    // 3. Track each controller's idle deadline even while the bridge or base stations are off.
    auto live_controller = [](const PowerDeviceSnapshot& d) {
        return d.connected && d.is_controller && !d.charging;
    };
    const auto wake_device = [&](const PowerDeviceSnapshot& d) {
        return live_controller(d) || (d.connected && !d.charging && d.is_tracker &&
                                     d.serial == cfg_.head_tracker_serial);
    };
    if (sleep_sync_) {
        std::erase_if(sleep_sync_->targets, [&](const auto& serial) {
            return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
                return d.serial == serial && wake_device(d);
            });
        });
    }
    std::erase_if(controller_activity_sec_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return live_controller(d) && d.serial == entry.first;
        });
    });
    std::erase_if(previous_wake_activity_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return wake_device(d) && d.serial == entry.first;
        });
    });
    bool any_active_knuckles = false;
    bool any_nonidle_knuckles = false;
    bool any_optical_tracking = false;
    bool wake_intent = false;
    for (const auto& d : in.devices) {
        if (!d.connected) continue;
        if (wake_device(d)) {
            auto [prev, newly_online] = previous_wake_activity_.try_emplace(d.serial, false);
            wake_intent |= newly_online || (d.any_button_or_motion && !prev->second);
            prev->second = d.any_button_or_motion;
        }
        if (live_controller(d)) {
            any_active_knuckles = true;
            auto activity = controller_activity_sec_.try_emplace(d.serial, in.now_sec).first;
            if (d.any_button_or_motion || d.controller_held) activity->second = in.now_sec;
            if (cfg_.controller_idle_off_sec > 0 &&
                !keep_pickup_devices &&
                in.now_sec - activity->second >= cfg_.controller_idle_off_sec) {
                // The sleep cycle already owns this device's shutdown and single retry.
                if (!sleep_sync_ || !sleep_sync_->targets.contains(d.serial)) {
                    act.power_off_devices.push_back({d.serial, "controller_idle"});
                }
            } else {
                any_nonidle_knuckles = true;
            }
        }
        if (d.tracking_valid) any_optical_tracking = true;
    }

    const bool pico_needs_lh = any_nonidle_knuckles && hmd_session_has_pose_ &&
                              !in.phys_pico_controllers_active && !in.hand_tracking_active;

    act.want_pico_bridge_active = pico_needs_lh;

    if (pico_needs_lh) {
        act.bs_reason = "pico_active";
        grace_start_sec_.reset();
        sleep_sync_.reset();
        head_tracker_powered_off_for_sleep_ = false;
        if (bs_state_ == BaseStationState::UnknownAsleep) {
            // Wake base stations immediately on demand!
            if (cfg_.enable_ble_power) {
                act.wake_base_stations = true;
                last_wake_send_sec_ = in.now_sec;
            }
            bs_state_ = BaseStationState::Awake;
        } else if (bs_state_ == BaseStationState::GraceCountdown) {
            // User resumed before grace timer expired: cancel sleep!
            bs_state_ = BaseStationState::Awake;
        } else if (!any_optical_tracking && cfg_.enable_ble_power && (in.now_sec - last_wake_send_sec_ >= 30.0)) {
            // Retry wake if BS didn't catch the first BLE write.
            act.wake_base_stations = true;
            act.bs_reason = "no_optical_tracking";
            last_wake_send_sec_ = in.now_sec;
        }
        return act;
    }

    // Before wearing the headset, an online/activity edge starts a bounded
    // grace period. A held button or a device left online cannot renew it.
    const bool prewear_grace = bs_state_ == BaseStationState::GraceCountdown && grace_reason_ == "prewear_input";
    const bool prewear_wake = wake_intent && !hmd_session_has_pose_ && !in.phys_pico_controllers_active &&
                             (bs_state_ == BaseStationState::UnknownAsleep || prewear_grace);
    if (prewear_wake || (in.knuckles_prewake_requested && bs_state_ != BaseStationState::Awake)) {
        if (bs_state_ == BaseStationState::UnknownAsleep && cfg_.enable_ble_power) {
            act.wake_base_stations = true;
            last_wake_send_sec_ = in.now_sec;
        }
        bs_state_ = BaseStationState::GraceCountdown;
        sleep_sync_.reset();
        grace_reason_ = "prewear_input";
        grace_start_sec_ = in.now_sec;
        head_tracker_powered_off_for_sleep_ = false;
    }

    // 4. Neither SteamVR nor PICO native needs Lighthouse:
    //    Start the base-station and head-tracker deadlines together.
    if (bs_state_ == BaseStationState::Awake) {
        bs_state_ = BaseStationState::GraceCountdown;
        grace_start_sec_ = in.now_sec;
        if (!in.headset_reachable) grace_reason_ = "headset_offline";
        else if (in.phys_pico_controllers_active) grace_reason_ = "physical_pico";
        else if (sustained_no_pose) grace_reason_ = "sustained_no_pose";
        else if (in.hand_tracking_active) grace_reason_ = "hand_tracking";
        else if (any_active_knuckles) grace_reason_ = "controller_idle";
        else grace_reason_ = "controllers_offline";
    }

    if (grace_start_sec_) {
        act.bs_reason = grace_reason_;
        const double elapsed = in.now_sec - *grace_start_sec_;
        if (bs_state_ == BaseStationState::GraceCountdown &&
            elapsed >= static_cast<double>(cfg_.bs_sleep_grace_sec)) {
            if (cfg_.enable_ble_power) {
                act.sleep_base_stations = true;
                sleep_sync_ = SleepSync{in.now_sec, {}};
                for (const auto& d : in.devices) {
                    if (keep_pickup_devices || !wake_device(d)) continue;
                    sleep_sync_->targets.insert(d.serial);
                    const auto pending = std::find_if(act.power_off_devices.begin(), act.power_off_devices.end(),
                                                      [&](const auto& req) { return req.serial == d.serial; });
                    if (pending != act.power_off_devices.end()) pending->reason = "bs_sleep_sync";
                    else act.power_off_devices.push_back({d.serial, "bs_sleep_sync"});
                }
                head_tracker_powered_off_for_sleep_ = !keep_pickup_devices;
            }
            bs_state_ = BaseStationState::UnknownAsleep;
        }

        if (!keep_pickup_devices && !head_tracker_powered_off_for_sleep_ &&
            elapsed >= static_cast<double>(cfg_.head_tracker_idle_off_sec)) {
            for (const auto& d : in.devices) {
                if (d.connected && !d.charging && d.serial == cfg_.head_tracker_serial) {
                    act.power_off_devices.push_back({d.serial, "head_tracker_idle"});
                }
            }
            head_tracker_powered_off_for_sleep_ = true;
        }
    }

    if (sleep_sync_ && !sleep_sync_->retry_sent && in.now_sec - sleep_sync_->started_sec >= kPowerOffRetrySec) {
        for (const auto& serial : sleep_sync_->targets) {
            act.power_off_devices.push_back({serial, "bs_sleep_sync", true});
        }
        sleep_sync_->retry_sent = true;
    }

    return act;
}

} // namespace pib
