#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rcs {

// Visits the last `count` entries written before monotonic index `end` in a ring
// of `capacity` slots. Uses unsigned subtraction (`end - count`) and modular offset
// arithmetic so uint32_t index wraparound never causes early loop exit.
template <typename Fn>
inline void VisitDiagRing(uint32_t end, uint32_t count, uint32_t capacity, Fn&& fn) {
    if (capacity == 0 || count == 0) return;
    count = std::min(count, capacity);
    const uint32_t start = end - count;
    for (uint32_t n = 0; n < count; ++n) {
        fn((start + n) % capacity);
    }
}

// Computes positive elapsed nanoseconds `(nowNs - sinceNs)` in the integer domain
// before converting to double, preserving single-nanosecond precision above 2^53
// and clamping invalid/skewed timestamps to 0.0.
inline double ElapsedPositiveNs(int64_t nowNs, uint64_t sinceNs) {
    if (!sinceNs || nowNs <= 0) return 0.0;
    const uint64_t nowU = uint64_t(nowNs);
    return nowU > sinceNs ? double(nowU - sinceNs) : 0.0;
}

// Computes `given - bridgeReplaced` with a lower bound of 0 so separate atomic
// counter exchanges on a 10 s boundary cannot underflow uint32_t.
inline uint32_t BoundedConvertedCount(uint32_t given, uint32_t bridgeReplaced) {
    return given > bridgeReplaced ? (given - bridgeReplaced) : 0u;
}

// Head motion for the 1 s VR diag. Missing tracking is invalid, never a zero speed.
// A headset that cannot report OpenXR velocity sends zeros; position and orientation
// deltas still show sitting, standing, walking, and turning.
struct HeadMotionState {
    bool havePrev = false;
    float prevPos[3] = {};
    float prevOri[4] = {0.f, 0.f, 0.f, 1.f};
    int64_t prevNs = 0;
};

struct HeadMotionSample {
    bool valid = false;
    bool linKnown = false;
    float angDegS = 0.f;
    float linCmS = 0.f;
    float moveCm = 0.f;
};

inline float HeadVecLen3(const float* v) {
    return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

inline float HeadOrientationDeltaDeg(const float* before, const float* now) {
    const float ax = -before[0], ay = -before[1], az = -before[2], aw = before[3];
    const float bx = now[0], by = now[1], bz = now[2], bw = now[3];
    float dx = aw * bx + ax * bw + ay * bz - az * by;
    float dy = aw * by - ax * bz + ay * bw + az * bx;
    float dz = aw * bz + ax * by - ay * bx + az * bw;
    float dw = aw * bw - ax * bx - ay * by - az * bz;
    if (dw < 0.f) {
        dx = -dx;
        dy = -dy;
        dz = -dz;
        dw = -dw;
    }
    const float s = std::sqrt(dx * dx + dy * dy + dz * dz);
    return 2.f * std::atan2(s, dw) * 57.2957795f;
}

inline HeadMotionSample SampleHeadMotion(HeadMotionState& state, bool hmdValid, const float* position,
                                         const float* orientation, const float* linearVelocity,
                                         const float* angularVelocity, int64_t sampleNs) {
    HeadMotionSample out;
    if (!hmdValid || !position || !orientation || !linearVelocity || !angularVelocity) {
        state.havePrev = false;  // a tracking loss breaks the baseline: the next sample starts fresh
        return out;
    }
    bool finite = true;
    for (int i = 0; i < 3; i++) finite = finite && std::isfinite(position[i]) && std::isfinite(linearVelocity[i]);
    for (int i = 0; i < 4; i++) finite = finite && std::isfinite(orientation[i]);
    for (int i = 0; i < 3; i++) finite = finite && std::isfinite(angularVelocity[i]);
    if (!finite) {
        // Never let a NaN sample poison prevPos/prevOri for every later frame.
        state.havePrev = false;
        return out;
    }
    out.valid = true;
    out.angDegS = HeadVecLen3(angularVelocity) * 57.2957795f;
    const float linMs = HeadVecLen3(linearVelocity);
    float moveM = 0.f;
    float dispMs = 0.f;
    float angFromOri = 0.f;
    if (state.havePrev && sampleNs > state.prevNs) {
        const float dx = position[0] - state.prevPos[0];
        const float dy = position[1] - state.prevPos[1];
        const float dz = position[2] - state.prevPos[2];
        moveM = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float dt = float(sampleNs - state.prevNs) * 1e-9f;
        if (dt > 0.f) {
            dispMs = moveM / dt;
            angFromOri = HeadOrientationDeltaDeg(state.prevOri, orientation) / dt;
        }
        out.linKnown = true;
    } else if (linMs > 0.f) {
        out.linKnown = true;
    }
    if (out.angDegS == 0.f && angFromOri > 0.f) out.angDegS = angFromOri;
    const float linUse = linMs > 0.f ? linMs : dispMs;
    out.linCmS = linUse * 100.f;
    out.moveCm = moveM * 100.f;
    state.prevPos[0] = position[0];
    state.prevPos[1] = position[1];
    state.prevPos[2] = position[2];
    state.prevOri[0] = orientation[0];
    state.prevOri[1] = orientation[1];
    state.prevOri[2] = orientation[2];
    state.prevOri[3] = orientation[3];
    state.prevNs = sampleNs;
    state.havePrev = true;
    return out;
}

}  // namespace rcs

