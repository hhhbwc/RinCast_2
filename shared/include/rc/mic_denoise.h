#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rc {

// Decision-directed (Ephraim-Malah) Wiener spectral noise suppressor for 48 kHz mono
// microphone audio. Processes 480-sample (10 ms) frames via two 240-sample (5 ms) hops
// with 50% overlap-add using a 480-sample sqrt-Hann window and a 512-point radix-2 FFT.
//
// Properties:
// - Header-only, no heap allocation, no exceptions, no locks, fixed-size arrays only.
// - Fully deterministic: identical input yields bit-identical output.
// - Frequency-dependent per-bin gain floor (lower at low/high noise bands, higher in 1-4 kHz).
// - Asymmetric gain smoothing (fast release on speech onset, slow attack on speech offset).
// - Per-hop/per-frame global gain clamp guarantees effective spectral gain never exceeds 1.0.
class MicDenoiseDd {
   public:
    static constexpr int kFftSize = 512;
    static constexpr int kWinSize = 480;
    static constexpr int kHopSize = 240;
    static constexpr int kNumBins = kFftSize / 2 + 1;  // 257

    MicDenoiseDd() { Reset(); }

    void Reset() {
        m_prevIn.fill(0.f);
        m_olaTail.fill(0.f);
        m_noisePsd.fill(0.f);
        m_prevCleanPower.fill(0.f);
        m_gain.fill(1.f);
        m_initialized = false;
        m_lastMeanGainDb = 0.f;
        m_lastSpeechProb = 0.f;
    }

