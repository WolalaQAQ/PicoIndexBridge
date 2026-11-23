#include "pib/aligner.hpp"
#include <algorithm>
#include <cmath>

namespace pib {

namespace {
constexpr double kRad2Deg = 180.0 / 3.14159265358979323846;
constexpr double kDeg2Rad = 3.14159265358979323846 / 180.0;
constexpr double kHistorySec = 0.250;
constexpr double kMaxPairGapSec = 0.050;
// HMD packets report packet generation time, not SLAM exposure time. Estimate
// LAN transit, packet assembly and PC poll wait in the PC clock; never extrapolate.
constexpr double kHmdReceiveLagSec = 0.010;
} // namespace

const TimedTrackerPose& TrackerPoseHistory::At(size_t i) const {
    return samples_[(next_ + samples_.size() - size_ + i) % samples_.size()];
}

void TrackerPoseHistory::Push(const TimedTrackerPose& sample) {
    if (!std::isfinite(sample.host_sec)) return;
    if (size_ && sample.host_sec <= At(size_ - 1).host_sec) {
        // Snapshot polling can repeat a device pose; clock jitter may also reorder it.
        if (At(size_ - 1).host_sec - sample.host_sec < kHistorySec) return;
        Clear();
    }
    samples_[next_] = sample;
    next_ = (next_ + 1) % samples_.size();
    size_ = std::min(size_ + 1, samples_.size());
    while (size_ > 1 && sample.host_sec - At(0).host_sec > kHistorySec) --size_;
}

TrackerPosePair TrackerPoseHistory::PairAt(double host_sec) const {
    if (!size_) return {};
    auto nearby = [&](const TimedTrackerPose& sample) -> TrackerPosePair {
        const double skew = sample.host_sec - host_sec;
        if (std::abs(skew) > kMaxPairGapSec) return {};
        return {sample, skew == 0.0 ? TrackerPairMode::Exact : TrackerPairMode::Nearest, skew};
    };
    if (host_sec <= At(0).host_sec) return nearby(At(0));
    if (host_sec >= At(size_ - 1).host_sec) return nearby(At(size_ - 1));

    for (size_t i = size_ - 1; i > 0; --i) {
        const auto& a = At(i - 1);
        if (host_sec < a.host_sec) continue;
        const auto& b = At(i);
        if (host_sec == a.host_sec) return nearby(a);
        const double span = b.host_sec - a.host_sec;
        if (span > kMaxPairGapSec) {
            return nearby((host_sec - a.host_sec <= b.host_sec - host_sec) ? a : b);
        }
        const double mix = (host_sec - a.host_sec) / span;
        const double speed = std::max({a.angular_speed, b.angular_speed,
                                     Quat::AngleRad(a.pose.q, b.pose.q) / span});
        return {{host_sec, {Quat::Slerp(a.pose.q, b.pose.q, mix),
                            a.pose.p * (1.0 - mix) + b.pose.p * mix}, speed},
                TrackerPairMode::Interpolated, 0.0};
    }
    return {};
}

FollowSlamAligner::FollowSlamAligner(const MountCalibration& cal) : cal_(cal) {}

void FollowSlamAligner::SetCalibration(const MountCalibration& cal) {
    cal_ = cal;
    if (cal_.hmd_scale < 0.5 || cal_.hmd_scale > 2.0) cal_.hmd_scale = 1.0;
    cal_.rel_q = cal_.rel_q.normalized();
}

void FollowSlamAligner::Reset() {
    locked_ = false;
    q_sl_ = Quat::Identity();
    t_sl_ = {};
    ClearTrackerHistory();
    previous_rx_sec_.reset();
    stats_ = {};
}

void FollowSlamAligner::ClearTrackerHistory() {
    history_.Clear();
    pending_snap_count_ = 0;
    stats_.pair_mode = TrackerPairMode::Missing;
    stats_.pair_skew_ms = 0.0;
}

bool FollowSlamAligner::UpdateFromHmd(const Pose3& hmd_slam, bool hmd_valid, double rx_host_sec) {
    const double dt = previous_rx_sec_ ? rx_host_sec - *previous_rx_sec_ : 0.011;
    previous_rx_sec_ = rx_host_sec;
    if (dt <= 0.0 || dt > kMaxPairGapSec) pending_snap_count_ = 0;

    const auto pair = hmd_valid ? history_.PairAt(rx_host_sec - kHmdReceiveLagSec) : TrackerPosePair{};
    stats_.pair_mode = pair.mode;
    stats_.pair_skew_ms = pair.skew_sec * 1000.0;
    return Update(pair.sample.pose, pair.mode != TrackerPairMode::Missing,
                  pair.sample.angular_speed, hmd_slam, hmd_valid, dt);
}

bool FollowSlamAligner::Update(const Pose3& tracker_lh,
                               bool tracker_valid,
                               double tracker_ang_vel_rad_s,
                               const Pose3& hmd_slam,
                               bool hmd_valid,
                               double dt_sec) {
    if (!tracker_valid || !hmd_valid) {
        pending_snap_count_ = 0;
        if (locked_) ++stats_.coast_frames;
        return locked_;
    }

    const double scale = (cal_.hmd_scale >= 0.5 && cal_.hmd_scale <= 2.0) ? cal_.hmd_scale : 1.0;

    // 1. Compute HMD pose in Lighthouse world from head-mounted tracker + calibrated rigid mount:
    //    T_HMD_lh = T_tracker_lh * T_rel
    const Quat q_hmd_lh = (tracker_lh.q * cal_.rel_q).normalized();
    const Vec3 p_hmd_lh = tracker_lh.p + tracker_lh.q.rotate(cal_.rel_t);

    // 2. Instantaneous Lighthouse -> scaled-SLAM transform:
    //    q_SL * q_hmd_lh = q_hmd_slam  =>  q_SL = q_hmd_slam * q_hmd_lh^-1
    //    R(q_SL) * p_hmd_lh + t_SL = scale * p_hmd_slam
    const Quat q_meas = (hmd_slam.q * q_hmd_lh.conjugate()).normalized();
    const Vec3 t_meas = (hmd_slam.p * scale) - q_meas.rotate(p_hmd_lh);

    if (!locked_) {
        q_sl_ = q_meas;
        t_sl_ = t_meas;
        locked_ = true;
        stats_.locked = true;
        stats_.last_pos_residual_mm = 0.0;
        stats_.last_rot_residual_deg = 0.0;
        ++stats_.updates_accepted;
        pending_snap_count_ = 0;
        return true;
    }

    // Compare predicted HMD SLAM position under current transform against measured HMD SLAM position.
    const Vec3 pred_hmd_slam = (q_sl_.rotate(p_hmd_lh) + t_sl_) / scale;
    const double pos_err_m = (pred_hmd_slam - hmd_slam.p).norm();
    const double rot_err_rad = Quat::AngleRad(q_sl_, q_meas);

    stats_.last_pos_residual_mm = pos_err_m * 1000.0;
    stats_.last_rot_residual_deg = rot_err_rad * kRad2Deg;

    // 3. Motion gating: during rapid head rotation, small Wi-Fi/clock phase lag produces apparent
    //    offset even when calibration is exact -> coast smoothly instead of letting alignment swim.
    constexpr double kJumpPosM = 0.15;
    constexpr double kJumpRotRad = 15.0 * kDeg2Rad;
    const bool large_jump = pos_err_m > kJumpPosM || rot_err_rad > kJumpRotRad;
    if (tracker_ang_vel_rad_s > 1.8) {
        pending_snap_count_ = 0;
        ++stats_.coast_frames;
        if (large_jump) ++stats_.outliers_rejected;
        return true;
    }

    // 4. Outlier guard with consecutive-frame confirmation (handles PICO guardian recenter cleanly
    //    while rejecting single-frame optical glitches).
    if (large_jump) {
        if (pending_snap_count_ == 0 || (t_meas - pending_snap_t_).norm() >= 0.05 ||
            Quat::AngleRad(q_meas, pending_snap_q_) >= 3.0 * kDeg2Rad) {
            pending_snap_count_ = 1;
            pending_snap_q_ = q_meas;
            pending_snap_t_ = t_meas;
        } else {
            ++pending_snap_count_;
        }

        if (pending_snap_count_ >= 5) {
            // Confirmed real space shift (e.g. PICO recenter): accept new transform cleanly.
            q_sl_ = q_meas;
            t_sl_ = t_meas;
            pending_snap_count_ = 0;
            ++stats_.updates_accepted;
            ++stats_.relocalizations;
        } else {
            ++stats_.outliers_rejected;
        }
        return true;
    }
    pending_snap_count_ = 0;

    // 5. Adaptive low-pass update (fast convergence for small errors, extra calm while moving).
    double dt = std::clamp(dt_sec, 0.001, 0.1);
    double tau = (tracker_ang_vel_rad_s > 0.6) ? 1.5 : 0.35;
    double alpha = 1.0 - std::exp(-dt / tau);
    alpha = std::clamp(alpha, 0.01, 0.5);

    q_sl_ = Quat::Slerp(q_sl_, q_meas, alpha);
    t_sl_ = t_sl_ * (1.0 - alpha) + t_meas * alpha;
    ++stats_.updates_accepted;
    return true;
}

Pose3 FollowSlamAligner::TransformPose(const Pose3& dev_lh, const Pose3& local_offset) const {
    const double scale = (cal_.hmd_scale >= 0.5 && cal_.hmd_scale <= 2.0) ? cal_.hmd_scale : 1.0;
    const Quat q_base = (q_sl_ * dev_lh.q).normalized();
    const Vec3 p_base = (q_sl_.rotate(dev_lh.p) + t_sl_) / scale;

    Pose3 out;
    out.q = (q_base * local_offset.q).normalized();
    out.p = p_base + q_base.rotate(local_offset.p);
    return out;
}

Vec3 FollowSlamAligner::TransformLinearVelocity(const Vec3& vel_lh) const {
    const double scale = (cal_.hmd_scale >= 0.5 && cal_.hmd_scale <= 2.0) ? cal_.hmd_scale : 1.0;
    return q_sl_.rotate(vel_lh) / scale;
}

Vec3 FollowSlamAligner::TransformAngularVelocity(const Vec3& ang_vel_lh) const {
    return q_sl_.rotate(ang_vel_lh);
}

} // namespace pib
