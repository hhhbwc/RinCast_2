// Frame generation: how the picture moved, carried after VrFrameMetadata in a VR frame.
//
//   [MotionHeader][runs: uint8 still blocks, uint8 moving blocks, then x, y per moving block]
//
// x and y are int8, in kMotionUnitPixels per frame. Head turns are already taken out, because
// the Quest's compositor handles those itself. Most blocks don't move, so this stays small.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace rc {

inline constexpr int kMotionUnitPixels = 4;
static_assert(kMotionUnitPixels == 4);
inline constexpr uint64_t kMinMotionIntervalNs = 4'000'000ULL;
inline constexpr uint64_t kMaxMotionIntervalNs = 200'000'000ULL;

inline float MotionFieldExtent(uint32_t cells, uint32_t blockSize) {
    return float(cells) * float(blockSize);
}

// Side-by-side stereo grid width is always even: each eye owns floor((width / 2) / blockSize)
// columns so no block straddles the eye boundary and CPU/GPU eye-seam isolation stays active.
inline uint32_t StereoMotionGridWidth(uint32_t frameWidth, uint32_t blockSize) {
    if (blockSize == 0) return 0;
    const uint32_t eyeGridW = (frameWidth / 2) / blockSize;
    return eyeGridW * 2;
}

// Picture UV to normalized motion-texture coordinates; GL maps texel centers itself.
inline float MotionFieldUvScale(uint32_t cells, uint32_t blockSize, uint32_t outputPixels) {
    const float extent = MotionFieldExtent(cells, blockSize);
    return extent > 0.f && outputPixels ? float(outputPixels) / extent : 0.f;
}

// Encodes a signed motion cell [-127, 127] into biased GL_RG8 [1, 255] with 0 -> 128.
// Avoids GL_RG8_SNORM linear-filtering/UBWC quirks on Adreno 650 while keeping exact zero
// and affine GL_LINEAR interpolation: (raw * 255.0 - 128.0) / 127.0.
inline uint8_t EncodeMotionUnormByte(int8_t v) {
    return uint8_t(std::clamp<int>(v, -127, 127) + 128);
}

// Skip heavy GPU motion estimation when encoding is severely backed up, so 6 compute
// passes do not worsen a GPU stall into stale-flush storms.
//
// The threshold needs HYSTERESIS. A single line flips whenever the encode average straddles
// it, and that average is a fast EMA (vr_stream.cpp:1226, 7/8 weight): measured 2026-12-09
// at 72 Hz the encode sat at p50 24.9 / p95 27.6 ms against a 20.8 ms line and the field
// count alternated between 0 and 45 frame by frame. Every flip also costs the caller a
// ResetPrevious() (the motion chain restarts), so the churn is not only wasted GPU work -
// it throws the field away on each frame that lands on the wrong side.
//
// `skipping` carries the previous decision: entering takes 1.5x the frame period, leaving
// only 1.2x. Frame generation is the optional feature and the encoder is not, so a machine
// that cannot hold 1.2x without motion estimation stays in skip - that is the correct
// outcome rather than a lock-up, and the user's frameGeneration switch is the way out.
// Budget GPU motion pressure against the actual rate the game submits frames, capped at the
// display refresh rate and floored at min(15, configFps). Otherwise a heavy 30 fps VR scene on
// a 120 Hz headset (33.3 ms submit period, 16 ms encode wait, 0 drops) gets judged against the
// 8.33 ms display period and skips motion on 99%+ of frames - the exact frames that need it.
inline double EffectiveMotionPressureFps(double configFps, double gameFps) {
    if (!(configFps > 0.0)) return 0.0;
    if (!(gameFps > 0.0)) return configFps;
    return std::clamp(gameFps, std::min(15.0, configFps), configFps);
}

// Bounded budget (ms) for the post-encode motion readback wait. Zero when the next encode
// job is already queued so a newer frame never stalls behind the previous frame's readback.
// Otherwise 45% of the frame interval, tightened by half the measured encode time, in [1, 5] ms.
inline double MotionReadbackWaitBudgetMs(double fps, double encodeMs, bool jobPending) {
    if (jobPending) return 0.0;
    const double safeFps = (std::isfinite(fps) && fps >= 10.0 && fps <= 1000.0) ? fps : 90.0;
    double budgetMs = 0.45 * (1000.0 / safeFps);
    if (std::isfinite(encodeMs) && encodeMs > 0.0) {
        budgetMs = std::min(budgetMs, encodeMs * 0.5);
    }
    return std::clamp(budgetMs, 1.0, 5.0);
}