    // Processes one 480-sample (10 ms @ 48 kHz) mono float frame in place.
    void Process(float* frame480) {
        if (!frame480) return;

        const auto& win = SqrtHann480();
        const auto& floorTable = GainFloorTable();

        float re[kFftSize];
        float im[kFftSize];
        float binPower[kNumBins];
        float sortedPower[kNumBins];
        float hopGain[kNumBins];

        float sumMeanGain = 0.f;
        float sumSpeechProb = 0.f;

        for (int hop = 0; hop < 2; ++hop) {
            float* cur = frame480 + hop * kHopSize;
            float savedCur[kHopSize];
            for (int i = 0; i < kHopSize; ++i) {
                const float s = cur[i];
                savedCur[i] = std::isfinite(s) ? std::clamp(s, -1e9f, 1e9f) : 0.f;
            }

            for (int i = 0; i < kHopSize; ++i) {
                re[i] = m_prevIn[static_cast<std::size_t>(i)] * win[static_cast<std::size_t>(i)];
                re[i + kHopSize] = savedCur[i] * win[static_cast<std::size_t>(i + kHopSize)];
            }
            for (int i = kWinSize; i < kFftSize; ++i) {
                re[i] = 0.f;
            }
            std::memset(im, 0, sizeof(im));

            Fft512(re, im, false);

            // Compute per-bin power in double precision to avoid float overflow on extreme inputs.
            float maxPower = 0.f;
            for (int k = 0; k < kNumBins; ++k) {
                const double r = static_cast<double>(re[k]);
                const double q = static_cast<double>(im[k]);
                const double p = r * r + q * q;
                const float pf = (std::isfinite(p) && p > 0.0)
                                     ? static_cast<float>(std::min(p, 1e30))
                                     : 0.f;
                binPower[k] = pf;
                sortedPower[k] = pf;
                if (pf > maxPower) maxPower = pf;
            }

            // Compute median bin power for tone-safe noise initialization.
            // For exponential bin power in white noise, mean = median / ln(2) ~= 1.4427 * median.
            float medianPower = 0.f;
            if (maxPower > 1e-18f) {
                std::nth_element(sortedPower, sortedPower + kNumBins / 2, sortedPower + kNumBins);
                medianPower = sortedPower[kNumBins / 2];
            }
            const float seedNoise = medianPower * 1.4427f;

            // Ephraim-Malah decision-directed parameters.
            constexpr float kDdAlpha = 0.98f;
            constexpr float kEps = 1e-12f;
            // Asymmetric gain smoothing:
            // - Fast release (gain increasing on speech onset): preserves consonant attacks.
            // - Slow attack (gain decreasing on speech offset): damps musical noise and word tails.
            constexpr float kSmoothRelease = 0.25f;  // prev weight when rawGain > prevGain
            constexpr float kSmoothAttack = 0.80f;   // prev weight when rawGain <= prevGain
            constexpr float kMaxGain = 1.0f;

            // Speech band for diagnostic probability estimate: ~300 Hz .. 4000 Hz (bins 3..43).
            constexpr int kSpeechBinLo = 3;
            constexpr int kSpeechBinHi = 43;
            float speechXiSum = 0.f;
            int speechBinCount = 0;
            float maxHopGain = 0.f;

            for (int k = 0; k < kNumBins; ++k) {
                const std::size_t idx = static_cast<std::size_t>(k);
                const float power = binPower[k];
                const float gFloor = floorTable[idx];

                // Unbiased noise PSD estimation (speech-presence-probability-free):
                // - Tone-safe initialization from frame median power.
                // - Balanced exponential update for noise-like bins (power < 4 * noise) so
                //   stationary noise converges near the true mean PSD rather than underestimating it.
                // - Speech-like bins (power >= 4 * noise) freeze noise tracking to protect speech.
                if (!m_initialized) {
                    if (maxPower > 1e-18f) {
                        const float initVal = (seedNoise > 1e-18f) ? std::min(power, seedNoise * 2.0f) : power;
                        m_noisePsd[idx] = std::max(initVal, seedNoise * 0.5f);
                        m_prevCleanPower[idx] = 0.f;
                        m_gain[idx] = 1.0f;
                    } else {
                        m_noisePsd[idx] = 0.f;
                        m_prevCleanPower[idx] = 0.f;
                        m_gain[idx] = gFloor;
                    }
                } else {
                    float noise = m_noisePsd[idx];
                    if (noise <= 1e-18f && power > 1e-18f) {
                        const float initVal = (seedNoise > 1e-18f) ? std::min(power, seedNoise * 2.0f) : power;
                        noise = std::max(initVal, seedNoise * 0.5f);
                    } else if (power < noise) {
                        // Slightly slower downward step than upward step compensates for
                        // upper truncation at 4 * noise on exponentially distributed noise bins.
                        noise = noise * 0.96f + power * 0.04f;
                    } else if (power < noise * 4.0f) {
                        noise = noise * 0.95f + power * 0.05f;
                    }
                    m_noisePsd[idx] = noise;
                }

                // A-posteriori SNR: gamma(k) = |Y(k)|^2 / N(k)
                const float noiseDenom = m_noisePsd[idx] + kEps;
                const float gamma = std::clamp(power / noiseDenom, 0.f, 1e6f);

                // Decision-directed a-priori SNR (Ephraim-Malah):
                // xi(k) = alpha * (|X_hat_prev(k)|^2 / N(k)) + (1 - alpha) * max(gamma(k) - 1, 0)
                const float prevSnr = std::clamp(m_prevCleanPower[idx] / noiseDenom, 0.f, 1e6f);
                const float instSnr = std::max(gamma - 1.0f, 0.f);
                const float xi = std::clamp(kDdAlpha * prevSnr + (1.0f - kDdAlpha) * instSnr, 0.f, 1e6f);

                // Wiener gain rule: G(k) = xi(k) / (1 + xi(k)), clamped to [gFloor(k), 1.0].
                const float wienerGain = (power > 1e-18f) ? (xi / (1.0f + xi)) : gFloor;
                const float rawGain = std::clamp(wienerGain, gFloor, kMaxGain);

                // Asymmetric temporal smoothing.
                const float prevGain = m_gain[idx];
                const float alphaSmooth = (rawGain > prevGain) ? kSmoothRelease : kSmoothAttack;
                float g = prevGain * alphaSmooth + rawGain * (1.0f - alphaSmooth);
                if (!std::isfinite(g)) g = gFloor;
                g = std::clamp(g, gFloor, kMaxGain);

                hopGain[k] = g;
                if (g > maxHopGain) maxHopGain = g;

                if (k >= kSpeechBinLo && k <= kSpeechBinHi) {
                    speechXiSum += xi;
                    ++speechBinCount;
                }
            }

            // Per-frame/per-hop global gain clamp: guarantees gain never exceeds 1.0.
            const float globalScale = (maxHopGain > kMaxGain) ? (kMaxGain / maxHopGain) : 1.0f;
            float hopGainSum = 0.f;
            for (int k = 0; k < kNumBins; ++k) {
                const std::size_t idx = static_cast<std::size_t>(k);
                const float g = std::min(hopGain[k] * globalScale, kMaxGain);
                m_gain[idx] = g;
                m_prevCleanPower[idx] = g * g * binPower[k];
                hopGainSum += g;

                // Apply real symmetric gain to FFT bin and its conjugate mirror.
                re[k] *= g;
                im[k] *= g;
                if (k > 0 && k < kFftSize / 2) {
                    const int mirror = kFftSize - k;
                    re[mirror] *= g;
                    im[mirror] *= g;
                }
            }

            if (maxPower > 1e-18f) {
                m_initialized = true;
            }

            Fft512(re, im, true);

            for (int i = 0; i < kHopSize; ++i) {
                const float outSample = m_olaTail[static_cast<std::size_t>(i)] +
                                        re[i] * win[static_cast<std::size_t>(i)];
                cur[i] = std::isfinite(outSample) ? outSample : 0.f;
                const float tailSample = re[i + kHopSize] * win[static_cast<std::size_t>(i + kHopSize)];
                m_olaTail[static_cast<std::size_t>(i)] = std::isfinite(tailSample) ? tailSample : 0.f;
                m_prevIn[static_cast<std::size_t>(i)] = savedCur[i];
            }

            const float hopMeanGain = hopGainSum / static_cast<float>(kNumBins);
            sumMeanGain += hopMeanGain;

            const float meanSpeechXi =
                (speechBinCount > 0) ? (speechXiSum / static_cast<float>(speechBinCount)) : 0.f;
            const float hopSpeechProb = std::clamp(meanSpeechXi / (1.0f + meanSpeechXi), 0.f, 1.f);
            sumSpeechProb += hopSpeechProb;
        }

        const float frameMeanGain = std::clamp(sumMeanGain * 0.5f, 1e-6f, 1.0f);
        m_lastMeanGainDb = 20.0f * std::log10(frameMeanGain);
        m_lastSpeechProb = std::clamp(sumSpeechProb * 0.5f, 0.f, 1.f);
    }

