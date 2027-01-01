// Headset audio: PC audio playback and microphone capture (Opus), through AAudio on Android and
// PulseAudio (PipeWire on SteamOS) on Linux.
#pragma once

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <functional>
#include <mutex>
#include <vector>

#include "rc/audio_resampler.h"
#include "rc/audio_aec.h"

#include "audio_level.h"
#include "audio_recovery.h"
#include "mic_agc_logic.h"
#include "rc/audio_codec.h"
#include "rc/mic_denoise.h"
#include "rc/rnnoise_denoise.h"
#include "rc/settings_bounds.h"

namespace rv {

struct AudioAvSyncConfig {
    int minTargetMs = 18;
    int maxTargetMs = 90;
    float audioOverheadMs = 15.f;
    float emaTauSec = 5.f;
    int maxStepMs = 5;
    int deadbandMs = 2;
    int64_t adjustIntervalNs = 10'000'000'000LL;
};

// Slowly follows video pipeline latency (EMA + deadband + slew-rate limit) to produce a
// jitter-buffer target in ms without abrupt buffer jumps.
class AudioAvSyncController {
   public:
    void Reset(int initialTargetMs, AudioAvSyncConfig cfg = {}) {
        m_cfg = cfg;
        if (m_cfg.maxTargetMs < m_cfg.minTargetMs) m_cfg.maxTargetMs = m_cfg.minTargetMs;
        if (m_cfg.maxStepMs < 1) m_cfg.maxStepMs = 1;
        if (m_cfg.deadbandMs < 0) m_cfg.deadbandMs = 0;
        if (m_cfg.adjustIntervalNs < 0) m_cfg.adjustIntervalNs = 0;
        m_currentTargetMs = std::clamp(initialTargetMs, m_cfg.minTargetMs, m_cfg.maxTargetMs);
        m_emaVideoMs = 0.f;
        m_hasVideoSample = false;
        m_lastSampleNs = 0;
        m_lastAdjustNs = 0;
    }

    // Feeds the latest video pipeline latency (ms) at monotonic timestamp nowNs.
    // Returns true when CurrentTargetMs() stepped and should be applied to JitterBuffer.
    bool Update(float videoPipelineLatencyMs, int64_t nowNs) {
        if (!std::isfinite(videoPipelineLatencyMs) || videoPipelineLatencyMs <= 0.f) {
            return false;
        }
        if (!m_hasVideoSample) {
            m_emaVideoMs = videoPipelineLatencyMs;
            m_hasVideoSample = true;
            m_lastSampleNs = nowNs;
            m_lastAdjustNs = nowNs;
            return false;
        }
        const int64_t dtNs = nowNs - m_lastSampleNs;
        if (dtNs > 0) {
            const float dtSec = float(double(dtNs) * 1e-9);
            const float alpha = (m_cfg.emaTauSec > 0.f)
                                    ? std::clamp(dtSec / (m_cfg.emaTauSec + dtSec), 0.f, 1.f)
                                    : 1.f;
            m_emaVideoMs += (videoPipelineLatencyMs - m_emaVideoMs) * alpha;
            m_lastSampleNs = nowNs;
        }
        if (nowNs - m_lastAdjustNs < m_cfg.adjustIntervalNs) {
            return false;
        }
        const float rawDesired = std::clamp(m_emaVideoMs - m_cfg.audioOverheadMs,
                                            float(m_cfg.minTargetMs), float(m_cfg.maxTargetMs));
        const int desiredMs = std::clamp(int(std::lrintf(rawDesired)),
                                         m_cfg.minTargetMs, m_cfg.maxTargetMs);
        const int diff = desiredMs - m_currentTargetMs;
        if (std::abs(diff) <= m_cfg.deadbandMs) {
            m_lastAdjustNs = nowNs;
            return false;
        }
        const int step = std::clamp(diff, -m_cfg.maxStepMs, m_cfg.maxStepMs);
        m_currentTargetMs = std::clamp(m_currentTargetMs + step,
                                       m_cfg.minTargetMs, m_cfg.maxTargetMs);
        m_lastAdjustNs = nowNs;
        return true;
    }

    int CurrentTargetMs() const { return m_currentTargetMs; }
    float EmaVideoMs() const { return m_emaVideoMs; }
    bool HasVideoSample() const { return m_hasVideoSample; }

