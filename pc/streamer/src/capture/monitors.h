#pragma once

#include "win_compat.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace rcs {

// Converts a DisplayConfig rational refresh rate to Hz, falling back to 60 Hz when degenerate.
// Prevents zero-denominator, zero-numerator, or bogus driver values from poisoning capture pacing.
// Called by QueryDisplayConfig() in monitors.cpp and unit-tested by rincast-streamer-tests.
inline double SanitizeRefreshHz(uint32_t numerator, uint32_t denominator) {
    if (denominator == 0 || numerator == 0) return 60.0;
    const double hz = double(numerator) / double(denominator);
    if (!std::isfinite(hz) || hz < 10.0 || hz > 1000.0) return 60.0;
    return hz;
}

struct MonitorInfo {
    int index = 0;              // stable order: primary first, then left-to-right
    std::string id;             // \\.\DISPLAY1
    std::string name;           // "DELL U2720Q"
    RECT desktopRect{};         // virtual desktop coordinates
    int width = 0;              // native mode, unrotated
    int height = 0;
    bool primary = false;
    LUID adapterLuid{};
    double refreshHz = 60;
    int rotation = 0;           // 0/90/180/270
    float sdrWhiteLevel = 1.0f; // Windows HDR SDR white level multiplier (SDRWhiteLevel / 1000.0f)
};

std::vector<MonitorInfo> EnumerateMonitors();

}  // namespace rcs