    // Read-only diagnostics for logcat / telemetry.
    float LastMeanGainDb() const { return m_lastMeanGainDb; }
    float LastSpeechProb() const { return m_lastSpeechProb; }

   private:
    static const std::array<float, kWinSize>& SqrtHann480() {
        static const std::array<float, kWinSize> w = [] {
            std::array<float, kWinSize> out{};
            constexpr double kPi = 3.14159265358979323846;
            for (int n = 0; n < kWinSize; ++n) {
                out[static_cast<std::size_t>(n)] =
                    static_cast<float>(std::sin(kPi * (static_cast<double>(n) + 0.5) / static_cast<double>(kWinSize)));
            }
            return out;
        }();
        return w;
    }

    // Frequency-dependent gain floor at 48 kHz (93.75 Hz per bin):
    // - < 300 Hz:        0.03 (~ -30.5 dB) where fan rumble and low-frequency noise dominate
    // - 300 .. 1000 Hz:  linear ramp 0.03 -> 0.08
    // - 1000 .. 4000 Hz: 0.08 (~ -21.9 dB) where speech intelligibility and consonants live
    // - 4000 .. 8000 Hz: linear ramp 0.08 -> 0.04
    // - > 8000 Hz:       0.04 (~ -28.0 dB) to suppress high-frequency hiss
    static const std::array<float, kNumBins>& GainFloorTable() {
        static const std::array<float, kNumBins> table = [] {
            std::array<float, kNumBins> out{};
            constexpr float kBinHz = 48000.0f / static_cast<float>(kFftSize);
            constexpr float kLowFloor = 0.03f;
            constexpr float kMidFloor = 0.08f;
            constexpr float kHighFloor = 0.04f;
            for (int k = 0; k < kNumBins; ++k) {
                const float hz = static_cast<float>(k) * kBinHz;
                float f = kLowFloor;
                if (hz < 300.0f) {
                    f = kLowFloor;
                } else if (hz < 1000.0f) {
                    const float t = (hz - 300.0f) / 700.0f;
                    f = kLowFloor + (kMidFloor - kLowFloor) * t;
                } else if (hz <= 4000.0f) {
                    f = kMidFloor;
                } else if (hz < 8000.0f) {
                    const float t = (hz - 4000.0f) / 4000.0f;
                    f = kMidFloor + (kHighFloor - kMidFloor) * t;
                } else {
                    f = kHighFloor;
                }
                out[static_cast<std::size_t>(k)] = f;
            }
            return out;
        }();
        return table;
    }

    static void Fft512(float* re, float* im, bool inverse) {
        int j = 0;
        for (int i = 1; i < kFftSize; ++i) {
            int bit = kFftSize >> 1;
            while ((j & bit) != 0) {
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
        for (int len = 2; len <= kFftSize; len <<= 1) {
            const double ang = (inverse ? 2.0 : -2.0) * kPi / static_cast<double>(len);
            const float wlenRe = static_cast<float>(std::cos(ang));
            const float wlenIm = static_cast<float>(std::sin(ang));
            const int half = len >> 1;
            for (int i = 0; i < kFftSize; i += len) {
                float wRe = 1.0f;
                float wIm = 0.0f;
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
            constexpr float kInvN = 1.0f / static_cast<float>(kFftSize);
            for (int i = 0; i < kFftSize; ++i) {
                re[i] *= kInvN;
                im[i] *= kInvN;
            }
        }
    }

    std::array<float, kHopSize> m_prevIn{};
    std::array<float, kHopSize> m_olaTail{};
    std::array<float, kNumBins> m_noisePsd{};
    std::array<float, kNumBins> m_prevCleanPower{};
    std::array<float, kNumBins> m_gain{};
    bool m_initialized = false;
    float m_lastMeanGainDb = 0.f;
    float m_lastSpeechProb = 0.f;
};

}  // namespace rc

