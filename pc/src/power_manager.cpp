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

void ControllerArbiter::UpdateConfig(const BridgeConfig& cfg) {
    auto_release_for_hand_tracking_ = cfg.auto_release_for_hand_tracking;
    knuckles_putdown_ms_ = cfg.knuckles_putdown_sec * 1000.0;
}

ArbitrationDecision ControllerArbiter::Evaluate(const ArbitrationInputs& in) {
    constexpr uint64_t kTrackingLossGraceMs = 300;
    constexpr uint64_t kPendingIntentMs = 10'000; // Bounded wait for optics/alignment after a prewake.
    constexpr uint64_t kHandPickupPendingMs = 30'000; // Allow a cold base station to spin up.
    const auto choose = [&](ControllerSource next, const char* reason, bool prewake = false) {
        if (next != source_) {
            if (next == ControllerSource::Pico) pico_since_ms_ = in.now_ms;
            for (auto& h : hands_) {
                h.pending_since_ms.reset();
                h.button_intent = false;
            }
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
    const bool allow_hand_release = auto_release_for_hand_tracking_ && in.headset_hand_tracking_enabled;
    const bool waiting_in_hands = source_ == ControllerSource::Hand && allow_hand_release;
    if (source_ == ControllerSource::Hand && !allow_hand_release) {
        hand_policy_ = {};
    }
    bool available = false, tracked = false, ready_intent = false, ready_button_intent = false, prewake = false;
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
        const uint16_t new_edges = sample.intent_mask & ~history.intent_mask;
        const bool intent_edge = new_edges != 0;
        const bool button_intent_edge = (new_edges & 0x0FFFu) != 0; // deliberate button/trigger/stick, not bare motion
        history.intent_mask = sample.intent_mask;
        available = true;
        tracked |= sample.tracking_valid;
        if (pico_busy) {
            history.pending_since_ms.reset();
            history.button_intent = false;
        } else if ((waiting_in_hands && (sample.hand_switch.pickup_ready || button_intent_edge)) ||
                   (pico_online && source_ == ControllerSource::Pico && in.now_ms > pico_since_ms_ && intent_edge)) {
            history.pending_since_ms = in.now_ms;
            if (waiting_in_hands && button_intent_edge) history.button_intent = true;
            prewake = true;
        }
        // Contact alone wakes optics, but never grants a lease.
        if (waiting_in_hands && sample.hand_switch.trackpad_touched) prewake = true;
        const auto pending_ms = waiting_in_hands ? kHandPickupPendingMs : kPendingIntentMs;
        if (history.pending_since_ms && in.now_ms - *history.pending_since_ms >= pending_ms) {
            history.pending_since_ms.reset();
            history.button_intent = false;
        }
        ready_intent |= sample.tracking_valid && history.pending_since_ms.has_value();
        ready_button_intent |= sample.tracking_valid && history.pending_since_ms.has_value() && history.button_intent;
    }

    if (pico_busy) return choose(ControllerSource::Pico, "phys_user_active");
    if (waiting_in_hands) {
        if (in.alignment_locked && ready_button_intent) {
            hand_policy_ = {};
            return choose(ControllerSource::Knuckles, "knuckles_intent");
        }
        const auto wanted = hand_policy_.Evaluate(in.now_ms, in.hands, knuckles_putdown_ms_);
        if (wanted != ControllerSource::Knuckles) {
            for (auto& hand : hands_) {
                if (!hand.button_intent) hand.pending_since_ms.reset();
            }
        } else if (in.alignment_locked && ready_intent) {
            return choose(ControllerSource::Knuckles, "knuckles_pickup");
        }
        return choose(ControllerSource::Hand, "knuckles_putdown", prewake);
    }

    const auto fallback = pico_online ? ControllerSource::Pico : ControllerSource::None;
    if (!available) return choose(fallback, "knuckles_offline");
    if (!in.alignment_locked) return choose(fallback, "alignment_unavailable", prewake);
    if (source_ == ControllerSource::Knuckles && allow_hand_release) {
        if (!in.knuckles_streaming) hand_policy_ = {};
        else if (hand_policy_.Evaluate(in.now_ms, in.hands, knuckles_putdown_ms_) == ControllerSource::Hand)
            return choose(ControllerSource::Hand, "knuckles_putdown");
    } else if (source_ == ControllerSource::Knuckles) {
        hand_policy_ = {};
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
    if (!cfg_.power_off_body_trackers_on_steamvr_exit) {
        pending_post_steamvr_body_off_ = false;
        post_steamvr_body_off_deadline_ = 0.0;
    }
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

void PowerManager::ReportPowerOffRejected(const std::string& serial, double now_sec) {
    constexpr int kMaxRejectedRetries = 3;
    auto refund = [&](std::map<std::string, IdleOffState>& table) {
        auto it = table.find(serial);
        if (it != table.end() && it->second.attempts > 0 && it->second.rejected < kMaxRejectedRetries) {
            --it->second.attempts;
            ++it->second.rejected;
            it->second.last_sent_sec = now_sec - kPowerOffRetrySec + 2.0;
        }
    };
    refund(controller_idle_off_state_);
    refund(tracker_idle_off_state_);
    if (sleep_sync_) {
        auto it = sleep_sync_->targets.find(serial);
        if (it != sleep_sync_->targets.end() && it->second.rejected < kMaxRejectedRetries) {
            ++it->second.rejected;
            it->second.retry_sent = false;
            it->second.next_retry_sec = now_sec + 2.0;
        }
    }
}

PowerActions PowerManager::Evaluate(const PowerInputs& in) {
    constexpr double kPostChargeWakeSuppressSec = 10.0;
    constexpr double kPostChargeMotionSuppressSec = 3.0;
    constexpr double kOpticalWakeSyncSec = 1.5;
    constexpr double kOpticalWakeCooldownSec = 15.0;
    constexpr double kExternalSyncCooldownSec = 20.0;
    constexpr double kNoOpticalRetryGraceSec = 3.0;
    constexpr int kMaxIdleOffAttempts = 2;

    const bool ble_active = cfg_.enable_ble_power && in.ble_power_available;
    PowerActions act{};

    // Track recent charging timestamps on every tick (including during SteamVR)
    // so finishing a charge or unplugging a cable never looks like a cold power-on
    // or steals PICO OS focus while the user is wearing the headset.
    for (const auto& d : in.devices) {
        if (!d.connected) continue;
        if (d.charging) {
            last_charging_sec_[d.serial] = in.now_sec;
            post_charge_idle_serials_.erase(d.serial);
        } else {
            const auto chg_it = last_charging_sec_.find(d.serial);
            const bool recently_charging = chg_it != last_charging_sec_.end() &&
                                           in.now_sec >= chg_it->second &&
                                           in.now_sec - chg_it->second <= kPostChargeWakeSuppressSec;
            const bool post_unplug_settle = chg_it != last_charging_sec_.end() &&
                                            in.now_sec >= chg_it->second &&
                                            in.now_sec - chg_it->second <= kPostChargeMotionSuppressSec;
            if (recently_charging && d.is_controller && !d.any_button_or_motion && !d.controller_held) {
                post_charge_idle_serials_.insert(d.serial);
            } else if (d.is_controller && (d.controller_held || (d.any_button_or_motion && !post_unplug_settle))) {
                post_charge_idle_serials_.erase(d.serial);
                last_charging_sec_.erase(d.serial);
            }
        }
    }
    std::erase_if(last_charging_sec_, [&](const auto& entry) {
        return in.now_sec < entry.second || in.now_sec - entry.second > kPostChargeWakeSuppressSec;
    });
    std::erase_if(post_charge_idle_serials_, [&](const auto& serial) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return d.connected && !d.charging && d.is_controller && d.serial == serial;
        });
    });

    // Apply explicit manual BLE requests/completions and one-shot external V2 BLE readback.
    if (in.manual_ble_sleep) {
        bs_state_ = BaseStationState::UnknownAsleep;
        grace_start_sec_.reset();
        sleep_sync_.reset();
        last_sleep_send_sec_ = in.now_sec;
        optical_light_since_sec_.reset();
        manual_sleep_hold_ = true;
        manual_sleep_ble_pending_ = ble_active;
        act.bs_reason = "manual_sleep";
    } else if (in.manual_ble_wake) {
        bs_state_ = BaseStationState::Awake;
        grace_start_sec_.reset();
        sleep_sync_.reset();
        last_wake_send_sec_ = in.now_sec;
        manual_sleep_hold_ = false;
        manual_sleep_ble_pending_ = false;
        act.bs_reason = "manual_wake";
    } else if (ble_active && in.observed_bs_power == ObservedBaseStationPower::Asleep &&
               bs_state_ != BaseStationState::UnknownAsleep &&
               in.now_sec - last_wake_send_sec_ >= kExternalSyncCooldownSec) {
        bs_state_ = BaseStationState::UnknownAsleep;
        grace_start_sec_.reset();
        sleep_sync_.reset();
        optical_light_since_sec_.reset();
        act.bs_reason = "external_ble_sleep";
    } else if (ble_active && in.observed_bs_power == ObservedBaseStationPower::Awake &&
               bs_state_ == BaseStationState::UnknownAsleep &&
               !manual_sleep_ble_pending_ &&
               in.now_sec - last_sleep_send_sec_ >= kExternalSyncCooldownSec) {
        bs_state_ = BaseStationState::Awake;
        act.bs_reason = "external_ble_wake";
    }
    if (in.manual_ble_sleep_completed && !in.manual_ble_wake) {
        manual_sleep_ble_pending_ = false;
        if (bs_state_ == BaseStationState::UnknownAsleep || manual_sleep_hold_) {
            last_sleep_send_sec_ = in.now_sec;
            optical_light_since_sec_.reset();
        }
    }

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
            post_steamvr_body_off_deadline_ = in.now_sec + 25.0;
        }
        seen_real_steamvr_session_ = false;
        // Preserve an in-flight manual BLE sleep hold across SteamVR exit until BLE completes or Wake arrives.
        if (!manual_sleep_ble_pending_) {
            manual_sleep_hold_ = false;
        }
    }
    prev_steamvr_running_ = steamvr_active;

    // 1. While SteamVR (or its launcher/monitor) is running:
    //    - Pause native virtual controllers to avoid duplicate SteamVR inputs.
    //    - Hold base-station ref-count awake (unless user explicitly clicked Sleep)!
    if (steamvr_active) {
        pending_post_steamvr_body_off_ = false;
        grace_start_sec_.reset();
        sleep_sync_.reset();
        controller_activity_sec_.clear();
        controller_idle_off_state_.clear();
        tracker_activity_sec_.clear();
        tracker_idle_off_state_.clear();
        previous_wake_activity_.clear();
        optical_light_since_sec_.reset();
        pico_needs_lh_since_sec_.reset();
        act.want_pico_bridge_active = false;
        act.bs_reason = manual_sleep_hold_ ? "manual_sleep" : "steamvr_handoff";
        if (ble_active && !manual_sleep_hold_) {
            if (bs_state_ == BaseStationState::UnknownAsleep) {
                if (in.now_sec - last_wake_send_sec_ >= 15.0) {
                    act.wake_base_stations = true;
                    last_wake_send_sec_ = in.now_sec;
                }
                bs_state_ = BaseStationState::Awake;
            } else {
                bs_state_ = BaseStationState::Awake;
            }
        }
        return act;
    }

    auto live_controller = [](const PowerDeviceSnapshot& d) {
        return d.connected && d.is_controller && !d.charging;
    };
    auto live_tracker = [](const PowerDeviceSnapshot& d) {
        return d.connected && d.is_tracker && !d.is_controller && !d.charging;
    };
    auto live_lighthouse_device = [&](const PowerDeviceSnapshot& d) {
        return live_controller(d) || live_tracker(d);
    };
    const auto wake_device = [&](const PowerDeviceSnapshot& d) {
        return live_controller(d) || (live_tracker(d) && d.serial == cfg_.head_tracker_serial);
    };

    // Manual base-station sleep powers off all running non-charging Lighthouse devices
    // (controllers, head tracker, and body trackers) immediately, with a per-device retry if needed.
    if (in.manual_ble_sleep) {
        SleepSync manual_sync{{}, "manual_bs_sleep"};
        for (const auto& d : in.devices) {
            if (!live_lighthouse_device(d)) continue;
            manual_sync.targets[d.serial] = SleepTarget{in.now_sec + kPowerOffRetrySec, 0.0, false, 0};
            act.power_off_devices.push_back({d.serial, "manual_bs_sleep"});
        }
        if (!manual_sync.targets.empty()) sleep_sync_ = std::move(manual_sync);
    }

    // 2. Post-SteamVR-exit selective body-tracker PowerOff:
    //    Power off all connected body trackers (non-allowlisted trackers) while keeping
    //    the head tracker + Knuckles ON so user seamlessly resumes PICO OS control.
    //    If head_tracker_serial is unconfigured, only power off explicit body_tracker_serials.
    if (pending_post_steamvr_body_off_ && cfg_.power_off_body_trackers_on_steamvr_exit) {
        if (in.now_sec > post_steamvr_body_off_deadline_) {
            pending_post_steamvr_body_off_ = false;
        } else {
            for (const auto& d : in.devices) {
                if (!live_tracker(d)) continue;
                if (IsKeepOnSerial(d.serial)) continue;
                if (sleep_sync_ && sleep_sync_->targets.contains(d.serial)) continue;
                const bool unknown_allowed = cfg_.auto_power_off_unknown_trackers_on_exit &&
                                             !cfg_.head_tracker_serial.empty();
                bool is_body = IsExplicitBodyTracker(d.serial) || unknown_allowed;
                if (is_body) {
                    act.power_off_devices.push_back({d.serial, "steamvr_handoff"});
                }
            }
        }
    } else if (pending_post_steamvr_body_off_) {
        pending_post_steamvr_body_off_ = false;
    }

    // 3. Track each controller's and tracker's idle deadline independently of base station state.
    if (sleep_sync_) {
        const bool manual_sync = sleep_sync_->reason == "manual_bs_sleep";
        std::erase_if(sleep_sync_->targets, [&](const auto& entry) {
            if (manual_sync && entry.second.retry_sent && in.now_sec >= entry.second.retry_sent_sec + 5.0) {
                return true;
            }
            return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
                return d.serial == entry.first && live_lighthouse_device(d);
            });
        });
        if (sleep_sync_->targets.empty()) sleep_sync_.reset();
    }
    std::erase_if(controller_activity_sec_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return live_controller(d) && d.serial == entry.first;
        });
    });
    std::erase_if(controller_idle_off_state_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return live_controller(d) && d.serial == entry.first;
        });
    });
    std::erase_if(tracker_activity_sec_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return live_tracker(d) && d.serial == entry.first;
        });
    });
    std::erase_if(tracker_idle_off_state_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return live_tracker(d) && d.serial == entry.first;
        });
    });
    std::erase_if(previous_wake_activity_, [&](const auto& entry) {
        return std::none_of(in.devices.begin(), in.devices.end(), [&](const auto& d) {
            return wake_device(d) && d.serial == entry.first;
        });
    });
    bool any_active_knuckles = false;
    bool any_nonidle_knuckles = false;
    bool any_optical_light = false;
    bool wake_intent = false;
    for (const auto& d : in.devices) {
        if (!d.connected) continue;
        if (wake_device(d)) {
            const auto chg_it = last_charging_sec_.find(d.serial);
            const bool recently_charging = chg_it != last_charging_sec_.end() &&
                                           in.now_sec >= chg_it->second &&
                                           in.now_sec - chg_it->second <= kPostChargeWakeSuppressSec;
            const bool post_unplug_settle = chg_it != last_charging_sec_.end() &&
                                            in.now_sec >= chg_it->second &&
                                            in.now_sec - chg_it->second <= kPostChargeMotionSuppressSec;
            auto [prev, newly_online] = previous_wake_activity_.try_emplace(d.serial, d.any_button_or_motion);
            const bool cold_online_wake = newly_online && !recently_charging;
            const bool activity_edge_wake = !newly_online && d.any_button_or_motion && !prev->second && !post_unplug_settle;
            const auto sync_it = sleep_sync_ ? sleep_sync_->targets.find(d.serial) : std::map<std::string, SleepTarget>::iterator{};
            const bool shutting_down = manual_sleep_hold_ && sleep_sync_ && sync_it != sleep_sync_->targets.end() &&
                                       (!sync_it->second.retry_sent || in.now_sec < sync_it->second.retry_sent_sec + 5.0);
            if (!shutting_down) wake_intent |= cold_online_wake || activity_edge_wake;
            prev->second = d.any_button_or_motion;
        }
        if (live_controller(d)) {
            any_active_knuckles = true;
            auto activity = controller_activity_sec_.try_emplace(d.serial, in.now_sec).first;
            if (d.any_button_or_motion || d.controller_held) {
                activity->second = in.now_sec;
                controller_idle_off_state_.erase(d.serial);
            }
            if (cfg_.controller_idle_off_sec > 0 &&
                !keep_pickup_devices &&
                in.now_sec - activity->second >= cfg_.controller_idle_off_sec) {
                // The sleep cycle already owns this device's shutdown and single retry.
                if (!sleep_sync_ || !sleep_sync_->targets.contains(d.serial)) {
                    auto& st = controller_idle_off_state_[d.serial];
                    if (st.attempts < kMaxIdleOffAttempts && in.now_sec - st.last_sent_sec >= kPowerOffRetrySec) {
                        st.last_sent_sec = in.now_sec;
                        ++st.attempts;
                        act.power_off_devices.push_back({d.serial, "controller_idle", st.attempts > 1});
                    }
                }
            } else if (!post_charge_idle_serials_.contains(d.serial)) {
                any_nonidle_knuckles = true;
            }
        }
        if (d.optical_light_seen) any_optical_light = true;
    }

    const bool any_sync_draining = sleep_sync_ && std::any_of(
        sleep_sync_->targets.begin(), sleep_sync_->targets.end(),
        [&](const auto& entry) { return !entry.second.retry_sent || in.now_sec < entry.second.retry_sent_sec + 5.0; });
    const bool manual_sleep_draining = manual_sleep_hold_ && (manual_sleep_ble_pending_ || any_sync_draining);
    const bool raw_pico_needs_lh = any_nonidle_knuckles && hmd_session_has_pose_ &&
                                   !in.phys_pico_controllers_active && !in.hand_tracking_active;
    if (!manual_sleep_draining && (!raw_pico_needs_lh || wake_intent)) {
        manual_sleep_hold_ = false;
    }
    const bool pico_needs_lh = raw_pico_needs_lh && !manual_sleep_hold_;

    // One-way optical wake sync (covers HTC V1 & Valve V2 when bases are woken externally).
    // Never infer sleep from optical darkness: putting devices in a case/shelf only proves occlusion.
    if (ble_active && any_optical_light && !manual_sleep_ble_pending_) {
        if (!optical_light_since_sec_) optical_light_since_sec_ = in.now_sec;
        if (bs_state_ == BaseStationState::UnknownAsleep &&
            in.now_sec - *optical_light_since_sec_ >= kOpticalWakeSyncSec &&
            in.now_sec - last_sleep_send_sec_ >= kOpticalWakeCooldownSec) {
            bs_state_ = BaseStationState::Awake;
            manual_sleep_hold_ = false;
            act.bs_reason = "external_optical_wake";
        }
    } else {
        optical_light_since_sec_.reset();
    }

    act.want_pico_bridge_active = pico_needs_lh;

    auto evaluate_tracker_idle = [&](bool head_exempt) {
        for (const auto& d : in.devices) {
            if (!live_tracker(d)) continue;
            const bool is_head = !cfg_.head_tracker_serial.empty() && d.serial == cfg_.head_tracker_serial;
            const bool unknown_allowed = cfg_.auto_power_off_unknown_trackers_on_exit && !cfg_.head_tracker_serial.empty();
            const bool is_body = !is_head && !IsKeepOnSerial(d.serial) &&
                                 (IsExplicitBodyTracker(d.serial) || unknown_allowed);
            if (!is_head && !is_body) continue;
            if (is_head && head_exempt) {
                tracker_activity_sec_[d.serial] = in.now_sec;
                tracker_idle_off_state_.erase(d.serial);
                continue;
            }
            auto activity = tracker_activity_sec_.try_emplace(d.serial, in.now_sec).first;
            if (d.any_button_or_motion) {
                activity->second = in.now_sec;
                tracker_idle_off_state_.erase(d.serial);
                continue;
            }
            const int timeout_sec = is_head ? cfg_.head_tracker_idle_off_sec : cfg_.body_tracker_idle_off_sec;
            if (timeout_sec <= 0 || in.now_sec - activity->second < static_cast<double>(timeout_sec)) continue;
            if (sleep_sync_ && sleep_sync_->targets.contains(d.serial)) continue;
            const bool already_queued = std::any_of(act.power_off_devices.begin(), act.power_off_devices.end(),
                                                    [&](const auto& req) { return req.serial == d.serial; });
            if (already_queued) continue;
            auto& st = tracker_idle_off_state_[d.serial];
            const int max_attempts = is_head ? 1 : kMaxIdleOffAttempts;
            if (st.attempts < max_attempts && in.now_sec - st.last_sent_sec >= kPowerOffRetrySec) {
                st.last_sent_sec = in.now_sec;
                ++st.attempts;
                act.power_off_devices.push_back({d.serial, is_head ? "head_tracker_idle" : "body_tracker_idle", st.attempts > 1});
            }
        }
    };

    if (pico_needs_lh) {
        if (!pico_needs_lh_since_sec_) pico_needs_lh_since_sec_ = in.now_sec;
        act.bs_reason = manual_sleep_hold_ ? "manual_sleep" : "pico_active";
        grace_start_sec_.reset();
        sleep_sync_.reset();
        if (ble_active && !manual_sleep_hold_) {
            if (bs_state_ == BaseStationState::UnknownAsleep) {
                act.wake_base_stations = true;
                last_wake_send_sec_ = in.now_sec;
                bs_state_ = BaseStationState::Awake;
            } else if (bs_state_ == BaseStationState::GraceCountdown) {
                bs_state_ = BaseStationState::Awake;
            } else if (!any_optical_light &&
                       in.now_sec - *pico_needs_lh_since_sec_ >= kNoOpticalRetryGraceSec &&
                       in.now_sec - last_wake_send_sec_ >= 30.0) {
                // Retry wake if BS didn't catch the first BLE write (after brief optical lock grace).
                act.wake_base_stations = true;
                act.bs_reason = "no_optical_tracking";
                last_wake_send_sec_ = in.now_sec;
            }
        }
        // Body trackers still auto-power-off if left idle outside SteamVR; head tracker stays exempted.
        evaluate_tracker_idle(/*head_exempt=*/true);
        return act;
    }
    pico_needs_lh_since_sec_.reset();

    // Before wearing the headset, an online/activity edge starts a bounded
    // grace period. A held button or a device left online cannot renew it.
    if (ble_active) {
        const bool prewear_grace = bs_state_ == BaseStationState::GraceCountdown && grace_reason_ == "prewear_input";
        const bool prewear_wake = !manual_sleep_hold_ && wake_intent && !hmd_session_has_pose_ && !in.phys_pico_controllers_active &&
                                 (bs_state_ == BaseStationState::UnknownAsleep || prewear_grace);
        if (prewear_wake || (!manual_sleep_hold_ && in.knuckles_prewake_requested && bs_state_ != BaseStationState::Awake)) {
            if (bs_state_ == BaseStationState::UnknownAsleep) {
                act.wake_base_stations = true;
                last_wake_send_sec_ = in.now_sec;
            }
            manual_sleep_hold_ = false;
            bs_state_ = BaseStationState::GraceCountdown;
            sleep_sync_.reset();
            grace_reason_ = "prewear_input";
            grace_start_sec_ = in.now_sec;
            if (!cfg_.head_tracker_serial.empty()) {
                tracker_activity_sec_[cfg_.head_tracker_serial] = in.now_sec;
                tracker_idle_off_state_.erase(cfg_.head_tracker_serial);
            }
        }

        // 4. Neither SteamVR nor PICO native needs Lighthouse:
        //    Start the base-station grace countdown if bases are currently awake.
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

        if (bs_state_ == BaseStationState::GraceCountdown && !grace_start_sec_) {
            grace_start_sec_ = in.now_sec;
            if (grace_reason_.empty()) grace_reason_ = "controllers_offline";
        }

        if (grace_start_sec_) {
            act.bs_reason = grace_reason_;
            const double elapsed = in.now_sec - *grace_start_sec_;
            if (bs_state_ == BaseStationState::GraceCountdown &&
                elapsed >= static_cast<double>(cfg_.bs_sleep_grace_sec)) {
                act.sleep_base_stations = true;
                last_sleep_send_sec_ = in.now_sec;
                sleep_sync_ = SleepSync{{}, "bs_sleep_sync"};
                for (const auto& d : in.devices) {
                    if (keep_pickup_devices || !wake_device(d)) continue;
                    sleep_sync_->targets[d.serial] = SleepTarget{in.now_sec + kPowerOffRetrySec, 0.0, false, 0};
                    const auto pending = std::find_if(act.power_off_devices.begin(), act.power_off_devices.end(),
                                                      [&](const auto& req) { return req.serial == d.serial; });
                    if (pending != act.power_off_devices.end()) pending->reason = "bs_sleep_sync";
                    else act.power_off_devices.push_back({d.serial, "bs_sleep_sync"});
                }
                bs_state_ = BaseStationState::UnknownAsleep;
                grace_start_sec_.reset();
            }
        }
    } else {
        if (bs_state_ == BaseStationState::GraceCountdown) {
            bs_state_ = BaseStationState::Awake;
        }
        grace_start_sec_.reset();
        if (sleep_sync_ && sleep_sync_->reason != "manual_bs_sleep") sleep_sync_.reset();
    }

    // 5. Independent per-tracker idle auto-off (works even when base stations are already asleep
    //    or BLE management is disabled, and after charging finishes).
    evaluate_tracker_idle(/*head_exempt=*/keep_pickup_devices);

    if (sleep_sync_) {
        for (auto& [serial, target] : sleep_sync_->targets) {
            if (!target.retry_sent && in.now_sec >= target.next_retry_sec) {
                act.power_off_devices.push_back({serial, sleep_sync_->reason, true});
                target.retry_sent = true;
                target.retry_sent_sec = in.now_sec;
            }
        }
    }

    return act;
}

} // namespace pib
