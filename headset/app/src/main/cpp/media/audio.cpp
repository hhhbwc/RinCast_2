#include "audio.h"

#include "rc/audio_resampler.h"
#include "rc/audio_aec.h"
#include "rc/mic_gate.h"
#include "rc/mic_redundancy.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#ifndef __ANDROID__
#include <pulse/error.h>
#include <pulse/simple.h>
#else
#include <sys/system_properties.h>
#endif

#include "rc/platform.h"
#include "rc/protocol.h"
#ifdef __ANDROID__
#include "android_api_compat.h"
#endif

namespace rv {

namespace {

constexpr int kSpecFftSize = 512;
constexpr int kSpecWinSize = 480;
constexpr int kSpecHop = 240;
constexpr int kSpecBins = kSpecFftSize / 2 + 1;

const std::array<float, kSpecWinSize>& SqrtHann480() {
    static const std::array<float, kSpecWinSize> w = [] {
        std::array<float, kSpecWinSize> out{};
        constexpr double kPi = 3.14159265358979323846;
        for (int n = 0; n < kSpecWinSize; ++n) {
            out[size_t(n)] = float(std::sin(kPi * (double(n) + 0.5) / double(kSpecWinSize)));
        }
        return out;
    }();
    return w;
}

void Fft512(float* re, float* im, bool inverse) {
    int j = 0;
    for (int i = 1; i < kSpecFftSize; ++i) {
        int bit = kSpecFftSize >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    constexpr double kPi = 3.14159265358979323846;
    for (int len = 2; len <= kSpecFftSize; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * kPi / double(len);
        const float wlenRe = float(std::cos(ang));
        const float wlenIm = float(std::sin(ang));
        const int half = len >> 1;
        for (int i = 0; i < kSpecFftSize; i += len) {
            float wRe = 1.f;
            float wIm = 0.f;
            for (int k = 0; k < half; ++k) {
                const float uRe = re[i + k];
                const float uIm = im[i + k];
                const float vRe = re[i + k + half] * wRe - im[i + k + half] * wIm;
                const float vIm = re[i + k + half] * wIm + im[i + k + half] * wRe;
                re[i + k] = uRe + vRe;
                im[i + k] = uIm + vIm;
                re[i + k + half] = uRe - vRe;
                im[i + k + half] = uIm - vIm;
                const float nextRe = wRe * wlenRe - wIm * wlenIm;
                wIm = wRe * wlenIm + wIm * wlenRe;
                wRe = nextRe;
            }
        }
    }
    if (inverse) {
        constexpr float kInvN = 1.f / float(kSpecFftSize);
        for (int i = 0; i < kSpecFftSize; ++i) {
            re[i] *= kInvN;
            im[i] *= kInvN;
        }
    }
}

bool IsAudioAvSyncEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.audio_av_sync", val);
    if (len <= 0) return false;
    return val[0] == '1' || val[0] == 't' || val[0] == 'T' || val[0] == 'y' || val[0] == 'Y';
#else
    const char* val = std::getenv("RINCAST_AUDIO_AV_SYNC");
    if (!val || !val[0]) return false;
    return val[0] == '1' || val[0] == 't' || val[0] == 'T' || val[0] == 'y' || val[0] == 'Y';
#endif
}

// Smooth fractional-rate drift correction in the jitter buffer: default on;
// set debug.rincast.audio_drift_smooth=0 to fall back to the legacy 1% step path.
bool IsAudioDriftSmoothEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.audio_drift_smooth", val);
    if (len <= 0) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_AUDIO_DRIFT_SMOOTH");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

// Fade-out at an underrun cut and fade-in on the recovery after it, so a buffer that runs
// dry does not hard-step to silence. Default on; set debug.rincast.audio_underrun_fade=0 to disable.
bool IsAudioUnderrunFadeEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.audio_underrun_fade", val);
    if (len <= 0) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_AUDIO_UNDERRUN_FADE");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

#ifdef __ANDROID__
bool IsMicOffloadEnabled() {
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.mic_offload", val);
    if (len <= 0) return true;  // default 1: keep DSP, Opus, UDP, and logging off the RT AAudio callback
    if (val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N') {
        return false;
    }
    return true;
}
#endif

// Decision-directed (Ephraim-Malah) Wiener suppressor instead of the legacy magnitude
// spectral subtraction: default on; set debug.rincast.mic_ns2=0 to fall back.
bool IsMicDenoiseNewEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.mic_ns2", val);
    if (len <= 0) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_MIC_NS2");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

// RNNoise (48 kHz / 10 ms) is the default microphone denoiser; it replaces the hand-written
// NS2/legacy spectral path while noise suppression is on (strength 0 bypasses everything).
// For A/B testing without a rebuild set debug.rincast.mic_denoise=ns2 (Android) or
// RINCAST_MIC_DENOISE=ns2 (desktop) to fall back to the old chain; mic_ns2=0 still selects
// the legacy spectral-subtraction fallback within the old chain.
bool IsRnnoiseDenoiseEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.mic_denoise", val);
    if (len <= 0) return true;
    return !(std::strcmp(val, "ns2") == 0 || std::strcmp(val, "old") == 0 || std::strcmp(val, "0") == 0);
#else
    const char* val = std::getenv("RINCAST_MIC_DENOISE");
    if (!val || !val[0]) return true;
    return !(std::strcmp(val, "ns2") == 0 || std::strcmp(val, "old") == 0 || std::strcmp(val, "0") == 0);
#endif
}

// Sends a 10 ms time-diverse MicToPcRedundancy copy of the previous frame right before
// the next primary frame so single-packet/micro-burst losses decode cleanly without PLC.
// Default on; set debug.rincast.mic_redundancy=0 to disable.
bool IsMicRedundancyEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.mic_redundancy", val);
    if (len <= 0) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_MIC_REDUNDANCY");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

// High-quality 44.1k<->48k polyphase resampling for microphones. Default off;
// set debug.rincast.audio_hq_resample=1 to enable.
bool IsMicHqResampleEnabled() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.audio_hq_resample", val);
    if (len <= 0) return false;
    return val[0] == '1' && val[1] == '\0';
#else
    const char* val = std::getenv("RINCAST_AUDIO_HQ_RESAMPLE");
    return val && val[0] == '1' && val[1] == '\0';
#endif
}

// Microphone acoustic echo cancellation (AEC) mode. Default 0 (off / byte-identical legacy);
// set debug.rincast.mic_aec=1 for system-AEC-first + fallback, or 2 for force software AEC.
rc::AecMode GetMicAecMode() {
#ifdef __ANDROID__
    char val[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("debug.rincast.mic_aec", val);
    if (len <= 0) return rc::AecMode::Off;
    return rc::ParseMicAecMode(val);
#else
    const char* val = std::getenv("RINCAST_MIC_AEC");
    return rc::ParseMicAecMode(val);
#endif
}

AudioAvSyncConfig MakeAvSyncConfig(bool lowLatencyPath) {
    AudioAvSyncConfig cfg{};
    cfg.minTargetMs = lowLatencyPath ? 18 : 30;
    cfg.maxTargetMs = 90;
    cfg.audioOverheadMs = 15.f;
    cfg.emaTauSec = 5.f;
    cfg.maxStepMs = 5;
    cfg.deadbandMs = 2;
    cfg.adjustIntervalNs = 10'000'000'000LL;
    return cfg;
}

}  // namespace

#ifdef __ANDROID__