inline bool ShouldSkipMotionForGpuPressure(int64_t encodeAvgNs, double fps, bool& skipping) {
    if (encodeAvgNs <= 0 || !(fps > 0.0)) {
        skipping = false;
        return false;
    }
    const double periodNs = 1e9 / fps;
    const double ns = double(encodeAvgNs);
    skipping = skipping ? ns > periodNs * 1.2 : ns > periodNs * 1.5;
    return skipping;
}

// A18 (TASK-MOTION-HYSTERESIS-2026-11-22): block matching is at its worst on static text -
// repeated high-contrast glyphs mismatch into their neighbours, and a still block comes out
// with a bogus +-1 unit vector, +-3.4 px of displacement on the generated frame (x0.85xamount
// in the headset's shader). That is the "static text jitters" report. A Schmidt hysteresis on
// the quantized grid, per block and per component, keeps that noise out: a still block only
// starts moving on real motion of kMotionEnterPx or more, and a +-1 unit block only settles
// back to still once the motion falls under kMotionExitPx. Blocks already at 2+ units just
// follow quantization - the hysteresis only guards the 0 <-> 1 boundary, where the noise lives.
// The accepted trade: a slow pan of 2-4 px/frame can stay frozen out of the generated frame
// (the real frames still pan correctly), so on slow pans the generated frame may disagree
// with the real one by 2-4 px. Static text's 3.4 px jitter was the worse evil; a real-device
// A/B decides.
inline constexpr float kMotionEnterPx = 4.0f;  // 0 -> +-1 unit needs real motion >= 4 px/frame
inline constexpr float kMotionExitPx = 2.0f;   // +-1 unit -> 0 once real motion < 2 px/frame

// Quantizes `field` (pixels per frame) into `grid` (int8 units of kMotionUnitPixels) with that
// hysteresis. `grid` doubles as the state: on the way in it holds the previous frame's values
// (all zero on the first frame, after a reset, and wherever the grid was resized), on the way
// out this frame's. Per component:
//   prev == 0    : |field| >= kMotionEnterPx -> candidate; otherwise stays 0
//   |prev| == 1  : |field| <  kMotionExitPx  -> 0; otherwise candidate
//   |prev| >= 2  : candidate (large motion follows quantization, no hysteresis)
//   candidate = clamp(lround(field / kMotionUnitPixels), -127, 127)
// The wire format and the unit are untouched (old APKs decode this byte for byte): a block the
// hysteresis keeps at exactly 0 simply falls into a still run, so the noise blocks that used
// to shred the runs into moving ones disappear and the runs get longer.
inline void ApplyMotionHysteresis(const std::vector<float>& field, std::vector<int8_t>& grid) {
    const auto candidate = [](float px) {
        const float bounded = std::clamp(px / kMotionUnitPixels, -127.f, 127.f);
        return int8_t(std::lround(bounded));
    };
    grid.resize(field.size());  // new entries start at 0: the first frame / a reset sees an all-still grid
    for (size_t i = 0; i < field.size(); i++) {
        const float px = field[i];
        if (!std::isfinite(px)) {
            grid[i] = 0;
            continue;
        }
        const int prev = grid[i];
        if (prev == 0)
            grid[i] = std::fabs(px) >= kMotionEnterPx ? candidate(px) : int8_t(0);
        else if (prev == 1 || prev == -1)
            grid[i] = std::fabs(px) >= kMotionExitPx ? candidate(px) : int8_t(0);
        else
            grid[i] = candidate(px);
    }
}

struct MotionGate {
    bool worth = false;
    int moving = 0;
    int mean = 0;
    int spread = 0;
    int farRejected = 0;
    int coherent = 0;
    int global = 0;
};

