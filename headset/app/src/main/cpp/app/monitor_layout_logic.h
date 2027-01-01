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

// Places a desktop panel strictly in front of the nearest streamed monitor. The old
// 0.85 m floor could park the taskbar menu behind a close screen (distance 0.80 m),
// so after recenter the menu opened inside the desktop window and was covered.
inline float PanelDistanceInFrontOfMonitor(float preferredDist, float nearestMonitorFront,
                                           float clearanceM, float minDistM = 0.30f) {
    const float preferred = (std::isfinite(preferredDist) && preferredDist > 0.f) ? preferredDist : minDistM;
    if (!std::isfinite(nearestMonitorFront) || nearestMonitorFront >= 9.f) return preferred;
    const float clearance = (std::isfinite(clearanceM) && clearanceM > 0.f) ? clearanceM : 0.05f;
    const float minDist = (std::isfinite(minDistM) && minDistM > 0.f) ? minDistM : 0.30f;
    float dist = std::min(preferred, nearestMonitorFront - clearance);
    if (dist >= nearestMonitorFront - 0.02f) dist = nearestMonitorFront - clearance;
    // A dragged monitor can sit at 0.35 m. The old 0.40 m floor then placed the
    // panel behind the monitor. Stay in front even when that means going under
    // the comfort floor, but never closer than 0.20 m.
    if (dist >= nearestMonitorFront - 0.02f) dist = nearestMonitorFront - std::max(0.05f, clearance);
    const float floor = std::min(minDist, std::max(0.20f, nearestMonitorFront - 0.05f));
    return std::max(floor, dist);
}

// Computes yaw angles (in degrees, left-to-right) for monitors arranged around the user
// at `distance` metres with at least `gapM` metres of clearance between adjacent edges.
// When `curved` is true, uses arc span (w / d); when false (flat/low-curvature panels),
// uses the exact tangent-chord angular span 2*atan((w/2)/d) to avoid wasted bezel gaps.
// When `primaryIndex` is in range, shifts the arc so that monitor anchors near 0 deg
// while keeping the full array inside [-175, +175] deg.
inline std::vector<float> ComputeMonitorArcYawDeg(const std::vector<float>& widths, float distance, float gapM,
                                                  bool curved = true, int primaryIndex = -1) {
    constexpr float kRadToDeg = 57.29577951308232f;
    constexpr float kMaxFiniteDim = 1e4f;
    std::vector<float> yaws(widths.size(), 0.f);
    if (widths.empty()) return yaws;
    const float d = (std::isfinite(distance) && distance > 0.25f) ? std::min(distance, kMaxFiniteDim) : 0.25f;
    const float safeGap = (std::isfinite(gapM) && gapM > 0.f) ? std::min(gapM, kMaxFiniteDim) : 0.f;
    const float gapAngle = safeGap / d;

    std::vector<float> spans(widths.size(), 0.f);
    float totalAngle = gapAngle * float(widths.size() - 1);
    for (size_t i = 0; i < widths.size(); ++i) {
        const float w = (std::isfinite(widths[i]) && widths[i] > 0.05f) ? std::min(widths[i], kMaxFiniteDim) : 0.05f;
        const float arcSpan = w / d;
        const float flatSpan = 2.f * std::atan((w * 0.5f) / d);
        spans[i] = curved ? arcSpan : flatSpan;
        totalAngle += spans[i];
    }

    float cursor = -totalAngle * 0.5f;
    for (size_t i = 0; i < widths.size(); ++i) {
        const float centerRad = cursor + spans[i] * 0.5f;
        yaws[i] = centerRad * kRadToDeg;
        cursor += spans[i] + gapAngle;
    }
    if (primaryIndex >= 0 && size_t(primaryIndex) < yaws.size()) {
        const float shift = yaws[size_t(primaryIndex)];
        const float minShift = yaws.back() - 175.f;
        const float maxShift = yaws.front() + 175.f;
        const float clampedShift = (minShift <= maxShift) ? std::clamp(shift, minShift, maxShift) : 0.f;
        for (float& y : yaws) y -= clampedShift;
    }
    return yaws;
}

