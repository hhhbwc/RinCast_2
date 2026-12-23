#pragma once

#include <algorithm>
#include <cmath>

namespace rc {

// Soft-knee noise gate thresholds for the headset microphone chain.
//
// The caller measures RMS BEFORE noise suppression (after the 80 Hz high-pass) and feeds it
// into this gate, so a suppressor can never push speech below the gate threshold and close it
// (the old order measured AFTER suppression: NS attenuation -> gate saw quiet -> gate closed
// to -32 dB -> NS + gate stacked to a near-silent state, then a loud syllable snapped both open).
//
// Closed-state depth is bounded as well: -10 dB at 50% suppression strength, -20 dB at 100%,
// never deeper, so quiet words stay audible instead of vanishing.
struct MicGateThresholds {
    float openRms;    // RMS at/above which the gate opens fully
    float closeRms;   // RMS below which the gate settles to floorGain
    float floorGain;  // retained gain while closed (bounded)
};

inline MicGateThresholds MicGateThresholdsFor(float noiseFloorRms, float strength) {
    const float s = std::isfinite(strength) ? std::clamp(strength, 0.f, 1.f) : 0.5f;
    const float nf = std::isfinite(noiseFloorRms) ? std::clamp(noiseFloorRms, 0.0012f, 0.012f) : 0.004f;
    MicGateThresholds t{};
    t.openRms = std::max(0.0032f, nf * (1.8f + 0.25f * s));
    t.closeRms = t.openRms * 0.65f;
    t.floorGain = std::clamp(std::pow(0.10f, s), 0.10f, 0.60f);
    return t;
}

}  // namespace rc
