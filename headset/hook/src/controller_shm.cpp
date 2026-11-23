#include "controller_shm.h"
#include "../../common/include/pib/live_pose.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace pib {

namespace {

// Exact model_type=1.0 (PICO 4 / Phoenix) lever-arm offsets added by
// libpico_controller_tracking.client.so::alg_get_controller_data_new (0x141f8 / 0x14728),
// in millimeters in the post-Z-swap output global frame.
constexpr double kLeverLeftMm[3]  = {-7.2606, -16.4648, 6.4187};
constexpr double kLeverRightMm[3] = { 7.2606, -16.4648, 6.4187};

constexpr double kMaxPosMeters = 100.0;
constexpr double kMaxLinearMmPerSec = 4000.0;
constexpr double kMaxAngularRadPerSec = 12.0;

void LimitMagnitude(double (&v)[3], double limit) {
    const double norm = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!std::isfinite(norm)) {
        v[0] = v[1] = v[2] = 0.0;
    } else if (norm > limit) {
        for (double& axis : v) axis *= limit / norm;
    }
}

// Rotate 3D vector v by unit quaternion q = (w, x, y, z): q * (0, v) * conj(q).
void RotateByQuat(double qw, double qx, double qy, double qz,
                  double vx, double vy, double vz,
                  double out[3]) {
    const double tx = 2.0 * (qy * vz - qz * vy);
    const double ty = 2.0 * (qz * vx - qx * vz);
    const double tz = 2.0 * (qx * vy - qy * vx);
    out[0] = vx + qw * tx + (qy * tz - qz * ty);
    out[1] = vy + qw * ty + (qz * tx - qx * tz);
    out[2] = vz + qw * tz + (qx * ty - qy * tx);
}

void InitEmptySlot(PibAlgoResult* r, int64_t qtimer_ns) {
    std::memset(r, 0, sizeof(*r));
    r->timestamp_ns = qtimer_ns;
    r->rw = 1.0;
    r->type = 0;
    r->confidence = 0;
    r->error = 0;
    r->model_type = 1.0;
    r->is_6dof_hw = 1;
    r->track_state = 2;
}

} // namespace

bool ValidateControllerRingHeader(const void* ring_base, size_t ring_bytes) {
    if (!ring_base || ring_bytes < sizeof(PibControllerRingHeader)) return false;
    const auto* hdr = reinterpret_cast<const PibControllerRingHeader*>(ring_base);
    if (hdr->version != 1u) return false;
    if (hdr->elem_size != 2u * sizeof(PibAlgoResult)) return false;
    if (hdr->capacity < 2u || hdr->capacity > 1024u) return false;
    if (hdr->data_offset < sizeof(PibControllerRingHeader)) return false;
    const size_t total = static_cast<size_t>(hdr->data_offset) +
                         static_cast<size_t>(hdr->capacity) * static_cast<size_t>(hdr->elem_size);
    return total <= ring_bytes;
}

void EncodeControllerAlgoResult(int hand,
                                const PibControllerHand& src,
                                int64_t qtimer_ns,
                                uint64_t frame_age_ms,
                                PibAlgoResult* out) {
    if (!out) return;
    InitEmptySlot(out, qtimer_ns);
    if (hand != 0 && hand != 1) return;
    if (!src.connected || !src.tracking_valid) return;

    const double px_m = static_cast<double>(src.pose_p[0]);
    const double py_m = static_cast<double>(src.pose_p[1]);
    const double pz_m = static_cast<double>(src.pose_p[2]);
    if (!std::isfinite(px_m) || !std::isfinite(py_m) || !std::isfinite(pz_m) ||
        std::fabs(px_m) > kMaxPosMeters ||
        std::fabs(py_m) > kMaxPosMeters ||
        std::fabs(pz_m) > kMaxPosMeters) {
        return;
    }

    double qx = static_cast<double>(src.pose_q[0]);
    double qy = static_cast<double>(src.pose_q[1]);
    double qz = static_cast<double>(src.pose_q[2]);
    double qw = static_cast<double>(src.pose_q[3]);
    double norm2 = qw * qw + qx * qx + qy * qy + qz * qz;
    if (!std::isfinite(norm2) || norm2 < 1e-6) {
        qx = 0.0;
        qy = 0.0;
        qz = 0.0;
        qw = 1.0;
    } else {
        const double inv = 1.0 / std::sqrt(norm2);
        qx *= inv;
        qy *= inv;
        qz *= inv;
        qw *= inv;
    }

    // 1. Pre-subtract the model=1.0 lever arm added by alg_get_controller_data_new
    //    so final output pos equals (px_m, py_m, pz_m) * 1000.0 in output global frame.
    const double* lever = (hand == 0) ? kLeverLeftMm : kLeverRightMm;
    double rot_lever[3] = {};
    RotateByQuat(qw, qx, qy, qz, lever[0], lever[1], lever[2], rot_lever);

    const double pre_x_mm = px_m * 1000.0 - rot_lever[0];
    const double pre_y_mm = py_m * 1000.0 - rot_lever[1];
    const double pre_z_mm = pz_m * 1000.0 - rot_lever[2];

    // 2. Inverse of alg_get_controller_data_new's +90deg Z-axis basis swap:
    //    Forward:  out_x = -in_y, out_y = +in_x, out_z = +in_z
    //    Inverse:  in_x  = +out_y, in_y = -out_x, in_z = +out_z
    out->x = pre_y_mm;
    out->y = -pre_x_mm;
    out->z = pre_z_mm;

    out->rw = qw;
    out->rx = qy;
    out->ry = -qx;
    out->rz = qz;

    out->type = 1;
    out->confidence = 1;
    out->error = 0;
    out->model_type = 1.0;
    out->is_6dof_hw = 1;
    out->track_state = 1;

    if (frame_age_ms >= kControllerShmMotionMaxAgeMs) return;

    double world_omega[3] = {src.ang_vel[0], src.ang_vel[1], src.ang_vel[2]};
    LimitMagnitude(world_omega, kMaxAngularRadPerSec);
    const auto [wx, wy, wz] = world_omega;
    // The stored point is before the native lever correction. Remove the lever's
    // tangent velocity too, or native rotation would move the Aim anchor twice.
    double world_v[3] = {
        src.lin_vel[0] * 1000.0 - (wy * rot_lever[2] - wz * rot_lever[1]),
        src.lin_vel[1] * 1000.0 - (wz * rot_lever[0] - wx * rot_lever[2]),
        src.lin_vel[2] * 1000.0 - (wx * rot_lever[1] - wy * rot_lever[0]),
    };
    LimitMagnitude(world_v, kMaxLinearMmPerSec);
    out->lin_vel[0] = world_v[1];
    out->lin_vel[1] = -world_v[0];
    out->lin_vel[2] = world_v[2];

    double body_omega[3] = {};
    RotateByQuat(qw, -qx, -qy, -qz, wx, wy, wz, body_omega);
    out->ang_vel[0] = body_omega[1];
    out->ang_vel[1] = -body_omega[0];
    out->ang_vel[2] = body_omega[2];
    // Both acceleration arrays stay zero.
}