// Static background must not veto a connected local object; moving blocks need directional and spatial consensus.
inline MotionGate JudgeMotionField(std::vector<int8_t>& grid, int w, int h) {
    MotionGate g;
    if (w < 1 || h < 1 || size_t(h) > std::numeric_limits<size_t>::max() / size_t(w)) return g;
    const size_t blocks = size_t(w) * size_t(h);
    if (blocks > std::numeric_limits<size_t>::max() / 2) return g;
    const size_t expected = blocks * 2;
    if (grid.size() < expected) return g;
    const auto mag = [](int v) { return v < 0 ? -v : v; };
    constexpr int kFarUnits = 12;
    for (size_t i = 0; i < expected; i += 2) {
        if (mag(grid[i]) > kFarUnits || mag(grid[i + 1]) > kFarUnits) {
            g.farRejected++;
            grid[i] = grid[i + 1] = 0;
        }
    }
    long sx = 0, sy = 0;
    for (size_t i = 0; i < expected; i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        g.moving++;
        sx += grid[i];
        sy += grid[i + 1];
    }
    if (g.moving < 2) return g;
    const int mx = int(sx / g.moving), my = int(sy / g.moving);
    g.mean = mag(mx) + mag(my);

    int histX[2 * kFarUnits + 1]{};
    int histY[2 * kFarUnits + 1]{};
    for (size_t i = 0; i < expected; i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        histX[int(grid[i]) + kFarUnits]++;
        histY[int(grid[i + 1]) + kFarUnits]++;
    }
    const auto median = [moving = g.moving](const int* hist) {
        size_t count = 0;
        for (int i = 0; i <= 2 * kFarUnits; i++) {
            count += size_t(hist[i]);
            if (count * 2 >= size_t(moving)) return i - kFarUnits;
        }
        return 0;
    };
    const int gx = median(histX), gy = median(histY);
    g.global = mag(gx) + mag(gy);
    const int tolerance = 2 + g.global / 2;
    int aligned = 0;
    for (size_t i = 0; i < expected; i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        if (int(grid[i]) * gx + int(grid[i + 1]) * gy > 0) aligned++;
        if (mag(int(grid[i]) - gx) + mag(int(grid[i + 1]) - gy) > tolerance)
            g.spread++;
        else
            g.coherent++;
    }
    const size_t required = std::max<size_t>({size_t(2), blocks / 100, size_t(g.moving) / 2});
    const size_t minPatch = std::max<size_t>(4, blocks / 500);
    const bool splitEyes = (w & 1) == 0;
    const int mid = w / 2;
    const bool globalCandidate =
        g.global > 0 && size_t(g.coherent) >= required && size_t(g.spread) <= size_t(g.moving) / 2 &&
        size_t(aligned) >= size_t(g.moving) * 3 / 5;
    if (globalCandidate) {
        const auto eligible = [&](size_t block) {
            const int x = grid[block * 2], y = grid[block * 2 + 1];
            if ((!x && !y) || mag(x - gx) + mag(y - gy) > tolerance) return false;
            return x * gx + y * gy > 0;
        };
        std::vector<uint8_t> seen(blocks, 0);
        std::vector<size_t> pending;
        pending.reserve(g.coherent);
        size_t supported = 0;
        for (size_t start = 0; start < blocks && supported < required; start++) {
            if (seen[start] || !eligible(start)) continue;
            size_t component = 0;
            pending.push_back(start);
            seen[start] = 1;
            while (!pending.empty()) {
                const size_t at = pending.back();
                pending.pop_back();
                component++;
                const int x = int(at % size_t(w)), y = int(at / size_t(w));
                const size_t neighbours[4] = {
                    x > 0 ? at - 1 : blocks,
                    x + 1 < w ? at + 1 : blocks,
                    y > 0 ? at - size_t(w) : blocks,
                    y + 1 < h ? at + size_t(w) : blocks,
                };
                for (size_t next : neighbours) {
                    if (next == blocks || seen[next] || !eligible(next)) continue;
                    if (splitEyes && ((next == at + 1 && x + 1 == mid) ||
                                      (next == at - 1 && x == mid))) continue;
                    seen[next] = 1;
                    pending.push_back(next);
                }
            }
            if (component >= minPatch) supported += component;
        }
        g.worth = supported >= required;
        if (g.worth) {
            for (size_t block = 0; block < blocks; block++) {
                if (!eligible(block)) grid[block * 2] = grid[block * 2 + 1] = 0;
            }
            return g;
        }
    }

    // Multi-region / 3D radial locomotion fallback (e.g. walking forward/backward where left/right
    // and top/bottom expand radially with zero global median, or multiple independently moving
    // objects). Requires strict 2D local smoothness (max(|dvx|, |dvy|) <= 1 and positive dot with
    // >= 4 of 8 same-eye neighbours) so alternating-sign noise and isolated speckles cannot pass,
    // and only keeps blocks inside connected smooth patches >= minPatch whose total >= required.
    std::vector<uint8_t> smooth(blocks, 0);
    size_t smoothCount = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const size_t b = size_t(y) * size_t(w) + size_t(x);
            const int vx = grid[b * 2], vy = grid[b * 2 + 1];
            if (!vx && !vy) continue;
            const int x0 = splitEyes && x >= mid ? mid : 0;
            const int x1 = splitEyes && x < mid ? mid : w;
            int agree = 0;
            for (int dy = -1; dy <= 1 && agree < 4; dy++) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    const int nx = x + dx;
                    if (nx < x0 || nx >= x1) continue;
                    const size_t nb = size_t(ny) * size_t(w) + size_t(nx);
                    const int nvx = grid[nb * 2], nvy = grid[nb * 2 + 1];
                    if (!nvx && !nvy) continue;
                    if (vx * nvx + vy * nvy <= 0) continue;
                    if (mag(vx - nvx) <= 1 && mag(vy - nvy) <= 1) agree++;
                }
            }
            if (agree >= 4) {
                smooth[b] = 1;
                smoothCount++;
            }
        }
    }
    // P0-3: relax g.moving/2 -> g.moving/4 in the local fallback path while preserving
    // minPatch, splitEyes, and adding a scattered-noise ratio guard against supported blocks.
    const size_t localRequired = std::max<size_t>({size_t(2), blocks / 100, size_t(g.moving) / 4});
    if (smoothCount < localRequired) return g;

    std::vector<uint8_t> seen(blocks, 0);
    std::vector<uint8_t> kept(blocks, 0);
    std::vector<size_t> pending;
    std::vector<size_t> compBlocks;
    pending.reserve(smoothCount);
    compBlocks.reserve(smoothCount);
    size_t supported = 0;
    for (size_t start = 0; start < blocks; start++) {
        if (seen[start] || !smooth[start]) continue;
        compBlocks.clear();
        pending.push_back(start);
        seen[start] = 1;
        while (!pending.empty()) {
            const size_t at = pending.back();
            pending.pop_back();
            compBlocks.push_back(at);
            const int x = int(at % size_t(w)), y = int(at / size_t(w));
            const int vx = grid[at * 2], vy = grid[at * 2 + 1];
            const size_t neighbours[4] = {
                x > 0 ? at - 1 : blocks,
                x + 1 < w ? at + 1 : blocks,
                y > 0 ? at - size_t(w) : blocks,
                y + 1 < h ? at + size_t(w) : blocks,
            };
            for (size_t next : neighbours) {
                if (next == blocks || seen[next] || !smooth[next]) continue;
                if (splitEyes && ((next == at + 1 && x + 1 == mid) || (next == at - 1 && x == mid))) continue;
                const int nvx = grid[next * 2], nvy = grid[next * 2 + 1];
                if (vx * nvx + vy * nvy <= 0 || mag(vx - nvx) > 1 || mag(vy - nvy) > 1) continue;
                seen[next] = 1;
                pending.push_back(next);
            }
        }
        if (compBlocks.size() >= minPatch) {
            supported += compBlocks.size();
            for (size_t b : compBlocks) kept[b] = 1;
        }
    }
    const size_t noiseCount = size_t(g.moving) > supported ? (size_t(g.moving) - supported) : 0;
    g.worth = supported >= localRequired && noiseCount <= supported * 2;
    if (g.worth) {
        for (size_t block = 0; block < blocks; block++) {
            if (!kept[block]) grid[block * 2] = grid[block * 2 + 1] = 0;
        }
    }
    return g;
}

