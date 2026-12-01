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

// Neo 2 panel: 2048x2160 per eye, 75 Hz (early firmware 72 Hz).
inline constexpr uint32_t kNeo2EyeWidth = 2048;
inline constexpr uint32_t kNeo2EyeHeight = 2160;
inline constexpr float kNeo2RefreshHz = 75.0f;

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

}  // namespace rv::pico_legacy
