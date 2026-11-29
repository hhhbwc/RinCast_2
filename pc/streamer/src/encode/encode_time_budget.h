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
