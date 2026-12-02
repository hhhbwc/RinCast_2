#include "audio.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifndef __ANDROID__
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

#include "rc/platform.h"
#include "rc/protocol.h"
#ifdef __ANDROID__
#include "android_api_compat.h"
#endif

namespace rv {

#ifdef __ANDROID__

bool AudioPlayer::Start(bool lowLatencyPath) {
    std::lock_guard lock(m_mutex);
    m_lowLatencyPath = lowLatencyPath;
    m_enabled = true;
    m_lastSeq = 0;
    m_restart = false;
    m_recovery.Reset();
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard lock(m_mutex);
    m_enabled = false;
    StopLocked();
    m_restart = false;
    m_recovery.Reset();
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
    if (m_lowLatencyPath)
        m_jitter.Configure(2, rc::kAudioSampleRate, 18, 120);
    else
        m_jitter.Configure(2, rc::kAudioSampleRate, 30, 150);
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
    AAudioStream_setBufferSizeInFrames(m_stream, AAudioStream_getFramesPerBurst(m_stream) * 2);
    const aaudio_result_t startRes = AAudioStream_requestStart(m_stream);
    if (startRes != AAUDIO_OK) {
        RC_LOGE("AAudioStream_requestStart failed: %s", AAudio_convertResultToText(startRes));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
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
    if (v < 0.999f)
        for (int i = 0; i < frames * 2; i++) out[i] = int16_t(out[i] * v);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    auto* self = static_cast<AudioPlayer*>(user);
    if (error == AAUDIO_ERROR_DISCONNECTED && self->m_enabled) self->m_restart = true;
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
    return StartLocked();
}

void AudioPlayer::Stop() {
    std::lock_guard lock(m_mutex);
    m_enabled = false;
    StopLocked();
    m_restart = false;
    m_recovery.Reset();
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
    if (m_lowLatencyPath)
        m_jitter.Configure(2, rc::kAudioSampleRate, 18, 120);
    else
        m_jitter.Configure(2, rc::kAudioSampleRate, 30, 150);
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
        if (v < 0.999f)
            for (int i = 0; i < kFrames * 2; i++) out[i] = int16_t(out[i] * v);
        int error = 0;
        if (pa_simple_write(static_cast<pa_simple*>(m_stream), out, sizeof(out), &error) < 0) {
            RC_LOGW("PulseAudio: playback stopped: %s", pa_strerror(error));
            if (m_enabled) m_restart = true;
            break;
        }
    }
}

#endif

int AudioPlayer::BufferedMs() { return m_jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate); }