   private:
    AudioAvSyncConfig m_cfg{};
    int m_currentTargetMs = 18;
    float m_emaVideoMs = 0.f;
    bool m_hasVideoSample = false;
    int64_t m_lastSampleNs = 0;
    int64_t m_lastAdjustNs = 0;
};

// Fixed-capacity, wait-free SPSC ring buffer for raw microphone PCM frames.
// Producer (real-time audio callback) only calls Push(): no allocation, no locks, no syscalls.
// On overflow, drops the incoming burst (drop-newest) and increments drop counters.
class MicPcmRingBuffer {
   public:
    void Configure(size_t minCapacityFrames, size_t frameBytes) {
        if (frameBytes == 0) {
            m_capacityFrames = 0;
            m_mask = 0;
            m_frameBytes = 0;
            m_buf.clear();
            Reset();
            return;
        }
        size_t cap = 64;
        while (cap < minCapacityFrames && cap < (size_t(1) << 20)) cap <<= 1;
        m_capacityFrames = cap;
        m_mask = cap - 1;
        m_frameBytes = frameBytes;
        m_buf.assign(cap * frameBytes, 0);
        Reset();
    }

    void Reset() {
        m_writePos.store(0, std::memory_order_relaxed);
        m_readPos.store(0, std::memory_order_relaxed);
        m_highWaterFrames.store(0, std::memory_order_relaxed);
        m_droppedPackets.store(0, std::memory_order_relaxed);
        m_droppedFrames.store(0, std::memory_order_relaxed);
    }

    bool Push(const void* data, size_t frames) {
        if (!data || frames == 0 || m_capacityFrames == 0 || m_frameBytes == 0) return false;
        const uint64_t w = m_writePos.load(std::memory_order_relaxed);
        const uint64_t r = m_readPos.load(std::memory_order_acquire);
        const size_t used = size_t(w - r);
        const size_t freeFrames = m_capacityFrames - used;
        if (frames > freeFrames) {
            m_droppedPackets.fetch_add(1, std::memory_order_relaxed);
            m_droppedFrames.fetch_add(frames, std::memory_order_relaxed);
            m_highWaterFrames.store(m_capacityFrames, std::memory_order_relaxed);
            return false;
        }
        const size_t idx = size_t(w & m_mask);
        const size_t first = std::min(frames, m_capacityFrames - idx);
        const auto* src = static_cast<const uint8_t*>(data);
        std::memcpy(m_buf.data() + idx * m_frameBytes, src, first * m_frameBytes);
        if (frames > first) {
            std::memcpy(m_buf.data(), src + first * m_frameBytes, (frames - first) * m_frameBytes);
        }
        m_writePos.store(w + frames, std::memory_order_release);
        const size_t newUsed = used + frames;
        if (newUsed > m_highWaterFrames.load(std::memory_order_relaxed)) {
            m_highWaterFrames.store(newUsed, std::memory_order_relaxed);
        }
        return true;
    }

    size_t Pop(void* out, size_t maxFrames) {
        if (!out || maxFrames == 0 || m_capacityFrames == 0 || m_frameBytes == 0) return 0;
        const uint64_t r = m_readPos.load(std::memory_order_relaxed);
        const uint64_t w = m_writePos.load(std::memory_order_acquire);
        const size_t avail = size_t(w - r);
        const size_t toRead = std::min(avail, maxFrames);
        if (toRead == 0) return 0;
        const size_t idx = size_t(r & m_mask);
        const size_t first = std::min(toRead, m_capacityFrames - idx);
        auto* dst = static_cast<uint8_t*>(out);
        std::memcpy(dst, m_buf.data() + idx * m_frameBytes, first * m_frameBytes);
        if (toRead > first) {
            std::memcpy(dst + first * m_frameBytes, m_buf.data(), (toRead - first) * m_frameBytes);
        }
        m_readPos.store(r + toRead, std::memory_order_release);
        return toRead;
    }

    size_t AvailableFrames() const {
        const uint64_t w = m_writePos.load(std::memory_order_acquire);
        const uint64_t r = m_readPos.load(std::memory_order_acquire);
        return w >= r ? size_t(w - r) : 0;
    }

    size_t CapacityFrames() const { return m_capacityFrames; }
    size_t FrameBytes() const { return m_frameBytes; }

