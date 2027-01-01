// Digital automatic gain control for the mic chain: keeps speech near a target level so
// users of quiet microphones don't have to push the volume slider to its 300% stop.
// Pure logic so tools/headset-tests can verify it on the host.
#pragma once

#include <algorithm>
#include <cmath>

namespace rc {

// Speech RMS target, linear (1.0 = full scale). About -24 dBFS: comfortably above the
// noise floor, well inside the soft-limiter's headroom even at 300% total gain.
inline constexpr float kMicAgcTargetRms = 0.06f;
// AGC gain bounds. The product with the user's slider gain is clamped again to the
// user-facing [0, 3] range before it touches samples.
inline constexpr float kMicAgcMinGain = 0.5f;
inline constexpr float kMicAgcMaxGain = 3.f;
// Below this RMS a frame is room tone, not speech: AGC must not chase it.
inline constexpr float kMicAgcMinSpeechRms = 0.008f;  // ~ -42 dBFS
// Per 10 ms frame approach factor: continuous speech reaches ~90% of the correction in
// about one second, which is fast enough to fix a quiet mic and slow enough to never pump.
inline constexpr float kMicAgcApproach = 0.03f;

struct MicAgcState {
    float gain = 1.f;       // AGC multiplier; stays where it was last calibrated while silent
    float speechRms = 0.f;  // smoothed speech level, linear
};

// Advances the AGC by one 10 ms frame.
//   speechRms: post-suppression frame RMS (0..1)
//   speech:    whether the frame carries voice (RNNoise VAD when available, RMS heuristic otherwise)
//   enabled:   the user's automatic-gain switch
// Returns the AGC gain to apply. Disabled or silent frames leave the calibration untouched,
// so the level never drifts while nobody talks.
inline float MicAgcNext(MicAgcState& st, float speechRms, bool speech, bool enabled) {
    if (!enabled) {
        st.gain = 1.f;
        return st.gain;
    }
    if (speech && speechRms > kMicAgcMinSpeechRms && std::isfinite(speechRms)) {
        st.speechRms = st.speechRms * 0.9f + speechRms * 0.1f;
        const float want = kMicAgcTargetRms / std::max(st.speechRms, 1e-6f);
        const float target = std::clamp(want, kMicAgcMinGain, kMicAgcMaxGain);
        st.gain = std::clamp(st.gain + (target - st.gain) * kMicAgcApproach, kMicAgcMinGain, kMicAgcMaxGain);
    }
    return st.gain;
}

// Total gain a frame is multiplied by: the slider's gain times the AGC correction, clamped
// to the user-facing bounds so a loud mic plus a pushed slider can never exceed 300%.
inline float MicAgcEffectiveGain(float userGain, float agcGain) {
    const float user = std::isfinite(userGain) ? std::clamp(userGain, 0.f, 3.f) : 1.f;
    const float agc = std::isfinite(agcGain) ? std::clamp(agcGain, 0.f, 3.f) : 1.f;
    return std::clamp(user * agc, 0.f, 3.f);
}

}  // namespace rc
