#include "rc/audio_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "opus.h"
#include "rc/platform.h"

namespace rc {

namespace {

// Fade windows are a quarter of the target fill, at most 5 ms: long enough to remove the
// step (a step is broadband, 5 ms of ramp puts its energy under ~200 Hz) and short enough
// that a 18 ms target still only gives up 4.5 ms of it - and only when it has actually
// underrun.
int ComputeFadeFrames(int targetFrames, int sampleRate) {
    const int minFade = std::max(1, sampleRate / 1000);
    const int maxFade = std::max(minFade, sampleRate * 5 / 1000);
    return (targetFrames > 0) ? std::clamp(targetFrames / 4, minFade, maxFade) : minFade;
}

int16_t FadeScale(int16_t sample, double gain) {
    const long scaled = std::lround(double(sample) * gain);
    return int16_t(std::clamp<long>(scaled, -32768L, 32767L));
}

// Shapes the PCM Pop has already written: a raised-cosine fade-out over the frames that
// lead into the silence of an underrun, and a fade-in over the first frames after it.
// `fadeInLeft` is the fade-in still owed, so a pop shorter than the window (AAudio bursts
// can be 96 frames) continues the same ramp on the next call instead of restarting it.
void ApplyUnderrunFade(int16_t* out, size_t nFrames, size_t ch, int real, size_t cutAt, int fadeInAtEntry,
                       int targetAtEntry, int sampleRate, int& fadeInLeft, int& fadeInTotal) {
    constexpr double kPi = 3.14159265358979323846;
    const int K = ComputeFadeFrames(targetAtEntry, sampleRate);
    const bool underran = cutAt < nFrames;
    // Both windows in one call only when the buffer held less than the owed fade-in; then
    // the fade-out alone is the honest shape (fading in and straight back out would just
    // attenuate the little that played).
    if (fadeInAtEntry > 0 && real > 0 && cutAt > 0 && !(underran && cutAt < size_t(fadeInAtEntry))) {
        const int fLen = std::min(fadeInAtEntry, real);
        const int totalFade = std::max(fadeInTotal > 0 ? fadeInTotal : K, fadeInAtEntry);
        const int done = totalFade - fadeInAtEntry;
        for (int n = 0; n < fLen; n++) {
            const double gain = 0.5 * (1.0 - std::cos(kPi * double(done + n) / double(totalFade)));
            for (size_t c = 0; c < ch; c++) out[size_t(n) * ch + c] = FadeScale(out[size_t(n) * ch + c], gain);
        }
        fadeInLeft = std::max(0, fadeInLeft - fLen);
        if (fadeInLeft == 0) fadeInTotal = 0;
    }
    if (underran) {
        const int fadeLen = std::min(K, int(cutAt));
        for (int n = 0; n < fadeLen; n++) {
            const size_t k = cutAt - size_t(fadeLen) + size_t(n);
            const double gain = 0.5 * (1.0 + std::cos(kPi * double(n + 1) / double(fadeLen)));
            for (size_t c = 0; c < ch; c++) out[k * ch + c] = FadeScale(out[k * ch + c], gain);
        }
        fadeInLeft = K;
        fadeInTotal = K;
    }
}

}  // namespace

AudioEncoder::~AudioEncoder() {
    if (m_enc) opus_encoder_destroy(m_enc);
}

bool AudioEncoder::Init(int sampleRate, int channels, int bitrate, bool lowDelay) {
    if (m_enc) {
        opus_encoder_destroy(m_enc);
        m_enc = nullptr;
    }
    int err = 0;
    m_channels = channels;
    m_enc = opus_encoder_create(sampleRate, channels, lowDelay ? OPUS_APPLICATION_RESTRICTED_LOWDELAY : OPUS_APPLICATION_AUDIO,
                                &err);
    if (err != OPUS_OK || !m_enc) {
        RC_LOGE("opus_encoder_create failed: %d", err);
        if (m_enc) {
            opus_encoder_destroy(m_enc);
            m_enc = nullptr;
        }
        return false;
    }
    opus_encoder_ctl(m_enc, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(m_enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(m_enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(m_enc, OPUS_SET_PACKET_LOSS_PERC(5));
    return true;
}

int AudioEncoder::Encode(const int16_t* pcm, int frameSamples, uint8_t* out, int capacity) {
    if (!m_enc || !pcm || !out || frameSamples <= 0 || capacity <= 0) return -1;
    return opus_encode(m_enc, pcm, frameSamples, out, capacity);
}

AudioDecoder::~AudioDecoder() {
    if (m_dec) opus_decoder_destroy(m_dec);
}

bool AudioDecoder::Init(int sampleRate, int channels) {
    int err = 0;
    // Again with the same format: start over without reallocating.
    opus_int32 rate = 0;
    if (m_dec && channels == m_channels && opus_decoder_ctl(m_dec, OPUS_GET_SAMPLE_RATE(&rate)) == OPUS_OK && rate == sampleRate)
        return opus_decoder_ctl(m_dec, OPUS_RESET_STATE) == OPUS_OK;
    if (m_dec) opus_decoder_destroy(m_dec);
    m_channels = channels;
    m_dec = opus_decoder_create(sampleRate, channels, &err);
    if (err != OPUS_OK || !m_dec) {
        if (m_dec) {
            opus_decoder_destroy(m_dec);
            m_dec = nullptr;
        }
        RC_LOGE("opus_decoder_create failed: %d", err);
        return false;
    }
    return true;
}

int AudioDecoder::Decode(const uint8_t* data, int size, int16_t* pcm, int maxFrameSamples) {
    if (!m_dec || !pcm || maxFrameSamples <= 0) return -1;
    // Opus max frame size at 48 kHz is 120 ms (5760 samples/ch); PLC loops up to frame_size
    // unconditionally in libopus, so an unchecked wire value would overflow fixed PCM buffers.
    const int safeSamples = std::min(maxFrameSamples, 5760);
    return opus_decode(m_dec, data, size, pcm, safeSamples, 0);
}

void JitterBuffer::Configure(int channels, int sampleRate, int targetMs, int maxMs) {
    std::lock_guard lock(m_mutex);
    if (channels <= 0 || channels > 8 || sampleRate <= 0 || maxMs <= 0) {
        m_data.clear();
        m_read = 0;
        m_size = 0;
        m_priming = true;
        m_started = false;
        m_target = 0;
        m_minTarget = 0;
        m_max = 0;
        m_channels = 2;
        m_sampleRate = 48000;
        m_calmSinceNs = NowNs();
        m_driftPhase = 0.0;
        m_driftRatio = 1.0;
        m_driftErrFrames = 0;
        std::memset(m_driftPrev, 0, sizeof(m_driftPrev));
        m_driftHasPrev = false;
        m_fadeInLeft = 0;
        m_fadeInTotal = 0;
        return;
    }
    const int clampedTargetMs = std::clamp(targetMs, 0, maxMs);
    const int64_t maxFrames = int64_t(sampleRate) * int64_t(maxMs) / 1000;
    const int64_t targetFrames = int64_t(sampleRate) * int64_t(clampedTargetMs) / 1000;
    m_channels = channels;
    m_sampleRate = sampleRate;
    m_max = int(std::clamp<int64_t>(maxFrames, 1, std::numeric_limits<int>::max() / 2));
    m_target = int(std::clamp<int64_t>(targetFrames, 0, m_max));
    m_minTarget = m_target;
    m_started = false;
    m_calmSinceNs = NowNs();
    m_data.assign(size_t(m_max) * 2 * size_t(m_channels), 0);
    m_read = 0;
    m_size = 0;
    m_priming = true;
    m_driftPhase = 0.0;
    m_driftRatio = 1.0;
    m_driftErrFrames = 0;
    std::memset(m_driftPrev, 0, sizeof(m_driftPrev));
    m_driftHasPrev = false;
    m_fadeInLeft = 0;
    m_fadeInTotal = 0;
    m_underruns = 0;
}

void JitterBuffer::Clear() {
    std::lock_guard lock(m_mutex);
    // A clear mid-session re-primes from silence, so the audio that follows it starts
    // again from nothing: fade it in like the recovery after an underrun.
    if (m_underrunFade && m_started) {
        m_fadeInLeft = ComputeFadeFrames(m_target, m_sampleRate);
        m_fadeInTotal = m_fadeInLeft;
    }
    m_read = 0;
    m_size = 0;
    m_priming = true;
    m_started = false;
    m_driftPhase = 0.0;
    m_driftRatio = 1.0;
    m_driftErrFrames = 0;
    std::memset(m_driftPrev, 0, sizeof(m_driftPrev));
    m_driftHasPrev = false;
}

int JitterBuffer::TargetMs() {
    std::lock_guard lock(m_mutex);
    return m_sampleRate > 0 ? int(int64_t(m_target) * 1000 / m_sampleRate) : 0;
}

int JitterBuffer::BufferedFrames() {
    std::lock_guard lock(m_mutex);
    return int(m_size);
}

void JitterBuffer::Push(const int16_t* pcm, int frames) {
    std::lock_guard lock(m_mutex);
    if (!pcm || frames <= 0 || m_channels <= 0 || m_data.empty()) return;
    const size_t ch = size_t(m_channels);
    const size_t capacity = m_data.size() / ch;
    if (capacity == 0) return;
    const size_t nFrames = size_t(frames);
    if (nFrames >= capacity) {
        m_read = 0;
        m_size = 0;
        std::memcpy(m_data.data(), pcm + (nFrames - capacity) * ch, capacity * ch * sizeof(int16_t));
        m_size = capacity;
        // Round 14 P2-4: the whole buffer was replaced with unrelated audio; the drift
        // interpolator's previous-sample history belongs to the dropped past and must go.
        m_driftHasPrev = false;
        m_driftPhase = 0.0;
        if (m_priming && m_size >= size_t(m_target)) m_priming = false;
        return;
    }
    // Overflow: drop the oldest audio to bound latency.
    if (m_size + nFrames > size_t(m_max)) {
        const size_t targetDrop =
            (m_size + nFrames > size_t(m_target)) ? (m_size + nFrames - size_t(m_target)) : size_t(0);
        const size_t capDrop =
            (m_size + nFrames > capacity) ? (m_size + nFrames - capacity) : size_t(0);
        const size_t drop = std::max(targetDrop, capDrop);
        const size_t d = std::min(drop, m_size);
        m_read = (m_read + d) % capacity;
        m_size -= d;
        // Round 14 P2-4: the drop discarded buffered audio, so any interpolated history
        // from the dropped past must not bleed into the next frame read.
        if (d > 0) {
            m_driftHasPrev = false;
            m_driftPhase = 0.0;
        }
    }
    size_t write = (m_read + m_size) % capacity;
    for (size_t i = 0; i < nFrames; i++) {
        std::memcpy(&m_data[write * ch], pcm + i * ch, sizeof(int16_t) * ch);
        write = (write + 1) % capacity;
    }
    m_size += nFrames;
    if (m_priming && m_size >= size_t(m_target)) m_priming = false;
}

int JitterBuffer::Pop(int16_t* out, int frames) {
    std::lock_guard lock(m_mutex);
    if (!out || frames <= 0 || m_channels <= 0) return 0;
    const size_t ch = size_t(m_channels);
    const size_t nFrames = size_t(frames);
    if (m_target > m_minTarget && NowNs() - m_calmSinceNs > 15'000'000'000LL) {
        m_target = std::max(m_minTarget, m_target - m_sampleRate / 100);
        m_calmSinceNs = NowNs();
    }
    const size_t capacity = m_data.size() / ch;
    if (m_data.empty() || capacity == 0 || m_priming) {
        std::memset(out, 0, sizeof(int16_t) * nFrames * ch);
        return 0;
    }
    const int fadeInAtEntry = m_fadeInLeft;
    const int targetAtEntry = m_target;
    size_t cutAt = nFrames;  // frames of real audio written; < nFrames means we underran
    if (!m_driftSmooth) {
        // Legacy drift correction: when well above target, consume one extra frame per
        // ~100 output frames; when below, repeat one. Inaudible at 1%.
        int real = 0;
        for (size_t i = 0; i < nFrames; i++) {
            if (m_size == 0) {
                cutAt = i;
                ++m_underruns;
                std::memset(out + i * ch, 0, sizeof(int16_t) * (nFrames - i) * ch);
                m_priming = true;
                // Audio arrived too late for this buffer: hold more from now on.
                if (m_started) {
                    // Round 14 P1-6: the growth cap must never pull the target BELOW the
                    // configured floor (SetTargetMs can raise m_minTarget above m_max/2).
                    m_target = std::min(m_target + m_sampleRate / 50, std::max(m_minTarget, m_max / 2));
                    m_calmSinceNs = NowNs();
                }
                break;
            }
            m_started = true;
            std::memcpy(out + i * ch, &m_data[m_read * ch], sizeof(int16_t) * ch);
            real++;
            bool advance = true;
            if (i % 100 == 50) {
                if (m_size > size_t(m_target) * 3 / 2 && m_size > 1) {
                    m_read = (m_read + 1) % capacity;  // skip one
                    m_size--;
                } else if (m_size < size_t(m_target) / 2) {
                    advance = false;  // hold one
                }
            }
            if (advance) {
                m_read = (m_read + 1) % capacity;
                m_size--;
            }
        }
        if (m_underrunFade && (cutAt < nFrames || fadeInAtEntry > 0)) {
            ApplyUnderrunFade(out, nFrames, ch, real, cutAt, fadeInAtEntry, targetAtEntry, m_sampleRate, m_fadeInLeft,
                          m_fadeInTotal);
        }
        return real;
    }

    // Smooth fractional-rate drift correction.
    //
    // The legacy path corrects in 1 % steps and only once the fill has left the
    // [0.5, 1.5] x target band, which on a real link (tens of ppm of crystal mismatch)
    // means: nothing for 45-180 s, then 480 one-sample discontinuities per second until
    // the excess drains - an audible ticking burst. Here the rate is corrected
    // continuously: a proportional target ratio inside +-0.5 % (8.6 cents, below the
    // pitch JND on game/voice audio), reached in 50 ms so the change is a glide and not
    // a step, and applied as a fractional read position with a 4-point Catmull-Rom
    // interpolation so there is no sample-boundary discontinuity at all.
    //
    // Inside the dead band the ratio stays exactly 1.0 and the phase exactly 0.0, and
    // the frame is a plain memcpy: an idle buffer is bit-for-bit the old path.
    constexpr double kMaxSlew = 0.005;  // +-0.5 % (+-8.6 cents)
    constexpr double kRampSec = 0.05;   // 50 ms for a full 0 -> kMaxSlew swing
    const int minDeadband = std::max(1, m_sampleRate / 500);            // 2 ms
    const int maxDeadband = std::max(minDeadband, m_sampleRate / 100);  // 10 ms
    const int deadband = (m_target > 0) ? std::clamp(m_target / 6, minDeadband, maxDeadband) : 0;
    m_driftErrFrames = int32_t(int64_t(m_size) - int64_t(m_target));
    double wantedRatio = 1.0;
    if (m_target > 0 && (m_driftErrFrames > deadband || m_driftErrFrames < -deadband)) {
        const int32_t excess =
            (m_driftErrFrames > 0) ? (m_driftErrFrames - deadband) : (m_driftErrFrames + deadband);
        const double fullScale = double(std::max(deadband / 2, 1));
        const double norm = std::clamp(double(excess) / fullScale, -1.0, 1.0);
        wantedRatio = 1.0 + kMaxSlew * norm;  // > 1 drains a full buffer faster
    }
    const double maxRatioStep = (m_sampleRate > 0) ? (kMaxSlew / (double(m_sampleRate) * kRampSec)) : kMaxSlew;

    int real = 0;
    for (size_t i = 0; i < nFrames; i++) {
        if (m_size == 0) {
            cutAt = i;
            ++m_underruns;
            std::memset(out + i * ch, 0, sizeof(int16_t) * (nFrames - i) * ch);
            m_priming = true;
            m_driftPhase = 0.0;
            m_driftRatio = 1.0;
            m_driftErrFrames = 0;
            std::memset(m_driftPrev, 0, sizeof(m_driftPrev));
            m_driftHasPrev = false;
            // Audio arrived too late for this buffer: hold more from now on.
            if (m_started) {
                // Round 14 P1-6: see the legacy path - the cap must not drop below the floor.
                m_target = std::min(m_target + m_sampleRate / 50, std::max(m_minTarget, m_max / 2));
                m_calmSinceNs = NowNs();
            }
            break;
        }
        m_started = true;
        const double diff = wantedRatio - m_driftRatio;
        if (diff > maxRatioStep) {
            m_driftRatio += maxRatioStep;
        } else if (diff < -maxRatioStep) {
            m_driftRatio -= maxRatioStep;
        } else {
            m_driftRatio = wantedRatio;
        }
        m_driftRatio = std::clamp(m_driftRatio, 1.0 - kMaxSlew, 1.0 + kMaxSlew);

        if (m_driftRatio == 1.0 && m_driftPhase == 0.0) {
            const int16_t* cur = &m_data[m_read * ch];
            std::memcpy(out + i * ch, cur, sizeof(int16_t) * ch);
            if (ch <= size_t(8)) {
                std::memcpy(m_driftPrev, cur, sizeof(int16_t) * ch);
                m_driftHasPrev = true;
            }
            m_read = (m_read + 1) % capacity;
            m_size--;
            real++;
            continue;
        }

        if (m_size >= 4 && ch <= size_t(8)) {
            const int16_t* p1 = &m_data[m_read * ch];
            const int16_t* p2 = &m_data[((m_read + 1) % capacity) * ch];
            const int16_t* p3 = &m_data[((m_read + 2) % capacity) * ch];
            const double t = m_driftPhase;
            for (size_t c = 0; c < ch; c++) {
                const double y0 = double(m_driftHasPrev ? m_driftPrev[c] : p1[c]);
                const double y1 = double(p1[c]);
                const double y2 = double(p2[c]);
                const double y3 = double(p3[c]);
                const double a0 = -0.5 * y0 + 1.5 * y1 - 1.5 * y2 + 0.5 * y3;
                const double a1 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
                const double a2 = -0.5 * y0 + 0.5 * y2;
                const double val = ((a0 * t + a1) * t + a2) * t + y1;
                const double clamped = std::clamp(val, -32768.0, 32767.0);
                out[i * ch + c] = int16_t(clamped >= 0.0 ? clamped + 0.5 : clamped - 0.5);
            }
        } else {
            std::memcpy(out + i * ch, &m_data[m_read * ch], sizeof(int16_t) * ch);
        }
        real++;

        m_driftPhase += m_driftRatio;
        while (m_driftPhase >= 1.0) {
            m_driftPhase -= 1.0;
            if (ch <= size_t(8)) {
                std::memcpy(m_driftPrev, &m_data[m_read * ch], sizeof(int16_t) * ch);
                m_driftHasPrev = true;
            }
            m_read = (m_read + 1) % capacity;
            m_size--;
            if (m_size == 0) {
                m_driftPhase = 0.0;
                break;
            }
        }
        if (m_driftPhase < 1e-12) m_driftPhase = 0.0;
    }
    if (m_underrunFade && (cutAt < nFrames || fadeInAtEntry > 0)) {
        ApplyUnderrunFade(out, nFrames, ch, real, cutAt, fadeInAtEntry, targetAtEntry, m_sampleRate, m_fadeInLeft,
                          m_fadeInTotal);
    }
    return real;
}

}  // namespace rc
