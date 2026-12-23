#include "kb_sound.h"

#include <algorithm>

#if defined(__linux__) && !defined(__ANDROID__)
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

#include "platform/assets.h"
#include "rc/platform.h"
#ifdef __ANDROID__
#include "../media/android_api_compat.h"
#endif

namespace rv::kb {

ClickPlayer::~ClickPlayer() { Close(); }

void ClickPlayer::Load(const Assets& assets) {
    const char* names[4] = {"click-deep-key", "click-deep-big", "click-light-key", "click-light-big"};
    for (int i = 0; i < 4; i++) {
        std::vector<uint8_t> raw;
        if (!assets.Read((std::string("keyboard/") + names[i] + ".pcm").c_str(), raw)) continue;
        m_clicks[i].resize(raw.size() / 2);
        std::copy_n(raw.data(), m_clicks[i].size() * 2, reinterpret_cast<uint8_t*>(m_clicks[i].data()));
    }
    m_voices.reserve(16);
}

void ClickPlayer::SetOpen(bool open) {
    if (open) {
        if (m_restart.exchange(false)) Close();
        if (!m_stream) Open();
    } else if (m_stream) {
        Close();
    }
}

void ClickPlayer::Play(const std::string& sound, bool big) {
    const int i = (sound == "light" ? 2 : 0) + (big ? 1 : 0);
    if (m_clicks[i].empty()) return;
    if (m_restart.exchange(false)) Close();
    if (!m_stream && !Open()) return;
    std::lock_guard<std::mutex> l(m_lock);
    if (m_voices.size() < 8) m_voices.push_back({&m_clicks[i], 0});  // a burst of repeats is not a wall of noise
}

void ClickPlayer::Render(int16_t* out, int frames) {
    std::lock_guard<std::mutex> l(m_lock);
    for (int f = 0; f < frames; f++) {
        int v = 0;
        for (Voice& voice : m_voices)
            if (voice.pos < voice.pcm->size()) v += (*voice.pcm)[voice.pos++];
        const int16_t s = int16_t(std::clamp(v, -32768, 32767));
        out[f * 2] = out[f * 2 + 1] = s;
    }
    m_voices.erase(std::remove_if(m_voices.begin(), m_voices.end(), [](const Voice& v) { return v.pos >= v.pcm->size(); }),
                   m_voices.end());
}

#ifdef __ANDROID__
bool ClickPlayer::Open() {
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t br = AAudio_createStreamBuilder(&b);
    if (br != AAUDIO_OK || !b) {
        RC_LOGW("Keyboard: failed to create audio stream builder: %s", AAudio_convertResultToText(br));
        return false;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);  // a click is late or it's wrong
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    rc::android_compat::AudioSetUsage(b, AAUDIO_USAGE_ASSISTANCE_SONIFICATION);
    rc::android_compat::AudioSetContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    m_restart.store(false);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    if (r != AAUDIO_OK || !m_stream) {
        // Older AAudio HALs (e.g. Android 8.1 on Neo 2) can reject a second low-latency stream.
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        r = AAudioStreamBuilder_openStream(b, &m_stream);
    }
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !m_stream) {
        RC_LOGW("Keyboard: no audio output for clicks: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    const aaudio_format_t actualFmt = AAudioStream_getFormat(m_stream);
    const int32_t actualCh = AAudioStream_getChannelCount(m_stream);
    if (actualFmt != AAUDIO_FORMAT_PCM_I16 || actualCh != 2) {
        RC_LOGW("Keyboard: unexpected AAudio format=%d channels=%d, disabling clicks", int(actualFmt), int(actualCh));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    const aaudio_result_t sr = AAudioStream_requestStart(m_stream);
    if (sr != AAUDIO_OK) {
        RC_LOGW("Keyboard: failed to start audio output for clicks: %s", AAudio_convertResultToText(sr));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    return true;
}

void ClickPlayer::Close() {
    if (!m_stream) {
        m_restart.store(false);
        return;
    }
    AAudioStream_requestStop(m_stream);
    AAudioStream_close(m_stream);
    m_stream = nullptr;
    m_restart.store(false);
    std::lock_guard<std::mutex> l(m_lock);
    m_voices.clear();
}

aaudio_data_callback_result_t ClickPlayer::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    static_cast<ClickPlayer*>(user)->Render(static_cast<int16_t*>(audio), frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void ClickPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    if (!user) return;
    if (error != AAUDIO_OK) {
        RC_LOGW("Keyboard: audio output disconnected (%s), will reopen", AAudio_convertResultToText(error));
        static_cast<ClickPlayer*>(user)->m_restart.store(true);
    }
}

#elif !defined(__linux__)  // the UI preview on Windows: no sound

bool ClickPlayer::Open() { return false; }
void ClickPlayer::Close() {}

#else  // PulseAudio: 10 ms blocks

bool ClickPlayer::Open() {
    pa_sample_spec spec{};
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = 48000;
    spec.channels = 2;
    pa_buffer_attr attr{};
    attr.maxlength = uint32_t(-1);
    attr.tlength = 480 * 4 * 2;  // about 20 ms queued
    attr.prebuf = uint32_t(-1);
    attr.minreq = uint32_t(-1);
    attr.fragsize = uint32_t(-1);
    int error = 0;
    pa_simple* s = pa_simple_new(nullptr, "RinCast", PA_STREAM_PLAYBACK, nullptr, "Keyboard", &spec, nullptr, &attr, &error);
    if (!s) {
        RC_LOGW("Keyboard: no audio output for clicks: %s", pa_strerror(error));
        return false;
    }
    m_stream = s;
    m_restart.store(false);
    m_running = true;
    m_output = std::thread([this] {
        int16_t block[480 * 2];
        while (m_running) {
            Render(block, 480);
            int err = 0;
            if (pa_simple_write(static_cast<pa_simple*>(m_stream), block, sizeof(block), &err) < 0) {
                m_restart.store(true);
                break;
            }
        }
    });
    return true;
}

void ClickPlayer::Close() {
    if (!m_stream) {
        m_restart.store(false);
        return;
    }
    m_running = false;
    if (m_output.joinable()) m_output.join();
    pa_simple_free(static_cast<pa_simple*>(m_stream));
    m_stream = nullptr;
    m_restart.store(false);
    std::lock_guard<std::mutex> l(m_lock);
    m_voices.clear();
}

#endif

}  // namespace rv::kb
