// A61: where the full-density square goes in one eye. Pure so the tests can pin the
// arithmetic - the two failure modes it exists for (a zero-sum tangent pair and a
// non-finite gaze sample) both used to produce a NaN corner that the 0.04 move
// threshold then kept forever.
#pragma once

#include <algorithm>
#include <cmath>

#include "stream_profile.h"

namespace rc {

// `halves` is the eye's fov tangents (left, right, up, down); `gaze` is the eye's look
// vector (x right, y up, z forward as a negative), or nullptr. `s` is the remembered
// top-left corner and doubles as the hysteresis state. `placed` is false on the first
// frame and after a reset.
//
// An unusable pair falls back to the eye's centre: the squeezed size and the
// VrFoveationMetadata sent with the frame must describe the same square, and the centre
// needs no fov. The square is geometrically correct wherever it sits - a wrong place
// only puts the sharp region away from the lens centre.
inline void FoveaSquare(const float halves[4], const float* gaze, float f, bool placed, float s[2]) {
    float u = 0.5f, v = 0.5f;
    if (PlausibleFovPair(halves[0], halves[1]) && PlausibleFovPair(halves[2], halves[3])) {
        u = halves[0] / (halves[0] + halves[1]);  // straight ahead
        v = halves[2] / (halves[2] + halves[3]);
        if (gaze && gaze[2] < -0.2f) {
            u = (gaze[0] / -gaze[2] + halves[0]) / (halves[0] + halves[1]);
            v = (halves[2] - gaze[1] / -gaze[2]) / (halves[2] + halves[3]);
        }
        // A non-finite gaze sample is as unusable as a missing fov.
        if (!std::isfinite(u)) u = 0.5f;
        if (!std::isfinite(v)) v = 0.5f;
    }
    // Sanitize the square size first: std::clamp requires lo <= hi, so f > 1 or NaN
    // would be UB / leak NaN into the placement.
    const float safeF = (std::isfinite(f) && f > 0.0f) ? (f < 1.0f ? f : 1.0f) : 0.0f;
    const float x = std::clamp(u - safeF / 2, 0.f, 1.f - safeF);
    const float y = std::clamp(v - safeF / 2, 0.f, 1.f - safeF);
    // Move only on a real move: when actively tracking gaze (gaze != nullptr), use a tight 0.008 threshold
    // for responsive low-latency tracking. When fallback to lens centre (gaze == nullptr), keep the 0.04
    // hysteresis gate to protect reference frames and avoid jitter.
    const float moveThresh = (gaze && gaze[2] < -0.2f) ? 0.008f : 0.04f;
    if (!placed || !std::isfinite(s[0]) || !std::isfinite(s[1]) || std::fabs(x - s[0]) > moveThresh ||
        std::fabs(y - s[1]) > moveThresh) {
        s[0] = x;
        s[1] = y;
    }
}

// Task 4.2: Snap a normalized fovea origin `a` in [0, 1 - fSize] so that inside
// [a, a + fSize), PC Foveator::Squeeze and headset kFoveateFs both shift by an exact
// EVEN integer number of source pixels:
//     deltaPx = a * (1 - density) * eyeDim = 2 * N
// An even integer shift preserves 1:1 luma texel centers (eliminating double-bilinear
// softening) and locks 2x2 NV12/P010 chroma blocks in phase.
inline float SnapFoveaOriginToEvenPixels(float a, float fSize, float density, uint32_t eyeDim) {
    // Sanitize the square size before computing the range: a -Inf fSize used to make
    // maxStart +Inf and the non-finite fallback returned +Inf.
    const float safeF = std::isfinite(fSize) ? std::clamp(fSize, 0.0f, 1.0f) : 1.0f;
    const float maxStart = 1.0f - safeF;
    if (!std::isfinite(a) || !std::isfinite(fSize) || !std::isfinite(density))
        return std::clamp(0.5f * maxStart, 0.0f, maxStart);
    const float clampedA = std::clamp(a, 0.0f, maxStart);
    if (eyeDim < 4u || density >= 1.0f - 1e-4f || maxStart <= 1e-5f) return clampedA;
    const double spanPx = double(1.0f - std::max(1e-3f, density)) * double(eyeDim);
    if (spanPx < 2.0) return clampedA;
    const double maxEvenPx = std::floor(double(maxStart) * spanPx / 2.0) * 2.0;
    const double targetEvenPx = std::clamp(std::round(double(clampedA) * spanPx / 2.0) * 2.0, 0.0, maxEvenPx);
    return std::clamp(float(targetEvenPx / spanPx), 0.0f, maxStart);
}

// Two-frame confirmation for saccade bypass. A single-frame downward blink spike from an
// external eye tracker (e.g. PaperTracker) must not snap the fovea box; a real jump keeps its
// target displaced from the pre-jump anchor in a consistent direction on the next frame too.
struct FoveaSaccadeGate {
    float startX = 0.0f, startY = 0.0f;
    float dirX = 0.0f, dirY = 0.0f;
    int frames = 0;

    void Reset() {
        startX = startY = dirX = dirY = 0.0f;
        frames = 0;
    }

    bool Confirm(bool candidate, float targetX, float targetY, float currentX, float currentY) {
        if (!std::isfinite(targetX) || !std::isfinite(targetY) ||
            !std::isfinite(currentX) || !std::isfinite(currentY)) {
            Reset();
            return false;
        }
        if (frames == 0) {
            if (!candidate) return false;
            startX = currentX;
            startY = currentY;
            dirX = targetX - currentX;
            dirY = targetY - currentY;
            if (std::hypot(dirX, dirY) < 0.05f) {
                Reset();
                return false;
            }
            frames = 1;
            return false;
        }
        const float dx = targetX - startX;
        const float dy = targetY - startY;
        const float len = std::hypot(dx, dy);
        const float plen = std::hypot(dirX, dirY);
        const float cosDir = (len > 1e-6f && plen > 1e-6f) ? (dx * dirX + dy * dirY) / (len * plen) : 0.0f;
        if (len >= 0.06f && cosDir >= 0.7f) {
            dirX = dx;
            dirY = dy;
            frames = std::min(frames + 1, 2);
            return frames >= 2;
        }
        const float remainX = targetX - currentX, remainY = targetY - currentY;
        if (candidate && std::hypot(remainX, remainY) >= 0.08f) {
            startX = currentX;
            startY = currentY;
            dirX = remainX;
            dirY = remainY;
            frames = 1;
        } else {
            Reset();
        }
        return false;
    }
};

}  // namespace rc