// Separates overlapping monitors in `yawsDeg` whenever a manual drag or resize caused two
// monitors to overlap. Sorts indices by current yaw first so dragging a monitor past another
// reorders cleanly instead of snapping back. Keeps `anchorIndex` (when in range) fixed and
// nudges neighbors outward within [-175, +175] deg so outer monitors never wrap behind the user.
// When `heights` and `yCenters` are provided, vertically stacked monitors (non-overlapping in Y)
// are left untouched. When `locked` has size `n` and marks at least one monitor true, every locked
// monitor stays fixed (even if two locked monitors deliberately overlap), and only unlocked
// monitors are repositioned inside [-175, +175] deg clear of locked obstacles and each other
// (falling back to zero gap, then maximum circular flat-span clearance if no full-gap slot exists).
// Returns true if any monitor yaw was adjusted.
inline bool ResolveMonitorArcOverlap(std::vector<float>& yawsDeg, const std::vector<float>& widths,
                                     const std::vector<float>& distances, float gapM, int anchorIndex = -1,
                                     const std::vector<float>& heights = {}, const std::vector<float>& yCenters = {},
                                     bool curved = true, const std::vector<bool>& locked = {}) {
    constexpr float kRadToDeg = 57.29577951308232f;
    constexpr float kMaxAbsYawDeg = 175.f;
    constexpr float kMaxFiniteDim = 1e4f;
    const size_t n = yawsDeg.size();
    if (n < 2 || widths.size() != n || distances.size() != n) return false;
    const bool checkY = heights.size() == n && yCenters.size() == n;
    const float safeGap = (std::isfinite(gapM) && gapM > 0.f) ? std::min(gapM, kMaxFiniteDim) : 0.f;
    auto safeDist = [&](size_t i) {
        return (std::isfinite(distances[i]) && distances[i] > 0.25f) ? std::min(distances[i], kMaxFiniteDim) : 0.25f;
    };
    auto safeWidth = [&](size_t i) {
        return (std::isfinite(widths[i]) && widths[i] > 0.05f) ? std::min(widths[i], kMaxFiniteDim) : 0.05f;
    };
    auto halfSpanDeg = [&](size_t i) {
        const float d = safeDist(i);
        const float w = safeWidth(i);
        const float spanRad = curved ? (w / d) : (2.f * std::atan((w * 0.5f) / d));
        return 0.5f * spanRad * kRadToDeg;
    };
    auto flatHalfSpanDeg = [&](size_t i) {
        return std::atan((safeWidth(i) * 0.5f) / safeDist(i)) * kRadToDeg;
    };
    auto minDeltaDegWithGap = [&](size_t left, size_t right, bool useGap) {
        const float gap = useGap ? ((safeGap / (0.5f * (safeDist(left) + safeDist(right)))) * kRadToDeg) : 0.f;
        return halfSpanDeg(left) + halfSpanDeg(right) + gap;
    };
    auto minDeltaDeg = [&](size_t left, size_t right) { return minDeltaDegWithGap(left, right, true); };
    auto overlapsVertically = [&](size_t a, size_t b) {
        if (!checkY) return true;
        if (!std::isfinite(yCenters[a]) || !std::isfinite(yCenters[b]) ||
            !std::isfinite(heights[a]) || !std::isfinite(heights[b])) {
            return true;
        }
        const float ha = std::max(0.f, heights[a]);
        const float hb = std::max(0.f, heights[b]);
        return std::fabs(yCenters[a] - yCenters[b]) < 0.5f * (ha + hb) + 0.04f;
    };

    if (locked.size() == n) {
        size_t lockedCount = 0;
        for (bool isLocked : locked)
            if (isLocked) ++lockedCount;
        if (lockedCount == n) return false;
        if (lockedCount > 0) {
            bool moved = false;
            std::vector<size_t> fixedInit;
            std::vector<size_t> unlocked;
            fixedInit.reserve(lockedCount);
            unlocked.reserve(n - lockedCount);
            for (size_t i = 0; i < n; ++i) {
                if (locked[i]) {
                    if (std::isfinite(yawsDeg[i])) fixedInit.push_back(i);
                } else {
                    if (!std::isfinite(yawsDeg[i])) {
                        yawsDeg[i] = std::isnan(yawsDeg[i]) ? 0.f
                                     : (yawsDeg[i] > 0.f ? kMaxAbsYawDeg : -kMaxAbsYawDeg);
                        moved = true;
                    }
                    unlocked.push_back(i);
                }
            }

            auto angDiffDeg = [](float a, float b) {
                const float d = std::fmod(std::fabs(a - b), 360.f);
                return d > 180.f ? (360.f - d) : d;
            };

            bool hasConflict = moved;
            for (size_t u : unlocked) {
                if (hasConflict) break;
                for (size_t j = 0; j < n; ++j) {
                    if (j == u || !std::isfinite(yawsDeg[j]) || !overlapsVertically(u, j)) continue;
                    if (angDiffDeg(yawsDeg[u], yawsDeg[j]) < minDeltaDeg(u, j) - 1e-3f) {
                        hasConflict = true;
                        break;
                    }
                }
            }
            if (!hasConflict) return false;

            // Subtract forbidden circular intervals of `placed` monitors from [-175, +175] deg.
            auto findLegalYaw = [&](size_t u, const std::vector<size_t>& placed, const std::vector<float>& yBuf,
                                    bool useGap, bool hugEndpoint, float& outYaw) -> bool {
                std::vector<std::pair<float, float>> blocked;
                for (size_t p : placed) {
                    if (!overlapsVertically(u, p)) continue;
                    const float need = minDeltaDegWithGap(u, p, useGap);
                    if (need >= 180.f) return false;
                    const float yp = std::remainder(yBuf[p], 360.f);
                    for (float shift : {-360.f, 0.f, 360.f}) {
                        const float c = yp + shift;
                        const float lo = c - need;
                        const float hi = c + need;
                        if (hi > -kMaxAbsYawDeg && lo < kMaxAbsYawDeg) {
                            blocked.push_back({lo, hi});
                        }
                    }
                }
                std::sort(blocked.begin(), blocked.end());
                std::vector<std::pair<float, float>> legal;
                float cursor = -kMaxAbsYawDeg;
                for (const auto& b : blocked) {
                    if (b.first >= cursor) legal.push_back({cursor, std::min(b.first, kMaxAbsYawDeg)});
                    cursor = std::max(cursor, b.second);
                    if (cursor > kMaxAbsYawDeg) break;
                }
                if (cursor <= kMaxAbsYawDeg) legal.push_back({cursor, kMaxAbsYawDeg});
                if (legal.empty()) return false;

                const float origYaw = yawsDeg[u];
                const float refYaw = std::clamp(origYaw, -kMaxAbsYawDeg, kMaxAbsYawDeg);
                float bestYaw = legal.front().first;
                float bestDist = 1e9f;
                for (const auto& iv : legal) {
                    if (!hugEndpoint && refYaw >= iv.first && refYaw <= iv.second) {
                        outYaw = refYaw;
                        return true;
                    }
                    for (float cand : {iv.first, iv.second}) {
                        const float d = std::fabs(cand - refYaw);
                        if (d < bestDist - 1e-5f) {
                            bestDist = d;
                            bestYaw = cand;
                        }
                    }
                }
                outYaw = bestYaw;
                return true;
            };

            auto violationDepth = [&](size_t u) {
                float depth = 0.f;
                for (size_t p : fixedInit) {
                    if (!overlapsVertically(u, p)) continue;
                    depth = std::max(depth, minDeltaDeg(u, p) - angDiffDeg(yawsDeg[u], yawsDeg[p]));
                }
                return depth;
            };

            std::vector<size_t> ordAsc = unlocked;
            std::stable_sort(ordAsc.begin(), ordAsc.end(),
                             [&](size_t a, size_t b) { return yawsDeg[a] < yawsDeg[b]; });
            std::vector<size_t> ordDesc = ordAsc;
            std::reverse(ordDesc.begin(), ordDesc.end());
            std::vector<size_t> ordWide = ordAsc;
            std::stable_sort(ordWide.begin(), ordWide.end(),
                             [&](size_t a, size_t b) { return halfSpanDeg(a) > halfSpanDeg(b); });
            std::vector<size_t> ordBlocked = ordAsc;
            std::stable_sort(ordBlocked.begin(), ordBlocked.end(),
                             [&](size_t a, size_t b) { return violationDepth(a) > violationDepth(b); });

            const std::vector<size_t>* orderings[4] = {&ordAsc, &ordDesc, &ordWide, &ordBlocked};
            size_t bestUnplaced = n + 1;
            float bestMove = 1e30f;
            std::vector<float> bestYBuf = yawsDeg;
            std::vector<size_t> bestPlaced = fixedInit;
            std::vector<size_t> bestUnplacedList;

            for (bool hugEndpoint : {false, true}) {
                if (hugEndpoint && bestUnplaced == 0) break;
                for (const auto* ord : orderings) {
                    std::vector<size_t> placed = fixedInit;
                    std::vector<float> yBuf = yawsDeg;
                    std::vector<size_t> unplacedList;
                    float totalMove = 0.f;
                    for (size_t u : *ord) {
                        float cand = yBuf[u];
                        if (findLegalYaw(u, placed, yBuf, true, hugEndpoint, cand)) {
                            totalMove += std::fabs(cand - yawsDeg[u]);
                            yBuf[u] = cand;
                            placed.push_back(u);
                        } else {
                            unplacedList.push_back(u);
                        }
                    }
                    if (unplacedList.size() < bestUnplaced ||
                        (unplacedList.size() == bestUnplaced && totalMove < bestMove - 1e-4f)) {
                        bestUnplaced = unplacedList.size();
                        bestMove = totalMove;
                        bestYBuf = std::move(yBuf);
                        bestPlaced = std::move(placed);
                        bestUnplacedList = std::move(unplacedList);
                    }
                }
            }

            // Fallback for any unlocked monitor that had no full-gap slot in [-175, +175] deg.
            for (size_t u : bestUnplacedList) {
                float cand = bestYBuf[u];
                if (findLegalYaw(u, bestPlaced, bestYBuf, false, false, cand)) {
                    bestYBuf[u] = cand;
                    bestPlaced.push_back(u);
                    continue;
                }
                auto worstFlatClearance = [&](float y) {
                    float worst = 1e9f;
                    for (size_t p : bestPlaced) {
                        if (!overlapsVertically(u, p)) continue;
                        const float c = angDiffDeg(y, bestYBuf[p]) - (flatHalfSpanDeg(p) + flatHalfSpanDeg(u));
                        worst = std::min(worst, c);
                    }
                    return worst;
                };
                const float refYaw = std::clamp(yawsDeg[u], -kMaxAbsYawDeg, kMaxAbsYawDeg);
                const float curClear = worstFlatClearance(refYaw);
                if (curClear < 0.f) {
                    std::vector<float> cands = {-kMaxAbsYawDeg, kMaxAbsYawDeg, refYaw};
                    std::vector<float> obsYaws;
                    for (size_t p : bestPlaced) {
                        if (!overlapsVertically(u, p)) continue;
                        const float yp = std::remainder(bestYBuf[p], 360.f);
                        obsYaws.push_back(yp);
                        const float need = flatHalfSpanDeg(p) + flatHalfSpanDeg(u);
                        for (float edge : {yp - need, yp + need}) {
                            const float w = std::remainder(edge, 360.f);
                            if (w >= -kMaxAbsYawDeg && w <= kMaxAbsYawDeg) cands.push_back(w);
                        }
                    }
                    std::sort(obsYaws.begin(), obsYaws.end());
                    for (size_t k = 0; k < obsYaws.size(); ++k) {
                        const float a = obsYaws[k];
                        const float b = (k + 1 < obsYaws.size()) ? obsYaws[k + 1] : (obsYaws[0] + 360.f);
                        const float mid = std::remainder(0.5f * (a + b), 360.f);
                        if (mid >= -kMaxAbsYawDeg && mid <= kMaxAbsYawDeg) cands.push_back(mid);
                    }
                    float bestCand = refYaw;
                    float bestClear = curClear;
                    float bestDist = 0.f;
                    for (float y : cands) {
                        const float cl = worstFlatClearance(y);
                        const float d = std::fabs(y - refYaw);
                        if (cl > bestClear + 1e-4f || (std::fabs(cl - bestClear) <= 1e-4f && d < bestDist)) {
                            bestClear = cl;
                            bestCand = y;
                            bestDist = d;
                        }
                    }
                    if (bestClear > curClear + 0.5f) bestYBuf[u] = bestCand;
                }
                bestPlaced.push_back(u);
            }

            for (size_t u : unlocked) {
                if (std::fabs(bestYBuf[u] - yawsDeg[u]) > 1e-5f) {
                    yawsDeg[u] = bestYBuf[u];
                    moved = true;
                }
            }
            return moved;
        }
    }

    bool moved = false;
    // Sanitize non-finite yaws before sorting so std::stable_sort always sees a strict weak ordering.
    for (float& y : yawsDeg) {
        if (!std::isfinite(y)) {
            y = std::isnan(y) ? 0.f : (y > 0.f ? kMaxAbsYawDeg : -kMaxAbsYawDeg);
            moved = true;
        }
    }

    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return yawsDeg[a] < yawsDeg[b]; });

    const bool anchorLocked = anchorIndex >= 0 && size_t(anchorIndex) < n;
    size_t anchorPos = n / 2;
    if (anchorLocked) {
        for (size_t k = 0; k < n; ++k) {
            if (order[k] == size_t(anchorIndex)) {
                anchorPos = k;
                break;
            }
        }
    }

    bool rightWallHit = false;
    // Push monitors to the right of anchor outward against all prior vertically-overlapping monitors.
    for (size_t jr = anchorPos + 1; jr < n; ++jr) {
        const size_t j = order[jr];
        for (size_t ir = 0; ir < jr; ++ir) {
            const size_t i = order[ir];
            if (!overlapsVertically(i, j)) continue;
            const float need = minDeltaDeg(i, j);
            if (yawsDeg[j] - yawsDeg[i] < need - 1e-3f) {
                const float desired = yawsDeg[i] + need;
                if (desired > kMaxAbsYawDeg) rightWallHit = true;
                const float clamped = std::min(kMaxAbsYawDeg, desired);
                if (std::fabs(clamped - yawsDeg[j]) > 1e-5f) {
                    yawsDeg[j] = clamped;
                    moved = true;
                }
            }
        }
    }

    bool leftWallHit = false;
    // Push monitors to the left of anchor outward against all following vertically-overlapping monitors.
    for (size_t jl = anchorPos; jl > 0; --jl) {
        const size_t left = order[jl - 1];
        for (size_t ir = n; ir > jl; --ir) {
            const size_t right = order[ir - 1];
            if (!overlapsVertically(left, right)) continue;
            const float need = minDeltaDeg(left, right);
            if (yawsDeg[right] - yawsDeg[left] < need - 1e-3f) {
                const float desired = yawsDeg[right] - need;
                if (desired < -kMaxAbsYawDeg) leftWallHit = true;
                const float clamped = std::max(-kMaxAbsYawDeg, desired);
                if (std::fabs(clamped - yawsDeg[left]) > 1e-5f) {
                    yawsDeg[left] = clamped;
                    moved = true;
                }
            }
        }
    }

    // Rebound from +175 deg wall if right-side monitors saturated, keeping a locked anchor fixed.
    if (rightWallHit) {
        for (size_t jl = n - 1; jl > 0; --jl) {
            const size_t leftPos = jl - 1;
            if (anchorLocked && leftPos <= anchorPos) break;
            const size_t left = order[leftPos];
            float target = yawsDeg[left];
            for (size_t ir = jl; ir < n; ++ir) {
                const size_t right = order[ir];
                if (!overlapsVertically(left, right)) continue;
                const float need = minDeltaDeg(left, right);
                if (yawsDeg[right] - target < need - 1e-3f) {
                    target = std::min(target, yawsDeg[right] - need);
                }
            }
            float minAllowed = -kMaxAbsYawDeg;
            if (anchorLocked) {
                for (size_t ir = 0; ir <= anchorPos; ++ir) {
                    const size_t fixedIdx = order[ir];
                    if (!overlapsVertically(fixedIdx, left)) continue;
                    minAllowed = std::max(minAllowed, yawsDeg[fixedIdx] + minDeltaDeg(fixedIdx, left));
                }
            }
            const float clamped = std::max(minAllowed, target);
            if (clamped < yawsDeg[left] - 1e-5f) {
                yawsDeg[left] = clamped;
                moved = true;
            }
        }
    }

    // Rebound from -175 deg wall if left-side monitors saturated, keeping a locked anchor fixed.
    if (leftWallHit) {
        for (size_t jr = 1; jr < n; ++jr) {
            if (anchorLocked && jr >= anchorPos) break;
            const size_t right = order[jr];
            float target = yawsDeg[right];
            for (size_t ir = 0; ir < jr; ++ir) {
                const size_t left = order[ir];
                if (!overlapsVertically(left, right)) continue;
                const float need = minDeltaDeg(left, right);
                if (target - yawsDeg[left] < need - 1e-3f) {
                    target = std::max(target, yawsDeg[left] + need);
                }
            }
            float maxAllowed = kMaxAbsYawDeg;
            if (anchorLocked) {
                for (size_t ir = anchorPos; ir < n; ++ir) {
                    const size_t fixedIdx = order[ir];
                    if (!overlapsVertically(right, fixedIdx)) continue;
                    maxAllowed = std::min(maxAllowed, yawsDeg[fixedIdx] - minDeltaDeg(right, fixedIdx));
                }
            }
            const float clamped = std::min(maxAllowed, target);
            if (clamped > yawsDeg[right] + 1e-5f) {
                yawsDeg[right] = clamped;
                moved = true;
            }
        }
    }

    return moved;
}

}  // namespace rv

