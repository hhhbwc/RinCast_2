// Opus encode/decode helpers and a PCM jitter buffer with gentle drift
// correction, shared by the streamer (PC audio out, mic in) and the headset.
#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;

namespace rc {

class AudioEncoder {
   public:
    AudioEncoder() = default;
    ~AudioEncoder();
    AudioEncoder(const AudioEncoder&) = delete;
    AudioEncoder& operator=(const AudioEncoder&) = delete;
    bool Init(int sampleRate, int channels, int bitrate, bool lowDelay);
    // `pcm` holds frameSamples * channels interleaved int16. Returns encoded size or <0.
    int Encode(const int16_t* pcm, int frameSamples, uint8_t* out, int capacity);
    int Channels() const { return m_channels; }

   private:
    OpusEncoder* m_enc = nullptr;
    int m_channels = 2;
};

class AudioDecoder {
   public:
    AudioDecoder() = default;
    ~AudioDecoder();
    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;
    bool Init(int sampleRate, int channels);
    // Returns decoded samples per channel, or <0 on error. Pass data=nullptr for PLC.
    int Decode(const uint8_t* data, int size, int16_t* pcm, int maxFrameSamples);
    int Channels() const { return m_channels; }

   private:
    OpusDecoder* m_dec = nullptr;
    int m_channels = 2;
};

// Interleaved int16 FIFO that keeps its fill level around a target latency. The target
// adapts: every underrun (the network delivered late) raises it by 20 ms, up to half of
// maxMs; after 15 s without one it comes down again by 10 ms, to targetMs at the least.
class JitterBuffer {
   public:
    void Configure(int channels, int sampleRate, int targetMs, int maxMs);
    // Opt-in smooth fractional-rate drift correction (default false: the legacy
    // 1-sample skip/hold path). The flag survives Configure() and Clear() because
    // callers reconfigure on A/V-sync target steps and on audio device switches,
    // and none of those should silently drop the choice.
    void SetDriftSmooth(bool on) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_driftSmooth = on;
    }
    // Opt-in raised-cosine fade-out at an underrun cut and fade-in on the recovery
    // that follows it (default false: the legacy hard cut to silence, which clicks).
    // The flag survives Configure() and Clear() for the same reason as SetDriftSmooth.
    void SetUnderrunFade(bool on) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_underrunFade = on;
        // Not on the very first start: a session must begin exactly as it always did.
        // Turning the fade off also drops any unfinished ramp so re-enabling starts clean.
        if (!on || !m_started) {
            m_fadeInLeft = 0;
            m_fadeInTotal = 0;
        }
    }
    // Diagnostics only: number of times Pop ran out of buffered audio.
    uint64_t UnderrunCount() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_underruns;
    }
    int TargetMs();

    // Dynamically adjusts the floor target latency without clearing buffered PCM or
    // resetting priming state. Clamped to [1 ms, maxMs / 2].
    void SetTargetMs(int targetMs) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_sampleRate <= 0 || m_max <= 0) return;
        const int minFrames = std::max(1, m_sampleRate / 1000);
        const int maxFrames = std::max(minFrames, m_max / 2);
        const int64_t reqFrames = int64_t(targetMs) * int64_t(m_sampleRate) / 1000;
        const int clamped = int(std::clamp<int64_t>(reqFrames, minFrames, maxFrames));
        const int prevMin = m_minTarget;
        m_minTarget = clamped;
        if (m_target < m_minTarget) {
            m_target = m_minTarget;
        } else if (m_minTarget < prevMin && m_target == prevMin) {
            m_target = m_minTarget;
        }
    }
    void Push(const int16_t* pcm, int frames);
    // Always fills `frames` frames (silence on underrun). Returns frames of real audio.
    int Pop(int16_t* out, int frames);
    int BufferedFrames();
    void Clear();

   private:
    std::mutex m_mutex;
    std::vector<int16_t> m_data;
    size_t m_read = 0;
    size_t m_size = 0;  // frames buffered
    int m_channels = 2;
    int m_sampleRate = 48000;
    int m_target = 2400;     // frames, current
    int m_minTarget = 2400;  // frames, as configured
    int m_max = 9600;
    bool m_priming = true;
    bool m_started = false;  // has played audio since Configure / Clear
    int64_t m_calmSinceNs = 0;
    bool m_driftSmooth = false;   // opt-in fractional-rate correction, see SetDriftSmooth
    double m_driftPhase = 0.0;    // read position inside the current frame, [0, 1)
    double m_driftRatio = 1.0;    // samples consumed per sample emitted, [1-kMaxSlew, 1+kMaxSlew]
    int32_t m_driftErrFrames = 0;  // BufferedFrames - target at the last Pop, for diagnostics
    int16_t m_driftPrev[8] = {};  // last consumed frame, left neighbour of the cubic tap
    bool m_driftHasPrev = false;
    bool m_underrunFade = false;  // opt-in fade at the underrun cut, see SetUnderrunFade
    int m_fadeInLeft = 0;         // fade-in frames still owed, carried across Pop calls
    int m_fadeInTotal = 0;        // total fade-in length fixed when the ramp starts
    uint64_t m_underruns = 0;     // diagnostics only, never changes the PCM
};

}  // namespace rc
