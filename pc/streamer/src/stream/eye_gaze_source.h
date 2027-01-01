#pragma once

#include <cmath>
#include <cstdint>

#include "rc/protocol.h"

namespace rcs {

// Live eye-gaze arbitration (v3 design §6.2):
//   BuiltinOpenXR (priority 1) > ExternalOsc (priority 2, only when externalEyeTracking allows
//   it and the last valid sample is fresh) > FallbackCenter (tracked=false, zero rebuild).
// Pure and stateless: the caller owns the cached payloads and timestamps and passes nowNs, so
// this header pulls no Windows/D3D11 headers and never calls rc::NowNs(), SettingsStore or App.
enum class EyeGazeSource : uint8_t {
    FallbackCenter = 0,
    BuiltinOpenXR = 1,
    ExternalOsc = 2,
};

static constexpr int64_t kEyeSourceTimeoutNs = 1'500'000'000LL;  // 1500 ms silent-source timeout

inline const char* EyeGazeSourceName(EyeGazeSource source) {
    switch (source) {
        case EyeGazeSource::BuiltinOpenXR:
            return "BuiltinOpenXR";
        case EyeGazeSource::ExternalOsc:
            return "ExternalOsc";
        case EyeGazeSource::FallbackCenter:
            break;
    }
    return "FallbackCenter";
}

// Coordinate finiteness only; flags == 0 is checked by the validity/selection gates below so
// a zero-flag packet can never pass validity just because its floats happen to be finite.
inline bool IsFiniteGaze(const rc::GazePayload& gaze) {
    for (int eye = 0; eye < 2; ++eye) {
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(gaze.gaze[eye][axis])) return false;
        }
    }
    return true;
}

// A usable external gaze sample must carry at least one valid eye flag and finite floats.
inline bool IsExternalGazeValid(const rc::GazePayload& gaze) {
    return gaze.flags != 0 && IsFiniteGaze(gaze);
}

// Freshness on a monotonic clock: timestamps in the future or at/before epoch are not trusted.
inline bool IsGazeSampleFresh(int64_t lastNs, int64_t nowNs) {
    return lastNs > 0 && nowNs >= lastNs && (nowNs - lastNs) <= kEyeSourceTimeoutNs;
}

struct EyeGazeCandidates {
    rc::GazePayload builtin{};
    int64_t lastBuiltinNs = 0;
    rc::GazePayload external{};
    int64_t lastExternalNs = 0;
    bool externalAllowed = false;
};

struct EyeGazeChoice {
    EyeGazeSource source = EyeGazeSource::FallbackCenter;
    bool tracked = false;
    rc::GazePayload gaze{};  // flags == 0 on FallbackCenter so PlaceFovea holds then recenters smoothly
};

// Selects which source supplies gaze at nowNs. Payloads with flags == 0 or non-finite floats
// never win even if a timestamp looks fresh; FallbackCenter always returns a flags == 0 payload
// and never mutates fovea geometry (no stream restart, no foveatedEyeWidth/foveaSize changes).
inline EyeGazeChoice SelectEyeGaze(const EyeGazeCandidates& in, int64_t nowNs) {
    EyeGazeChoice out;
    if (in.builtin.flags != 0 && IsFiniteGaze(in.builtin) &&
        IsGazeSampleFresh(in.lastBuiltinNs, nowNs)) {
        out.source = EyeGazeSource::BuiltinOpenXR;
        out.tracked = true;
        out.gaze = in.builtin;
        return out;
    }
    if (in.externalAllowed && in.external.flags != 0 && IsFiniteGaze(in.external) &&
        IsGazeSampleFresh(in.lastExternalNs, nowNs)) {
        out.source = EyeGazeSource::ExternalOsc;
        out.tracked = true;
        out.gaze = in.external;
        return out;
    }
    out.source = EyeGazeSource::FallbackCenter;
    out.tracked = false;
    out.gaze = rc::GazePayload{};
    out.gaze.flags = 0;
    return out;
}

}  // namespace rcs
