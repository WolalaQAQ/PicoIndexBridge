#pragma once
// Independent SpaceSync-compatible Follow-SLAM spatial aligner.
// Written cleanly from standard SE(3) rigid-body geometry (MIT-clean, zero AGPL code).
//
// Given:
//   - Head tracker pose in Lighthouse world: T_T_lh = (q_T, p_T)
//   - Mount calibration T_HMD_in_T = (rel_q, rel_t) and SLAM scale s = hmd_scale
//   - Live PICO HMD pose in PICO SLAM space: T_HMD_slam = (q_H, p_H)
//
// Computes smoothed, outlier-guarded transform T_SL = (q_SL, t_SL) such that any
// Lighthouse device pose (q_dev, p_dev) maps into PICO SLAM space as:
//   q_slam = q_SL * q_dev
//   p_slam = (R(q_SL) * p_dev + t_SL) / hmd_scale

#include "pib/config.hpp"
#include "pib/math_utils.hpp"

#include <array>
#include <optional>

namespace pib {

struct TimedTrackerPose {
    double host_sec = 0.0;
    Pose3 pose;
    double angular_speed = 0.0;
};

enum class TrackerPairMode { Missing, Exact, Interpolated, Nearest };

struct TrackerPosePair {
    TimedTrackerPose sample;
    TrackerPairMode mode = TrackerPairMode::Missing;
    double skew_sec = 0.0; // Signed difference from the target time when using a nearby sample
};

class TrackerPoseHistory {
public:
    void Clear() { next_ = size_ = 0; }
    void Push(const TimedTrackerPose& sample);
    TrackerPosePair PairAt(double host_sec) const;

private:
    const TimedTrackerPose& At(size_t i) const;
    std::array<TimedTrackerPose, 64> samples_{};
    size_t next_ = 0;
    size_t size_ = 0;
};

struct AlignerStats {
    bool   locked = false;
    double last_pos_residual_mm = 0.0;
    double last_rot_residual_deg = 0.0;
    uint64_t updates_accepted = 0;
    uint64_t outliers_rejected = 0;
    uint64_t coast_frames = 0;
    uint64_t relocalizations = 0;
    TrackerPairMode pair_mode = TrackerPairMode::Missing;
    double pair_skew_ms = 0.0;
};

class FollowSlamAligner {
public:
    explicit FollowSlamAligner(const MountCalibration& cal = {});

    void SetCalibration(const MountCalibration& cal);
    void Reset();

    void PushTrackerPose(const TimedTrackerPose& sample) { history_.Push(sample); }
    void ClearTrackerHistory();
    // Call once for each newly received HMD packet. rx_host_sec uses the PC steady clock.
    bool UpdateFromHmd(const Pose3& hmd_slam, bool hmd_valid, double rx_host_sec);

    // Update alignment from a paired observation of head tracker (LH) and HMD (PICO SLAM).
    // ang_vel_rad_s: current head tracker angular speed (used to gate high-speed phase error).
    // dt_sec: elapsed seconds since previous update (clamped internally).
    // Returns true if alignment is locked (either freshly updated or coasting).
    bool Update(const Pose3& tracker_lh,
                bool tracker_valid,
                double tracker_ang_vel_rad_s,
                const Pose3& hmd_slam,
                bool hmd_valid,
                double dt_sec);

    bool IsLocked() const { return locked_; }
    const AlignerStats& Stats() const { return stats_; }

    // Transform a Lighthouse controller pose + velocities into PICO SLAM space,
    // applying local pose offset (aim or grip).
    Pose3 TransformPose(const Pose3& dev_lh, const Pose3& local_offset = {}) const;
    Vec3  TransformLinearVelocity(const Vec3& vel_lh) const;
    Vec3  TransformAngularVelocity(const Vec3& ang_vel_lh) const;

    // Expose current transform for diagnostics/tests.
    Pose3 CurrentTransform() const { return {q_sl_, t_sl_}; }

private:
    MountCalibration cal_;
    bool locked_ = false;
    Quat q_sl_ = Quat::Identity();
    Vec3 t_sl_{};
    TrackerPoseHistory history_;
    std::optional<double> previous_rx_sec_;

    // Consecutive large-jump confirmation (handles guardian recenter without single-frame glitch)
    int  pending_snap_count_ = 0;
    Quat pending_snap_q_ = Quat::Identity();
    Vec3 pending_snap_t_{};

    AlignerStats stats_{};
};

} // namespace pib
