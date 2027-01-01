// PICO Neo 2 controller/head pose conversions for the legacy PVR backend.
//
// Pure math, no SDK, no platform headers — so it is compiled and exercised by
// the offline PC test target (rincast-headset-tests). Every constant here is
// transcribed from alvr-pico-legacy (47d37c2) app_state.h:64-66 and
// render_thread.cpp:1360-1440, the reference implementation for this exact
// headset. Values marked CALIBRATE are the ones that MUST be confirmed on real
// hardware; until then they are the reference's known-good baselines.
#pragma once

#include <cmath>

#include "gfx/math.h"

namespace rv::pico_legacy {

// ---- Calibratable constants (see PICO_NEO2_CALIBRATION.md) -----------------
// Baseline values from the reference implementation. Degrees unless noted.
struct ControllerCalibration {
    float yawOutDeg = 35.0f;     // CALIBRATE: hand-outward yaw; left +, right -
    float rotXDeg = 10.0f;       // CALIBRATE: local rotation offset, X
    float rotYDeg = -34.0f;      // CALIBRATE: local rotation offset, Y (right negated)
    float rotZDeg = 0.0f;        // CALIBRATE: local rotation offset, Z (right negated)
    float gripSideMm = 0.0f;     // CALIBRATE: grip point local X, sideways
    float gripUpMm = 12.5f;      // CALIBRATE: grip point local Y, toward buttons
    float gripBackMm = 40.0f;    // CALIBRATE: grip point local Z, toward wrist
    float rotSwing = 1.0f;       // 1 = offset rigid in controller frame
    float predict = 0.4f;        // velocity prediction scale (0..1)
};

inline constexpr ControllerCalibration kNeo2DefaultCalibration{};

// Neo 2 panel: 3840x2160 total (1920x2160 per eye), 75 Hz (early firmware 72 Hz).
// SVR/DIATW default eye buffer from /vendor/etc/qvr/svrapi_config.txt is 1440x1440.
inline constexpr uint32_t kNeo2EyeWidth = 1920;
inline constexpr uint32_t kNeo2EyeHeight = 2160;
inline constexpr uint32_t kNeo2RecommendedEyeSize = 1440;
inline constexpr float kNeo2RefreshHz = 75.0f;
inline constexpr float kNeo2DefaultIpdM = 0.063f;

constexpr float kDeg2Rad = 0.0174532925199433f;

inline Quat AxisQuat(const Vec3& axis, float rad) {
    const Vec3 a = NormalizeOr(axis, Vec3{0, 1, 0}) * std::sin(rad * 0.5f);
    return {a.x, a.y, a.z, std::cos(rad * 0.5f)};
}

// The reference's from_euler(XYZ): qx * qy * qz.
inline Quat EulerXYZ(float xDeg, float yDeg, float zDeg) {
    const Quat qx = AxisQuat({1, 0, 0}, xDeg * kDeg2Rad);
    const Quat qy = AxisQuat({0, 1, 0}, yDeg * kDeg2Rad);
    const Quat qz = AxisQuat({0, 0, 1}, zDeg * kDeg2Rad);
    return (qx * qy) * qz;
}

// Convert a raw PVR controller orientation (xyzw from the SDK) into the pose
// frame the stream expects. The first flip (-x,-y,z,w) is the handedness change;
// then a per-hand outward yaw and a local XYZ rotation offset are applied.
// `hand`: 0 = left, 1 = right.
inline Quat ConvertControllerOrientation(const Quat& pvr, int hand,
                                         const ControllerCalibration& c = kNeo2DefaultCalibration) {
    Quat q{-pvr.x, -pvr.y, pvr.z, pvr.w};  // handedness flip
    const float yaw = (hand == 0 ? 1.f : -1.f) * c.yawOutDeg * kDeg2Rad;
    q = Normalize(q * AxisQuat({0, 1, 0}, yaw));
    const float ry = (hand == 0 ? c.rotYDeg : -c.rotYDeg);
    const float rz = (hand == 0 ? c.rotZDeg : -c.rotZDeg);
    q = Normalize(q * EulerXYZ(c.rotXDeg, ry, rz));
    return q;
}

// Convert a raw PVR controller position (millimetres) into metres in the app
// frame, adding the grip offset expressed in the controller's local frame and
// rotated by the CONVERTED orientation (so it swings with the controller).
inline Vec3 ConvertControllerPosition(const Vec3& posMm, const Quat& convertedQ, int hand,
                                      const ControllerCalibration& c = kNeo2DefaultCalibration) {
    const float sideSign = (hand == 0) ? 1.f : -1.f;  // mirror X on the right hand
    const Vec3 gripLocal{c.gripSideMm * 0.001f * sideSign, c.gripUpMm * 0.001f,
                         c.gripBackMm * 0.001f};
    const Vec3 gripWorld = convertedQ.Rotate(gripLocal);
    return {posMm.x * 0.001f + gripWorld.x, posMm.y * 0.001f + gripWorld.y,
            posMm.z * 0.001f + gripWorld.z};
}

// Gyro angular velocity from the PVR frame into the converted pose frame.
// The (-x,-y,z,w) orientation flip maps world omega the same way.
inline Vec3 ConvertAngularVelocity(const Vec3& pvrOmega,
                                   const ControllerCalibration& c = kNeo2DefaultCalibration) {
    return {-pvrOmega.x * c.predict, -pvrOmega.y * c.predict, pvrOmega.z * c.predict};
}

// Build an eye projection matrix from four half-angles in radians, matching the
// OpenXR path (xr_context.cpp:903): Mat4::Projection(tan(l),tan(r),tan(u),tan(d),...).
// Uses plain floats so this header stays free of any SDK/OpenXR type dependency.
struct EyeFov {
    float angleLeft = 0, angleRight = 0, angleUp = 0, angleDown = 0;
};
inline Mat4 FovToProjection(const EyeFov& fov, float nearZ = 0.05f, float farZ = 500.f) {
    return Mat4::Projection(std::tan(fov.angleLeft), std::tan(fov.angleRight),
                            std::tan(fov.angleUp), std::tan(fov.angleDown), nearZ, farZ);
}

// Normalizes a quaternion if finite and non-degenerate; otherwise returns fallback.
// The PVR warp's SelectRT rejects non-unit quaternions ("frame from past").
inline Quat SanitizeUnitQuat(const Quat& q, const Quat& fallback = {0.f, 0.f, 0.f, 1.f}) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) return fallback;
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(n2 > 1e-8f) || !std::isfinite(n2)) return fallback;
    const float inv = 1.f / std::sqrt(n2);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