bool AudioPlayer::Start(bool lowLatencyPath) {
    std::lock_guard joinLock(m_restartJoinMutex);
    m_stopRequested.store(true, std::memory_order_release);
    if (m_restartThread.joinable()) m_restartThread.join();
    m_restarting.store(false, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    std::lock_guard lock(m_mutex);
    m_lowLatencyPath = lowLatencyPath;
    m_enabled = true;
    m_lastSeq = 0;
    m_restart = false;
    m_recovery.Reset();
    m_avSync.Reset(lowLatencyPath ? 18 : 30, MakeAvSyncConfig(lowLatencyPath));
    // Every StartLocked() failure leaves m_stream null; arm retry backoff without changing return StartLocked().
    struct StartFailureGuard {
        AudioPlayer* self;
        ~StartFailureGuard() {
            if (!self->m_stream) self->m_recovery.OnRestartResult(rc::NowNs(), false);
        }
    } failGuard{this};
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard joinLock(m_restartJoinMutex);
    m_stopRequested.store(true, std::memory_order_release);
    {
        std::lock_guard lock(m_mutex);
        m_enabled = false;
        m_monitorEnabled.store(false, std::memory_order_release);
        m_restart = false;
    }
    if (m_restartThread.joinable()) m_restartThread.join();
    m_restarting.store(false, std::memory_order_release);
    std::lock_guard lock(m_mutex);
    StopLocked();
    DrainMonitorRing();
    m_recovery.Reset();
    m_avSyncEnabled = false;
    m_avSync.Reset(m_lowLatencyPath ? 18 : 30, MakeAvSyncConfig(m_lowLatencyPath));
}

bool AudioPlayer::Running() const {
    std::lock_guard lock(m_mutex);
    return m_stream != nullptr;
}

AAudioStream* AudioPlayer::OpenAndStartStream(bool lowLatencyPath, bool driftSmoothEnabled,
                                              const std::atomic<bool>* stopRequested, int32_t* outInitialXRuns) {
    if (outInitialXRuns) *outInitialXRuns = 0;
    if (stopRequested && stopRequested->load(std::memory_order_acquire)) return nullptr;
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t bRes = AAudio_createStreamBuilder(&b);
    if (bRes != AAUDIO_OK || !b) {
        RC_LOGE("AudioPlayer: AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(bRes));
        return nullptr;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, rc::kAudioSampleRate);
    rc::android_compat::AudioSetUsage(b, AAUDIO_USAGE_GAME);
    rc::android_compat::AudioSetContentType(b, AAUDIO_CONTENT_TYPE_MOVIE);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    AAudioStream* stream = nullptr;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
    if (r != AAUDIO_OK ||
        (stream && (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_I16 ||
                    AAudioStream_getChannelCount(stream) != 2 ||
                    AAudioStream_getSampleRate(stream) != int32_t(rc::kAudioSampleRate)))) {
        if (r == AAUDIO_OK && stream) {
            RC_LOGW("AAudio low-latency output opened with format=%d channels=%d rate=%d "
                    "(want format=%d channels=2 rate=%u), retrying without low-latency mode",
                    int(AAudioStream_getFormat(stream)), int(AAudioStream_getChannelCount(stream)),
                    int(AAudioStream_getSampleRate(stream)), int(AAUDIO_FORMAT_PCM_I16), rc::kAudioSampleRate);
            AAudioStream_close(stream);
            stream = nullptr;
        } else {
            RC_LOGW("AAudio low-latency output open failed (%s), retrying without low-latency mode",
                    AAudio_convertResultToText(r));
        }
        if (stopRequested && stopRequested->load(std::memory_order_acquire)) {
            AAudioStreamBuilder_delete(b);
            return nullptr;
        }
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        r = AAudioStreamBuilder_openStream(b, &stream);
    }
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !stream) {
        RC_LOGE("AAudio output open failed: %s", AAudio_convertResultToText(r));
        return nullptr;
    }
    if (stopRequested && stopRequested->load(std::memory_order_acquire)) {
        AAudioStream_close(stream);
        return nullptr;
    }
    const aaudio_format_t actualFmt = AAudioStream_getFormat(stream);
    const int32_t actualCh = AAudioStream_getChannelCount(stream);
    const int32_t actualRate = AAudioStream_getSampleRate(stream);
    if (actualFmt != AAUDIO_FORMAT_PCM_I16 || actualCh != 2 || actualRate != int32_t(rc::kAudioSampleRate)) {
        RC_LOGE("AudioPlayer: unexpected AAudio format=%d channels=%d rate=%d", int(actualFmt), int(actualCh),
                int(actualRate));
        AAudioStream_close(stream);
        return nullptr;
    }
    const int32_t framesPerBurst = AAudioStream_getFramesPerBurst(stream);
    if (framesPerBurst > 0) AAudioStream_setBufferSizeInFrames(stream, framesPerBurst * 2);
    if (stopRequested && stopRequested->load(std::memory_order_acquire)) {
        AAudioStream_close(stream);
        return nullptr;
    }
    const aaudio_result_t startRes = AAudioStream_requestStart(stream);
    if (startRes != AAUDIO_OK) {
        RC_LOGE("AAudioStream_requestStart failed: %s", AAudio_convertResultToText(startRes));
        AAudioStream_close(stream);
        return nullptr;
    }
    if (outInitialXRuns) *outInitialXRuns = AAudioStream_getXRunCount(stream);
    RC_LOGI("AudioPlayer: AAudio started (rate=%d burst=%d buf=%d perfMode=%d lowLatency=%d driftSmooth=%d)",
            AAudioStream_getSampleRate(stream), framesPerBurst, AAudioStream_getBufferSizeInFrames(stream),
            int(AAudioStream_getPerformanceMode(stream)), int(lowLatencyPath), int(driftSmoothEnabled));
    return stream;
}

bool AudioPlayer::StartLocked() {
    if (!m_enabled) return false;
    StopLocked();
    m_restart.store(false);
    m_lastSeq = 0;
    if (!m_decoder.Init(rc::kAudioSampleRate, 2)) return false;
    ConfigureJitterLocked();
    DrainMonitorRing();
    int32_t initialXRuns = 0;
    m_stream = OpenAndStartStream(m_lowLatencyPath, m_driftSmoothEnabled, nullptr, &initialXRuns);
    if (!m_stream) return false;
    m_lastXRunCount = initialXRuns;
    return true;
}

void AudioPlayer::StopLocked() {
    if (m_stream) {
        AAudioStream_requestStop(m_stream);
        AAudioStream_close(m_stream);
        m_stream = nullptr;
    }
}

void AudioPlayer::RestartWorker() {
    struct FinishGuard {
        AudioPlayer* self;
        AAudioStream* unowned = nullptr;
        ~FinishGuard() {
            if (unowned) {
                AAudioStream_requestStop(unowned);
                AAudioStream_close(unowned);
            }
            self->m_restarting.store(false, std::memory_order_release);
        }
    } finish{this};

    // Phase 1: detach the old stream under lock so closing it never stalls render or UDP threads.
    AAudioStream* oldStream = nullptr;
    {
        std::lock_guard lock(m_mutex);
        if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled) return;
        oldStream = m_stream;
        m_stream = nullptr;
        m_restart.store(false);
        m_lastSeq = 0;
    }

    // Phase 2: stop/close oldStream outside m_mutex; once closed, its callbacks cannot touch m_jitter/m_monitorRing.
    if (oldStream) {
        AAudioStream_requestStop(oldStream);
        AAudioStream_close(oldStream);
    }
    if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled.load(std::memory_order_acquire)) return;

    // Phase 3: rebuild decoder/jitter/monitor state with no active callback and PushPacket gated by m_restarting.
    bool lowLatencyPath = false;
    bool driftSmoothEnabled = false;
    {
        std::lock_guard lock(m_mutex);
        if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled) return;
        if (!m_decoder.Init(rc::kAudioSampleRate, 2)) {
            m_recovery.OnRestartResult(rc::NowNs(), false);
            return;
        }
        ConfigureJitterLocked();
        DrainMonitorRing();
        lowLatencyPath = m_lowLatencyPath;
        driftSmoothEnabled = m_driftSmoothEnabled;
    }

    // Phase 4: open and start the replacement stream outside m_mutex.
    int32_t initialXRuns = 0;
    finish.unowned = OpenAndStartStream(lowLatencyPath, driftSmoothEnabled, &m_stopRequested, &initialXRuns);

    // Phase 5: install the new stream (or defer cleanup to FinishGuard outside m_mutex if stopped).
    std::lock_guard lock(m_mutex);
    if (!m_stopRequested.load(std::memory_order_acquire) && m_enabled && finish.unowned) {
        m_stream = finish.unowned;
        finish.unowned = nullptr;
        m_lastXRunCount = initialXRuns;
        m_recovery.OnRestartResult(rc::NowNs(), true);
    } else if (!m_stopRequested.load(std::memory_order_acquire) && m_enabled) {
        m_recovery.OnRestartResult(rc::NowNs(), false);
    }
}

aaudio_data_callback_result_t AudioPlayer::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    auto* self = static_cast<AudioPlayer*>(user);
    auto* out = static_cast<int16_t*>(audio);
    self->m_jitter.Pop(out, frames);
    self->MixAndLimitOutput(out, frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    auto* self = static_cast<AudioPlayer*>(user);
    if (error != AAUDIO_OK && self && self->m_enabled) {
        if (error == AAUDIO_ERROR_DISCONNECTED)
            RC_LOGI("AudioPlayer: stream disconnected, scheduling restart");
        else
            RC_LOGW("AudioPlayer: stream error (%s), scheduling restart", AAudio_convertResultToText(error));
        self->m_restart = true;
    }
}

#else  // PulseAudio (PipeWire on SteamOS): a thread writes 10 ms blocks; the server paces it.

namespace {

pa_simple* OpenPulse(pa_stream_direction_t direction, int channels, const char* stream, uint32_t latencyMs) {
    pa_sample_spec spec{};
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = rc::kAudioSampleRate;
    spec.channels = uint8_t(channels);
    pa_buffer_attr attr{};
    const uint32_t bytes = uint32_t(rc::kAudioSampleRate / 1000 * latencyMs * channels * 2);
    attr.maxlength = uint32_t(-1);
    attr.tlength = direction == PA_STREAM_PLAYBACK ? bytes : uint32_t(-1);
    attr.prebuf = uint32_t(-1);
    attr.minreq = uint32_t(-1);
    attr.fragsize = direction == PA_STREAM_RECORD ? bytes : uint32_t(-1);
    int error = 0;
    pa_simple* s = pa_simple_new(nullptr, "RinCast", direction, nullptr, stream, &spec, nullptr, &attr, &error);
    if (!s) RC_LOGW("PulseAudio: couldn't open \"%s\": %s", stream, pa_strerror(error));
    return s;
}

}  // namespace