// JudgeMotionField only clears outlying blocks when it ACCEPTS the field (worth == true). A
// rejected field therefore still carries every scattered block matching invented, and a forced
// cadence uploads it. Requiring at least 4 agreeing 8-neighbours kills isolated 2x2 block-matching
// noise patches (at most 3 neighbours each) while keeping 3x3+ real moving objects intact, and
// clamping surviving components to kRejectedMaxUnits prevents any rogue block from jumping 40+ px.
// Eyes never support each other: the side-by-side frame splits at w/2, the same seam
// JudgeMotionField's connected-component walk refuses to cross.
inline void FilterMotionFieldLocalConsensus(std::vector<int8_t>& grid, int w, int h) {
    // Same guards as JudgeMotionField: this runs on header-supplied geometry, so the
    // multiplication must not be able to wrap before the size comparison.
    if (w < 1 || h < 1 || size_t(h) > std::numeric_limits<size_t>::max() / size_t(w)) return;
    const size_t blocks = size_t(w) * size_t(h);
    if (blocks > std::numeric_limits<size_t>::max() / 2) return;
    if (grid.size() < blocks * 2) return;
    constexpr int kRejectedMaxUnits = 4;  // ~16 px max per axis on a rejected field
    std::vector<int8_t> cleaned(blocks * 2, 0);  // never read and write the same buffer
    const bool splitEyes = (w & 1) == 0;
    const int mid = w / 2;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const size_t at = (size_t(y) * size_t(w) + size_t(x)) * 2;
            const int vx = grid[at], vy = grid[at + 1];
            if (!vx && !vy) continue;
            const int x0 = splitEyes && x >= mid ? mid : 0;
            const int x1 = splitEyes && x < mid ? mid : w;
            int agree = 0;
            for (int dy = -1; dy <= 1 && agree < 4; dy++) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    const int nx = x + dx;
                    if (nx < x0 || nx >= x1) continue;
                    const size_t neighbour = (size_t(ny) * size_t(w) + size_t(nx)) * 2;
                    const int nvx = grid[neighbour], nvy = grid[neighbour + 1];
                    if (!nvx && !nvy) continue;
                    if (nvx * vx + nvy * vy <= 0) continue;  // opposite or perpendicular
                    if (std::abs(nvx - vx) + std::abs(nvy - vy) <= 2) agree++;
                }
            }
            if (agree >= 4) {
                cleaned[at] = int8_t(std::clamp(vx, -kRejectedMaxUnits, kRejectedMaxUnits));
                cleaned[at + 1] = int8_t(std::clamp(vy, -kRejectedMaxUnits, kRejectedMaxUnits));
            }
        }
    }
    grid.swap(cleaned);
}

