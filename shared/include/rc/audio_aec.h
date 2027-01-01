#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace rc {

// Matches AAudio input preset constants from <aaudio/AAudio.h> without requiring NDK headers.
constexpr int32_t kAaudioInputPresetUnspecified = 0;
constexpr int32_t kAaudioInputPresetGeneric = 1;
constexpr int32_t kAaudioInputPresetVoiceCommunication = 7;

enum class AecMode : int {
    Off = 0,            // Default: byte-identical to legacy behavior.
    Auto = 1,           // Prefer device/system AEC; fall back to software AEC when unavailable.
    ForceSoftware = 2,  // Request GENERIC preset to avoid double-AEC and run software AEC.
};

enum class AecSysState : int {
    Unknown = 0,  // API < 28 or non-Android where preset cannot be read back.
    No = 1,       // Read-back preset is not VOICE_COMMUNICATION.
    Yes = 2,      // Read-back preset confirmed VOICE_COMMUNICATION.
};

enum class AecSwState : int {
    Off = 0,     // Software AEC disabled (mode=Off or system AEC confirmed in mode=Auto).
    Noop = 1,    // Software AEC path selected, but only NullAecProcessor is attached.
    Active = 2,  // Real software AEC backend is processing frames.
};

struct AecStatus {
    AecMode mode = AecMode::Off;
    int32_t actualPreset = kAaudioInputPresetUnspecified;
    AecSysState sysState = AecSysState::Unknown;
    AecSwState swState = AecSwState::Off;
    bool softwareRunning = false;
};

inline AecMode ParseMicAecMode(const char* val) {
    if (!val || !val[0]) return AecMode::Off;
    if (val[1] == '\0') {
        if (val[0] == '1') return AecMode::Auto;
        if (val[0] == '2') return AecMode::ForceSoftware;
        return AecMode::Off;
    }
    if (std::strcmp(val, "auto") == 0 || std::strcmp(val, "sys") == 0) return AecMode::Auto;
    if (std::strcmp(val, "sw") == 0 || std::strcmp(val, "software") == 0) return AecMode::ForceSoftware;
    return AecMode::Off;
}

inline AecStatus ResolveAecStatus(AecMode mode, int32_t actualPreset, bool hasActiveSwBackend) {
    AecStatus st;
    st.mode = mode;
    st.actualPreset = actualPreset;
    if (actualPreset == kAaudioInputPresetVoiceCommunication) {
        st.sysState = AecSysState::Yes;
    } else if (actualPreset == kAaudioInputPresetUnspecified) {
        st.sysState = AecSysState::Unknown;
    } else {
        st.sysState = AecSysState::No;
    }

    if (mode == AecMode::Off) {
        st.swState = AecSwState::Off;
        st.softwareRunning = false;
        return st;
    }
    if (mode == AecMode::Auto && st.sysState == AecSysState::Yes) {
        // Device-native system AEC confirmed; do not stack software AEC on top.
        st.swState = AecSwState::Off;
        st.softwareRunning = false;
        return st;
    }
    // Either Auto with unconfirmed/absent system AEC, or ForceSoftware.
    if (hasActiveSwBackend) {
        st.swState = AecSwState::Active;
        st.softwareRunning = true;
    } else {
        st.swState = AecSwState::Noop;
        st.softwareRunning = false;
    }
    return st;
}

inline const char* AecModeName(AecMode mode) {
    switch (mode) {
        case AecMode::Auto: return "auto";
        case AecMode::ForceSoftware: return "sw";
        case AecMode::Off:
        default: return "off";
    }
}

inline const char* AecSysStateName(AecSysState st) {
    switch (st) {
        case AecSysState::Yes: return "yes";
        case AecSysState::No: return "no";
        case AecSysState::Unknown:
        default: return "unk";
    }
}

inline const char* AecSwStateName(AecSwState st) {
    switch (st) {
        case AecSwState::Active: return "on";
        case AecSwState::Noop: return "noop";
        case AecSwState::Off:
        default: return "off";
    }
}

