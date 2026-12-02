#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace rcs {

inline int NextLowerPreset(int preset) {
    if (preset == 3) return 2;
    if (preset == 2) return 1;
    return preset;
}

inline int ChooseInitialNvencPreset(bool desktop, bool isModernRtx, int encoderEngines,
                                    uint32_t width, uint32_t height, float fps, bool tenBit) {
    if (desktop) return 4;
    if (!isModernRtx) return 1;
    const double safeFps = (std::isfinite(fps) && fps > 0.0f) ? double(fps) : 90.0;
    const double mpixPerSec = (double(width) * double(height) * safeFps) / 1e6;
    const double bitDepthFactor = tenBit ? 1.15 : 1.0;
    const double engineDivisor = encoderEngines >= 2 ? 1.7 : 1.0;
    const double effectiveLoad = (mpixPerSec * bitDepthFactor) / engineDivisor;
    if (effectiveLoad >= 950.0) return 1;
    if (effectiveLoad >= 550.0) return 2;
    return 3;
}

inline double PresetLatencyThresholdMs(double targetHz) {
    return targetHz > 0.0 ? 850.0 / targetHz : 0.0;
}

class PresetLatencyGate {
   public:
    int Observe(int preset, double p50Ms, double targetHz) {
        if (preset <= 1 || targetHz <= 0.0 || !std::isfinite(p50Ms) || p50Ms <= PresetLatencyThresholdMs(targetHz)) {
            m_consecutive = 0;
            return preset;
        }
        if (++m_consecutive < 2) return preset;
        m_consecutive = 0;
        return NextLowerPreset(preset);
    }

   private:
    int m_consecutive = 0;
};

inline double Median(std::vector<double> samples) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const size_t mid = samples.size() / 2;
    return samples.size() % 2 ? samples[mid] : (samples[mid - 1] + samples[mid]) * 0.5;
}

}  // namespace rcs