// Removes isolated noise blocks and replaces sharp local mismatches within an accepted motion field.
// Keeps eye boundaries (w/2) strictly isolated so left and right eyes never contaminate each other.
inline void CleanMotionOutliers(std::vector<int8_t>& grid, int w, int h) {
    if (w < 1 || h < 1 || size_t(h) > std::numeric_limits<size_t>::max() / size_t(w)) return;
    const size_t blocks = size_t(w) * size_t(h);
    if (blocks > std::numeric_limits<size_t>::max() / 2) return;
    if (grid.size() < blocks * 2) return;
    std::vector<int8_t> out = grid;
    const bool splitEyes = (w & 1) == 0;
    const int mid = w / 2;
    const auto mag = [](int v) { return v < 0 ? -v : v; };
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const size_t at = (size_t(y) * size_t(w) + size_t(x)) * 2;
            const int vx = grid[at], vy = grid[at + 1];
            if (!vx && !vy) continue;
            const int x0 = splitEyes && x >= mid ? mid : 0;
            const int x1 = splitEyes && x < mid ? mid : w;
            int nxList[8]{}, nyList[8]{};
            int count = 0;
            for (int dy = -1; dy <= 1; dy++) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    const int nx = x + dx;
                    if (nx < x0 || nx >= x1) continue;
                    const size_t nat = (size_t(ny) * size_t(w) + size_t(nx)) * 2;
                    const int nvx = grid[nat], nvy = grid[nat + 1];
                    if (nvx || nvy) {
                        nxList[count] = nvx;
                        nyList[count] = nvy;
                        count++;
                    }
                }
            }
            if (count < 2) {
                out[at] = out[at + 1] = 0;
                continue;
            }
            std::sort(nxList, nxList + count);
            std::sort(nyList, nyList + count);
            const int medX = nxList[count / 2];
            const int medY = nyList[count / 2];
            const int dot = vx * medX + vy * medY;
            const int dist = mag(vx - medX) + mag(vy - medY);
            if (dot < 0 || dist > 4) {
                int consistent = 0;
                for (int dy = -1; dy <= 1; dy++) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        if (!dx && !dy) continue;
                        const int nx = x + dx;
                        if (nx < x0 || nx >= x1) continue;
                        const size_t nat = (size_t(ny) * size_t(w) + size_t(nx)) * 2;
                        const int nvx = grid[nat], nvy = grid[nat + 1];
                        if ((nvx || nvy) && mag(nvx - medX) + mag(nvy - medY) <= 2) consistent++;
                    }
                }
                if (consistent >= 5) {
                    out[at] = int8_t(medX);
                    out[at + 1] = int8_t(medY);
                }
            }
        }
    }
    grid.swap(out);
}

#pragma pack(push, 1)
struct MotionHeader {
    uint16_t gridWidth;
    uint16_t gridHeight;
    uint16_t blockSize;           // pixels of the side-by-side frame per grid cell
    uint16_t reserved;
    uint64_t previousTimestampNs;  // current frame timestamp minus the source interval these vectors span
};
#pragma pack(pop)
static_assert(sizeof(MotionHeader) == 16);

// The field's endpoint is the picture it measured, which can be older than the frame being encoded.
inline uint64_t MotionPreviousTimestamp(uint64_t endpointTimestampNs, uint64_t intervalNs) {
    return intervalNs && intervalNs <= endpointTimestampNs ? endpointTimestampNs - intervalNs : endpointTimestampNs;
}