// Formats: aec=mode:<off|auto|sw>,preset:<vc|gen|unspec|other(N)>,sys:<yes|no|unk>,sw:<on|off|noop>
inline int FormatAecDiagToken(const AecStatus& st, char* out, size_t outSize) {
    if (!out || outSize == 0) return 0;
    char presetBuf[24] = {};
    if (st.actualPreset == kAaudioInputPresetVoiceCommunication) {
        std::snprintf(presetBuf, sizeof(presetBuf), "vc");
    } else if (st.actualPreset == kAaudioInputPresetGeneric) {
        std::snprintf(presetBuf, sizeof(presetBuf), "gen");
    } else if (st.actualPreset == kAaudioInputPresetUnspecified) {
        std::snprintf(presetBuf, sizeof(presetBuf), "unspec");
    } else {
        std::snprintf(presetBuf, sizeof(presetBuf), "other(%d)", int(st.actualPreset));
    }
    return std::snprintf(
        out, outSize, "aec=mode:%s,preset:%s,sys:%s,sw:%s",
        AecModeName(st.mode), presetBuf, AecSysStateName(st.sysState), AecSwStateName(st.swState));
}

// Lock-free SPSC ring buffer for decoupling AudioPlayer (producer) and MicCapture (consumer).
// Capacity is 16384 mono float samples (~341 ms at 48 kHz), power-of-two for bitmask wrap.
class AecFarEndRing {
public:
    static constexpr uint32_t kCapacity = 16384;
    static constexpr uint32_t kMask = kCapacity - 1;

    void Reset() {
        m_read.store(0, std::memory_order_relaxed);
        m_write.store(0, std::memory_order_relaxed);
        m_overruns.store(0, std::memory_order_relaxed);
    }

    uint32_t Available() const {
        // Read consumer first: m_read only advances toward m_write, so w - r cannot
        // underflow even when a third thread observes the ring mid-transfer.
        const uint32_t r = m_read.load(std::memory_order_acquire);
        const uint32_t w = m_write.load(std::memory_order_acquire);
        const uint32_t avail = w - r;
        return avail > kCapacity ? kCapacity : avail;
    }

    uint64_t OverrunCount() const {
        return m_overruns.load(std::memory_order_relaxed);
    }

