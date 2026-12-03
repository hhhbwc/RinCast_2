#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace rv {

struct MonitorLayoutDesc {
    int width = 0;
    int height = 0;
};

// Returns true when desktop monitors must be laid out again: first layout, monitor
// count or stream-ID set changed, or any monitor's pixel dimensions changed.
inline bool ShouldRelayoutMonitors(bool alreadyLaidOut,
                                   const std::map<uint8_t, MonitorLayoutDesc>& previous,
                                   const std::map<uint8_t, MonitorLayoutDesc>& next) {
    if (!alreadyLaidOut || previous.size() != next.size()) return true;
    for (const auto& [id, d] : next) {
        const auto it = previous.find(id);
        if (it == previous.end() || it->second.width != d.width || it->second.height != d.height) return true;
    }
    return false;
}

// Computes yaw angles (in degrees, left-to-right) for monitors arranged around the user
// at `distance` metres with at least `gapM` metres of clearance between adjacent edges.
// Uses max(arcSpan, tangentChordSpan) so neither curved nor flat tangent panels overlap.
inline std::vector<float> ComputeMonitorArcYawDeg(const std::vector<float>& widths, float distance, float gapM) {
    constexpr float kRadToDeg = 57.29577951308232f;
    std::vector<float> yaws(widths.size(), 0.f);
    if (widths.empty()) return yaws;
    const float d = std::max(0.25f, distance);
    const float gapAngle = std::max(0.f, gapM) / d;

    std::vector<float> spans(widths.size(), 0.f);
    float totalAngle = gapAngle * float(widths.size() - 1);
    for (size_t i = 0; i < widths.size(); ++i) {
        const float w = std::max(0.05f, widths[i]);
        const float arcSpan = w / d;
        const float flatSpan = 2.f * std::atan((w * 0.5f) / d);
        spans[i] = std::max(arcSpan, flatSpan);
        totalAngle += spans[i];
    }

    float cursor = -totalAngle * 0.5f;
    for (size_t i = 0; i < widths.size(); ++i) {
        const float centerRad = cursor + spans[i] * 0.5f;
        yaws[i] = centerRad * kRadToDeg;
        cursor += spans[i] + gapAngle;
    }
    return yaws;
}

// Separates adjacent monitors sorted left-to-right in `yawsDeg` whenever a manual drag or
// resize caused two monitors to overlap. Keeps `anchorIndex` (when in range) fixed and nudges
// neighbors outward so the user's moved/resized monitor stays where they placed it.
// Returns true if any monitor yaw was adjusted.
inline bool ResolveMonitorArcOverlap(std::vector<float>& yawsDeg, const std::vector<float>& widths,
                                     const std::vector<float>& distances, float gapM, int anchorIndex = -1) {
    constexpr float kRadToDeg = 57.29577951308232f;
    const size_t n = yawsDeg.size();
    if (n < 2 || widths.size() != n || distances.size() != n) return false;

    auto halfSpanDeg = [&](size_t i) {
        const float d = std::max(0.25f, distances[i]);
        const float w = std::max(0.05f, widths[i]);
        const float spanRad = std::max(w / d, 2.f * std::atan((w * 0.5f) / d));
        return 0.5f * spanRad * kRadToDeg;
    };
    auto minDeltaDeg = [&](size_t left, size_t right) {
        const float dAvg = 0.5f * (std::max(0.25f, distances[left]) + std::max(0.25f, distances[right]));
        return halfSpanDeg(left) + halfSpanDeg(right) + (std::max(0.f, gapM) / dAvg) * kRadToDeg;
    };

    bool moved = false;
    const int anchor = (anchorIndex >= 0 && size_t(anchorIndex) < n) ? anchorIndex : int(n / 2);
    // Push monitors to the right of anchor outward.
    for (size_t i = size_t(anchor); i + 1 < n; ++i) {
        const float need = minDeltaDeg(i, i + 1);
        if (yawsDeg[i + 1] - yawsDeg[i] < need - 1e-3f) {
            yawsDeg[i + 1] = yawsDeg[i] + need;
            moved = true;
        }
    }
    // Push monitors to the left of anchor outward.
    for (size_t i = size_t(anchor); i > 0; --i) {
        const float need = minDeltaDeg(i - 1, i);
        if (yawsDeg[i] - yawsDeg[i - 1] < need - 1e-3f) {
            yawsDeg[i - 1] = yawsDeg[i] - need;
            moved = true;
        }
    }
    return moved;
}

}  // namespace rv
