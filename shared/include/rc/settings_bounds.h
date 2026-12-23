// Single source of truth for user-tunable bounds that both ends enforce and both UIs
// display. When a bound changes, change it here and rebuild both sides; the WebUI
// slider attributes (pc/streamer/ui/index.html) are plain HTML and must be kept in
// sync by hand.
#pragma once

#include <algorithm>
#include <cmath>

namespace rc::bounds {

// Foveation (0.0 = Auto on every end). The headset is the enforcement point - it
// clamps whatever arrives to this window - so the PC side offers exactly the same.
// WebUI note: a pct-auto slider's leftmost cell IS the Auto slot (app.js maps
// <= auto-floor + 0.005 to 0), so the HTML min/data-auto-floor sit one 0.05 step
// BELOW these minimums (0.15 / 0.20) - same convention as the headset's VR bars.
inline constexpr float kFoveaSizeMin = 0.20f;
inline constexpr float kFoveaSizeMax = 0.80f;
inline constexpr float kFoveaPeripheryMin = 0.25f;
inline constexpr float kFoveaPeripheryMax = 0.80f;

// Bitrate limits (Mbps); the PC backend clamps, both UIs offer the same range.
inline constexpr int kVrBitrateMin = 10;
inline constexpr int kVrBitrateMax = 500;
inline constexpr int kDesktopBitrateMin = 5;
inline constexpr int kDesktopBitrateMax = 200;

// Color boost maxima; the headset VR UI maps its 0-100% sliders onto these.
inline constexpr float kVibranceMax = 0.50f;
inline constexpr float kDarkGammaMax = 0.35f;

// Audio volume and microphone noise suppression bounds shared by both ends.
inline constexpr float kSpeakerVolumeMin = 0.0f;
inline constexpr float kSpeakerVolumeMax = 1.5f;
inline constexpr float kMicVolumeMin = 0.0f;
inline constexpr float kMicVolumeMax = 3.0f;
inline constexpr float kMicNoiseStrengthMin = 0.0f;
inline constexpr float kMicNoiseStrengthMax = 1.0f;
inline constexpr float kMicNoiseStrengthDefault = 0.50f;

// Backwards-compatible mapping between legacy 3-level micNoiseSuppression (0/1/2)
// and continuous micNoiseStrength (0.0 .. 1.0).
inline constexpr float LegacyNoiseLevelToStrength(int level) {
    if (level <= 0) return 0.0f;
    if (level == 1) return kMicNoiseStrengthDefault;
    return 1.0f;
}

inline int NoiseStrengthToLegacyLevel(float strength) {
    if (!std::isfinite(strength) || strength <= 0.005f) return 0;
    if (strength < 0.65f) return 1;
    return 2;
}

}  // namespace rc::bounds
