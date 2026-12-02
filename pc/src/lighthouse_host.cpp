#include "pib/lighthouse_host.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef PIB_WITH_LIBLH
#include "lh/session.hpp"
#endif

namespace pib {

namespace {

uint8_t MapBatteryPercentToPicoLevel(int pct) {
    if (pct <= 10) return 1;
    if (pct <= 30) return 2;
    if (pct <= 55) return 3;
    if (pct <= 80) return 4;
    return 5;
}

constexpr float kPadPress = 0.25f;
constexpr float kPadRelease = 0.20f;
constexpr float kGripPress = 0.15f;
constexpr float kGripRelease = 0.05f;
constexpr float kGripFullForce = 0.50f;
constexpr float kGripHeldMin = 0.965f;
constexpr uint64_t kSinglePressMs = 400;
constexpr uint64_t kLongPressMs = 450;
constexpr uint64_t kDoubleClickGapMs = 220;
constexpr uint64_t kButtonPulseMs = 100;

bool PressureDown(bool was_down, float force, float press, float release) {
    return was_down ? force > release : force >= press;
}

bool SustainedMotion(bool moving, double pose_sec, double duration_sec,
                     std::optional<double>& since, double& last_pose_sec) {
    if (!moving) {
        since.reset();
        return false;
    }
    // Don't bridge a pose gap or count repeated reads of one pose as sustained motion.
    if (!since || pose_sec < last_pose_sec || pose_sec - last_pose_sec > 0.100) since = pose_sec;
    last_pose_sec = pose_sec;
    return pose_sec - *since >= duration_sec;
}

void UpdateSystemClick(IndexHandInputState& state, bool down, uint64_t now_ms) {
    using Phase = IndexHandInputState::SystemPhase;
    auto& phase = state.system_phase;
    auto& edge_ms = state.system_edge_ms;
    if (phase == Phase::WaitSecond && now_ms - edge_ms >= kDoubleClickGapMs) {
        if (state.single_pending) state.menu_until_ms = now_ms + kButtonPulseMs;
        phase = Phase::Idle;
    }
    switch (phase) {
        case Phase::WaitRelease:
            if (!down) phase = Phase::Idle;
            break;
        case Phase::Idle:
            if (down) {
                phase = Phase::FirstDown;
                edge_ms = now_ms;
            }
            break;
        case Phase::FirstDown:
            if (!down) {
                const auto duration = now_ms - edge_ms;
                state.single_pending = duration < kSinglePressMs;
                phase = duration < kLongPressMs ? Phase::WaitSecond : Phase::Idle;
                edge_ms = now_ms;
            }
            break;
        case Phase::WaitSecond:
            if (down) {
                state.single_pending = false;
                phase = Phase::SecondDown;
                edge_ms = now_ms;
            }
            break;
        case Phase::SecondDown:
            if (!down) {
                if (now_ms - edge_ms < kLongPressMs) state.home_until_ms = now_ms + kButtonPulseMs;
                phase = Phase::Idle;
            }
            break;
    }
}

} // namespace

uint16_t ControllerPowerActivity::Update(const LighthouseControllerSample& sample, double pose_sec,
                                         bool optical_tracking) {
    if (!sample.connected || sample.charging) {
        motion_since_sec_.reset();
        return 0;
    }
    // Keep independent edges: pressing A while already squeezing Grip is new intent.
    uint16_t input = 0;
    const bool controls[] = {
        sample.system_click, sample.a_click, sample.b_click, sample.trigger_click, sample.thumbstick_click,
        sample.trigger > 0.15f, sample.grip_force > 0.15f, sample.trackpad_force >= kPadPress,
        sample.stick_x > 0.20f, sample.stick_x < -0.20f, sample.stick_y > 0.20f, sample.stick_y < -0.20f,
    };
    for (unsigned i = 0; i < 12; ++i) if (controls[i]) input |= 1u << i;
    const bool moving = sample.tracking_valid && optical_tracking &&
                        (sample.lin_vel.norm() > 0.08 || sample.ang_vel.norm() > 0.25);
    if (SustainedMotion(moving, pose_sec, 0.150, motion_since_sec_, last_pose_sec_)) input |= 1u << 12;
    return input;
}

ArbitrationHand ToArbitrationHand(const std::optional<LighthouseControllerSample>& hand) {
    return hand ? ArbitrationHand{hand->serial, hand->connected && !hand->charging,
                                  hand->optical_tracking_valid, hand->user_intent_mask, hand->hand_switch}
                : ArbitrationHand{};
}

HandSwitchActivity ControllerPowerActivity::UpdateHandSwitch(const LighthouseControllerSample& sample,
                                                            double /*pose_sec*/, bool optical_tracking) {
    HandSwitchActivity out{};
    if (!sample.connected || sample.charging) return out;
    const auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    out.trackpad_known = sample.trackpad_touch_known;
    out.trackpad_touched = out.trackpad_known && sample.trackpad_touch;
    out.pose_known = sample.tracking_valid && optical_tracking && finite(sample.lin_vel) && finite(sample.ang_vel);
    const double v2 = sample.lin_vel.dot(sample.lin_vel), w2 = sample.ang_vel.dot(sample.ang_vel);
    out.moving = out.pose_known && (v2 > 0.02 * 0.02 || w2 > 0.15 * 0.15);
    out.stationary = out.pose_known && v2 <= 0.04 * 0.04 && w2 <= 0.40 * 0.40;
    out.pickup_ready = out.trackpad_touched && out.moving;
    out.putdown_ready = out.trackpad_known && !out.trackpad_touched && out.stationary;
    return out;
}

PibControllerHand MapIndexToPicoHand(const LighthouseControllerSample& src,
                                     bool is_right,
                                     const FollowSlamAligner& aligner,
                                     const HandOffsetConfig& aim_off,
                                     const HandOffsetConfig& grip_off,
                                      IndexHandInputState& input_state,
                                      uint64_t now_ms, MapIndexOptions opts) {
    PibControllerHand out{};
    if (!src.connected) {
        input_state.Reset();
        out.pose_q[3] = out.grip_q[3] = 1.0f;
        out.stick_x = out.stick_y = out.pad_x = out.pad_y = 128;
        return out;
    }
    const bool serial_changed = input_state.serial != src.serial;
    const bool replacing_device = serial_changed && !input_state.serial.empty();
    if (serial_changed) {
        input_state.Reset();
        input_state.serial = src.serial;
    }

    out.connected = src.connected ? 1 : 0;
    out.tracking_valid = (src.connected && src.tracking_valid && aligner.IsLocked()) ? 1 : 0;
    out.battery_level = MapBatteryPercentToPicoLevel(src.battery_percent);
    out.battery_pct_flags = pib_pack_battery(src.battery_percent, src.charging ? 1 : 0);

    if (out.tracking_valid) {
        const Pose3 base = aligner.TransformPose(src.world_from_head, {});
        const Pose3 aim_pose = base * aim_off.toPose();
        const Pose3 grip_pose = base * grip_off.toPose();
        const Vec3 head_lv = aligner.TransformLinearVelocity(src.lin_vel + src.ang_vel.cross(src.imu_to_head_world));
        const Vec3 av = aligner.TransformAngularVelocity(src.ang_vel);
        const Vec3 aim_lv = head_lv + av.cross(aim_pose.p - base.p);

        auto aq = aim_pose.q.toWireXYZW();
        std::memcpy(out.pose_q, aq.data(), sizeof(out.pose_q));
        out.pose_p[0] = static_cast<float>(aim_pose.p.x);
        out.pose_p[1] = static_cast<float>(aim_pose.p.y);
        out.pose_p[2] = static_cast<float>(aim_pose.p.z);

        auto gq = grip_pose.q.toWireXYZW();
        std::memcpy(out.grip_q, gq.data(), sizeof(out.grip_q));
        out.grip_p[0] = static_cast<float>(grip_pose.p.x);
        out.grip_p[1] = static_cast<float>(grip_pose.p.y);
        out.grip_p[2] = static_cast<float>(grip_pose.p.z);

        // Preserve Aim velocity as metadata without extrapolating the pose.
        out.lin_vel[0] = static_cast<float>(aim_lv.x);
        out.lin_vel[1] = static_cast<float>(aim_lv.y);
        out.lin_vel[2] = static_cast<float>(aim_lv.z);
        out.ang_vel[0] = static_cast<float>(av.x);
        out.ang_vel[1] = static_cast<float>(av.y);
        out.ang_vel[2] = static_cast<float>(av.z);
    } else {
        out.pose_q[3] = 1.0f;
        out.grip_q[3] = 1.0f;
    }

    // Button mapping: Valve Index Knuckles -> PICO 4 Pro
    uint16_t btns = 0;
    if (src.a_click) btns |= PIB_BTN_AX;
    if (src.b_click) btns |= PIB_BTN_BY;
    if (!opts.steamvr_mode) UpdateSystemClick(input_state, src.system_click, now_ms);
    // The PICO Menu only exists on the left. Never set the right Capture bit.
    if (!opts.steamvr_mode && now_ms < input_state.menu_until_ms)
        btns |= is_right ? PIB_BTN_LEFT_MENU_REQUEST : PIB_BTN_APP;

    const float grip = replacing_device ? 0.0f : std::clamp(src.grip_force, 0.0f, 1.0f);
    input_state.grip_pressed = PressureDown(input_state.grip_pressed, grip, kGripPress, kGripRelease);
    input_state.trackpad_pressed = PressureDown(input_state.trackpad_pressed, src.trackpad_force, kPadPress, kPadRelease);
    const bool trigger_held = src.trigger_click || src.trigger >= 0.70f;
    const bool combo_active = trigger_held && input_state.trackpad_pressed;
    if (!is_right && combo_active) btns |= PIB_BTN_APP;
    out.system_button = (is_right && combo_active) || (!opts.steamvr_mode && now_ms < input_state.home_until_ms);
    if (input_state.grip_pressed) btns |= PIB_BTN_GRIP;
    if (src.thumbstick_click) btns |= PIB_BTN_THUMBSTICK;
    if (!combo_active && (src.trigger_click || src.trigger >= 0.85f)) btns |= PIB_BTN_TRIGGER;
    out.buttons = btns;

    // Capacitive touch mapping
    uint16_t touches = 0;
    if (src.a_touch || src.a_click) touches |= PIB_TOUCH_AX;
    if (src.b_touch || src.b_click) touches |= PIB_TOUCH_BY;
    if (src.thumbstick_touch || src.thumbstick_click) touches |= PIB_TOUCH_THUMBSTICK;
    if (src.trigger_touch || src.trigger > 0.05f) touches |= PIB_TOUCH_TRIGGER;
    if (src.trackpad_touch) touches |= PIB_TOUCH_THUMBREST;
    out.touches = touches;

    // Analog channels
    out.trigger = combo_active ? 0 : pib_encode_unit(src.trigger);
    // Keep digital Grip and the analog squeeze threshold in the same latch.
    if (input_state.grip_pressed) {
        const float strength = (std::min(grip, kGripFullForce) - kGripRelease) / (kGripFullForce - kGripRelease);
        out.grip = pib_encode_unit(kGripHeldMin + (1.0f - kGripHeldMin) * strength);
    } else if (grip > kGripRelease) {
        const float strength = (grip - kGripRelease) / (kGripPress - kGripRelease);
        out.grip = pib_encode_unit(0.40f * strength);
    }
    out.stick_x = pib_encode_axis(src.stick_x);
    out.stick_y = pib_encode_axis(src.stick_y);
    out.pad_x = pib_encode_axis(src.trackpad_touch ? src.pad_x : 0.0f);
    out.pad_y = pib_encode_axis(src.trackpad_touch ? src.pad_y : 0.0f);
    return out;
}

#ifdef PIB_WITH_LIBLH

void CopyIndexInput(const lh::ControllerInput& in, LighthouseControllerSample& out) {
    out.input_known = in.hostTime > 0.0; // The decoder exists before the first real report.
    out.trackpad_touch_known = out.input_known;
    out.system_click = in.systemClick;
    out.a_click = in.aClick;
    out.b_click = in.bClick;
    out.trigger_click = in.triggerClick;
    out.thumbstick_click = in.thumbstickClick;
    out.trackpad_touch = in.trackpadTouch;
    out.a_touch = in.aTouch;
    out.b_touch = in.bTouch;
    out.trigger_touch = in.triggerTouch;
    out.thumbstick_touch = in.thumbstickTouch;
    out.system_touch = in.systemTouch;
    out.finger_curl = {static_cast<float>(in.fingerIndex), static_cast<float>(in.fingerMiddle),
                       static_cast<float>(in.fingerRing), static_cast<float>(in.fingerPinky)};
    out.trigger = static_cast<float>(in.trigger);
    out.grip_force = static_cast<float>(in.gripForce);
    out.trackpad_force = static_cast<float>(in.trackpadForce);
    out.stick_x = static_cast<float>(in.thumbstickX);
    out.stick_y = static_cast<float>(in.thumbstickY);
    out.pad_x = static_cast<float>(in.trackpadX);
    out.pad_y = static_cast<float>(in.trackpadY);
}

LighthouseHost::LighthouseHost(const BridgeConfig& cfg) : cfg_(cfg) {}

LighthouseHost::~LighthouseHost() {
    Stop();
}

bool LighthouseHost::Start(std::string* err) {
    if (session_ && session_->Running()) return true;
    lh::SessionOptions opt;
    opt.roomMapPath = cfg_.room_map_path;
    opt.steamDatabasePath = cfg_.steam_db_path;
    opt.steamConfigDir = cfg_.steam_config_dir;
    // Only write room maps when a dedicated path is configured; never overwrite OpenHouse's shared roommap.json.
    opt.saveRoomMap = !cfg_.room_map_path.empty();
    // Disable preinit ghost devices so powered-off Knuckles in %APPDATA%\lh\preinit never look connected or wake base stations.
    opt.preinitDirectory = "-";

    session_ = lh::Session::Create(opt);
    if (!session_) {
        if (err) *err = "lh::Session::Create returned null";
        return false;
    }
    if (!session_->Start(err)) {
        session_.reset();
        return false;
    }
    return true;
}

void LighthouseHost::Stop() {
    if (session_) {
        session_->Stop();
        session_.reset();
    }
    left_serial_.clear();
    right_serial_.clear();
    controller_power_activity_.clear();
}

bool LighthouseHost::IsRunning() const {
    return session_ && session_->Running();
}

LighthouseFrame LighthouseHost::Poll() {
    LighthouseFrame frame{};
    if (!session_ || !session_->Running()) return frame;

    auto snap = session_->Snapshot();
    frame.host_time_sec = snap.hostTime;
    frame.origin_epoch = snap.originEpoch;

    for (const auto& d : snap.devices) {
        if (!d.info.enabled) continue;

        const bool live_connected = d.info.connected && (d.pose.state != lh::TrackingState::Disconnected);

        PowerDeviceSnapshot pd{};
        pd.serial = d.info.serial;
        pd.connected = live_connected;
        pd.charging = d.info.charging;
        pd.tracking_valid = live_connected && d.pose.valid;
        pd.optical_light_seen = live_connected &&
                                (d.pose.state == lh::TrackingState::Tracking || !d.pose.coverage.empty()) &&
                                (snap.hostTime - d.pose.hostTime <= 0.5);
        pd.battery_pct = live_connected ? d.info.batteryPercent.value_or(-1) : -1;
        pd.is_controller = (d.info.role == lh::DeviceRole::Controller);
        pd.is_tracker = (d.info.role == lh::DeviceRole::Tracker);
        if (live_connected && snap.hostTime - d.pose.hostTime <= 0.5) {
            for (const auto& cov : d.pose.coverage) {
                if (cov.base != 0 &&
                    std::find(frame.observed_base_ids.begin(), frame.observed_base_ids.end(), cov.base) ==
                        frame.observed_base_ids.end()) {
                    frame.observed_base_ids.push_back(cov.base);
                }
            }
        }

        Pose3 head_pose{
            Quat{d.pose.worldFromHead.orientation[0],
                 d.pose.worldFromHead.orientation[1],
                 d.pose.worldFromHead.orientation[2],
                 d.pose.worldFromHead.orientation[3]}.normalized(),
            Vec3{d.pose.worldFromHead.position[0],
                 d.pose.worldFromHead.position[1],
                 d.pose.worldFromHead.position[2]}
        };
        Vec3 lv{d.pose.velocity[0], d.pose.velocity[1], d.pose.velocity[2]};
        Vec3 av{d.pose.angularVelocity[0], d.pose.angularVelocity[1], d.pose.angularVelocity[2]};

        if (d.info.role == lh::DeviceRole::Controller) {
            LighthouseControllerSample cs{};
            cs.serial = d.info.serial;
            cs.connected = live_connected;
            cs.charging = d.info.charging;
            cs.tracking_valid = live_connected && d.pose.valid;
            cs.battery_percent = d.info.batteryPercent.value_or(100);
            cs.world_from_head = head_pose;
            cs.imu_to_head_world = head_pose.p - Vec3{d.pose.worldFromImu.position[0],
                                                       d.pose.worldFromImu.position[1],
                                                       d.pose.worldFromImu.position[2]};
            cs.lin_vel = lv;
            cs.ang_vel = av;

            if (d.input) CopyIndexInput(*d.input, cs);
            if (live_connected && !cs.charging) {
                // OpenHouse can retain a valid pose while coasting after loss of light.
                cs.optical_tracking_valid = cs.tracking_valid && d.pose.state == lh::TrackingState::Tracking &&
                                            snap.hostTime - d.pose.hostTime <= 0.100;
                auto& activity = controller_power_activity_[cs.serial];
                cs.user_intent_mask = activity.Update(cs, d.pose.hostTime, cs.optical_tracking_valid);
                if (d.info.controllerType == lh::ControllerType::Index) {
                    const bool fresh_filter = snap.hostTime - d.pose.filterTime <= 0.100;
                    cs.hand_switch = activity.UpdateHandSwitch(
                        cs, d.pose.filterTime, cs.optical_tracking_valid && fresh_filter);
                }
                // Only actual capacitive touch / button / trigger / grip contact counts as held;
                // bare optical motion (bit 0x1000+) must remain subject to post-unplug settle suppression.
                pd.controller_held = cs.hand_switch.trackpad_touched || cs.thumbstick_touch ||
                                     cs.a_touch || cs.b_touch || cs.trigger_touch || (cs.user_intent_mask & 0x0FFFu) != 0;
                pd.any_button_or_motion = cs.user_intent_mask != 0;
            }

            if (d.info.controllerRole == "right_hand") {
                right_serial_ = d.info.serial;
                frame.right = cs;
            } else if (d.info.controllerRole == "left_hand" || !frame.left) {
                left_serial_ = d.info.serial;
                frame.left = cs;
            }
        } else if (d.info.role == lh::DeviceRole::Tracker) {
            LighthouseTrackerSample ts{};
            ts.serial = d.info.serial;
            ts.connected = live_connected;
            ts.charging = d.info.charging;
            ts.tracking_valid = live_connected && d.pose.valid;
            ts.pose_host_sec = d.pose.hostTime;
            ts.world_from_head = head_pose;
            ts.ang_vel = av;
            const bool tracker_optical = ts.tracking_valid && d.pose.state == lh::TrackingState::Tracking &&
                                         snap.hostTime - d.pose.hostTime <= 0.100;
            pd.any_button_or_motion = live_connected && !ts.charging && tracker_optical && av.norm() > 0.25;
            frame.trackers.push_back(ts);
        }

        frame.power_devices.push_back(pd);
    }

    for (const auto& b : snap.bases) {
        if (b.id == 0 || b.channel.empty()) continue;
        std::string ch = b.channel;
        if (ch == "a" || ch == "b" || ch == "c") ch[0] = static_cast<char>(ch[0] - 'a' + 'A');
        frame.observed_base_channels.emplace_back(b.id, std::move(ch));
    }

    std::erase_if(controller_power_activity_, [&](const auto& entry) {
        return std::none_of(frame.power_devices.begin(), frame.power_devices.end(), [&](const auto& d) {
            return d.serial == entry.first && d.is_controller && d.connected && !d.charging;
        });
    });
    return frame;
}

bool LighthouseHost::SendHaptic(bool is_right, float amplitude, float frequency_hz, uint32_t duration_ms) {
    if (!session_ || !session_->Running()) return false;
    const std::string& serial = is_right ? right_serial_ : left_serial_;
    if (serial.empty()) return false;
    double dur_sec = std::clamp(static_cast<double>(duration_ms) * 0.001, 0.002, 2.0);
    double amp = std::clamp(static_cast<double>(amplitude), 0.0, 1.0);
    double freq = frequency_hz > 0.0f ? static_cast<double>(frequency_hz) : 160.0;
    return session_->Haptic(serial, freq, amp, dur_sec);
}

bool LighthouseHost::PowerOff(const std::string& serial) {
    if (!session_ || !session_->Running() || serial.empty()) return false;
    return session_->PowerOff(serial);
}

#else

LighthouseHost::LighthouseHost(const BridgeConfig& cfg) : cfg_(cfg) {}
LighthouseHost::~LighthouseHost() = default;
bool LighthouseHost::Start(std::string* err) {
    if (err) *err = "built without PIB_WITH_LIBLH";
    return false;
}
void LighthouseHost::Stop() {}
bool LighthouseHost::IsRunning() const { return false; }
LighthouseFrame LighthouseHost::Poll() { return {}; }
bool LighthouseHost::SendHaptic(bool, float, float, uint32_t) { return false; }
bool LighthouseHost::PowerOff(const std::string&) { return false; }

#endif

} // namespace pib
