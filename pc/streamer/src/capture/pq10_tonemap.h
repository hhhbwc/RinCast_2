// Scalar reference of the psPq shader math (P3-2 D1): desktop HDR frames delivered as
// DXGI_FORMAT_R10G10B10A2_UNORM carry BT.2020 primaries with the ST.2084 (PQ) transfer.
// Pipeline: PQ -> linear nits -> BT.2020-to-BT.709 -> normalize by the Windows HDR SDR
// white level -> shared knee 0.8 / 0.2 shoulder roll-off -> sRGB OETF, matching the
// FP16 scRGB path (psHdr) tonemapper and encode/color_convert.cpp ToSdrSrgb.
// Unit-tested in rincast-streamer-tests; keep in sync with gpu.cpp psPq.
#pragma once

#include <algorithm>
#include <cmath>

namespace rcs {

struct Pq10Rgb {
    float r = 0.f, g = 0.f, b = 0.f;
};

// ST.2084 OETF: linear luminance in nits -> PQ signal in [0, 1] (test helper).
inline float Pq10NitsToPq(float nits) {
    if (!(nits > 0.0f)) return 0.0f;
    constexpr float kM1 = 0.1593017578125f;  // 2610 / 16384
    constexpr float kM2 = 78.84375f;         // 2523 / 4096 * 128
    constexpr float kC1 = 0.8359375f;        // 3424 / 4096
    constexpr float kC2 = 18.8515625f;       // 2413 / 4096 * 32
    constexpr float kC3 = 18.6875f;          // 2392 / 4096 * 32
    const float y = std::clamp(nits, 0.0f, 10000.0f) / 10000.0f;
    const float ym = std::pow(y, kM1);
    return std::pow((kC1 + kC2 * ym) / (1.0f + kC3 * ym), kM2);
}

// ST.2084 inverse EOTF: PQ signal in [0, 1] -> linear luminance in nits.
inline float Pq10PqToNits(float signal) {
    if (!(signal > 0.0f)) return 0.0f;
    constexpr float kM1 = 0.1593017578125f;  // 2610 / 16384
    constexpr float kM2 = 78.84375f;         // 2523 / 4096 * 128
    constexpr float kC1 = 0.8359375f;        // 3424 / 4096
    constexpr float kC2 = 18.8515625f;       // 2413 / 4096 * 32
    constexpr float kC3 = 18.6875f;          // 2392 / 4096 * 32
    const float p = std::pow(std::clamp(signal, 0.0f, 1.0f), 1.0f / kM2);
    const float num = std::max(p - kC1, 0.0f);
    const float den = std::max(kC2 - kC3 * p, 1e-6f);
    return num > 0.0f ? std::pow(num / den, 1.0f / kM1) * 10000.0f : 0.0f;
}

// Shared tail of psHdr / psPq: normalize linear nits by Windows SDR white level
// (sdrWhiteLevel is a multiple of 80 nits, clamped to [1.0, 12.5] = [80, 1000] nits),
// apply the knee 0.8 / 0.2 shoulder roll-off (identical to gpu.cpp ApplySdrShoulder and
// color_convert.cpp ToSdrSrgb), then encode with the sRGB OETF. The plain Reinhard
// 1/(1+rgb) used to collapse a 1.0 SDR white to a 0.5 linear gray.
inline float HdrNormalizeTonemapToSrgb(float linearNits, float sdrWhiteLevel) {
    if (!std::isfinite(linearNits) || linearNits <= 0.0f) return 0.0f;
    const float white = std::clamp(std::isfinite(sdrWhiteLevel) ? sdrWhiteLevel : 1.0f, 1.0f, 12.5f);
    float rgb = std::min(linearNits / (80.0f * white), 65504.0f);
    rgb = std::max(rgb, 0.0f);
    const float d = std::max(rgb - 0.8f, 0.0f);
    const float shoulder = 0.8f + (0.2f * d) / (0.2f + d);
    rgb = rgb < 0.8f ? rgb : shoulder;
    const float lo = rgb * 12.92f;
    const float hi = 1.055f * std::pow(std::max(rgb, 1e-6f), 1.0f / 2.4f) - 0.055f;
    return std::clamp(rgb >= 0.0031308f ? hi : lo, 0.0f, 1.0f);
}

// Full PQ10 -> SDR sRGB path (per primary through the 2020->709 matrix).
inline Pq10Rgb Pq10ToSdrSrgb(const Pq10Rgb& in, float sdrWhiteLevel) {
    const auto safe = [](float v) { return (std::isnan(v) || v <= 0.0f) ? 0.0f : std::min(v, 1.0f); };
    Pq10Rgb pq{safe(in.r), safe(in.g), safe(in.b)};
    // BT.2020 -> BT.709 linear RGB matrix (D65 white point, rows sum to 1.0).
    const float y[3] = {Pq10PqToNits(pq.r), Pq10PqToNits(pq.g), Pq10PqToNits(pq.b)};
    const float lin[3] = {
        1.6604910f * y[0] - 0.5876411f * y[1] - 0.0728499f * y[2],
        -0.1245505f * y[0] + 1.1328999f * y[1] - 0.0083494f * y[2],
        -0.0181508f * y[0] - 0.1005789f * y[1] + 1.1187297f * y[2],
    };
    return {HdrNormalizeTonemapToSrgb(lin[0], sdrWhiteLevel),
            HdrNormalizeTonemapToSrgb(lin[1], sdrWhiteLevel),
            HdrNormalizeTonemapToSrgb(lin[2], sdrWhiteLevel)};
}

}  // namespace rcs