    size_t ExchangeHighWaterFrames() {
        return m_highWaterFrames.exchange(AvailableFrames(), std::memory_order_relaxed);
    }

    uint64_t ExchangeDroppedPackets() {
        return m_droppedPackets.exchange(0, std::memory_order_relaxed);
    }

    uint64_t ExchangeDroppedFrames() {
        return m_droppedFrames.exchange(0, std::memory_order_relaxed);
    }

   private:
    std::vector<uint8_t> m_buf;
    size_t m_capacityFrames = 0;
    size_t m_mask = 0;
    size_t m_frameBytes = 0;
    std::atomic<uint64_t> m_writePos{0};
    std::atomic<uint64_t> m_readPos{0};
    std::atomic<size_t> m_highWaterFrames{0};
    std::atomic<uint64_t> m_droppedPackets{0};
    std::atomic<uint64_t> m_droppedFrames{0};
};

class AudioPlayer {
   public:
    AudioPlayer() { m_monitorRing.Configure(4096, sizeof(int16_t)); }
    ~AudioPlayer() { Stop(); }
    bool Start(bool lowLatencyPath = false);
    void Stop();
    bool Running() const;
    void PollRestart();
    // AudioPacketHeader + Opus payload from the network thread.
    void PushPacket(const uint8_t* data, size_t size);
    void SetVolume(float v) {
        m_volume = std::isfinite(v)
                       ? std::clamp(v, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax)
                       : 1.f;
    }
    // Gate PC->headset playback independently from m_enabled so micMonitor works when streamAudio=false.
    void SetPcAudioEnabled(bool enabled) { m_pcAudioEnabled.store(enabled, std::memory_order_release); }
    // Wait-free local microphone sidetone monitor (processed mono 48 kHz int16 PCM).
    void SetMonitorEnabled(bool enabled) { m_monitorEnabled.store(enabled, std::memory_order_release); }
    bool MonitorEnabled() const { return m_monitorEnabled.load(std::memory_order_acquire); }
    void PushMonitorPcm(const int16_t* monoPcm, size_t frames) {
        if (!m_monitorEnabled.load(std::memory_order_acquire) || !monoPcm || frames == 0) return;
        // Cap queued sidetone latency at ~40 ms (1920 frames @ 48 kHz) to prevent stale backlog.
        if (m_monitorRing.AvailableFrames() > 1920) return;
        m_monitorRing.Push(monoPcm, frames);
    }
    int BufferedMs();

    // Lock-free hint from the video/render loop (m_pipelineLatencyMs). Ignored when A/V sync is off.
    void SetVideoPipelineLatencyMs(float latencyMs) {
        m_videoPipelineLatencyMs.store(latencyMs, std::memory_order_relaxed);
    }

