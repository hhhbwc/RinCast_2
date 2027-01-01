#pragma once

// Pure policy for how the PC applies Windows' recording volume on the virtual microphone.
// Kept COM-free and header-only so it can be unit-tested offline.
//
// Background (measured on Windows 11 with Steam Streaming Microphone):
// - Steam's virtual microphone driver APPLIES the capture endpoint's Windows volume itself.
//   Its volume scale is [-96 dB .. +30 dB], non-linear in the 0..1 slider scalar: scalar 1.0
//   is +22..30 dB (tens of times amplification), scalar 0.537 is 0 dB, and scalar 0.31 is -8.3 dB.
// - Multiplying the mic samples by 10^(dB/20) in the streamer on top of that applies the volume a
//   second time. At Windows volume 31% (-8.33 dB) the result is 0.383 * 0.383 = 0.147 (-16.6 dB):
//   the user has to push the headset mic slider to its 300% ceiling to reach ~45% of normal loudness.
// - RinCast's own audio driver reports a volume node (-96..0 dB) that it never applies to samples.
//   For that driver only, multiplying by the Windows volume in the streamer is what makes the
//   Windows slider work.

#include <cmath>
#include <string>

namespace rc {

// Multiplication by Windows' capture volume belongs only on paths where the driver itself
// never applies that volume (RinCast's own driver). Steam's path applies it for real.
inline bool ShouldApplyManualEndpointVolume(const std::string& micSet) {
    return micSet == "rincast";
}

// Manual endpoint-volume factor from a measured level in dB. RinCast's node is -96..0 dB so
// the factor stays in [0, 1] (never amplifies).
inline double ManualEndpointVolumeGain(double dbLevel, bool mute, bool applyManual) {
    if (!applyManual) return 1.0;
    if (mute || !std::isfinite(dbLevel)) return mute ? 0.0 : 1.0;
    const double linear = std::pow(10.0, dbLevel / 20.0);
    if (!std::isfinite(linear) || linear < 0.0) return 1.0;
    return linear > 1.0 ? 1.0 : linear;
}

// Whether the virtual microphone's capture endpoint should be brought to 0 dB (unity) when the
// mic link starts, so that Windows volume neither attenuates nor over-amplifies and the headset's
// 100% slider really means 1x.
inline bool ShouldNormalizeCaptureVolumeToZeroDb(bool enabledBySetting) {
    return enabledBySetting;
}

// Levels closer than this to 0 dB are already neutral and are left untouched (so users who
// deliberately keep a small offset do not get their slider moved every session).
inline constexpr double kUnityVolumeToleranceDb = 0.35;

inline bool IsUnityLevelWithinTolerance(double dbLevel) {
    return std::isfinite(dbLevel) && std::fabs(dbLevel) <= kUnityVolumeToleranceDb;
}

// Pure bisection search for the scalar whose endpoint level in dB is closest to 0 dB. Volume
// curves are monotonic (dB grows with scalar); if a read fails we stop and keep the best so far.
class UnityScalarSearch {
   public:
    // Scalar to set before the next measurement (starts at the midpoint of [0, 1]).
    double NextScalar() const { return 0.5 * (lo_ + hi_); }

    // Feeds the measured dB after setting that scalar. Returns false once the search is over
    // (converged, out of iterations, or a failed reading).
    bool Observe(double scalar, double dB) {
        if (!std::isfinite(scalar) || !std::isfinite(dB)) {
            failed_ = true;
            return false;
        }
        const double absDb = std::fabs(dB);
        if (absDb < bestAbsDb_) {
            bestAbsDb_ = absDb;
            bestScalar_ = scalar;
            bestScalarRead_ = true;
        }
        ++iterations_;
        if (absDb <= kUnityVolumeToleranceDb || iterations_ >= kMaxIterations) return false;
        if (dB > 0.0) {
            hi_ = scalar;
        } else {
            lo_ = scalar;
        }
        return true;
    }

    // Best scalar found, or originalScalar when nothing useful was measured.
    double BestScalar(double originalScalar) const { return bestScalarRead_ ? bestScalar_ : originalScalar; }
    double BestAbsDb() const { return bestAbsDb_; }
    int Iterations() const { return iterations_; }

   private:
    static constexpr int kMaxIterations = 18;
    double lo_ = 0.0;
    double hi_ = 1.0;
    double bestScalar_ = -1.0;
    double bestAbsDb_ = 1e9;
    int iterations_ = 0;
    bool bestScalarRead_ = false;
    bool failed_ = false;
};

}  // namespace rc
