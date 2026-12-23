#include "rc/rnnoise_denoise.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "rnnoise.h"

namespace rc {

RnNoiseDenoiser::RnNoiseDenoiser() {
    // The model is compiled for 48 kHz / 10 ms frames (480 samples). Refuse to allocate
    // state if a build ever disagrees, so the caller's frame size is never mis-fed.
    if (rnnoise_get_frame_size() == kFrameSamples) m_state = rnnoise_create(nullptr);
}

RnNoiseDenoiser::~RnNoiseDenoiser() {
    if (m_state) rnnoise_destroy(m_state);
}

void RnNoiseDenoiser::Reset() {
    // rnnoise_init re-initialises the recurrent state and overlap buffers in place.
    if (m_state) rnnoise_init(m_state, nullptr);
    std::fill(&m_dry[0][0], &m_dry[0][0] + kDelayFrames * kFrameSamples, 0.f);
}

float RnNoiseDenoiser::ProcessFrame(float* frame, float mix) {
    if (!frame) return 0.f;
    if (!m_state) return 0.f;  // identity, without the dry delay
    const float wetMix = std::isfinite(mix) ? std::clamp(mix, 0.f, 1.f) : 1.f;
    const float dryMix = 1.f - wetMix;
    alignas(16) float in[kFrameSamples];
    alignas(16) float raw[kFrameSamples];
    alignas(16) float out[kFrameSamples];
    for (int i = 0; i < kFrameSamples; ++i) {
        const float s = frame[i];
        raw[i] = std::isfinite(s) ? s : 0.f;
        in[i] = std::clamp(raw[i], -1.f, 1.f) * 32768.f;
    }
    const float vad = rnnoise_process_frame(m_state, out, in);
    for (int i = 0; i < kFrameSamples; ++i) {
        // Delay the dry frame by kDelayFrames to match RNNoise's algorithmic latency.
        const float dry = m_dry[0][i];
        for (int d = 0; d + 1 < kDelayFrames; ++d) m_dry[d][i] = m_dry[d + 1][i];
        m_dry[kDelayFrames - 1][i] = raw[i];
        const float wet =
            std::isfinite(out[i]) ? std::clamp(out[i] * (1.f / 32768.f), -4.f, 4.f) : 0.f;
        frame[i] = wet * wetMix + dry * dryMix;
    }
    return std::isfinite(vad) ? std::clamp(vad, 0.f, 1.f) : 0.f;
}

}  // namespace rc
