#include "audio.h"

#include "rc/audio_resampler.h"
#include "rc/audio_aec.h"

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
    std::lock_guard lock(m_mutex);
    m_lowLatencyPath = lowLatencyPath;
    m_enabled = true;
    m_lastSeq = 0;
    m_restart = false;
    m_recovery.Reset();
    m_avSync.Reset(lowLatencyPath ? 18 : 30, MakeAvSyncConfig(lowLatencyPath));
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard lock(m_mutex);
    m_enabled = false;
    StopLocked();
    m_restart = false;
    m_recovery.Reset();
    m_avSyncEnabled = false;
    m_avSync.Reset(m_lowLatencyPath ? 18 : 30, MakeAvSyncConfig(m_lowLatencyPath));
}

bool AudioPlayer::Running() const {
    std::lock_guard lock(m_mutex);
    return m_stream != nullptr;
}

bool AudioPlayer::StartLocked() {
    if (!m_enabled) return false;
    StopLocked();
    m_lastSeq = 0;
    if (!m_decoder.Init(rc::kAudioSampleRate, 2)) return false;
    ConfigureJitterLocked();
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t bRes = AAudio_createStreamBuilder(&b);
    if (bRes != AAUDIO_OK || !b) {
        RC_LOGE("AudioPlayer: AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(bRes));
        return false;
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
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    if (r != AAUDIO_OK) {
        RC_LOGW("AAudio low-latency output open failed (%s), retrying without low-latency mode", AAudio_convertResultToText(r));
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        r = AAudioStreamBuilder_openStream(b, &m_stream);
    }
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !m_stream) {
        RC_LOGE("AAudio output open failed: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    const int32_t framesPerBurst = AAudioStream_getFramesPerBurst(m_stream);
    if (framesPerBurst > 0) AAudioStream_setBufferSizeInFrames(m_stream, framesPerBurst * 2);
    const aaudio_result_t startRes = AAudioStream_requestStart(m_stream);
    if (startRes != AAUDIO_OK) {
        RC_LOGE("AAudioStream_requestStart failed: %s", AAudio_convertResultToText(startRes));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    m_lastXRunCount = AAudioStream_getXRunCount(m_stream);
    RC_LOGI("AudioPlayer: AAudio started (rate=%d burst=%d buf=%d perfMode=%d lowLatency=%d driftSmooth=%d)",
            AAudioStream_getSampleRate(m_stream), framesPerBurst, AAudioStream_getBufferSizeInFrames(m_stream),
            int(AAudioStream_getPerformanceMode(m_stream)), int(m_lowLatencyPath), int(m_driftSmoothEnabled));
    return true;
}

void AudioPlayer::StopLocked() {
    if (m_stream) {
        AAudioStream_requestStop(m_stream);
        AAudioStream_close(m_stream);
        m_stream = nullptr;
    }
}

aaudio_data_callback_result_t AudioPlayer::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    auto* self = static_cast<AudioPlayer*>(user);
    auto* out = static_cast<int16_t*>(audio);
    self->m_jitter.Pop(out, frames);
    const float rawV = self->m_volume.load();
    const float v = std::isfinite(rawV) ? std::clamp(rawV, 0.f, 1.f) : 1.f;
    if (v <= 0.0001f) {
        std::memset(out, 0, size_t(frames) * 2 * sizeof(int16_t));
    } else if (v < 0.999f) {
        for (int i = 0; i < frames * 2; i++) out[i] = int16_t(out[i] * v);
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    auto* self = static_cast<AudioPlayer*>(user);
    if (error == AAUDIO_ERROR_DISCONNECTED && self && self->m_enabled) self->m_restart = true;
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
    std::lock_guard lock(m_mutex);
    m_lowLatencyPath = lowLatencyPath;
    m_enabled = true;
    m_lastSeq = 0;
    m_restart = false;
    m_recovery.Reset();
    m_avSync.Reset(lowLatencyPath ? 18 : 30, MakeAvSyncConfig(lowLatencyPath));
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard lock(m_mutex);
    m_enabled = false;
    StopLocked();
    m_restart = false;
    m_recovery.Reset();
    m_avSyncEnabled = false;
    m_avSync.Reset(m_lowLatencyPath ? 18 : 30, MakeAvSyncConfig(m_lowLatencyPath));
}

bool AudioPlayer::Running() const {
    std::lock_guard lock(m_mutex);
    return m_stream != nullptr;
}

bool AudioPlayer::StartLocked() {
    if (!m_enabled) return false;
    StopLocked();
    m_lastSeq = 0;
    if (!m_decoder.Init(rc::kAudioSampleRate, 2)) return false;
    ConfigureJitterLocked();
    
    m_stream = OpenPulse(PA_STREAM_PLAYBACK, 2, "PC audio", 20);
    if (!m_stream) return false;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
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

void AudioPlayer::Run() {
    constexpr int kFrames = 480;  // 10 ms
    int16_t out[kFrames * 2];
    while (m_running) {
        m_jitter.Pop(out, kFrames);
        const float rawV = m_volume.load();
        const float v = std::isfinite(rawV) ? std::clamp(rawV, 0.f, 1.f) : 1.f;
        if (v <= 0.0001f) {
            std::memset(out, 0, sizeof(out));
        } else if (v < 0.999f) {
            for (int i = 0; i < kFrames * 2; i++) out[i] = int16_t(out[i] * v);
        }
        int error = 0;
        if (pa_simple_write(static_cast<pa_simple*>(m_stream), out, sizeof(out), &error) < 0) {
            RC_LOGW("PulseAudio: playback stopped: %s", pa_strerror(error));
            m_restart = true;
            break;
        }
    }
}

#endif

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

void AudioPlayer::PushPacket(const uint8_t* data, size_t size) {
    if (!data || size < sizeof(rc::AudioPacketHeader)) return;
    if (size == sizeof(rc::AudioPacketHeader)) return;
    rc::AudioPacketHeader h;
    std::memcpy(&h, data, sizeof(h));
    int16_t pcm[5760 * 2];
    std::lock_guard lock(m_mutex);
    if (!m_enabled) return;
    if (m_restart.exchange(false)) m_recovery.Schedule();
    const bool running = (m_stream != nullptr);
    if (!running || m_recovery.retryPending) {
        const int64_t now = rc::NowNs();
        if (!m_recovery.ShouldAttemptRestart(now, running)) return;
        const bool started = StartLocked();
        m_recovery.OnRestartResult(now, started);
        if (!started) return;
    }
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
        if (m_avSyncEnabled) {
            RC_LOGI("AudioPlayer 10s: rx=%llu plc=%llu late=%llu restarts=%llu xruns=%d bufMs=%d targetMs=%d videoEmaMs=%.1f driftSmooth=%d urun=%llu",
                    static_cast<unsigned long long>(m_rxPkts), static_cast<unsigned long long>(m_plcPkts),
                    static_cast<unsigned long long>(m_lateDrops), static_cast<unsigned long long>(m_restarts),
                    xruns, bufMs, m_jitter.TargetMs(), m_avSync.EmaVideoMs(), int(m_driftSmoothEnabled),
                    static_cast<unsigned long long>(underruns));
        } else {
            RC_LOGI("AudioPlayer 10s: rx=%llu plc=%llu late=%llu restarts=%llu xruns=%d bufMs=%d driftSmooth=%d urun=%llu",
                    static_cast<unsigned long long>(m_rxPkts), static_cast<unsigned long long>(m_plcPkts),
                    static_cast<unsigned long long>(m_lateDrops), static_cast<unsigned long long>(m_restarts),
                    xruns, bufMs, int(m_driftSmoothEnabled), static_cast<unsigned long long>(underruns));
        }
        m_rxPkts = m_plcPkts = m_lateDrops = m_restarts = 0;
        m_lastDiagNs = diagNow;
    }
}

// ---------------------------------------------------------------------------

#ifdef __ANDROID__

bool MicCapture::Start(PacketSink sink) {
    m_recovery.Reset();
    return StartImpl(std::move(sink));
}

bool MicCapture::StartImpl(PacketSink sink) {
    StopImpl(false);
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
    m_rate = AAudioStream_getSampleRate(m_stream);
    m_channels = std::max(1, int(AAudioStream_getChannelCount(m_stream)));
    m_float = AAudioStream_getFormat(m_stream) == AAUDIO_FORMAT_PCM_FLOAT;
    m_resamplePos = 0;
    m_prevSample = 0;
    ResetDenoiseState();
    m_prevNoiseSuppression = std::clamp(m_noiseSuppression.load(), 0, 2);
    m_pending.reserve(1920);
    m_offloadEnabled = IsMicOffloadEnabled();
    m_micRedundancy = IsMicRedundancyEnabled();
    m_hqResample = IsMicHqResampleEnabled();
    if (m_hqResample) m_hqResampler.Configure(uint32_t(m_rate), rc::kAudioSampleRate, 1);
    m_lastXRunCount = AAudioStream_getXRunCount(m_stream);
    m_diagTxPkts = 0;
    m_diagRedundPkts = 0;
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
            AAudioStream_close(m_stream);
            m_stream = nullptr;
        }
        StopWorker();
        m_ring.Reset();
        return false;
    }
    return true;
}

void MicCapture::Stop() { StopImpl(true); }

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
        m_workerWakeCv.wait_for(lk, std::chrono::milliseconds(2), [this] {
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
    const bool ns2Active = (std::clamp(m_noiseSuppression.load(), 0, 2) == 2) && IsMicDenoiseNewEnabled();
    char aecTok[96] = {};
    rc::FormatAecDiagToken(m_aecStatus, aecTok, sizeof(aecTok));
    RC_LOGI("MicCapture 10s: offload=%d tx=%llu redund=%llu xruns=%d ringBuf=%zu ringHigh=%zu/%zu(%dms) "
            "dropPkts=%llu dropFrames=%llu %s",
            int(m_offloadEnabled), static_cast<unsigned long long>(m_diagTxPkts),
            static_cast<unsigned long long>(m_diagRedundPkts), xruns, ringBuf, ringHigh, ringCap, ringHighMs,
            static_cast<unsigned long long>(dropPkts), static_cast<unsigned long long>(dropFrames), aecTok);
    RC_LOGI("MicCapture 10s: ns2=%d ns2GainDb=%.1f ns2Sp=%.2f", int(ns2Active),
            m_ns2.LastMeanGainDb(), m_ns2.LastSpeechProb());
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
    m_recovery.Reset();
    return StartImpl(std::move(sink));
}

bool MicCapture::StartImpl(PacketSink sink) {
    StopImpl(false);
    m_sink = std::move(sink);
    m_enabled.store(true);
    if (!m_encoder.Init(rc::kAudioSampleRate, 1, 48000, false)) return false;
    m_hasPrevRedund = false;
    m_prevRedundBytes = 0;
    m_stream = OpenPulse(PA_STREAM_RECORD, 1, "Microphone", 10);
    if (!m_stream) return false;
    m_rate = int(rc::kAudioSampleRate);
    m_channels = 1;
    m_float = false;
    ResetDenoiseState();
    m_prevNoiseSuppression = std::clamp(m_noiseSuppression.load(), 0, 2);
    m_pending.reserve(1920);
    m_micRedundancy = IsMicRedundancyEnabled();
    RC_LOGI("Microphone: 48 kHz mono through PulseAudio (redundancy=%d)", int(m_micRedundancy));
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void MicCapture::Stop() { StopImpl(true); }

void MicCapture::StopImpl(bool disableAndReset) {
    if (disableAndReset) {
        m_enabled.store(false);
        m_restart.store(false);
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

void MicCapture::Run() {
    constexpr int kFrames = 480;  // 10 ms
    int16_t in[kFrames];
    while (m_running) {
        int error = 0;
        if (pa_simple_read(static_cast<pa_simple*>(m_stream), in, sizeof(in), &error) < 0) {
            RC_LOGW("PulseAudio: microphone stopped: %s", pa_strerror(error));
            if (m_enabled.load()) ScheduleRestart();
            break;
        }
        OnSamples(in, kFrames);
    }
}

#endif

void MicCapture::PollRestart() {
    if (!m_enabled.load() || !m_sink) return;
    if (m_restart.exchange(false)) m_recovery.Schedule();
    if (!m_recovery.retryPending) return;
    const int64_t now = rc::NowNs();
    if (!m_recovery.ShouldAttemptRestart(now, Running())) return;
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
        m_pending.clear();
        m_hasPrevRedund = false;
        m_prevRedundBytes = 0;
        ResetDenoiseState();
        m_hqResampler.Reset();
#ifdef __ANDROID__
        MaybeLogDiag();
#endif
        return;
    }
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
    const int nsLevel = std::clamp(m_noiseSuppression.load(), 0, 2);
    const bool ns2Enabled = (nsLevel == 2) && IsMicDenoiseNewEnabled();
    if (nsLevel != m_prevNoiseSuppression || ns2Enabled != m_prevNs2Enabled) {
        ResetDenoiseState();
        m_prevNoiseSuppression = nsLevel;
        m_prevNs2Enabled = ns2Enabled;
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
        const float userGain = std::isfinite(rawGain) ? std::clamp(rawGain, 0.f, 2.f) : 1.f;
        if (nsLevel == 0) {
            // Level 0: raw passthrough (apply user gain only when non-unity).
            if (std::fabs(userGain - 1.f) > 1e-4f) {
                for (int i = 0; i < kFrame; i++) {
                    const float out = float(m_pending[pendingOff + size_t(i)]) * userGain;
                    m_pending[pendingOff + size_t(i)] = int16_t(std::clamp(int(std::lrintf(out)), -32768, 32767));
                }
            }
        } else {
            // 1) 80 Hz 1-pole high-pass filter removes DC offset, breath pops, and fan rumble.
            // 2) Level 2 adds 512-point FFT spectral subtraction; level 1 stays byte-identical to legacy.
            // 3) Adaptive noise-floor soft-knee gate suppresses speaker bleed and steady hiss.
            constexpr float kHpfAlpha = 0.9896f;  // 80 Hz @ 48 kHz
            double sumSq = 0.0;
            float filtered[kFrame];
            for (int i = 0; i < kFrame; i++) {
                const float x = float(m_pending[pendingOff + size_t(i)]) * (1.f / 32768.f);
                const float y = kHpfAlpha * (m_hpfPrevOut + x - m_hpfPrevIn);
                m_hpfPrevIn = x;
                m_hpfPrevOut = y;
                filtered[i] = y;
                sumSq += double(y) * double(y);
            }
            if (nsLevel == 2) {
                if (ns2Enabled) {
                    ApplyDecisionDirectedNoiseSuppression(filtered, kFrame);
                } else {
                    ApplySpectralSubtraction(filtered, kFrame);
                }
                sumSq = 0.0;
                for (int i = 0; i < kFrame; i++) sumSq += double(filtered[i]) * double(filtered[i]);
            }
            const float rms = std::sqrt(float(sumSq / kFrame));
            // Track background floor: drop quickly when quieter, creep up slowly only in quiet frames.
            if (rms < m_noiseFloor) {
                m_noiseFloor = m_noiseFloor * 0.90f + rms * 0.10f;
            } else if (rms < m_noiseFloor * 2.2f) {
                m_noiseFloor = m_noiseFloor * 0.995f + rms * 0.005f;
            }
            m_noiseFloor = std::clamp(m_noiseFloor, 0.0012f, 0.012f);  // -58 dBFS .. -38.4 dBFS
            const float openThresh = std::max(0.004f, m_noiseFloor * 1.9f);
            const float closeThresh = openThresh * 0.65f;
            const float gateFloor = nsLevel == 2 ? 0.03f : 0.06f;  // -30 dB strong / -24 dB light
            float targetGate = gateFloor;  // soft floor avoids abrupt dead-air pumping
            if (rms >= openThresh) {
                m_gateHoldFrames = 22;  // 220 ms hold protects word endings
                targetGate = 1.f;
            } else if (m_gateHoldFrames > 0) {
                m_gateHoldFrames--;
                targetGate = 1.f;
            } else if (rms > closeThresh) {
                const float t = (rms - closeThresh) / std::max(1e-5f, openThresh - closeThresh);
                targetGate = gateFloor + (1.f - gateFloor) * t;
            }
            const bool opening = targetGate > m_gateGain;
            const float smoothCoeff = opening ? 0.85f : 0.12f;  // fast attack protects plosives, smooth release
            const float nextGain = m_gateGain + (targetGate - m_gateGain) * smoothCoeff;
            const int rampSamples = opening ? 96 : kFrame;  // 2 ms attack ramp vs 10 ms release ramp
            for (int i = 0; i < kFrame; i++) {
                // Per-sample linear ramp prevents clicks while opening fast on consonant onsets.
                const float frac = i < rampSamples ? (float(i + 1) / float(rampSamples)) : 1.f;
                const float g = m_gateGain + (nextGain - m_gateGain) * frac;
                const float out = filtered[i] * g * userGain * 32767.f;
                m_pending[pendingOff + size_t(i)] = int16_t(std::clamp(int(std::lrintf(out)), -32768, 32767));
            }
            m_gateGain = nextGain;
        }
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
            if (m_micRedundancy && sizeof(rc::AudioPacketHeader) + size_t(n) <= m_prevRedundPacket.size()) {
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