// Interval between consecutive captured frames. A shared or rewound headset target is not a
// shorter capture period: keep the last valid interval, and only use the host submit gap when
// no target-derived period exists yet.
inline uint64_t ResolveMotionIntervalNs(uint64_t currentTargetNs, uint64_t previousTargetNs,
                                        int64_t currentSubmitNs, int64_t previousSubmitNs,
                                        uint64_t lastIntervalNs) {
    if (!previousTargetNs) return 0;
    const bool validLast = lastIntervalNs >= kMinMotionIntervalNs && lastIntervalNs <= kMaxMotionIntervalNs;
    if (currentTargetNs > previousTargetNs) {
        const uint64_t delta = currentTargetNs - previousTargetNs;
        if (delta >= kMinMotionIntervalNs && delta <= kMaxMotionIntervalNs) return delta;
        if (validLast) return lastIntervalNs;
        return std::clamp(delta, kMinMotionIntervalNs, kMaxMotionIntervalNs);
    }
    if (validLast) return lastIntervalNs;
    if (previousSubmitNs && currentSubmitNs > previousSubmitNs) {
        return std::clamp(uint64_t(currentSubmitNs - previousSubmitNs), kMinMotionIntervalNs, kMaxMotionIntervalNs);
    }
    return 0;
}

inline bool ShouldResetMotionPrevious(uint64_t currentFrameIndex, uint64_t previousFrameIndex,
                                      bool deliberateSkipPending) {
    if (!previousFrameIndex) return false;
    if (currentFrameIndex <= previousFrameIndex) return true;
    return currentFrameIndex - previousFrameIndex != 1 &&
           !(deliberateSkipPending && currentFrameIndex - previousFrameIndex == 2);
}

struct MotionReadbackTiming {
    uint64_t timestampNs = 0;
    uint64_t intervalNs = 0;
    uint64_t frameIndex = 0;
};

enum class MotionSkipReason : uint8_t {
    None = 0,
    Pressure,
    ResetGap,
    Idle,
    Stride,
    Other,
};

struct MotionMailboxStats {
    uint64_t produced = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t skipped = 0;
    uint64_t skippedPressure = 0;
    uint64_t resetGap = 0;
    uint64_t skippedIdle = 0;
    uint64_t skippedStride = 0;
    uint64_t expired = 0;
    uint64_t evicted = 0;
    uint64_t cleared = 0;
    uint64_t invalid = 0;
    uint64_t pending = 0;
    uint64_t oldestTimestampNs = 0;
    uint64_t newestTimestampNs = 0;
    uint64_t oldestEnqueuedNs = 0;
    uint64_t newestEnqueuedNs = 0;
};

inline bool MotionMailboxHasActivity(const MotionMailboxStats& current, const MotionMailboxStats& previous) {
    return current.pending || current.produced != previous.produced || current.hits != previous.hits ||
           current.misses != previous.misses || current.skipped != previous.skipped ||
           current.skippedPressure != previous.skippedPressure || current.resetGap != previous.resetGap ||
           current.skippedIdle != previous.skippedIdle || current.skippedStride != previous.skippedStride ||
           current.expired != previous.expired || current.evicted != previous.evicted ||
           current.cleared != previous.cleared || current.invalid != previous.invalid;
}

inline bool ShouldLogMotionDiagnostics(bool enabled, bool hasMailboxActivity,
                                      bool stateKnown, bool previousEnabled) {
    return enabled || hasMailboxActivity || !stateKnown || enabled != previousEnabled;
}

// Readback and encoding run on different threads; only the field whose frame and endpoint match
// the encoded frame may be attached to it. frameIndex is PC-internal: the headset target can be
// shared or rewound without collapsing two distinct fields. Enqueue time uses the producer's
// monotonic clock, not the headset endpoint clock carried by timestampNs.
class MotionFieldMailbox {
   public:
    static constexpr size_t kCapacity = 8;

    void Put(uint64_t frameIndex, uint64_t timestampNs, std::vector<uint8_t> data, uint64_t enqueuedNs) {
        if (!frameIndex || !timestampNs) {
            std::lock_guard lock(m_mutex);
            ++m_stats.invalid;
            return;
        }
        std::lock_guard lock(m_mutex);
        m_pending[frameIndex] = {timestampNs, enqueuedNs, std::move(data)};
        ++m_stats.produced;
        while (m_pending.size() > kCapacity) {
            m_pending.erase(m_pending.begin());
            ++m_stats.evicted;
        }
    }

    // Unbounded test-only accessor: no byte-size gate.  Production code MUST use
    // TakeIfFits() so the wire's uint16 metadata length can never be exceeded.
    bool TakeUnboundedForTest(uint64_t frameIndex, uint64_t timestampNs, std::vector<uint8_t>& out) {
        std::lock_guard lock(m_mutex);
        const auto it = m_pending.find(frameIndex);
        if (it == m_pending.end()) {
            ++m_stats.misses;
            return false;
        }
        if (it->second.timestampNs != timestampNs) {
            ++m_stats.invalid;
            return false;
        }
        return TakeMatchedLocked(frameIndex, timestampNs, out);
    }

