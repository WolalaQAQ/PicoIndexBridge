#pragma once
// Clean standalone double-precision 3D vector, quaternion, and SE(3) pose math.
// Quaternion convention: (w, x, y, z) internally; helpers convert to/from wire (x, y, z, w).

#include <array>
#include <cmath>

namespace pib {

struct Vec3 {
    double x = 0.0, y = 0.0, z = 0.0;

    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(double s) const { return {x * s, y * s, z * s}; }
    Vec3 operator/(double s) const { return {x / s, y / s, z / s}; }
    double dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec3 cross(const Vec3& o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    double norm() const { return std::sqrt(x * x + y * y + z * z); }
};

struct Quat {
    double w = 1.0, x = 0.0, y = 0.0, z = 0.0;

    static Quat Identity() { return {1.0, 0.0, 0.0, 0.0}; }

    double norm() const { return std::sqrt(w * w + x * x + y * y + z * z); }

    Quat normalized() const {
        double n = norm();
        if (n < 1e-12) return Identity();
        return {w / n, x / n, y / n, z / n};
    }

    Quat conjugate() const { return {w, -x, -y, -z}; }

    Quat operator*(const Quat& q) const {
        return {
            w * q.w - x * q.x - y * q.y - z * q.z,
            w * q.x + x * q.w + y * q.z - z * q.y,
            w * q.y - x * q.z + y * q.w + z * q.x,
            w * q.z + x * q.y - y * q.x + z * q.w
        };
    }

    Vec3 rotate(const Vec3& v) const {
        // q * (0, v) * q^-1
        Quat vq{0.0, v.x, v.y, v.z};
        Quat r = (*this) * vq * conjugate();
        return {r.x, r.y, r.z};
    }

    static Quat FromAxisAngle(const Vec3& axis, double angle_rad) {
        double n = axis.norm();
        if (n < 1e-12 || std::fabs(angle_rad) < 1e-12) return Identity();
        double half = 0.5 * angle_rad;
        double s = std::sin(half) / n;
        return Quat{std::cos(half), axis.x * s, axis.y * s, axis.z * s}.normalized();
    }

    // Intrinsic Y-X-Z Euler (yaw around +Y, pitch around +X, roll around +Z) in degrees.
    static Quat FromEulerDegYXZ(double yaw_deg, double pitch_deg, double roll_deg) {
        constexpr double kDeg2Rad = 3.14159265358979323846 / 180.0;
        Quat qy = FromAxisAngle({0, 1, 0}, yaw_deg * kDeg2Rad);
        Quat qx = FromAxisAngle({1, 0, 0}, pitch_deg * kDeg2Rad);
        Quat qz = FromAxisAngle({0, 0, 1}, roll_deg * kDeg2Rad);
        return (qy * qx * qz).normalized();
    }

    static double AngleRad(const Quat& a, const Quat& b) {
        Quat an = a.normalized(), bn = b.normalized();
        double d = std::fabs(an.w * bn.w + an.x * bn.x + an.y * bn.y + an.z * bn.z);
        if (d > 1.0) d = 1.0;
        return 2.0 * std::acos(d);
    }

    static Quat Slerp(const Quat& a, const Quat& b_in, double t) {
        if (t <= 0.0) return a.normalized();
        if (t >= 1.0) return b_in.normalized();
        Quat an = a.normalized();
        Quat bn = b_in.normalized();
        double dot = an.w * bn.w + an.x * bn.x + an.y * bn.y + an.z * bn.z;
        if (dot < 0.0) {
            dot = -dot;
            bn = {-bn.w, -bn.x, -bn.y, -bn.z};
        }
        if (dot > 0.9995) {
            return Quat{
                an.w + t * (bn.w - an.w),
                an.x + t * (bn.x - an.x),
                an.y + t * (bn.y - an.y),
                an.z + t * (bn.z - an.z)
            }.normalized();
        }
        double theta0 = std::acos(dot);
        double theta = theta0 * t;
        double sin0 = std::sin(theta0);
        double s0 = std::cos(theta) - dot * std::sin(theta) / sin0;
        double s1 = std::sin(theta) / sin0;
        return Quat{
            s0 * an.w + s1 * bn.w,
            s0 * an.x + s1 * bn.x,
            s0 * an.y + s1 * bn.y,
            s0 * an.z + s1 * bn.z
        }.normalized();
    }

    std::array<float, 4> toWireXYZW() const {
        Quat n = normalized();
        return {(float)n.x, (float)n.y, (float)n.z, (float)n.w};
    }

    static Quat FromWireXYZW(const float q[4]) {
        return Quat{(double)q[3], (double)q[0], (double)q[1], (double)q[2]}.normalized();
    }
};

struct Pose3 {
    Quat q = Quat::Identity();
    Vec3 p{};

    Pose3 inverse() const {
        Quat qi = q.normalized().conjugate();
        return {qi, qi.rotate(p * -1.0)};
    }

    Pose3 operator*(const Pose3& b) const {
        return {(q * b.q).normalized(), p + q.rotate(b.p)};
    }
};

} // namespace pib
