// Playspace offset math shared by the SteamVR driver, streamer, and unit tests.
// Right-handed Y-up coordinates (+X right, +Y up, -Z forward), matching SteamVR
// and OpenXR. Quaternions in BridgePose are stored as (x, y, z, w).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "vr_bridge.h"

namespace rcvr {

inline constexpr float kPlayspaceEpsilon = 1e-6f;
inline constexpr float kPlayspacePi = 3.14159265358979323846f;
inline constexpr float kPlayspaceTwoPi = 6.28318530717958647692f;
// Soft bound for a single playspace translation component. Comfortable room for
// long Space Drag sessions (a full VR play move is orders of magnitude smaller),
// yet far below anything that could corrupt pose math or shared-memory payloads.
inline constexpr float kPlayspaceMaxOffsetM = 100.f;

// Normalizes yaw into (-pi, pi].
inline float NormalizeYawRad(float yawRad) {
    if (!std::isfinite(yawRad)) return 0.f;
    yawRad = std::fmod(yawRad, kPlayspaceTwoPi);
    if (yawRad > kPlayspacePi) yawRad -= kPlayspaceTwoPi;
    if (yawRad <= -kPlayspacePi) yawRad += kPlayspaceTwoPi;
    return yawRad;
}

// Sanitizes non-finite fields to zero and clamps translations into
// [-kPlayspaceMaxOffsetM, +kPlayspaceMaxOffsetM] so corrupt shared memory or a
// runaway hotkey accumulation can never poison poses with unbounded offsets.
inline PlayspaceOffset SanitizePlayspaceOffset(const PlayspaceOffset& ps) {
    PlayspaceOffset out{};
    for (int i = 0; i < 3; i++) {
        const float v = std::isfinite(ps.offset[i]) ? ps.offset[i] : 0.f;
        out.offset[i] = std::clamp(v, -kPlayspaceMaxOffsetM, kPlayspaceMaxOffsetM);
    }
    out.yawRad = NormalizeYawRad(ps.yawRad);
    return out;
}

inline bool IsZeroPlayspaceOffset(const PlayspaceOffset& ps) {
    return std::fabs(ps.offset[0]) < kPlayspaceEpsilon &&
           std::fabs(ps.offset[1]) < kPlayspaceEpsilon &&
           std::fabs(ps.offset[2]) < kPlayspaceEpsilon &&
           std::fabs(ps.yawRad) < kPlayspaceEpsilon;
}

inline bool PlayspaceOffsetNearEqual(const PlayspaceOffset& a, const PlayspaceOffset& b,
                                     float eps = kPlayspaceEpsilon) {
    return std::fabs(a.offset[0] - b.offset[0]) <= eps &&
           std::fabs(a.offset[1] - b.offset[1]) <= eps &&
           std::fabs(a.offset[2] - b.offset[2]) <= eps &&
           std::fabs(NormalizeYawRad(a.yawRad - b.yawRad)) <= eps;
}

// Rotates a 3D vector around world +Y by +yawRad (CCW when viewed from +Y).
inline void RotateVecY(const float in[3], float yawRad, float out[3]) {
    const float c = std::cos(yawRad);
    const float s = std::sin(yawRad);
    const float x = in[0];
    const float y = in[1];
    const float z = in[2];
    out[0] = c * x + s * z;
    out[1] = y;
    out[2] = -s * x + c * z;
}

// Left-multiplies quaternion q (x, y, z, w) by q_yaw(yawRad) = (0, sin(a/2), 0, cos(a/2)).
inline void LeftMultiplyYawQuat(const float q[4], float yawRad, float out[4]) {
    const float half = yawRad * 0.5f;
    const float wy = std::cos(half);
    const float yy = std::sin(half);
    const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    const float rx = wy * qx + yy * qz;
    const float ry = wy * qy + yy * qw;
    const float rz = wy * qz - yy * qx;
    const float rw = wy * qw - yy * qy;
    const float lenSq = rx * rx + ry * ry + rz * rz + rw * rw;
    if (std::isfinite(lenSq) && lenSq > 1e-12f) {
        const float inv = 1.f / std::sqrt(lenSq);
        out[0] = rx * inv;
        out[1] = ry * inv;
        out[2] = rz * inv;
        out[3] = rw * inv;
    } else {
        out[0] = 0.f;
        out[1] = yy;
        out[2] = 0.f;
        out[3] = wy;
    }
}

// Applies playspace offset to a BridgePose in place:
//   p' = pivot + R_y(yawRad) * (p - pivot) + offset
//   q' = q_yaw(yawRad) * q
//   v' = zeroVelocity ? 0 : R_y(yawRad) * v
//   w' = zeroVelocity ? 0 : R_y(yawRad) * w
// Zero offset is an exact no-op passthrough.
inline void ApplyPlayspaceOffset(BridgePose& pose, const float pivot[3], const PlayspaceOffset& rawPs,
                                 bool zeroVelocity = false) {
    const PlayspaceOffset ps = SanitizePlayspaceOffset(rawPs);
    if (IsZeroPlayspaceOffset(ps)) {
        if (zeroVelocity) {
            pose.linearVelocity[0] = pose.linearVelocity[1] = pose.linearVelocity[2] = 0.f;
            pose.angularVelocity[0] = pose.angularVelocity[1] = pose.angularVelocity[2] = 0.f;
        }
        return;
    }
    const float px = (pivot && std::isfinite(pivot[0])) ? pivot[0] : 0.f;
    const float py = (pivot && std::isfinite(pivot[1])) ? pivot[1] : 0.f;
    const float pz = (pivot && std::isfinite(pivot[2])) ? pivot[2] : 0.f;

    const float rel[3] = {pose.position[0] - px, pose.position[1] - py, pose.position[2] - pz};
    float rot[3];
    RotateVecY(rel, ps.yawRad, rot);
    pose.position[0] = px + rot[0] + ps.offset[0];
    pose.position[1] = py + rot[1] + ps.offset[1];
    pose.position[2] = pz + rot[2] + ps.offset[2];

    float qOut[4];
    LeftMultiplyYawQuat(pose.orientation, ps.yawRad, qOut);
    for (int i = 0; i < 4; i++) pose.orientation[i] = qOut[i];

    if (zeroVelocity) {
        pose.linearVelocity[0] = pose.linearVelocity[1] = pose.linearVelocity[2] = 0.f;
        pose.angularVelocity[0] = pose.angularVelocity[1] = pose.angularVelocity[2] = 0.f;
    } else {
        float lv[3], av[3];
        RotateVecY(pose.linearVelocity, ps.yawRad, lv);
        RotateVecY(pose.angularVelocity, ps.yawRad, av);
        for (int i = 0; i < 3; i++) {
            pose.linearVelocity[i] = lv[i];
            pose.angularVelocity[i] = av[i];
        }
    }
}

// Inverse of ApplyPlayspaceOffset: converts an offset SteamVR render pose back
// into raw headset space for ATW reprojection on the unmodified headset client.
inline void RemovePlayspaceOffset(BridgePose& pose, const float pivot[3], const PlayspaceOffset& rawPs) {
    const PlayspaceOffset ps = SanitizePlayspaceOffset(rawPs);
    if (IsZeroPlayspaceOffset(ps)) return;
    const float px = (pivot && std::isfinite(pivot[0])) ? pivot[0] : 0.f;
    const float py = (pivot && std::isfinite(pivot[1])) ? pivot[1] : 0.f;
    const float pz = (pivot && std::isfinite(pivot[2])) ? pivot[2] : 0.f;

    const float shifted[3] = {
        pose.position[0] - ps.offset[0] - px,
        pose.position[1] - ps.offset[1] - py,
        pose.position[2] - ps.offset[2] - pz,
    };
    float unrot[3];
    RotateVecY(shifted, -ps.yawRad, unrot);
    pose.position[0] = px + unrot[0];
    pose.position[1] = py + unrot[1];
    pose.position[2] = pz + unrot[2];

    float qOut[4];
    LeftMultiplyYawQuat(pose.orientation, -ps.yawRad, qOut);
    for (int i = 0; i < 4; i++) pose.orientation[i] = qOut[i];
}

// Driver-side latch helper: retains the previous frame's offset when a seqlock
// read fails, and resets to zero when the streamer is offline.
struct PlayspaceLatch {
    PlayspaceOffset current{};

    PlayspaceOffset Update(bool streamerAlive, bool readOk, const PlayspaceOffset& sample) {
        if (!streamerAlive) {
            current = {};
            return current;
        }
        if (readOk) current = SanitizePlayspaceOffset(sample);
        return current;
    }
};

}  // namespace rcvr