bool AudioPlayer::Start(bool lowLatencyPath) {
    std::lock_guard joinLock(m_restartJoinMutex);
    m_stopRequested.store(true, std::memory_order_release);
    if (m_restartThread.joinable()) m_restartThread.join();
    m_restarting.store(false, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    std::lock_guard lock(m_mutex);
    m_lowLatencyPath = lowLatencyPath;
    m_enabled = true;
    m_lastSeq = 0;
    m_restart = false;
    m_recovery.Reset();
    m_avSync.Reset(lowLatencyPath ? 18 : 30, MakeAvSyncConfig(lowLatencyPath));
    // Every StartLocked() failure leaves m_stream null; arm retry backoff without changing return StartLocked().
    struct StartFailureGuard {
        AudioPlayer* self;
        ~StartFailureGuard() {
            if (!self->m_stream) self->m_recovery.OnRestartResult(rc::NowNs(), false);
        }
    } failGuard{this};
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard joinLock(m_restartJoinMutex);
    m_stopRequested.store(true, std::memory_order_release);
    {
        std::lock_guard lock(m_mutex);
        m_enabled = false;
        m_monitorEnabled.store(false, std::memory_order_release);
        m_restart = false;
    }
    if (m_restartThread.joinable()) m_restartThread.join();
    m_restarting.store(false, std::memory_order_release);
    std::lock_guard lock(m_mutex);
    StopLocked();
    DrainMonitorRing();
    m_recovery.Reset();
    m_avSyncEnabled = false;
    m_avSync.Reset(m_lowLatencyPath ? 18 : 30, MakeAvSyncConfig(m_lowLatencyPath));
}

bool AudioPlayer::Running() const {
    std::lock_guard lock(m_mutex);
    return m_stream != nullptr;
}

void* AudioPlayer::OpenAndStartStream(bool, bool, const std::atomic<bool>* stopRequested, int32_t* outInitialXRuns) {
    if (outInitialXRuns) *outInitialXRuns = 0;
    if (stopRequested && stopRequested->load(std::memory_order_acquire)) return nullptr;
    return OpenPulse(PA_STREAM_PLAYBACK, 2, "PC audio", 20);
}

bool AudioPlayer::StartLocked() {
    if (!m_enabled) return false;
    StopLocked();
    m_restart.store(false);
    m_lastSeq = 0;
    if (!m_decoder.Init(rc::kAudioSampleRate, 2)) return false;
    ConfigureJitterLocked();
    DrainMonitorRing();
    m_stream = OpenAndStartStream(m_lowLatencyPath, m_driftSmoothEnabled, nullptr, nullptr);
    if (!m_stream) return false;
    void* stream = m_stream;
    m_running = true;
    try {
        m_thread = std::thread([this, stream] { Run(stream); });
    } catch (...) {
        // Thread creation failed: release the opened stream and hand the retry back to Start()'s guard.
        m_running = false;
        pa_simple_free(static_cast<pa_simple*>(m_stream));
        m_stream = nullptr;
        return false;
    }
    return true;
}

void AudioPlayer::StopLocked() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_stream) {
        pa_simple_free(static_cast<pa_simple*>(m_stream));
        m_stream = nullptr;
    }
}

void AudioPlayer::RestartWorker() {
    struct FinishGuard {
        AudioPlayer* self;
        void* unowned = nullptr;
        ~FinishGuard() {
            if (unowned) pa_simple_free(static_cast<pa_simple*>(unowned));
            self->m_restarting.store(false, std::memory_order_release);
        }
    } finish{this};

    void* oldStream = nullptr;
    std::thread oldThread;
    {
        std::lock_guard lock(m_mutex);
        if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled) return;
        oldStream = m_stream;
        m_stream = nullptr;
        m_running = false;
        oldThread = std::move(m_thread);
        m_restart.store(false);
        m_lastSeq = 0;
    }

    if (oldThread.joinable()) oldThread.join();
    if (oldStream) pa_simple_free(static_cast<pa_simple*>(oldStream));
    if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled.load(std::memory_order_acquire)) return;

    bool lowLatencyPath = false;
    bool driftSmoothEnabled = false;
    {
        std::lock_guard lock(m_mutex);
        if (m_stopRequested.load(std::memory_order_acquire) || !m_enabled) return;
        if (!m_decoder.Init(rc::kAudioSampleRate, 2)) {
            m_recovery.OnRestartResult(rc::NowNs(), false);
            return;
        }
        ConfigureJitterLocked();
        DrainMonitorRing();
        lowLatencyPath = m_lowLatencyPath;
        driftSmoothEnabled = m_driftSmoothEnabled;
    }

    finish.unowned = OpenAndStartStream(lowLatencyPath, driftSmoothEnabled, &m_stopRequested, nullptr);

    std::lock_guard lock(m_mutex);
    if (!m_stopRequested.load(std::memory_order_acquire) && m_enabled && finish.unowned) {
        void* stream = finish.unowned;
        m_stream = stream;
        finish.unowned = nullptr;
        m_running = true;
        try {
            m_thread = std::thread([this, stream] { Run(stream); });
        } catch (...) {
            // Thread creation failed: roll the replacement stream back and report a failed restart.
            m_running = false;
            pa_simple_free(static_cast<pa_simple*>(m_stream));
            m_stream = nullptr;
            m_recovery.OnRestartResult(rc::NowNs(), false);
            return;
        }
        m_recovery.OnRestartResult(rc::NowNs(), true);
    } else if (!m_stopRequested.load(std::memory_order_acquire) && m_enabled) {
        m_recovery.OnRestartResult(rc::NowNs(), false);
    }
}

void AudioPlayer::Run(void* stream) {
    constexpr int kFrames = 480;  // 10 ms
    int16_t out[kFrames * 2];
    while (m_running) {
        m_jitter.Pop(out, kFrames);
        MixAndLimitOutput(out, kFrames);
        int error = 0;
        if (pa_simple_write(static_cast<pa_simple*>(stream), out, sizeof(out), &error) < 0) {
            RC_LOGW("PulseAudio: playback stopped: %s", pa_strerror(error));
            m_restart = true;
            break;
        }
    }
}

#endif

void AudioPlayer::DrainMonitorRing() {
    int16_t discard[480];
    while (m_monitorRing.Pop(discard, 480) > 0) {
    }
    m_monitorPrimed = false;
    m_lastMonSample = 0.f;
    m_monFade = 0.f;
}

void AudioPlayer::MixAndLimitOutput(int16_t* stereoOut, int32_t frames) {
    if (!stereoOut || frames <= 0) return;
    const float rawV = m_volume.load(std::memory_order_relaxed);
    const float targetV = std::isfinite(rawV)
                              ? std::clamp(rawV, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax)
                              : 1.f;
    const bool pcAudioOn = m_pcAudioEnabled.load(std::memory_order_acquire);
    const bool monOn = m_monitorEnabled.load(std::memory_order_acquire);
    if (!monOn) {
        // Drain any leftover sidetone frames so re-enabling monitor later never plays stale audio.
        DrainMonitorRing();
    }
    const bool needGainOrLimit =
        !pcAudioOn || monOn || std::fabs(targetV - 1.f) > 1e-4f || std::fabs(m_smoothVolume - 1.f) > 1e-4f;
    if (!needGainOrLimit) {
        NoteOutputLevel(stereoOut, frames);
        return;
    }
    if (monOn && !m_monitorPrimed && m_monitorRing.AvailableFrames() >= 720) {
        m_monitorPrimed = true;
        m_monFade = 0.f;
    }
    int16_t monBuf[480];
    int32_t offset = 0;
    while (offset < frames) {
        const int32_t chunk = std::min<int32_t>(frames - offset, 480);
        size_t monGot = 0;
        if (monOn && m_monitorPrimed) {
            monGot = m_monitorRing.Pop(monBuf, size_t(chunk));
            if (monGot < size_t(chunk)) {
                m_monitorPrimed = false;
            }
        }
        for (int32_t i = 0; i < chunk; ++i) {
            // Smooth speaker gain over ~10 ms (480 samples @ 48 kHz) to prevent slider zipper noise.
            const float diff = targetV - m_smoothVolume;
            if (std::fabs(diff) < 1e-4f) {
                m_smoothVolume = targetV;
            } else {
                m_smoothVolume += diff * 0.005f;
            }
            const float g = m_smoothVolume;
            const float pcGain = pcAudioOn ? g : 0.f;
            const float monGain = std::min(g, 1.f);
            float mon = 0.f;
            if (size_t(i) < monGot) {
                if (m_monFade < 1.f) {
                    m_monFade = std::min(1.f, m_monFade + (1.f / 64.f));
                }
                mon = float(monBuf[i]) * (1.f / 32768.f) * monGain * m_monFade;
                m_lastMonSample = mon;
            } else if (std::fabs(m_lastMonSample) > 1e-5f) {
                m_lastMonSample *= 0.95f;
                mon = m_lastMonSample;
            } else {
                m_lastMonSample = 0.f;
            }
            const size_t base = size_t(offset + i) * 2;
            const float l = float(stereoOut[base]) * (1.f / 32768.f) * pcGain + mon;
            const float r = float(stereoOut[base + 1]) * (1.f / 32768.f) * pcGain + mon;
            const float limL = rc::SoftLimitSample(l, 0.90f);
            const float limR = rc::SoftLimitSample(r, 0.90f);
            stereoOut[base] = int16_t(std::clamp(int(std::lrintf(limL * 32767.f)), -32768, 32767));
            stereoOut[base + 1] = int16_t(std::clamp(int(std::lrintf(limR * 32767.f)), -32768, 32767));
        }
        offset += chunk;
    }
    NoteOutputLevel(stereoOut, frames);
}