   private:
    void MixAndLimitOutput(int16_t* stereoOut, int32_t frames);
    // For the ten-second line: keeps the loudest sample handed to the speaker.
    void NoteOutputLevel(const int16_t* stereo, int32_t frames);
    void DrainMonitorRing();
    bool StartLocked();
    void ConfigureJitterLocked();
    void StopLocked();
    void RestartWorker();
#ifdef __ANDROID__
    AAudioStream* OpenAndStartStream(bool lowLatencyPath, bool driftSmoothEnabled,
                                     const std::atomic<bool>* stopRequested, int32_t* outInitialXRuns);
    static aaudio_data_callback_result_t Callback(AAudioStream*, void* user, void* audio, int32_t frames);
    static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error);
    AAudioStream* m_stream = nullptr;
    int32_t m_lastXRunCount = 0;
#else
    void* OpenAndStartStream(bool lowLatencyPath, bool driftSmoothEnabled,
                             const std::atomic<bool>* stopRequested, int32_t* outInitialXRuns);
    void Run(void* stream);
    void* m_stream = nullptr;  // pa_simple
    std::thread m_thread;
    std::atomic<bool> m_running{false};
#endif
    rc::AudioDecoder m_decoder;
    rc::JitterBuffer m_jitter;
    std::atomic<float> m_volume{1.f};
    float m_smoothVolume = 1.f;
    std::atomic<bool> m_pcAudioEnabled{true};
    std::atomic<bool> m_monitorEnabled{false};
    MicPcmRingBuffer m_monitorRing;
    bool m_monitorPrimed = false;
    float m_lastMonSample = 0.f;
    float m_monFade = 0.f;
    std::atomic<bool> m_restart{false};
    std::atomic<bool> m_enabled{false};
    std::atomic<bool> m_restarting{false};
    std::atomic<bool> m_stopRequested{false};
    std::thread m_restartThread;
    // Lock order: m_restartJoinMutex may be held while acquiring m_mutex, never the reverse.
    std::mutex m_restartJoinMutex;
    AudioRestartBackoff m_recovery{500'000'000LL, 5'000'000'000LL};
    bool m_lowLatencyPath = false;
    AudioAvSyncController m_avSync;
    bool m_avSyncEnabled = false;
    bool m_driftSmoothEnabled = false;  // smooth jitter drift correction, default off
    std::atomic<float> m_videoPipelineLatencyMs{0.f};
    uint32_t m_lastSeq = 0;
    uint64_t m_rxPkts = 0;
    uint64_t m_plcPkts = 0;
    uint64_t m_lateDrops = 0;
    uint64_t m_restarts = 0;
    uint64_t m_lastUnderrunPrint = 0;  // UnderrunCount() at the last 10 s line
    std::atomic<int> m_diagPeak{0};  // loudest sample played since the last 10 s line
    int64_t m_lastDiagNs = 0;
    mutable std::mutex m_mutex;
};

class MicCapture {
   public:
    using PacketSink = std::function<void(const uint8_t* data, size_t size)>;
    ~MicCapture() { Stop(); }
    bool Start(PacketSink sink);
    void Stop();
    bool Running() const {
        std::lock_guard<std::mutex> lk(m_lifecycleMutex);
        return m_stream != nullptr;
    }
    void PollRestart();
    void ScheduleRestart() { m_restart.store(true); }
    void SetMuted(bool m) { m_muted = m; }
    void SetGain(float g) {
        m_gain = std::isfinite(g)
                     ? std::clamp(g, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)
                     : 1.f;
    }  // microphone volume, 0 .. 3
    // Automatic gain control: keeps speech near a target level on quiet microphones.
    void SetAutoGain(bool on) { m_autoGain.store(on, std::memory_order_relaxed); }
    bool AutoGain() const { return m_autoGain.load(std::memory_order_relaxed); }
    // Continuous noise suppression strength in [0.0, 1.0].
    void SetNoiseStrength(float strength) {
        const float clamped = std::isfinite(strength)
                                  ? std::clamp(strength, rc::bounds::kMicNoiseStrengthMin,
                                               rc::bounds::kMicNoiseStrengthMax)
                                  : rc::bounds::kMicNoiseStrengthDefault;
        m_noiseStrength.store(clamped, std::memory_order_relaxed);
        m_noiseSuppression.store(rc::bounds::NoiseStrengthToLegacyLevel(clamped), std::memory_order_relaxed);
    }
    float NoiseStrength() const { return m_noiseStrength.load(std::memory_order_relaxed); }
    // Legacy 3-level compatibility: 0 = off, 1 = light (50%), 2 = strong (100%).
    void SetNoiseSuppression(int level) {
        const int clamped = std::clamp(level, 0, 2);
        m_noiseSuppression.store(clamped, std::memory_order_relaxed);
        m_noiseStrength.store(rc::bounds::LegacyNoiseLevelToStrength(clamped), std::memory_order_relaxed);
    }
    int NoiseSuppression() const { return m_noiseSuppression.load(std::memory_order_relaxed); }
    // Lock-free local sidetone target (must outlive active capture or be cleared before destruction).
    void SetMonitorPlayer(AudioPlayer* player) { m_monitorTarget.store(player, std::memory_order_release); }
    bool MonitoringPlayer(const AudioPlayer* player) const {
        return m_monitorTarget.load(std::memory_order_acquire) == player;
    }

