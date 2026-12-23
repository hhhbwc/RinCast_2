#pragma once

struct DenoiseState;

namespace rc {

// Thin RAII wrapper around RNNoise (xiph/rnnoise, BSD-3-Clause) for the headset mic
// pipeline: 48 kHz mono, 480 samples (10 ms) per frame, normalized [-1, 1] float I/O.
//
// - State is allocated once in the constructor; ProcessFrame does no heap allocation,
//   locking or logging, so it is safe on the audio worker thread.
// - RNNoise works in int16-scale float with 50% overlap analysis/synthesis (960-sample
//   windows, 480-sample hop) and a one-frame delayed spectrum, giving TWO frames (20 ms)
//   of algorithmic latency: the first two output frames are zeros and output frame k
//   carries input frame k-2. The dry path is delayed by the same two frames so wet/dry
//   blending stays time-aligned (delaying dry by only one frame misaligns the paths by
//   10 ms and comb-filters every partial-strength setting).
// - mix in [0, 1]: 0 = dry (delayed by kDelayFrames), 1 = full RNNoise output; values in
//   between blend the two paths so the UI's 0-100% noise-suppression strength remains
//   meaningful.
class RnNoiseDenoiser {
   public:
    static constexpr int kFrameSamples = 480;  // 10 ms @ 48 kHz
    static constexpr int kDelayFrames = 2;     // measured RNNoise latency, 2 frames = 20 ms

    RnNoiseDenoiser();
    ~RnNoiseDenoiser();
    RnNoiseDenoiser(const RnNoiseDenoiser&) = delete;
    RnNoiseDenoiser& operator=(const RnNoiseDenoiser&) = delete;

    bool Ready() const { return m_state != nullptr; }
    // Clears the RNN state, overlap buffers and the dry delay line.
    void Reset();
    // Processes one kFrameSamples mono frame in place.
    // Returns RNNoise's voice-activity probability in [0, 1] (0 when unavailable).
    float ProcessFrame(float* frame, float mix);

   private:
    DenoiseState* m_state = nullptr;
    float m_dry[kDelayFrames][kFrameSamples] = {};
};

}  // namespace rc