// The loudest sample of what went to the speaker since the last ten-second line.
void AudioPlayer::NoteOutputLevel(const int16_t* stereo, int32_t frames) {
    int peak = m_diagPeak.load(std::memory_order_relaxed);
    const size_t n = size_t(frames) * 2;
    for (size_t i = 0; i < n; ++i) peak = std::max(peak, std::abs(int(stereo[i])));
    int seen = m_diagPeak.load(std::memory_order_relaxed);
    // The ten-second line takes the peak on another thread; a sample read before that take
    // simply counts for the next line.
    while (peak > seen && !m_diagPeak.compare_exchange_weak(seen, peak, std::memory_order_relaxed)) {}
}

void AudioPlayer::ConfigureJitterLocked() {
    m_avSyncEnabled = IsAudioAvSyncEnabled();
    if (m_avSyncEnabled) {
        m_jitter.Configure(2, rc::kAudioSampleRate, m_avSync.CurrentTargetMs(), 240);
        RC_LOGI("AudioPlayer: A/V soft-sync enabled (initTargetMs=%d lowLatency=%d)",
                m_avSync.CurrentTargetMs(), int(m_lowLatencyPath));
    } else if (m_lowLatencyPath) {
        m_jitter.Configure(2, rc::kAudioSampleRate, 18, 120);
    } else {
        m_jitter.Configure(2, rc::kAudioSampleRate, 30, 150);
    }
    const bool driftSmooth = IsAudioDriftSmoothEnabled();
    m_driftSmoothEnabled = driftSmooth;
    m_jitter.SetDriftSmooth(driftSmooth);
    m_jitter.SetUnderrunFade(IsAudioUnderrunFadeEnabled());
}

int AudioPlayer::BufferedMs() { return m_jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate); }

void AudioPlayer::PollRestart() {
    if (!m_enabled.load(std::memory_order_acquire)) return;
    if (m_restarting.load(std::memory_order_acquire)) return;
    std::unique_lock joinLock(m_restartJoinMutex, std::try_to_lock);
    if (!joinLock.owns_lock()) return;
    if (!m_enabled.load(std::memory_order_acquire)) return;
    if (m_restarting.load(std::memory_order_acquire)) return;
    if (m_restartThread.joinable()) m_restartThread.join();
    bool needSpawn = false;
    {
        std::lock_guard lock(m_mutex);
        if (!m_enabled) return;
        if (m_restart.exchange(false)) m_recovery.Schedule();
        const bool running = (m_stream != nullptr);
        if (running && !m_recovery.retryPending) return;
        const int64_t now = rc::NowNs();
        if (!m_recovery.ShouldAttemptRestart(now, running)) return;
        m_restarting.store(true, std::memory_order_release);
        needSpawn = true;
    }
    if (needSpawn) {
        try {
            m_restartThread = std::thread([this] { RestartWorker(); });
        } catch (...) {
            std::lock_guard lock(m_mutex);
            m_restarting.store(false, std::memory_order_release);
            if (!m_stopRequested.load(std::memory_order_acquire) && m_enabled) {
                m_recovery.OnRestartResult(rc::NowNs(), false);
            }
        }
    }
}

void AudioPlayer::PushPacket(const uint8_t* data, size_t size) {
    if (!data || size < sizeof(rc::AudioPacketHeader)) return;
    if (size == sizeof(rc::AudioPacketHeader)) return;
    if (size - sizeof(rc::AudioPacketHeader) > 4000) return;
    if (m_restarting.load(std::memory_order_acquire)) return;
    rc::AudioPacketHeader h;
    std::memcpy(&h, data, sizeof(h));
    if (h.stream != uint8_t(rc::AudioStream::PcToHeadset)) return;
    if (h.channels < 1 || h.channels > 2) return;
    if (h.frameSamples < 120 || h.frameSamples > 5760) return;
    int16_t pcm[5760 * 2];
    std::lock_guard lock(m_mutex);
    if (!m_enabled) return;
    if (m_restart.load(std::memory_order_relaxed)) return;
    if (m_restarting.load(std::memory_order_acquire)) return;
    if (!m_stream || m_recovery.retryPending) return;
    if (!m_pcAudioEnabled.load(std::memory_order_acquire)) return;
    // Too late (a newer packet was already played): playing it now would scramble the
    // sound. A big jump back means the PC restarted its stream.
    const AudioSeqDecision seq = ClassifyAudioSequence(m_lastSeq, h.sequence);
    if (seq.action == AudioSeqAction::DropLate) {
        ++m_lateDrops;
        return;
    }
    if (seq.action == AudioSeqAction::StreamRestart) {
        ++m_restarts;
        m_lastSeq = 0;
        m_jitter.Clear();
    }
    const uint32_t missing = seq.missingFrames;
    if (missing > 0 && missing < 5) {
        // Packet loss concealment for short gaps.
        const int plcSamples = (h.frameSamples >= 120 && h.frameSamples <= 5760) ? int(h.frameSamples) : 480;
        for (uint32_t i = 0; i < missing; i++) {
            const int n = m_decoder.Decode(nullptr, 0, pcm, plcSamples);
            if (n > 0) {
                m_jitter.Push(pcm, n);
                ++m_plcPkts;
            }
        }
    }
    m_lastSeq = h.sequence;
    const int n = m_decoder.Decode(data + sizeof(h), int(size - sizeof(h)), pcm, 5760);
    if (n > 0) {
        m_jitter.Push(pcm, n);
        ++m_rxPkts;
    }
    const int64_t diagNow = rc::NowNs();
    if (m_avSyncEnabled) {
        const float videoMs = m_videoPipelineLatencyMs.load(std::memory_order_relaxed);
        if (m_avSync.Update(videoMs, diagNow)) {
            m_jitter.SetTargetMs(m_avSync.CurrentTargetMs());
            RC_LOGI("AudioPlayer avSync: targetMs=%d jitterTargetMs=%d videoEmaMs=%.1f bufMs=%d",
                    m_avSync.CurrentTargetMs(), m_jitter.TargetMs(), m_avSync.EmaVideoMs(),
                    m_jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate));
        }
    }
    if (m_lastDiagNs == 0) {
        m_lastDiagNs = diagNow;
    } else if (diagNow - m_lastDiagNs >= 10'000'000'000LL) {
        int32_t xruns = 0;
#ifdef __ANDROID__
        if (m_stream) {
            const int32_t curXRuns = AAudioStream_getXRunCount(m_stream);
            xruns = curXRuns >= m_lastXRunCount ? (curXRuns - m_lastXRunCount) : curXRuns;
            m_lastXRunCount = curXRuns;
        }
#endif
        const int bufMs = m_jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate);
        const uint64_t underrunsNow = m_jitter.UnderrunCount();
        const uint64_t underruns = underrunsNow >= m_lastUnderrunPrint ? underrunsNow - m_lastUnderrunPrint : 0;
        m_lastUnderrunPrint = underrunsNow;
        // The loudest sample played, after the headset's own volume: tells sound that never
        // arrived from sound that arrived and was turned down.
        char levelText[16] = {};
        const int levelPeak = m_diagPeak.exchange(0, std::memory_order_relaxed);
        if (m_avSyncEnabled) {
            RC_LOGI("AudioPlayer 10s: rx=%llu plc=%llu late=%llu restarts=%llu xruns=%d bufMs=%d targetMs=%d videoEmaMs=%.1f driftSmooth=%d urun=%llu level=%s dBFS",
                    static_cast<unsigned long long>(m_rxPkts), static_cast<unsigned long long>(m_plcPkts),
                    static_cast<unsigned long long>(m_lateDrops), static_cast<unsigned long long>(m_restarts),
                    xruns, bufMs, m_jitter.TargetMs(), m_avSync.EmaVideoMs(), int(m_driftSmoothEnabled),
                    static_cast<unsigned long long>(underruns), PeakDbText(levelPeak, levelText, sizeof(levelText)));
        } else {
            RC_LOGI("AudioPlayer 10s: rx=%llu plc=%llu late=%llu restarts=%llu xruns=%d bufMs=%d driftSmooth=%d urun=%llu level=%s dBFS",
                    static_cast<unsigned long long>(m_rxPkts), static_cast<unsigned long long>(m_plcPkts),
                    static_cast<unsigned long long>(m_lateDrops), static_cast<unsigned long long>(m_restarts),
                    xruns, bufMs, int(m_driftSmoothEnabled), static_cast<unsigned long long>(underruns),
                    PeakDbText(levelPeak, levelText, sizeof(levelText)));
        }
        m_rxPkts = m_plcPkts = m_lateDrops = m_restarts = 0;
        m_lastDiagNs = diagNow;
    }
}