   private:
    bool StartImpl(PacketSink sink);
    void StopImpl(bool disableAndReset);
    void ResetDenoiseState();
    void ApplySpectralSubtraction(float* frame, int count);
    void ApplyDecisionDirectedNoiseSuppression(float* frame, int count);
    // Converts what the microphone delivers to 48 kHz mono and sends it in 10 ms packets.
    void OnSamples(const void* audio, int32_t frames);
#ifdef __ANDROID__
    static aaudio_data_callback_result_t Callback(AAudioStream*, void* user, void* audio, int32_t frames);
    static void ErrorCallback(AAudioStream*, void* user, aaudio_result_t error);
    void WorkerLoop();
    void StopWorker();
    void MaybeLogDiag();
    AAudioStream* m_stream = nullptr;
    bool m_offloadEnabled = false;
    MicPcmRingBuffer m_ring;
    std::thread m_workerThread;
    std::atomic<bool> m_workerRunning{false};
    std::mutex m_workerWakeMutex;
    std::condition_variable m_workerWakeCv;
    std::mutex m_streamDiagMutex;
    int32_t m_lastXRunCount = 0;
    uint64_t m_diagTxPkts = 0;
    uint64_t m_diagRedundPkts = 0;
    std::atomic<int> m_diagLevelPeak{0};  // loudest sample sent since the last 10 s line
    int64_t m_lastDiagNs = 0;
#else
    void Run(void* stream);
    void* m_stream = nullptr;  // pa_simple
    std::thread m_thread;
    std::atomic<bool> m_running{false};
#endif
    rc::AudioEncoder m_encoder;
    PacketSink m_sink;
    std::vector<int16_t> m_pending;
    uint32_t m_seq = 0;
    // Sends each Opus frame a second time one frame (10 ms) later under MicToPcRedundancy
    // so Wi-Fi micro-bursts don't drop both copies and the PC cache is populated right
    // before the following primary packet arrives. Default on; set debug.rincast.mic_redundancy=0 to disable.
    bool m_micRedundancy = false;
    bool m_hasPrevRedund = false;
    std::array<uint8_t, 1040> m_prevRedundPacket{};
    size_t m_prevRedundBytes = 0;
    // What the microphone actually delivers (Android may not grant the 48 kHz mono we
    // ask for); converted to 48 kHz mono before encoding.
    int m_rate = 48000;
    int m_channels = 1;
    bool m_float = false;
    double m_resamplePos = 0;
    int16_t m_prevSample = 0;
    // High-quality polyphase resampling for non-48k microphones (default off).
    bool m_hqResample = false;
    rc::AudioResampler m_hqResampler;
    // Acoustic echo cancellation (default off; debug.rincast.mic_aec).
    rc::AecMode m_aecMode = rc::AecMode::Off;
    rc::AecStatus m_aecStatus{};
    rc::AecFarEndRing* m_aecFarEnd = nullptr;
    rc::IAecProcessor* m_aecProcessor = nullptr;
    std::atomic<bool> m_restart{false};
    std::atomic<bool> m_enabled{false};
    AudioRestartBackoff m_recovery{1'000'000'000LL, 5'000'000'000LL};
    std::atomic<bool> m_muted{false};
    std::atomic<float> m_gain{1.f};
    std::atomic<bool> m_autoGain{false};
    rc::MicAgcState m_agc{};  // touched only by OnSamples (the capture thread)
    std::atomic<int> m_noiseSuppression{1};
    std::atomic<float> m_noiseStrength{rc::bounds::kMicNoiseStrengthDefault};
    std::atomic<AudioPlayer*> m_monitorTarget{nullptr};
    // Voice cleanup: 80 Hz high-pass filter + adaptive soft-knee noise gate.
    float m_hpfPrevIn = 0.f;
    float m_hpfPrevOut = 0.f;
    float m_noiseFloor = 0.004f;  // ~ -48 dBFS initial estimate
    float m_gateGain = 1.f;
    float m_smoothGain = 1.f;
    int m_gateHoldFrames = 0;
    bool m_wasMuted = false;
    bool m_prevNoiseActive = false;
    bool m_prevNs2Enabled = false;
    bool m_prevRnnoiseActive = false;
    // 10 s diagnostic window for the RNNoise path: max VAD and wet/dry energy ratio.
    float m_diagRnVadMax = 0.f;
    double m_diagRnInSq = 0.0;
    double m_diagRnOutSq = 0.0;
    // Strong-mode (level 2) 512-point FFT spectral subtraction with 240-sample (5 ms) 50% OLA.
    std::array<float, 240> m_specPrevIn{};
    std::array<float, 240> m_specOlaTail{};
    std::array<float, 257> m_specNoise{};
    std::array<float, 257> m_specGain{};
    bool m_specInit = false;
    rc::MicDenoiseDd m_ns2;
    rc::RnNoiseDenoiser m_rnnoise;
    mutable std::mutex m_lifecycleMutex;
};

}  // namespace rv
