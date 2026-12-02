#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rcvr {

inline float SanitizeRefreshRate(float hz, float fallback = 90.0f) {
    if (!std::isfinite(hz) || hz < 20.0f || hz > 480.0f) return fallback;
    return hz;
}

inline int64_t VsyncPeriodNsFromHz(float hz, float fallback = 90.0f) {
    const float validHz = SanitizeRefreshRate(hz, fallback);
    return static_cast<int64_t>(1e9 / static_cast<double>(validHz));
}

inline bool IsValidLiveDisplayConfig(uint32_t eyeWidth, uint32_t eyeHeight, float refreshRate,
                                     float ipd, const float fovTan[8]) {
    if (eyeWidth == 0 || eyeHeight == 0 || eyeWidth > 16384 || eyeHeight > 16384) return false;
    if (!std::isfinite(refreshRate) || refreshRate < 20.0f || refreshRate > 480.0f) return false;
    if (!std::isfinite(ipd) || ipd < 0.0f || ipd > 0.2f) return false;
    if (!fovTan) return false;
    for (int i = 0; i < 8; i++) {
        if (!std::isfinite(fovTan[i])) return false;
    }
    return true;
}

// Euclidean floor division (b > 0) so NextVsyncNs never skips a vsync when now < epoch.
inline int64_t FloorDivNs(int64_t a, int64_t b) {
    int64_t q = a / b;
    int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) --q;
    return q;
}

inline int64_t NextVsyncNs(int64_t now, int64_t epoch, int64_t period, int64_t last = 0) {
    if (period <= 0) period = 11'111'111LL;
    int64_t next = epoch + (FloorDivNs(now - epoch, period) + 1) * period;
    if (last && next - last < period / 2) next += period;
    return next;
}

}  // namespace rcvr