// ---------------------------------------------------------------------------

#ifdef __ANDROID__

bool MicCapture::Start(PacketSink sink) {
    std::lock_guard<std::mutex> lk(m_lifecycleMutex);
    m_recovery.Reset();
    const bool ok = StartImpl(std::move(sink));
    if (!ok) m_recovery.OnRestartResult(rc::NowNs(), false);
    return ok;
}

bool MicCapture::StartImpl(PacketSink sink) {
    StopImpl(false);
    m_restart.store(false);
    m_sink = std::move(sink);
    m_enabled.store(true);
    if (!m_encoder.Init(rc::kAudioSampleRate, 1, 48000, false)) return false;
    m_hasPrevRedund = false;
    m_prevRedundBytes = 0;
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t bRes = AAudio_createStreamBuilder(&b);
    if (bRes != AAUDIO_OK || !b) {
        RC_LOGE("MicCapture: AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(bRes));
        return false;
    }
    m_aecMode = GetMicAecMode();
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, rc::kAudioSampleRate);
    const aaudio_input_preset_t initialPreset =
        (m_aecMode == rc::AecMode::ForceSoftware)
            ? AAUDIO_INPUT_PRESET_GENERIC
            : AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
    rc::android_compat::AudioSetInputPreset(b, initialPreset);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    if (r != AAUDIO_OK && m_aecMode == rc::AecMode::Auto) {
        RC_LOGW("Microphone low-latency / voice communication open failed (%s), retrying normal-latency voice communication",
                AAudio_convertResultToText(r));
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        rc::android_compat::AudioSetInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
        r = AAudioStreamBuilder_openStream(b, &m_stream);
    }
    if (r != AAUDIO_OK) {
        RC_LOGW("Microphone low-latency / voice communication open failed (%s), retrying generic fallback",
                AAudio_convertResultToText(r));
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        rc::android_compat::AudioSetInputPreset(b, AAUDIO_INPUT_PRESET_GENERIC);
        r = AAudioStreamBuilder_openStream(b, &m_stream);
    }
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !m_stream) {
        RC_LOGW("Microphone unavailable: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    const int32_t actualPreset = int32_t(rc::android_compat::AudioGetInputPreset(m_stream));
    const bool hasActiveSwAec = (m_aecProcessor != nullptr) && m_aecProcessor->IsActiveBackend();
    m_aecStatus = rc::ResolveAecStatus(m_aecMode, actualPreset, hasActiveSwAec);
    if (m_aecProcessor) {
        m_aecProcessor->Reset(rc::kAudioSampleRate, 480);
    }
    if (m_aecFarEnd) {
        m_aecFarEnd->Reset();
    }
    const aaudio_format_t actualFmt = AAudioStream_getFormat(m_stream);
    const int32_t actualRate = AAudioStream_getSampleRate(m_stream);
    if ((actualFmt != AAUDIO_FORMAT_PCM_I16 && actualFmt != AAUDIO_FORMAT_PCM_FLOAT) || actualRate <= 0) {
        RC_LOGW("MicCapture: unexpected AAudio format=%d rate=%d", int(actualFmt), int(actualRate));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    m_rate = actualRate;
    m_channels = std::max(1, int(AAudioStream_getChannelCount(m_stream)));
    m_float = actualFmt == AAUDIO_FORMAT_PCM_FLOAT;
    m_resamplePos = 0;
    m_prevSample = 0;
    m_wasMuted = false;
    const float initGain = m_gain.load(std::memory_order_relaxed);
    m_smoothGain = std::isfinite(initGain)
                       ? std::clamp(initGain, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)
                       : 1.f;
    ResetDenoiseState();
    m_prevNoiseActive = m_noiseStrength.load(std::memory_order_relaxed) > 0.005f;
    m_pending.reserve(1920);
    m_offloadEnabled = IsMicOffloadEnabled();
    m_micRedundancy = IsMicRedundancyEnabled();
    m_hqResample = IsMicHqResampleEnabled();
    if (m_hqResample) m_hqResampler.Configure(uint32_t(m_rate), rc::kAudioSampleRate, 1);
    m_lastXRunCount = AAudioStream_getXRunCount(m_stream);
    m_diagTxPkts = 0;
    m_diagRedundPkts = 0;
    m_diagLevelPeak.store(0, std::memory_order_relaxed);
    m_lastDiagNs = 0;
    if (m_offloadEnabled) {
        const int32_t framesPerBurst = AAudioStream_getFramesPerBurst(m_stream);
        const size_t minFor200Ms = size_t(std::max(m_rate, 8000)) / 5;
        const size_t minForBursts = size_t(std::max<int32_t>(framesPerBurst, 480)) * 16;
        const size_t targetFrames = std::min<size_t>(131072, std::max<size_t>(minFor200Ms, minForBursts));
        const size_t frameBytes = size_t(m_channels) * (m_float ? sizeof(float) : sizeof(int16_t));
        m_ring.Configure(targetFrames, frameBytes);
        m_workerRunning.store(true, std::memory_order_release);
        m_workerThread = std::thread([this] { WorkerLoop(); });
    }
    RC_LOGI("Microphone: %d Hz, %d channel(s), %s%s (offload=%d, ringCap=%zu frames)",
            m_rate, m_channels, m_float ? "float" : "16-bit",
            m_rate != int(rc::kAudioSampleRate) || m_channels != 1 || m_float ? ", converting to 48 kHz mono 16-bit" : "",
            int(m_offloadEnabled), m_offloadEnabled ? m_ring.CapacityFrames() : size_t(0));
    const aaudio_result_t startRes = AAudioStream_requestStart(m_stream);
    if (startRes != AAUDIO_OK) {
        RC_LOGE("MicCapture: AAudioStream_requestStart failed: %s", AAudio_convertResultToText(startRes));
        {
            std::lock_guard<std::mutex> lk(m_streamDiagMutex);
            if (m_stream) {
                AAudioStream_requestStop(m_stream);
                AAudioStream_close(m_stream);
                m_stream = nullptr;
            }
        }
        StopWorker();
        m_ring.Reset();
        m_pending.clear();
        return false;
    }
    return true;
}

void MicCapture::Stop() {
    std::lock_guard<std::mutex> lk(m_lifecycleMutex);
    StopImpl(true);
}

void MicCapture::StopWorker() {
    m_workerRunning.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_workerWakeMutex);
        m_workerWakeCv.notify_all();
    }
    if (m_workerThread.joinable() && m_workerThread.get_id() != std::this_thread::get_id()) {
        m_workerThread.join();
    }
}

void MicCapture::StopImpl(bool disableAndReset) {
    if (disableAndReset) {
        m_enabled.store(false);
        m_restart.store(false);
        m_monitorTarget.store(nullptr, std::memory_order_release);
        m_recovery.Reset();
    }
    {
        std::lock_guard<std::mutex> lk(m_streamDiagMutex);
        if (m_stream) {
            AAudioStream_requestStop(m_stream);
            AAudioStream_close(m_stream);
            m_stream = nullptr;
        }
    }
    StopWorker();
    m_ring.Reset();
    m_pending.clear();
}

void MicCapture::WorkerLoop() {
    constexpr size_t kChunkFrames = 960;  // up to 20 ms @ 48 kHz per pop
    const size_t frameBytes = m_ring.FrameBytes();
    if (frameBytes == 0) return;
    std::vector<uint8_t> scratch(kChunkFrames * frameBytes);
    while (m_workerRunning.load(std::memory_order_acquire)) {
        const size_t popped = m_ring.Pop(scratch.data(), kChunkFrames);
        if (popped > 0) {
            OnSamples(scratch.data(), int32_t(popped));
            continue;
        }
        std::unique_lock<std::mutex> lk(m_workerWakeMutex);
        m_workerWakeCv.wait_for(lk, std::chrono::milliseconds(5), [this] {
            return !m_workerRunning.load(std::memory_order_acquire) || m_ring.AvailableFrames() > 0;
        });
    }
}