// Computes the per-eye pose from the head pose and software IPD (in meters).
// Neo 2 has software-only IPD (54..71 mm); eye=0 is left (-X), eye=1 is right (+X).
inline Pose ComputeEyePose(const Pose& head, int eye, float ipdMeters) {
    const float safeIpd =
        (std::isfinite(ipdMeters) && ipdMeters >= 0.045f && ipdMeters <= 0.080f) ? ipdMeters : kNeo2DefaultIpdM;
    const float sign = (eye == 0) ? -0.5f : 0.5f;
    const Quat safeQ = SanitizeUnitQuat(head.orientation);
    const Vec3 safeP = IsFinite(head.position) ? head.position : Vec3{};
    const Pose safeHead{safeQ, safeP};
    return safeHead * Pose{{}, {sign * safeIpd, 0.f, 0.f}};
}

// Packs a Pose into the 22-float PvrPoseBlk layout expected by PVR_ChangeRenderPose:
// v[0..3] = unit quaternion (x,y,z,w), v[4..6] = position (x,y,z), v[7..21] = 0.
inline void BuildPvrPoseBlock(const Pose& pose, float out[22]) {
    for (int i = 0; i < 22; ++i) out[i] = 0.f;
    const Quat q = SanitizeUnitQuat(pose.orientation);
    out[0] = q.x;
    out[1] = q.y;
    out[2] = q.z;
    out[3] = q.w;
    if (IsFinite(pose.position)) {
        out[4] = pose.position.x;
        out[5] = pose.position.y;
        out[6] = pose.position.z;
    }
}

struct ControllerInput {
    float joyX = 0.f;        // -1 .. +1
    float joyY = 0.f;        // -1 .. +1
    float trigger = 0.f;     // 0 .. 1
    float grip = 0.f;        // 0 .. 1
    bool triggerClick = false;
    bool gripClick = false;
    bool joyClick = false;
    bool menu = false;
    bool primary = false;    // A (right) / X (left)
    bool secondary = false;  // B (right) / Y (left)
    int battery = 0;         // 0 .. 100
};