    // Non-blocking producer call (safe from AudioPlayer RT callback).
    size_t PushMono(const float* samples, size_t count) {
        if (!samples || count == 0) return 0;
        const uint32_t r = m_read.load(std::memory_order_acquire);
        const uint32_t w = m_write.load(std::memory_order_relaxed);
        const uint32_t freeSpace = kCapacity - (w - r);
        const uint32_t toWrite = uint32_t(std::min<size_t>(count, freeSpace));
        if (toWrite < count) {
            m_overruns.fetch_add(count - toWrite, std::memory_order_relaxed);
        }
        for (uint32_t i = 0; i < toWrite; ++i) {
            m_buf[(w + i) & kMask] = samples[i];
        }
        m_write.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    size_t PushStereoInterleavedInt16(const int16_t* interleaved, size_t frames) {
        if (!interleaved || frames == 0) return 0;
        const uint32_t r = m_read.load(std::memory_order_acquire);
        const uint32_t w = m_write.load(std::memory_order_relaxed);
        const uint32_t freeSpace = kCapacity - (w - r);
        const uint32_t toWrite = uint32_t(std::min<size_t>(frames, freeSpace));
        if (toWrite < frames) {
            m_overruns.fetch_add(frames - toWrite, std::memory_order_relaxed);
        }
        constexpr float kScale = 0.5f / 32768.f;
        for (uint32_t i = 0; i < toWrite; ++i) {
            const float mono = (float(interleaved[size_t(i) * 2]) +
                                float(interleaved[size_t(i) * 2 + 1])) * kScale;
            m_buf[(w + i) & kMask] = mono;
        }
        m_write.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    size_t PushStereoInterleavedFloat(const float* interleaved, size_t frames) {
        if (!interleaved || frames == 0) return 0;
        const uint32_t r = m_read.load(std::memory_order_acquire);
        const uint32_t w = m_write.load(std::memory_order_relaxed);
        const uint32_t freeSpace = kCapacity - (w - r);
        const uint32_t toWrite = uint32_t(std::min<size_t>(frames, freeSpace));
        if (toWrite < frames) {
            m_overruns.fetch_add(frames - toWrite, std::memory_order_relaxed);
        }
        for (uint32_t i = 0; i < toWrite; ++i) {
            m_buf[(w + i) & kMask] = 0.5f * (interleaved[size_t(i) * 2] +
                                             interleaved[size_t(i) * 2 + 1]);
        }
        m_write.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    // Consumer call (from MicCapture offload thread). Zero-pads remainder on underrun.
    size_t PopMono(float* out, size_t count) {
        if (!out || count == 0) return 0;
        const uint32_t w = m_write.load(std::memory_order_acquire);
        const uint32_t r = m_read.load(std::memory_order_relaxed);
        const uint32_t avail = w - r;
        const uint32_t toRead = uint32_t(std::min<size_t>(count, avail));
        for (uint32_t i = 0; i < toRead; ++i) {
            out[i] = m_buf[(r + i) & kMask];
        }
        for (size_t i = toRead; i < count; ++i) {
            out[i] = 0.f;
        }
        m_read.store(r + toRead, std::memory_order_release);
        return toRead;
    }

private:
    std::array<float, kCapacity> m_buf{};
    std::atomic<uint32_t> m_read{0};
    std::atomic<uint32_t> m_write{0};
    std::atomic<uint64_t> m_overruns{0};
};

// Plugin interface for software AEC backends (e.g., SpeexDSP or WebRTC AEC3).
class IAecProcessor {
public:
    virtual ~IAecProcessor() = default;
    virtual bool IsActiveBackend() const = 0;
    virtual void Reset(uint32_t sampleRate, size_t frameSamples) = 0;
    // Processes nearEnd in-place using time-aligned farEnd reference (both normalized [-1, 1]).
    virtual void ProcessFrame(float* nearEnd, const float* farEnd, size_t frameSamples) = 0;
};

// Default no-op fallback: preserves input verbatim when no 3rd-party AEC engine is linked.
class NullAecProcessor final : public IAecProcessor {
public:
    bool IsActiveBackend() const override { return false; }
    void Reset(uint32_t, size_t) override {}
    void ProcessFrame(float*, const float*, size_t) override {}
};

// Pure-function AEC diagnostics & offline-testable signal primitives.
struct AecDelayEstimate {
    size_t lagSamples = 0;
    float correlation = 0.f;
};

// Normalized cross-correlation delay estimator: finds lag L in [0, maxLag] where
// near[i] best correlates with far[i - L].
inline AecDelayEstimate EstimateAecDelaySamples(
    const float* nearSig, const float* farSig, size_t count, size_t maxLag) {
    AecDelayEstimate best;
    if (!nearSig || !farSig || count == 0) return best;
    // Require a minimum overlap: a lag of count-1 correlates a single sample with
    // itself and always scores 1.0, hiding the real echo delay.
    constexpr size_t kMinOverlap = 16;
    const size_t minOverlap = std::min(count, kMinOverlap);
    const size_t clampedMaxLag = std::min(maxLag, count - minOverlap);
    for (size_t lag = 0; lag <= clampedMaxLag; ++lag) {
        double dot = 0.0;
        double eNear = 0.0;
        double eFar = 0.0;
        for (size_t i = lag; i < count; ++i) {
            const double x = double(nearSig[i]);
            const double y = double(farSig[i - lag]);
            dot += x * y;
            eNear += x * x;
            eFar += y * y;
        }
        const double denom = std::sqrt(eNear * eFar);
        const float corr = (denom > 1e-12) ? float(dot / denom) : 0.f;
        if (corr > best.correlation) {
            best.correlation = corr;
            best.lagSamples = lag;
        }
    }
    return best;
}

// Geigel double-talk detector: returns true when near-end peak exceeds threshold * far-end peak.
inline bool DetectDoubleTalkGeigel(
    const float* nearSig, const float* farSig, size_t count, float threshold = 0.5f) {
    if (!nearSig || !farSig || count == 0) return false;
    float maxNear = 0.f;
    float maxFar = 0.f;
    for (size_t i = 0; i < count; ++i) {
        maxNear = std::max(maxNear, std::fabs(nearSig[i]));
        maxFar = std::max(maxFar, std::fabs(farSig[i]));
    }
    if (maxNear < 1e-4f) return false;
    if (maxFar < 1e-4f) return true;
    return maxNear >= threshold * maxFar;
}

// Echo Return Loss Enhancement (dB) = 10 * log10(E_near / E_residual).
inline float ComputeErleDb(const float* nearSig, const float* residual, size_t count) {
    if (!nearSig || !residual || count == 0) return 0.f;
    double eNear = 0.0;
    double eRes = 0.0;
    for (size_t i = 0; i < count; ++i) {
        eNear += double(nearSig[i]) * double(nearSig[i]);
        eRes += double(residual[i]) * double(residual[i]);
    }
    if (eNear <= 1e-12) return 0.f;
    const double ratio = eNear / std::max(eRes, 1e-12);
    return float(10.0 * std::log10(ratio));
}

}  // namespace rc