void MicCapture::MaybeLogDiag() {
    const int64_t now = rc::NowNs();
    if (m_lastDiagNs == 0) {
        m_lastDiagNs = now;
        return;
    }
    if (now - m_lastDiagNs < 10'000'000'000LL) return;
    int32_t xruns = 0;
    {
        std::unique_lock<std::mutex> lk(m_streamDiagMutex, std::try_to_lock);
        if (lk.owns_lock() && m_stream) {
            const int32_t curXRuns = AAudioStream_getXRunCount(m_stream);
            xruns = curXRuns >= m_lastXRunCount ? (curXRuns - m_lastXRunCount) : curXRuns;
            m_lastXRunCount = curXRuns;
        }
    }
    const size_t ringBuf = m_offloadEnabled ? m_ring.AvailableFrames() : 0;
    const size_t ringHigh = m_offloadEnabled ? m_ring.ExchangeHighWaterFrames() : 0;
    const size_t ringCap = m_offloadEnabled ? m_ring.CapacityFrames() : 0;
    const uint64_t dropPkts = m_offloadEnabled ? m_ring.ExchangeDroppedPackets() : 0;
    const uint64_t dropFrames = m_offloadEnabled ? m_ring.ExchangeDroppedFrames() : 0;
    const int ringHighMs = (m_rate > 0) ? int(ringHigh * 1000 / size_t(m_rate)) : 0;
    const float nsStrengthDiag = std::clamp(m_noiseStrength.load(std::memory_order_relaxed), 0.f, 1.f);
    const bool rnActiveDiag = (nsStrengthDiag > 0.005f) && m_rnnoise.Ready() && IsRnnoiseDenoiseEnabled();
    const bool ns2Active = (nsStrengthDiag > 0.005f) && !rnActiveDiag && IsMicDenoiseNewEnabled();
    char aecTok[96] = {};
    rc::FormatAecDiagToken(m_aecStatus, aecTok, sizeof(aecTok));
    // The loudest sample sent in these ten seconds, after noise suppression, gate and gain: a
    // line that says "-inf" means the PC was sent silence, whatever the PC did with it.
    char levelText[16] = {};
    const int levelPeak = m_diagLevelPeak.exchange(0, std::memory_order_relaxed);
    RC_LOGI("MicCapture 10s: offload=%d tx=%llu redund=%llu xruns=%d ringBuf=%zu ringHigh=%zu/%zu(%dms) "
            "dropPkts=%llu dropFrames=%llu %s level=%s dBFS",
            int(m_offloadEnabled), static_cast<unsigned long long>(m_diagTxPkts),
            static_cast<unsigned long long>(m_diagRedundPkts), xruns, ringBuf, ringHigh, ringCap, ringHighMs,
            static_cast<unsigned long long>(dropPkts), static_cast<unsigned long long>(dropFrames), aecTok,
            PeakDbText(levelPeak, levelText, sizeof(levelText)));
    RC_LOGI("MicCapture 10s: ns2=%d ns2GainDb=%.1f ns2Sp=%.2f rn=%d vad=%.2f rnGainDb=%.1f agc=%.2f agcAuto=%d",
            int(ns2Active), m_ns2.LastMeanGainDb(), m_ns2.LastSpeechProb(), int(rnActiveDiag), m_diagRnVadMax,
            m_diagRnInSq > 1e-12 ? 10.0 * std::log10(std::max(1e-12, m_diagRnOutSq) / m_diagRnInSq) : 0.0,
            m_agc.gain, int(m_autoGain.load(std::memory_order_relaxed)));
    m_diagRnVadMax = 0.f;
    m_diagRnInSq = 0.0;
    m_diagRnOutSq = 0.0;
    m_diagTxPkts = 0;
    m_diagRedundPkts = 0;
    m_lastDiagNs = now;
}

aaudio_data_callback_result_t MicCapture::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    auto* self = static_cast<MicCapture*>(user);
    if (self->m_offloadEnabled) {
        self->m_ring.Push(audio, size_t(frames));
    } else {
        self->OnSamples(audio, frames);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void MicCapture::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    auto* self = static_cast<MicCapture*>(user);
    if (error != AAUDIO_OK && self && self->m_enabled.load()) {
        if (error == AAUDIO_ERROR_DISCONNECTED)
            RC_LOGI("Microphone stream disconnected, scheduling restart");
        else
            RC_LOGW("Microphone stream error (%s), scheduling restart", AAudio_convertResultToText(error));
        self->ScheduleRestart();
    }
}

#else  // PulseAudio: asked for 48 kHz mono 16-bit, so no conversion is needed

bool MicCapture::Start(PacketSink sink) {
    std::lock_guard<std::mutex> lk(m_lifecycleMutex);
    m_recovery.Reset();
    const bool ok = StartImpl(std::move(sink));
    if (!ok) m_recovery.OnRestartResult(rc::NowNs(), false);
    return ok;
}

bool MicCapture::StartImpl(PacketSink sink) {
    StopImpl(false);
    m_sink = std::move(sink);
    m_enabled.store(true);
    if (!m_encoder.Init(rc::kAudioSampleRate, 1, 48000, false)) return false;
    m_hasPrevRedund = false;
    m_prevRedundBytes = 0;
    m_stream = OpenPulse(PA_STREAM_RECORD, 1, "Microphone", 10);
    if (!m_stream) {
        m_pending.clear();
        return false;
    }
    m_rate = int(rc::kAudioSampleRate);
    m_channels = 1;
    m_float = false;
    m_wasMuted = false;
    const float initGain = m_gain.load(std::memory_order_relaxed);
    m_smoothGain = std::isfinite(initGain)
                       ? std::clamp(initGain, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)
                       : 1.f;
    ResetDenoiseState();
    m_prevNoiseActive = m_noiseStrength.load(std::memory_order_relaxed) > 0.005f;
    m_pending.reserve(1920);
    m_micRedundancy = IsMicRedundancyEnabled();
    RC_LOGI("Microphone: 48 kHz mono through PulseAudio (redundancy=%d)", int(m_micRedundancy));
    void* stream = m_stream;
    m_running = true;
    try {
        m_thread = std::thread([this, stream] { Run(stream); });
    } catch (...) {
        // Thread creation failed: free the capture handle here and clear m_stream, so
        // StopImpl's `if (m_stream)` guard can never free the same pa_simple twice.
        m_running = false;
        pa_simple_free(static_cast<pa_simple*>(stream));
        m_stream = nullptr;
        return false;
    }
    return true;
}

void MicCapture::Stop() {
    std::lock_guard<std::mutex> lk(m_lifecycleMutex);
    StopImpl(true);
}

void MicCapture::StopImpl(bool disableAndReset) {
    if (disableAndReset) {
        m_enabled.store(false);
        m_restart.store(false);
        m_monitorTarget.store(nullptr, std::memory_order_release);
        m_recovery.Reset();
    }
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_stream) {
        pa_simple_free(static_cast<pa_simple*>(m_stream));
        m_stream = nullptr;
    }
    m_pending.clear();
}

void MicCapture::Run(void* stream) {
    constexpr int kFrames = 480;  // 10 ms
    int16_t in[kFrames];
    while (m_running) {
        int error = 0;
        if (pa_simple_read(static_cast<pa_simple*>(stream), in, sizeof(in), &error) < 0) {
            RC_LOGW("PulseAudio: microphone stopped: %s", pa_strerror(error));
            if (m_enabled.load()) ScheduleRestart();
            break;
        }
        OnSamples(in, kFrames);
    }
}

#endif

void MicCapture::PollRestart() {
    if (AudioPlayer* mon = m_monitorTarget.load(std::memory_order_acquire)) {
        mon->PollRestart();
    }
    std::lock_guard<std::mutex> lk(m_lifecycleMutex);
    if (!m_enabled.load() || !m_sink) return;
    if (m_restart.exchange(false)) m_recovery.Schedule();
    const bool running = (m_stream != nullptr);
    if (running && !m_recovery.retryPending) return;
    const int64_t now = rc::NowNs();
    if (!m_recovery.ShouldAttemptRestart(now, running)) return;
    const bool ok = StartImpl(m_sink);
    m_recovery.OnRestartResult(now, ok);
}

void MicCapture::ResetDenoiseState() {
    m_hpfPrevIn = 0.f;
    m_hpfPrevOut = 0.f;
    m_noiseFloor = 0.004f;
    m_gateGain = 1.f;
    m_gateHoldFrames = 0;
    m_specPrevIn.fill(0.f);
    m_specOlaTail.fill(0.f);
    m_specNoise.fill(0.f);
    m_specGain.fill(1.f);
    m_specInit = false;
    m_ns2.Reset();
    m_rnnoise.Reset();
    m_diagRnVadMax = 0.f;
    m_diagRnInSq = 0.0;
    m_diagRnOutSq = 0.0;
}