void AudioPlayer::PushPacket(const uint8_t* data, size_t size) {
    if (size < sizeof(rc::AudioPacketHeader)) return;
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
    if (seq.action == AudioSeqAction::DropLate) return;
    if (seq.action == AudioSeqAction::StreamRestart) {
        m_lastSeq = 0;
        m_jitter.Clear();
    }
    const uint32_t missing = seq.missingFrames;
    if (missing > 0 && missing < 5) {
        // Packet loss concealment for short gaps.
        const int plcSamples = (h.frameSamples >= 120 && h.frameSamples <= 5760) ? int(h.frameSamples) : 480;
        for (uint32_t i = 0; i < missing; i++) {
            const int n = m_decoder.Decode(nullptr, 0, pcm, plcSamples);
            if (n > 0) m_jitter.Push(pcm, n);
        }
    }
    m_lastSeq = h.sequence;
    const int n = m_decoder.Decode(data + sizeof(h), int(size - sizeof(h)), pcm, 5760);
    if (n > 0) m_jitter.Push(pcm, n);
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
    if (!m_encoder.Init(rc::kAudioSampleRate, 1, 48000, true)) return false;
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t bRes = AAudio_createStreamBuilder(&b);
    if (bRes != AAUDIO_OK || !b) {
        RC_LOGE("MicCapture: AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(bRes));
        return false;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, rc::kAudioSampleRate);
    rc::android_compat::AudioSetInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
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
    m_rate = AAudioStream_getSampleRate(m_stream);
    m_channels = std::max(1, int(AAudioStream_getChannelCount(m_stream)));
    m_float = AAudioStream_getFormat(m_stream) == AAUDIO_FORMAT_PCM_FLOAT;
    m_resamplePos = 0;
    m_prevSample = 0;
    m_hpfPrevIn = 0.f;
    m_hpfPrevOut = 0.f;
    m_noiseFloor = 0.004f;
    m_gateGain = 1.f;
    m_gateHoldFrames = 0;
    RC_LOGI("Microphone: %d Hz, %d channel(s), %s%s", m_rate, m_channels, m_float ? "float" : "16-bit",
            m_rate != int(rc::kAudioSampleRate) || m_channels != 1 || m_float ? ", converting to 48 kHz mono 16-bit" : "");
    const aaudio_result_t startRes = AAudioStream_requestStart(m_stream);
    if (startRes != AAUDIO_OK) {
        RC_LOGE("MicCapture: AAudioStream_requestStart failed: %s", AAudio_convertResultToText(startRes));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    return true;
}

void MicCapture::Stop() { StopImpl(true); }

void MicCapture::StopImpl(bool disableAndReset) {
    if (disableAndReset) {
        m_enabled.store(false);
        m_restart.store(false);
        m_recovery.Reset();
    }
    if (m_stream) {
        AAudioStream_requestStop(m_stream);
        AAudioStream_close(m_stream);
        m_stream = nullptr;
    }
    m_pending.clear();
}

aaudio_data_callback_result_t MicCapture::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    static_cast<MicCapture*>(user)->OnSamples(audio, frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void MicCapture::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    auto* self = static_cast<MicCapture*>(user);
    if (error == AAUDIO_ERROR_DISCONNECTED && self && self->m_enabled.load()) {
        RC_LOGI("Microphone stream disconnected, scheduling restart");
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
    if (!m_encoder.Init(rc::kAudioSampleRate, 1, 48000, true)) return false;
    m_stream = OpenPulse(PA_STREAM_RECORD, 1, "Microphone", 10);
    if (!m_stream) return false;
    m_rate = int(rc::kAudioSampleRate);
    m_channels = 1;
    m_float = false;
    m_hpfPrevIn = 0.f;
    m_hpfPrevOut = 0.f;
    m_noiseFloor = 0.004f;
    m_gateGain = 1.f;
    m_gateHoldFrames = 0;
    RC_LOGI("Microphone: 48 kHz mono through PulseAudio");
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

void MicCapture::OnSamples(const void* audio, int32_t frames) {
    if (!audio || frames <= 0 || m_channels <= 0 || m_rate <= 0) return;
    if (m_muted.load()) {
        m_pending.clear();
        m_hpfPrevIn = 0.f;
        m_hpfPrevOut = 0.f;
        m_gateHoldFrames = 0;
        return;
    }
    const auto* in = static_cast<const int16_t*>(audio);
    const int ch = m_channels;
    if (m_rate == int(rc::kAudioSampleRate) && ch == 1 && !m_float) {
        m_pending.insert(m_pending.end(), in, in + frames);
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
    while (pendingOff + size_t(kFrame) <= m_pending.size()) {
        // 1) 80 Hz 1-pole high-pass filter removes DC offset, breath pops, and fan rumble.
        // 2) Adaptive noise-floor soft-knee gate suppresses speaker bleed and steady hiss.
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
        const float rms = std::sqrt(float(sumSq / kFrame));
        // Track background floor: drop quickly when quieter, creep up slowly only in quiet frames.
        if (rms < m_noiseFloor) {
            m_noiseFloor = m_noiseFloor * 0.90f + rms * 0.10f;
        } else if (rms < m_noiseFloor * 2.2f) {
            m_noiseFloor = m_noiseFloor * 0.995f + rms * 0.005f;
        }
        m_noiseFloor = std::clamp(m_noiseFloor, 0.0012f, 0.025f);  // -58 dBFS .. -32 dBFS
        const float openThresh = std::max(0.006f, m_noiseFloor * 2.4f);
        const float closeThresh = openThresh * 0.7f;
        float targetGate = 0.06f;  // -24 dB soft floor avoids abrupt dead-air pumping
        if (rms >= openThresh) {
            m_gateHoldFrames = 18;  // 180 ms hold protects word endings
            targetGate = 1.f;
        } else if (m_gateHoldFrames > 0) {
            m_gateHoldFrames--;
            targetGate = 1.f;
        } else if (rms > closeThresh) {
            const float t = (rms - closeThresh) / std::max(1e-5f, openThresh - closeThresh);
            targetGate = 0.06f + 0.94f * t;
        }
        const float rawGain = m_gain.load();
        const float userGain = std::isfinite(rawGain) ? std::clamp(rawGain, 0.f, 2.f) : 1.f;
        const float smoothCoeff = targetGate > m_gateGain ? 0.55f : 0.15f;  // fast attack, smooth release
        for (int i = 0; i < kFrame; i++) {
            // Per-sample linear ramp across the 10 ms frame prevents clicks.
            const float g = m_gateGain + (targetGate - m_gateGain) * smoothCoeff * (float(i + 1) / kFrame);
            const float out = filtered[i] * g * userGain * 32767.f;
            m_pending[pendingOff + size_t(i)] = int16_t(std::clamp(int(std::lrintf(out)), -32768, 32767));
        }
        m_gateGain += (targetGate - m_gateGain) * smoothCoeff;
        rc::AudioPacketHeader h{};
        h.stream = uint8_t(rc::AudioStream::MicToPc);
        h.channels = 1;
        h.frameSamples = kFrame;
        h.sequence = ++m_seq;
        h.timestampNs = uint64_t(rc::NowNs());
        const int n = m_encoder.Encode(m_pending.data() + pendingOff, kFrame, packet + sizeof(h), 1000);
        if (n > 0 && m_sink) {
            std::memcpy(packet, &h, sizeof(h));
            m_sink(packet, sizeof(h) + size_t(n));
        }
        pendingOff += size_t(kFrame);
    }
    if (pendingOff > 0) m_pending.erase(m_pending.begin(), m_pending.begin() + ptrdiff_t(pendingOff));
}

}  // namespace rv