    bool TakeIfFits(uint64_t frameIndex, uint64_t timestampNs, size_t maxBytes,
                    std::vector<uint8_t>& out, bool* rejectedOversize = nullptr) {
        if (rejectedOversize) *rejectedOversize = false;
        std::lock_guard lock(m_mutex);
        const auto it = m_pending.find(frameIndex);
        if (it == m_pending.end()) {
            ++m_stats.misses;
            return false;
        }
        if (it->second.timestampNs != timestampNs) {
            ++m_stats.invalid;
            return false;
        }
        if (it->second.data.size() > maxBytes) {
            if (rejectedOversize) *rejectedOversize = true;
            return false;
        }
        return TakeMatchedLocked(frameIndex, timestampNs, out);
    }

    void MarkSkipped(uint64_t frameIndex, MotionSkipReason reason) {
        if (!frameIndex) return;
        std::lock_guard lock(m_mutex);
        m_skippedReasons[frameIndex] = reason;
        constexpr size_t kSkipCapacity = kCapacity * 2;
        while (m_skippedReasons.size() > kSkipCapacity) m_skippedReasons.erase(m_skippedReasons.begin());
    }

    void RecordSkip(MotionSkipReason reason = MotionSkipReason::Other) {
        std::lock_guard lock(m_mutex);
        RecordSkipLocked(reason);
    }

    void RecordSkipForFrame(uint64_t frameIndex, MotionSkipReason explicitReason = MotionSkipReason::None) {
        std::lock_guard lock(m_mutex);
        MotionSkipReason reason = explicitReason;
        if (frameIndex) {
            const auto it = m_skippedReasons.find(frameIndex);
            if (it != m_skippedReasons.end()) {
                if (reason == MotionSkipReason::None) reason = it->second;
                m_skippedReasons.erase(it);
            }
        }
        RecordSkipLocked(reason == MotionSkipReason::None ? MotionSkipReason::Other : reason);
    }

    void Clear() {
        std::lock_guard lock(m_mutex);
        m_stats.cleared += m_pending.size();
        m_pending.clear();
        m_skippedReasons.clear();
    }

    bool HasTimestamp(uint64_t frameIndex, uint64_t timestampNs) const {
        std::lock_guard lock(m_mutex);
        const auto it = m_pending.find(frameIndex);
        return it != m_pending.end() && it->second.timestampNs == timestampNs;
    }

    MotionMailboxStats Stats() const {
        std::lock_guard lock(m_mutex);
        auto stats = m_stats;
        stats.pending = m_pending.size();
        if (!m_pending.empty()) {
            stats.oldestTimestampNs = m_pending.begin()->second.timestampNs;
            stats.newestTimestampNs = m_pending.rbegin()->second.timestampNs;
            stats.oldestEnqueuedNs = m_pending.begin()->second.enqueuedNs;
            stats.newestEnqueuedNs = m_pending.rbegin()->second.enqueuedNs;
        }
        return stats;
    }

   private:
    bool TakeMatchedLocked(uint64_t frameIndex, uint64_t timestampNs, std::vector<uint8_t>& out) {
        const auto it = m_pending.find(frameIndex);
        out = std::move(it->second.data);
        m_stats.expired += uint64_t(std::distance(m_pending.begin(), it));
        m_pending.erase(m_pending.begin(), std::next(it));
        ++m_stats.hits;
        return true;
    }

    void RecordSkipLocked(MotionSkipReason reason) {
        ++m_stats.skipped;
        switch (reason) {
            case MotionSkipReason::Pressure:
                ++m_stats.skippedPressure;
                break;
            case MotionSkipReason::ResetGap:
                ++m_stats.resetGap;
                break;
            case MotionSkipReason::Idle:
                ++m_stats.skippedIdle;
                break;
            case MotionSkipReason::Stride:
                ++m_stats.skippedStride;
                break;
            case MotionSkipReason::None:
            case MotionSkipReason::Other:
                break;
        }
    }

    struct PendingField {
        uint64_t timestampNs;
        uint64_t enqueuedNs;
        std::vector<uint8_t> data;
    };
    mutable std::mutex m_mutex;
    std::map<uint64_t, PendingField> m_pending;
    std::map<uint64_t, MotionSkipReason> m_skippedReasons;
    MotionMailboxStats m_stats;
};