void MicCapture::ApplySpectralSubtraction(float* frame, int count) {
    if (count != kSpecWinSize) return;
    const auto& win = SqrtHann480();
    float re[kSpecFftSize];
    float im[kSpecFftSize];
    for (int hop = 0; hop < 2; ++hop) {
        const float* cur = frame + hop * kSpecHop;
        float savedCur[kSpecHop];
        std::memcpy(savedCur, cur, sizeof(savedCur));
        for (int i = 0; i < kSpecHop; ++i) {
            re[i] = m_specPrevIn[size_t(i)] * win[size_t(i)];
            re[i + kSpecHop] = savedCur[i] * win[size_t(i + kSpecHop)];
        }
        for (int i = kSpecWinSize; i < kSpecFftSize; ++i) re[i] = 0.f;
        std::memset(im, 0, sizeof(im));
        Fft512(re, im, false);
        constexpr float kOverSub = 2.0f;
        constexpr float kSpecFloor = 0.12f;  // ~ -18.4 dB floor suppresses musical noise
        for (int k = 0; k < kSpecBins; ++k) {
            const float power = re[k] * re[k] + im[k] * im[k];
            if (!m_specInit) {
                m_specNoise[size_t(k)] = power;
                m_specGain[size_t(k)] = 1.f;
            } else if (power < m_specNoise[size_t(k)]) {
                m_specNoise[size_t(k)] = m_specNoise[size_t(k)] * 0.85f + power * 0.15f;
            } else if (power < m_specNoise[size_t(k)] * 2.5f) {
                m_specNoise[size_t(k)] = m_specNoise[size_t(k)] * 0.992f + power * 0.008f;
            }
            const float rawGain = std::clamp(1.f - kOverSub * m_specNoise[size_t(k)] / (power + 1e-12f),
                                             kSpecFloor, 1.f);
            const float g = m_specGain[size_t(k)] * 0.65f + rawGain * 0.35f;
            m_specGain[size_t(k)] = g;
            re[k] *= g;
            im[k] *= g;
            if (k > 0 && k < kSpecFftSize / 2) {
                const int mirror = kSpecFftSize - k;
                re[mirror] *= g;
                im[mirror] *= g;
            }
        }
        m_specInit = true;
        Fft512(re, im, true);
        float* dst = frame + hop * kSpecHop;
        for (int i = 0; i < kSpecHop; ++i) {
            dst[i] = m_specOlaTail[size_t(i)] + re[i] * win[size_t(i)];
            m_specOlaTail[size_t(i)] = re[i + kSpecHop] * win[size_t(i + kSpecHop)];
            m_specPrevIn[size_t(i)] = savedCur[i];
        }
    }
}

void MicCapture::ApplyDecisionDirectedNoiseSuppression(float* frame, int count) {
    if (count != kSpecWinSize) return;
    m_ns2.Process(frame);
}