// Converts the 11-int packed array from PicoControllerBridge into normalized axes/buttons.
// keys[0..1]=joyX/Y (0..255, center 128), keys[2]=trigDig, keys[3]=gripDig,
// keys[4]=joyClick, keys[5]=menu, keys[6]=A/X, keys[7]=B/Y,
// keys[8]=trigAnalog (0..255), keys[9]=gripAnalog (0..255), keys[10]=battery (0..100).
inline void NormalizeControllerInput(const int keys[11], ControllerInput& out) {
    out = ControllerInput{};
    if (!keys) return;
    out.joyX = std::clamp(float(keys[0] - 128) / 127.0f, -1.0f, 1.0f);
    out.joyY = std::clamp(float(keys[1] - 128) / 127.0f, -1.0f, 1.0f);
    out.triggerClick = (keys[2] != 0);
    out.gripClick = (keys[3] != 0);
    out.joyClick = (keys[4] != 0);
    out.menu = (keys[5] != 0);
    out.primary = (keys[6] != 0);
    out.secondary = (keys[7] != 0);
    out.trigger = keys[8] > 0 ? std::clamp(float(keys[8]) / 255.0f, 0.0f, 1.0f) : (out.triggerClick ? 1.0f : 0.0f);
    out.grip = keys[9] > 0 ? std::clamp(float(keys[9]) / 255.0f, 0.0f, 1.0f) : (out.gripClick ? 1.0f : 0.0f);
    out.battery = std::clamp(keys[10], 0, 100);
}

// Clamps a haptic pulse to the CV2 wand's safe range (amplitude 0..1, duration 12..1000 ms).
// Returns false for non-finite, zero, or negative requests.
inline bool ClampHapticPulse(float amplitude, float durationSec, float& outAmp, int& outMs) {
    if (!std::isfinite(amplitude) || !std::isfinite(durationSec) || amplitude <= 0.0f || durationSec <= 0.0f)
        return false;
    outAmp = std::clamp(amplitude, 0.0f, 1.0f);
    // Clamp in floating point before converting: a huge finite duration (FLT_MAX / >= 2147483.7 s)
    // overflows std::lround -> int and the integer clamp below would pick the shortest pulse (12 ms)
    // instead of the longest (1000 ms).
    const double clampedSec = std::clamp(double(durationSec), 0.012, 1.0);
    outMs = static_cast<int>(std::lround(clampedSec * 1000.0));
    return true;
}

// Estimates controller linear velocity from consecutive samples, clamping to 20 m/s
// and returning zero when dt is outside [2 ms, 200 ms] or inputs are non-finite.
inline Vec3 ComputeLinearVelocity(const Vec3& prevPos, const Vec3& currPos, int64_t dtNs) {
    if (dtNs < 2'000'000LL || dtNs > 200'000'000LL) return Vec3{};
    if (!IsFinite(prevPos) || !IsFinite(currPos)) return Vec3{};
    const float invDt = float(1'000'000'000.0 / double(dtNs));
    Vec3 v = (currPos - prevPos) * invDt;
    const float speed = Length(v);
    if (!std::isfinite(speed)) return Vec3{};
    constexpr float kMaxSpeedMps = 20.0f;
    if (speed > kMaxSpeedMps) v = v * (kMaxSpeedMps / speed);
    return v;
}

// Estimates angular velocity (rad/s) from consecutive orientations, clamping to 25 rad/s
// and returning zero when dt is outside [2 ms, 200 ms] or inputs are non-finite.
inline Vec3 ComputeAngularVelocity(const Quat& prevQ, const Quat& currQ, int64_t dtNs) {
    if (dtNs < 2'000'000LL || dtNs > 200'000'000LL) return Vec3{};
    const Quat p = SanitizeUnitQuat(prevQ);
    const Quat c = SanitizeUnitQuat(currQ);
    Quat d = SanitizeUnitQuat(c * p.Conjugate());
    if (d.w < 0.f) d = {-d.x, -d.y, -d.z, -d.w};
    const float s = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (!(s > 1e-6f) || !std::isfinite(s)) return Vec3{};
    const float angle = 2.f * std::atan2(s, d.w);
    const float invDt = float(1'000'000'000.0 / double(dtNs));
    Vec3 w = Vec3{d.x, d.y, d.z} * (angle / s * invDt);
    const float mag = Length(w);
    if (!std::isfinite(mag)) return Vec3{};
    constexpr float kMaxRadPerSec = 25.0f;
    if (mag > kMaxRadPerSec) w = w * (kMaxRadPerSec / mag);
    return w;
}

// Computes time remaining until the next vsync display slot from PVR::GetFractionalVsync().
// Returns one full period as a safe fallback if fracVsync is non-finite or out of range.
inline int64_t PredictDisplayOffsetNs(double fracVsync, int64_t periodNs) {
    if (periodNs <= 0) return 0;
    if (!std::isfinite(fracVsync) || fracVsync < 0.0) return periodNs;
    const double frac = fracVsync - std::floor(fracVsync);
    const double remain = (frac >= 0.0 && frac < 1.0) ? (1.0 - frac) : 1.0;
    return int64_t(std::llround(remain * double(periodNs)));
}

}  // namespace rv::pico_legacy