void EncodeLivePoseControllerSample(int hand, const PibLivePoseShm& pose, PibAlgoResult* out) {
    const auto& src = pose.hands[hand];
    PibControllerHand sample {};
    sample.connected = 1;
    sample.tracking_valid = src.tracking_valid != 0;
    std::copy_n(src.orientation_xyzw, 4, sample.pose_q);
    std::copy_n(src.position_m, 3, sample.pose_p);
    std::copy_n(src.linear_velocity_m_s, 3, sample.lin_vel);
    std::copy_n(src.angular_velocity_rad_s, 3, sample.ang_vel);
    EncodeControllerAlgoResult(hand, sample, pose.pose_qtimer_ns,
                              pose.sample_boottime_ms - pose.frame_rx_boottime_ms, out);
}

bool PublishControllerRingSlot(void* ring_base,
                               size_t ring_bytes,
                               const bool write_hand[2],
                               const PibAlgoResult hands[2]) {
    if (!write_hand || !hands) return false;
    if (!write_hand[0] && !write_hand[1]) return false;
    if (!ValidateControllerRingHeader(ring_base, ring_bytes)) return false;

    auto* hdr = reinterpret_cast<PibControllerRingHeader*>(ring_base);
    auto* bytes = reinterpret_cast<uint8_t*>(ring_base);
    const uint32_t cap = hdr->capacity;
    const uint32_t elem_size = hdr->elem_size;
    const uint32_t data_off = hdr->data_offset;

    auto* write_idx_atomic = reinterpret_cast<std::atomic<int32_t>*>(&hdr->write_index);
    const int32_t cur_idx = write_idx_atomic->load(std::memory_order_acquire);
    const bool cur_valid = (cur_idx >= 0 && static_cast<uint32_t>(cur_idx) < cap);
    const int32_t next_idx = cur_valid ? ((cur_idx + 1) % static_cast<int32_t>(cap)) : 0;

    PibAlgoResult pair[2];
    if (cur_valid) {
        const size_t cur_off = static_cast<size_t>(data_off) +
                               static_cast<size_t>(cur_idx) * static_cast<size_t>(elem_size);
        std::memcpy(pair, bytes + cur_off, sizeof(pair));
    } else {
        const int64_t ts = write_hand[0] ? hands[0].timestamp_ns : hands[1].timestamp_ns;
        InitEmptySlot(&pair[0], ts);
        InitEmptySlot(&pair[1], ts);
    }

    for (int h = 0; h < 2; ++h) {
        if (write_hand[h]) {
            pair[h] = hands[h];
        }
        // Keep is_6dof_hw=1 on both slots so alg_get_controller_data_with_head_with_large_space
        // never drops down to the 3DoF ArmModel fallback path.
        pair[h].is_6dof_hw = 1;
        if (pair[h].model_type == 0.0) {
            pair[h].model_type = 1.0;
        }
    }

    const size_t next_off = static_cast<size_t>(data_off) +
                            static_cast<size_t>(next_idx) * static_cast<size_t>(elem_size);
    std::memcpy(bytes + next_off, pair, sizeof(pair));

    std::atomic_thread_fence(std::memory_order_release);
    write_idx_atomic->store(next_idx, std::memory_order_release);

    auto* count_atomic = reinterpret_cast<std::atomic<uint32_t>*>(&hdr->count);
    const uint32_t cur_count = count_atomic->load(std::memory_order_relaxed);
    if (cur_count < cap) {
        count_atomic->store(cur_count + 1u, std::memory_order_release);
    }
    return true;
}

} // namespace pib