void MicCapture::OnSamples(const void* audio, int32_t frames) {
    if (!audio || frames <= 0 || m_channels <= 0 || m_rate <= 0) return;
    if (m_muted.load()) {
        if (!m_wasMuted) {
            m_wasMuted = true;
            m_pending.clear();
            m_hasPrevRedund = false;
            m_prevRedundBytes = 0;
            m_resamplePos = 0;
            m_prevSample = 0;
            const float rawG = m_gain.load(std::memory_order_relaxed);
            m_smoothGain = std::isfinite(rawG)
                               ? std::clamp(rawG, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)
                               : 1.f;
            ResetDenoiseState();
            m_hqResampler.Reset();
        }
#ifdef __ANDROID__
        MaybeLogDiag();
#endif
        return;
    }
    m_wasMuted = false;
    const auto* in = static_cast<const int16_t*>(audio);
    const int ch = m_channels;
    if (m_rate == int(rc::kAudioSampleRate) && ch == 1 && !m_float) {
        m_pending.insert(m_pending.end(), in, in + frames);
    } else if (m_hqResample) {
        // Polyphase windowed-sinc resampling to 48 kHz (debug.rincast.audio_hq_resample=1).
        // When m_rate == 48000 (e.g. stereo or float input), AudioResampler uses its 1:1 bypass.
        const float invCh = 1.f / float(ch);
        float outBuf[32];
        for (int32_t i = 0; i < frames; i++) {
            float sum = 0.f;
            for (int c = 0; c < ch; c++) {
                const size_t k = size_t(i) * ch + c;
                if (m_float) {
                    const float s = static_cast<const float*>(audio)[k];
                    sum += std::isfinite(s) ? std::clamp(s, -1.f, 1.f) : 0.f;
                } else {
                    sum += float(in[k]) / 32768.f;
                }
            }
            const int produced = m_hqResampler.PushMonoSample(sum * invCh, outBuf, 32);
            for (int k = 0; k < produced; ++k) {
                const float clamped = std::isfinite(outBuf[k]) ? std::clamp(outBuf[k], -1.f, 1.f) : 0.f;
                m_pending.push_back(int16_t(std::lround(clamped * 32767.f)));
            }
        }
    } else {
        // Treated as 48 kHz, audio at another rate would play too fast or too slow and at
        // the wrong pitch (a "voice changer"). Mix down to mono and resample linearly.
        const double step = double(m_rate) / rc::kAudioSampleRate;  // input frames per output sample
        for (int32_t i = 0; i < frames; i++) {
            int sum = 0;
            for (int c = 0; c < ch; c++) {
                const size_t k = size_t(i) * ch + c;
                if (m_float) {
                    const float s = static_cast<const float*>(audio)[k];
                    sum += int((std::isfinite(s) ? std::clamp(s, -1.f, 1.f) : 0.f) * 32767.f);
                } else {
                    sum += in[k];
                }
            }
            const int16_t cur = int16_t(sum / ch);
            while (m_resamplePos < 1.0) {
                const double p = m_resamplePos;
                m_pending.push_back(int16_t(m_prevSample + (cur - m_prevSample) * p));
                m_resamplePos += step;
            }
            m_resamplePos -= 1.0;
            m_prevSample = cur;
        }
    }
    constexpr int kFrame = 480;  // 10 ms
    uint8_t packet[sizeof(rc::AudioPacketHeader) + 1000];
    size_t pendingOff = 0;
    const float rawStrength = m_noiseStrength.load(std::memory_order_relaxed);
    const float nsStrength = std::isfinite(rawStrength)
                                 ? std::clamp(rawStrength, rc::bounds::kMicNoiseStrengthMin,
                                              rc::bounds::kMicNoiseStrengthMax)
                                 : rc::bounds::kMicNoiseStrengthDefault;
    const bool noiseActive = nsStrength > 0.005f;
    const bool rnnoiseActive = noiseActive && m_rnnoise.Ready() && IsRnnoiseDenoiseEnabled();
    const bool ns2Enabled = noiseActive && !rnnoiseActive && IsMicDenoiseNewEnabled();
    if (noiseActive != m_prevNoiseActive || ns2Enabled != m_prevNs2Enabled ||
        rnnoiseActive != m_prevRnnoiseActive) {
        ResetDenoiseState();
        m_prevNoiseActive = noiseActive;
        m_prevNs2Enabled = ns2Enabled;
        m_prevRnnoiseActive = rnnoiseActive;
    }
    while (pendingOff + size_t(kFrame) <= m_pending.size()) {
        if (m_aecStatus.softwareRunning && m_aecProcessor) {
            float nearFrame[kFrame];
            float farFrame[kFrame];
            for (int i = 0; i < kFrame; i++) {
                nearFrame[i] = float(m_pending[pendingOff + size_t(i)]) * (1.f / 32768.f);
            }
            if (m_aecFarEnd) {
                m_aecFarEnd->PopMono(farFrame, size_t(kFrame));
            } else {
                std::memset(farFrame, 0, sizeof(farFrame));
            }
            m_aecProcessor->ProcessFrame(nearFrame, farFrame, size_t(kFrame));
            for (int i = 0; i < kFrame; i++) {
                const float s = std::isfinite(nearFrame[i]) ? std::clamp(nearFrame[i], -1.f, 1.f) : 0.f;
                const float clamped = s * 32767.f;
                m_pending[pendingOff + size_t(i)] = int16_t(std::clamp(int(std::lrintf(clamped)), -32768, 32767));
            }
        }
        const float rawGain = m_gain.load();
        const float userGain = std::isfinite(rawGain)
                                   ? std::clamp(rawGain, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)
                                   : 1.f;
        if (!noiseActive) {
            // Raw passthrough: ramp user gain smoothly across the 10 ms frame with soft-limiter.
            // AGC still measures this frame: a quiet mic needs the boost even with NS off.
            double rmsSq = 0.0;
            for (int i = 0; i < kFrame; i++) {
                rmsSq += double(m_pending[pendingOff + size_t(i)]) * double(m_pending[pendingOff + size_t(i)]);
            }
            const float frameRms = std::sqrt(float(rmsSq / kFrame)) * (1.f / 32768.f);
            const bool speech = frameRms > rc::kMicAgcMinSpeechRms;
            const float agcGain = rc::MicAgcNext(m_agc, frameRms, speech,
                                                 m_autoGain.load(std::memory_order_relaxed));
            const float totalGain = rc::MicAgcEffectiveGain(userGain, agcGain);
            if (std::fabs(totalGain - 1.f) > 1e-4f || std::fabs(m_smoothGain - 1.f) > 1e-4f) {
                const float startGain = m_smoothGain;
                const float deltaGain = totalGain - startGain;
                for (int i = 0; i < kFrame; i++) {
                    const float curGain = startGain + deltaGain * (float(i + 1) / float(kFrame));
                    const float norm = float(m_pending[pendingOff + size_t(i)]) * (1.f / 32768.f) * curGain;
                    const float limited = rc::SoftLimitSample(norm, 0.85f);
                    m_pending[pendingOff + size_t(i)] =
                        int16_t(std::clamp(int(std::lrintf(limited * 32767.f)), -32768, 32767));
                }
            }
            m_smoothGain = totalGain;
        } else {
            // 1) 80 Hz 1-pole high-pass filter removes DC offset, breath pops, and fan rumble.
            // 2) RNNoise (default, 48 kHz / 10 ms) or the old decision-directed Wiener /
            //    spectral-subtraction chain when RNNoise is disabled via property.
            // 3) Adaptive noise-floor soft-knee gate (old chain only; RNNoise handles noise
            //    frames itself and gating on top would re-introduce level swings). Gate
            //    detection uses the pre-suppression RMS so NS cannot close the gate on speech.
            // 4) Smooth C1 soft-limiter protects int16_t output up to 300% gain boost.
            constexpr float kHpfAlpha = 0.9896f;  // 80 Hz @ 48 kHz
            double preSumSq = 0.0;
            float filtered[kFrame];
            for (int i = 0; i < kFrame; i++) {
                const float x = float(m_pending[pendingOff + size_t(i)]) * (1.f / 32768.f);
                const float y = kHpfAlpha * (m_hpfPrevOut + x - m_hpfPrevIn);
                m_hpfPrevIn = x;
                m_hpfPrevOut = y;
                filtered[i] = y;
                preSumSq += double(y) * double(y);
            }
            const float gateRms = std::sqrt(float(preSumSq / kFrame));
            float vad = 0.f;
            if (rnnoiseActive) {
                // Neural suppressor (48 kHz / 10 ms, 2-frame / 20 ms latency handled inside the
                // wrapper together with the aligned dry path). Strength blends RNNoise with the
                // dry signal (0 = bypass, 1 = full suppression).
                vad = m_rnnoise.ProcessFrame(filtered, nsStrength);
                if (vad > m_diagRnVadMax) m_diagRnVadMax = vad;
                double postRnSq = 0.0;
                for (int i = 0; i < kFrame; i++) postRnSq += double(filtered[i]) * double(filtered[i]);
                m_diagRnInSq += preSumSq;
                m_diagRnOutSq += postRnSq;
            } else if (ns2Enabled) {
                m_ns2.SetStrength(nsStrength);
                ApplyDecisionDirectedNoiseSuppression(filtered, kFrame);
            } else if (nsStrength >= 0.65f) {
                ApplySpectralSubtraction(filtered, kFrame);
            }
            // Track background floor on the pre-suppression level: drop quickly when quieter,
            // creep up slowly only in quiet frames.
            if (gateRms < m_noiseFloor) {
                m_noiseFloor = m_noiseFloor * 0.90f + gateRms * 0.10f;
            } else if (gateRms < m_noiseFloor * 2.2f) {
                m_noiseFloor = m_noiseFloor * 0.995f + gateRms * 0.005f;
            }
            m_noiseFloor = std::clamp(m_noiseFloor, 0.0012f, 0.012f);  // -58 dBFS .. -38.4 dBFS
            float targetGate = 1.f;
            if (!rnnoiseActive) {
                // RNNoise already handles noise-only frames; gating on top of it would only
                // re-introduce level swings, so the soft-knee gate stays on the old NS2 path.
                const rc::MicGateThresholds gate = rc::MicGateThresholdsFor(m_noiseFloor, nsStrength);
                targetGate = gate.floorGain;  // soft floor avoids abrupt dead-air pumping
                if (gateRms >= gate.openRms) {
                    m_gateHoldFrames = 22;  // 220 ms hold protects word endings
                    targetGate = 1.f;
                } else if (m_gateHoldFrames > 0) {
                    m_gateHoldFrames--;
                    targetGate = 1.f;
                } else if (gateRms > gate.closeRms) {
                    const float t = (gateRms - gate.closeRms) / std::max(1e-5f, gate.openRms - gate.closeRms);
                    targetGate = gate.floorGain + (1.f - gate.floorGain) * t;
                }
            }
            const bool opening = targetGate > m_gateGain;
            const float smoothCoeff = opening ? 0.85f : 0.12f;  // fast attack protects plosives, smooth release
            const float nextGain = m_gateGain + (targetGate - m_gateGain) * smoothCoeff;
            const int rampSamples = opening ? 96 : kFrame;  // 2 ms attack ramp vs 10 ms release ramp
            // AGC measures the post-suppression frame: speech frames pull the total gain
            // toward the target level, silence leaves the last calibration untouched.
            double postSq = 0.0;
            for (int i = 0; i < kFrame; i++) postSq += double(filtered[i]) * double(filtered[i]);
            const float frameRms = std::sqrt(float(postSq / kFrame));
            const bool speech = rnnoiseActive ? vad > 0.5f : frameRms > rc::kMicAgcMinSpeechRms;
            const float agcGain = rc::MicAgcNext(m_agc, frameRms, speech,
                                                 m_autoGain.load(std::memory_order_relaxed));
            const float totalGain = rc::MicAgcEffectiveGain(userGain, agcGain);
            const float startGain = m_smoothGain;
            const float deltaGain = totalGain - startGain;
            for (int i = 0; i < kFrame; i++) {
                // Per-sample linear ramp prevents clicks while opening fast on consonant onsets.
                const float frac = i < rampSamples ? (float(i + 1) / float(rampSamples)) : 1.f;
                const float g = m_gateGain + (nextGain - m_gateGain) * frac;
                const float curGain = startGain + deltaGain * (float(i + 1) / float(kFrame));
                const float boosted = filtered[i] * g * curGain;
                const float limited = rc::SoftLimitSample(boosted, 0.85f);
                m_pending[pendingOff + size_t(i)] =
                    int16_t(std::clamp(int(std::lrintf(limited * 32767.f)), -32768, 32767));
            }
            m_gateGain = nextGain;
            m_smoothGain = totalGain;
        }
        if (AudioPlayer* mon = m_monitorTarget.load(std::memory_order_acquire)) {
            mon->PushMonitorPcm(m_pending.data() + pendingOff, size_t(kFrame));
        }
#ifdef __ANDROID__
        {
            // For the ten-second line: the loudest sample of this frame as it goes out, after
            // everything done to it (noise suppression, gate, gain, limiter).
            int peak = 0;
            for (int i = 0; i < kFrame; i++) {
                peak = std::max(peak, std::abs(int(m_pending[pendingOff + size_t(i)])));
            }
            int seen = m_diagLevelPeak.load(std::memory_order_relaxed);
            while (peak > seen && !m_diagLevelPeak.compare_exchange_weak(seen, peak, std::memory_order_relaxed)) {}
        }
#endif
        rc::AudioPacketHeader h{};
        h.stream = uint8_t(rc::AudioStream::MicToPc);
        h.channels = 1;
        h.frameSamples = kFrame;
        h.sequence = ++m_seq;
        h.timestampNs = uint64_t(rc::NowNs());
        const int n = m_encoder.Encode(m_pending.data() + pendingOff, kFrame, packet + sizeof(h), 1000);
        if (n > 0 && m_sink) {
            if (m_micRedundancy && m_hasPrevRedund && m_prevRedundBytes > sizeof(rc::AudioPacketHeader)) {
                // Send the previous frame's redundancy copy (10 ms time diversity) right BEFORE
                // the current primary packet so the PC cache holds seq-1 when seq arrives.
                m_sink(m_prevRedundPacket.data(), m_prevRedundBytes);
#ifdef __ANDROID__
                ++m_diagRedundPkts;
#endif
            }
            std::memcpy(packet, &h, sizeof(h));
            m_sink(packet, sizeof(h) + size_t(n));
#ifdef __ANDROID__
            ++m_diagTxPkts;
#endif
            if (m_micRedundancy && size_t(n) <= rc::MicRedundancyCache::kMaxPayload &&
                sizeof(rc::AudioPacketHeader) + size_t(n) <= m_prevRedundPacket.size()) {
                rc::AudioPacketHeader r = h;
                r.stream = uint8_t(rc::AudioStream::MicToPcRedundancy);
                std::memcpy(m_prevRedundPacket.data(), &r, sizeof(r));
                std::memcpy(m_prevRedundPacket.data() + sizeof(r), packet + sizeof(h), size_t(n));
                m_prevRedundBytes = sizeof(r) + size_t(n);
                m_hasPrevRedund = true;
            } else {
                m_hasPrevRedund = false;
                m_prevRedundBytes = 0;
            }
        }
        pendingOff += size_t(kFrame);
    }
    if (pendingOff > 0) m_pending.erase(m_pending.begin(), m_pending.begin() + ptrdiff_t(pendingOff));
#ifdef __ANDROID__
    MaybeLogDiag();
#endif
}

}  // namespace rv
