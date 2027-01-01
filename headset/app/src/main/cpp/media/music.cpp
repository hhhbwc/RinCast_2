#include "music.h"

#include <chrono>
#include <string>

#ifndef __ANDROID__
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

#include "rc/platform.h"
#ifdef __ANDROID__
#include "android_api_compat.h"
#endif

namespace rv {

namespace {

// The tracks are matched to -16 LUFS; this puts the music at about -23 LUFS, well under
// a game or a video, so it stays in the background.
constexpr float kGain = 0.45f;

}  // namespace

MusicPlayer::~MusicPlayer() {
    if (m_loader.joinable()) m_loader.join();
    Close();
}

void MusicPlayer::Load(const Assets& assets) {
    if (m_loader.joinable()) return;
    m_mixer.SetGain(kGain);
    m_loader = std::thread([this, &assets] {
        std::vector<rc::TrackData> tracks;
        for (const MusicTrack& t : kMusicTracks) {
            std::vector<uint8_t> data;
            if (assets.Read((std::string("music/") + t.file).c_str(), data))
                tracks.push_back(std::make_shared<const std::vector<uint8_t>>(std::move(data)));
            else
                RC_LOGW("Music: %s is missing", t.file);
        }
        const auto seed = uint32_t(std::chrono::steady_clock::now().time_since_epoch().count());
        m_mixer.SetTracks(std::move(tracks), seed);
        m_loaded = true;
    });
}

void MusicPlayer::Update(bool wanted) {
    if (!m_loaded) return;
    m_mixer.SetActive(wanted);
    if (m_restart.exchange(false)) {
        Close();  // output device changed: reopen below
        m_openDelay = 0;
    }
    if (wanted && !m_stream) {
        // Without an output now, try again in a while rather than every frame.
        if (m_openDelay > 0) m_openDelay--;
        else if (!Open()) m_openDelay = 600;
    } else if (!wanted && m_stream && m_mixer.Idle()) {
        Close();
    }
}

#ifdef __ANDROID__
bool MusicPlayer::Open() {
    AAudioStreamBuilder* b = nullptr;
    const aaudio_result_t br = AAudio_createStreamBuilder(&b);
    if (br != AAUDIO_OK || !b) {
        RC_LOGW("Music: failed to create audio stream builder: %s", AAudio_convertResultToText(br));
        return false;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    // Latency doesn't matter for music; battery does.
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_POWER_SAVING);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    rc::android_compat::AudioSetUsage(b, AAUDIO_USAGE_GAME);
    rc::android_compat::AudioSetContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setDataCallback(b, Callback, this);
    AAudioStreamBuilder_setErrorCallback(b, ErrorCallback, this);
    m_restart.store(false);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &m_stream);
    if (r != AAUDIO_OK || !m_stream) {
        // Fallback for older AAudio HALs (e.g. Android 8.1) that reject POWER_SAVING mode.
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
        r = AAudioStreamBuilder_openStream(b, &m_stream);
    }
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !m_stream) {
        RC_LOGW("Music: no audio output: %s", AAudio_convertResultToText(r));
        m_stream = nullptr;
        return false;
    }
    const aaudio_format_t actualFmt = AAudioStream_getFormat(m_stream);
    const int32_t actualCh = AAudioStream_getChannelCount(m_stream);
    const int32_t actualRate = AAudioStream_getSampleRate(m_stream);
    // setSampleRate is only a request: a shared stream can come back at the device rate (44.1 kHz),
    // while the mixer renders fixed 48 kHz PCM - playing it there would be slower and a pitch down.
    if (actualFmt != AAUDIO_FORMAT_PCM_I16 || actualCh != 2 || actualRate != 48000) {
        RC_LOGW("Music: unexpected AAudio format=%d channels=%d rate=%d, disabling output", int(actualFmt),
                int(actualCh), int(actualRate));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    const aaudio_result_t sr = AAudioStream_requestStart(m_stream);
    if (sr != AAUDIO_OK) {
        RC_LOGW("Music: failed to start audio output: %s", AAudio_convertResultToText(sr));
        AAudioStream_close(m_stream);
        m_stream = nullptr;
        return false;
    }
    return true;
}

void MusicPlayer::Close() {
    if (!m_stream) {
        m_restart.store(false);
        return;
    }
    AAudioStream_requestStop(m_stream);
    AAudioStream_close(m_stream);
    m_stream = nullptr;
    m_restart.store(false);
}

aaudio_data_callback_result_t MusicPlayer::Callback(AAudioStream*, void* user, void* audio, int32_t frames) {
    if (!user || !audio || frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    static_cast<MusicPlayer*>(user)->m_mixer.Render(static_cast<int16_t*>(audio), frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void MusicPlayer::ErrorCallback(AAudioStream*, void* user, aaudio_result_t error) {
    if (error != AAUDIO_OK && user) static_cast<MusicPlayer*>(user)->m_restart = true;
}

#else  // PulseAudio: a thread renders 20 ms blocks; latency doesn't matter for music

bool MusicPlayer::Open() {
    pa_sample_spec spec{};
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = 48000;
    spec.channels = 2;
    int error = 0;
    pa_simple* s = pa_simple_new(nullptr, "RinCast", PA_STREAM_PLAYBACK, nullptr, "Music", &spec, nullptr, nullptr, &error);
    if (!s) {
        RC_LOGW("Music: no audio output: %s", pa_strerror(error));
        return false;
    }
    m_stream = s;
    m_restart.store(false);
    m_running = true;
    m_output = std::thread([this] {
        int16_t block[960 * 2];
        while (m_running) {
            m_mixer.Render(block, 960);
            int err = 0;
            if (pa_simple_write(static_cast<pa_simple*>(m_stream), block, sizeof(block), &err) < 0) {
                m_restart = true;
                break;
            }
        }
    });
    return true;
}

void MusicPlayer::Close() {
    if (!m_stream) {
        m_restart.store(false);
        return;
    }
    m_running = false;
    if (m_output.joinable()) m_output.join();
    pa_simple_free(static_cast<pa_simple*>(m_stream));
    m_stream = nullptr;
    m_restart.store(false);
}

#endif

}  // namespace rv
