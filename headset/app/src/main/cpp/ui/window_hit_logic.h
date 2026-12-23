// Ray-to-window projection shared by the window hit test (window.cpp) and headless tests.
#pragma once

#include <cmath>

namespace rv {

// Intersects a ray given in the window's local frame (origin at the window centre, +Z out of
// the screen) with the content pane. Flat windows sit on z = 0; curved windows lie on a cylinder
// of radius `curveRadius` centred at (0, *, curveRadius).
// With `requireBounds` the hit is rejected outside the pane. Without it the ray is projected
// onto the pane even when it misses, so a pointer captured by a press can keep sliding past the
// edge and release outside.
inline bool ProjectWindowRayUv(float ox, float oy, float oz, float dx, float dy, float dz, float widthM,
                               float heightM, float curveRadius, bool requireBounds, float& tOut, float& uOut,
                               float& vOut) {
    if (!(widthM > 0.f) || !(heightM > 0.f)) return false;
    const float hw = widthM * 0.5f, hh = heightM * 0.5f;
    if (curveRadius <= 0.f) {
        if (std::fabs(dz) < 1e-6f) return false;
        const float t = -oz / dz;
        if (t < 0.f) return false;
        const float x = ox + dx * t, y = oy + dy * t;
        if (requireBounds && (std::fabs(x) > hw || std::fabs(y) > hh)) return false;
        tOut = t;
        uOut = x / widthM + 0.5f;
        vOut = 0.5f - y / heightM;
        return true;
    }
    const float R = curveRadius;
    const float a = dx * dx + dz * dz;
    const float b = 2.f * (ox * dx + (oz - R) * dz);
    const float c = ox * ox + (oz - R) * (oz - R) - R * R;
    const float disc = b * b - 4.f * a * c;
    if (a < 1e-8f || disc < 0.f) return false;
    const float sq = std::sqrt(disc);
    const float ts[2] = {(-b - sq) / (2.f * a), (-b + sq) / (2.f * a)};
    for (float t : ts) {
        if (t < 0.f) continue;
        const float x = ox + dx * t, y = oy + dy * t, z = oz + dz * t;
        if (z > R) continue;  // only the half of the cylinder behind the axis
        const float arc = std::atan2(x, R - z) * R;
        if (requireBounds && (std::fabs(arc) > hw || std::fabs(y) > hh)) continue;
        tOut = t;
        uOut = arc / widthM + 0.5f;
        vOut = 0.5f - y / heightM;
        return true;
    }
    return false;
}

}  // namespace rv
