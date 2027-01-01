// Level meters for the Audio page of the UI. An audio thread only raises a peak, and only
// while a meter is open; the thread that reads it out shapes it into what a meter shows.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace rcs::audio {

// The loudest sample since the last Take. One thread pushes, another takes: no locks, and
// a push that loses a race with a take simply lands in the next read-out.
class PeakAccumulator {
   public:
    void Push(float v) {
        if (!std::isfinite(v) || v <= 0.f) return;  // silence and NaN raise nothing
        float seen = m_peak.load(std::memory_order_relaxed);
        while (v > seen && !m_peak.compare_exchange_weak(seen, v, std::memory_order_relaxed)) {}
    }
    // 0..1 since the last Take (0 when nothing was pushed), then starts over.
    float Take() { return m_peak.exchange(0.f, std::memory_order_relaxed); }
    void Reset() { m_peak.store(0.f, std::memory_order_relaxed); }

   private:
    std::atomic<float> m_peak{0.f};
};

// The floor of a meter: quieter than this reads as empty.
inline constexpr float kMeterFloorDb = -60.f;
// A new top stays put this long before it starts to fall.
inline constexpr float kMeterHoldNs = 100'000'000.f;
// IEC 60268's peak meter falls this fast, so a reading can be followed by eye.
inline constexpr float kMeterFallDbPerSec = 24.f;

// What the bar of a meter does with the peaks: jump to a new top, stay there a moment so a
// short sound is still seen, then fall at a steady pace.
class MeterNeedle {
   public:
    // peak: 0..1, the loudest sample since the last step. dtNs: time since the last step.
    // Returns the level as a fraction of the meter, 0 (floor) to 1 (full scale).
    float Step(float peak, float dtNs) {
        // A meter is full scale at 1.0: anything louder reads as full, not above the top.
        const float full = std::isfinite(peak) ? std::min(peak, 1.f) : 0.f;
        const float top = full > 0.f ? std::max(kMeterFloorDb, 20.f * std::log10(full)) : kMeterFloorDb;
        const float dt = std::isfinite(dtNs) && dtNs > 0.f ? std::min(dtNs, 1'000'000'000.f) : 0.f;
        if (top >= m_db) {
            m_db = top;
            m_holdNs = kMeterHoldNs;
        } else if (m_holdNs > 0.f) {
            m_holdNs = std::max(0.f, m_holdNs - dt);
        } else {
            m_db = std::max(top, m_db - kMeterFallDbPerSec * dt / 1e9f);
        }
        return (m_db - kMeterFloorDb) / -kMeterFloorDb;
    }

   private:
    float m_db = kMeterFloorDb;
    float m_holdNs = 0.f;
};

// The loudest sample of interleaved 16-bit sound as 0..1 (full scale is 1), and how many samples
// of the block were at full scale, which is sound that is already distorted where it was made.
inline float BlockLevel(const int16_t* samples, size_t count, uint64_t& atFullScale) {
    int peak = 0;
    uint64_t clipped = 0;
    for (size_t i = 0; i < count; ++i) {
        const int s = std::abs(int(samples[i]));
        peak = std::max(peak, s);
        clipped += uint64_t(s >= 32767);
    }
    atFullScale = clipped;
    return float(peak) * (1.f / 32768.f);
}

// How far below full scale a peak is, for the log: "-6.0" for half, "-inf" for no sound at all.
// Rounded to the decimal printed, so a hair below full scale reads "0.0" and never "-0.0".
inline std::string PeakDbText(float peak) {
    if (!std::isfinite(peak) || peak <= 0.f) return "-inf";
    double db = std::round(double(20.f * std::log10(peak)) * 10.0) / 10.0;
    if (db == 0.0) db = 0.0;
    char text[16] = {};
    std::snprintf(text, sizeof(text), "%.1f", db);
    return text;
}

// What one reporting window (ten seconds) of a stream added up to, for the log: the loudest
// sample, and how many samples sat at the ceiling. Kept whether or not a meter is open, since
// it is one comparison a sample; the ten-second lines are how a silent or distorted stream is
// told from a headset that plays nothing.
class LevelWindow {
   public:
    // peak: 0..1, the loudest sample of a block. atCeiling: its samples at the ceiling.
    void Add(float peak, uint64_t atCeiling = 0) {
        if (std::isfinite(peak) && peak > m_peak) m_peak = peak;
        m_atCeiling += atCeiling;
    }
    float Peak() const { return m_peak; }
    uint64_t AtCeiling() const { return m_atCeiling; }
    std::string PeakDbText() const { return rcs::audio::PeakDbText(m_peak); }
    void Reset() {
        m_peak = 0.f;
        m_atCeiling = 0;
    }

   private:
    float m_peak = 0.f;
    uint64_t m_atCeiling = 0;
};

}  // namespace rcs::audio