// grid: x, y per block, row by row.
inline void EncodeMotionRuns(const int8_t* grid, size_t blocks, std::vector<uint8_t>& out) {
    size_t i = 0;
    while (i < blocks) {
        size_t still = 0, moving = 0;
        while (i + still < blocks && still < 255 && grid[(i + still) * 2] == 0 && grid[(i + still) * 2 + 1] == 0) still++;
        const size_t start = i + still;
        while (start + moving < blocks && moving < 255 && (grid[(start + moving) * 2] != 0 || grid[(start + moving) * 2 + 1] != 0))
            moving++;
        out.push_back(uint8_t(still));
        out.push_back(uint8_t(moving));
        const auto* bytes = reinterpret_cast<const uint8_t*>(grid + start * 2);
        out.insert(out.end(), bytes, bytes + moving * 2);
        i = start + moving;
    }
}

// False if the data doesn't describe exactly `blocks` blocks.
inline bool DecodeMotionRuns(const uint8_t* data, size_t size, size_t blocks, std::vector<int8_t>& grid) {
    // blocks * 2 is used to size and index the grid; reject a block count that would
    // overflow size_t (32-bit targets) before the first loop consumes any data.
    if (blocks > (std::numeric_limits<size_t>::max)() / 2) return false;
    size_t i = 0, at = 0;
    while (at < size) {
        if (size - at < 2) return false;
        const size_t still = data[at], moving = data[at + 1];
        at += 2;
        if (still > blocks - i) return false;
        i += still;
        if (moving > blocks - i || moving > (size - at) / 2) return false;
        at += moving * 2;
        i += moving;
    }
    if (i != blocks) return false;
    grid.assign(blocks * 2, 0);
    i = at = 0;
    while (at < size) {
        const size_t still = data[at], moving = data[at + 1];
        at += 2;
        i += still;
        if (moving) std::memcpy(&grid[i * 2], data + at, moving * 2);
        at += moving * 2;
        i += moving;
    }
    return true;
}

inline void AppendMotionPacket(uint16_t gridWidth, uint16_t gridHeight, uint16_t blockSize,
                               const std::vector<float>& field, uint64_t endpointTimestampNs,
                               uint64_t intervalNs, std::vector<int8_t>& gridPrev, std::vector<uint8_t>& out) {
    ApplyMotionHysteresis(field, gridPrev);
    MotionHeader h{};
    h.gridWidth = gridWidth;
    h.gridHeight = gridHeight;
    h.blockSize = blockSize;
    h.previousTimestampNs = MotionPreviousTimestamp(endpointTimestampNs, intervalNs);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&h);
    out.insert(out.end(), bytes, bytes + sizeof(h));
    EncodeMotionRuns(gridPrev.data(), field.size() / 2, out);
}

inline bool PublishMotionField(MotionFieldMailbox& mailbox, bool motionRead, const MotionReadbackTiming& timing,
                               uint16_t gridWidth, uint16_t gridHeight, uint16_t blockSize,
                               const std::vector<float>& field, std::vector<int8_t>& gridPrev,
                               uint64_t enqueuedNs) {
    if (!motionRead || !timing.frameIndex || !timing.timestampNs || !timing.intervalNs ||
        !gridWidth || !gridHeight || !blockSize || timing.intervalNs > timing.timestampNs ||
        uint64_t(field.size()) != uint64_t(gridWidth) * uint64_t(gridHeight) * 2ull)
        return false;
    std::vector<uint8_t> packet;
    AppendMotionPacket(gridWidth, gridHeight, blockSize, field, timing.timestampNs, timing.intervalNs, gridPrev, packet);
    mailbox.Put(timing.frameIndex, timing.timestampNs, std::move(packet), enqueuedNs);
    return true;
}

inline bool AttachMotionField(bool motionFieldEnabled, MotionFieldMailbox& mailbox, uint64_t frameIndex,
                              uint64_t headsetTargetNs, std::vector<uint8_t>& frameMeta,
                              bool* rejectedOversize = nullptr, bool motionQueued = true,
                              MotionSkipReason skipReason = MotionSkipReason::None) {
    if (rejectedOversize) *rejectedOversize = false;
    if (!motionFieldEnabled) return false;
    if (!motionQueued) {
        mailbox.RecordSkipForFrame(frameIndex, skipReason);
        return false;
    }
    constexpr size_t wireLimit = std::numeric_limits<uint16_t>::max();
    const size_t baseSize = frameMeta.size();
    if (baseSize > wireLimit) {
        if (rejectedOversize) *rejectedOversize = true;
        return false;
    }
    std::vector<uint8_t> motion;
    if (!mailbox.TakeIfFits(frameIndex, headsetTargetNs, wireLimit - baseSize, motion, rejectedOversize)) return false;
    frameMeta.insert(frameMeta.end(), std::make_move_iterator(motion.begin()), std::make_move_iterator(motion.end()));
    return true;
}

}  // namespace rc
