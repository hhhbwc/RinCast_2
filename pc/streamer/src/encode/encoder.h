// Hardware video encoder abstraction (NVENC, AMF, Media Foundation; FFmpeg on Linux, VideoToolbox
// on macOS).
#pragma once

#ifdef _WIN32
#include <d3d11_4.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "../util.h"
#include "rc/protocol.h"
#include "rc/stream_profile.h"

namespace rcs {

struct EncoderConfig {
    rc::VideoCodec codec = rc::VideoCodec::HEVC;
    uint32_t width = 0;
    uint32_t height = 0;
    float fps = 72;  // ROUND18 L4 default (was 90)
    uint32_t bitrateKbps = 100000;
    bool tenBit = false;
    // Desktop content: favour sharpness (more bits for I-frames, slower preset).
    bool desktop = false;
#ifdef _WIN32
    DXGI_FORMAT inputFormat = DXGI_FORMAT_B8G8R8A8_UNORM;  // or R8G8B8A8_UNORM
#endif
    // VR: spend fewer bits towards the lens edges, where the Quest's optics blur the
    // image anyway (needs SetFoveation; NVENC only).
    bool foveated = false;
    // Use every NVENC engine for one frame on GPUs that have more than one (HEVC/AV1).
    bool splitFrame = true;
    // Number of horizontal slices per frame (1 = single slice; 4 = parallel decode).
    int sliceCount = 1;
    // More bits for flat areas (skies, walls), where blocking shows first; fewer for busy
    // detail that hides it. NVENC and AMF.
    bool adaptiveQuant = true;
    // A quick first pass over the frame before the real one, so rate control knows where
    // the detail is. Costs encode time. NVENC and AMF.
    bool twoPass = false;
    // What to favour: latency / balanced / picture quality. Decides the encoder's
    // spending policy (capped VBR) and, on the sender side, the queue budget.
    rc::StreamProfile profile = rc::StreamProfile::Balanced;
    // CBR is kept only for A/B benchmarks and as a fallback when the driver says
    // it has no VBR. Production uses capped VBR, where bitrateKbps is a ceiling.
    bool cappedVbr = true;
    // L17 fill mode: opt-in frame-rate-rung follow-down (floor 45). Default off:
    // the frozen D-034 rate plan runs unchanged. See rc/fps_ladder.h.
    bool fillMode = false;
    // Device tune (rc/device_tune.h): bits one frame may carry (KB) before the headset's
    // decode leaves its per-frame budget. 0 = no cap (the behaviour before r15). Applied
    // by the rate plan as maxBitrate <= maxFrameKb * 8 * rungFps; NVENC only.
    uint32_t maxFrameKb = 0;
    // QP floor: -1 = take the profile's value, 0 = off, >0 = override. This is
    // what makes a still picture cheap without starving a complex one.
    int vbrMinQp = -1;
    // Bench-only overrides: 0 = the built-in choice (VR = P1 + ultra-low-latency,
    // desktop = P4 + low-latency), so the streaming paths always stay 0 and behave
    // exactly as before. 1..7 = NVENC preset P1..P7 (slower = better quality);
    // tuning 1 = low latency, 2 = high quality. encode-bench sets these to price a
    // slower preset against the frame budget; production code never does.
    int preset = 0;
    int tuning = 0;
    // 0 = use the profile's value. Lets the benchmark answer "what if the average
    // target stayed at the ceiling and only the QP floor did the saving?".
    uint32_t vbrAveragePercent = 0;
};

enum class EncodePicType : uint8_t {
    Unknown = 0,
    IDR = 1,
    I = 2,
    P = 3,
    B = 4,
    BI = 5,
    Skip = 6,
};

inline const char* EncodePicTypeName(uint8_t picType) {
    switch (static_cast<EncodePicType>(picType)) {
        case EncodePicType::IDR: return "IDR";
        case EncodePicType::I: return "I";
        case EncodePicType::P: return "P";
        case EncodePicType::B: return "B";
        case EncodePicType::BI: return "BI";
        case EncodePicType::Skip: return "SKIP";
        default: return "UNK";
    }
}

struct EncodedFrame {
    std::vector<uint8_t> data;
    bool keyframe = false;
    uint64_t timestamp = 0;  // encoder-side id, for InvalidateAfter
    // P0-5: per-stage encode timing (us) and slot/picture-type diagnostics.
    // Default zero-initialized so non-NVENC backends (AMF/MF) require no changes.
    uint32_t mapUs = 0;
    uint32_t submitUs = 0;
    uint32_t lockUs = 0;
    uint32_t otherUs = 0;
    uint8_t inputBufferIndex = 0;
    uint8_t outputBufferIndex = 0;
    uint8_t picType = 0;
};

inline uint32_t PackDiagSlotPic(uint8_t inputBufferIndex, uint8_t outputBufferIndex, uint8_t picType) {
    return uint32_t(inputBufferIndex) | (uint32_t(outputBufferIndex) << 8) | (uint32_t(picType) << 16);
}

inline uint8_t UnpackDiagInputSlot(uint32_t packed) { return uint8_t(packed & 0xFFu); }
inline uint8_t UnpackDiagOutputSlot(uint32_t packed) { return uint8_t((packed >> 8) & 0xFFu); }
inline uint8_t UnpackDiagPicType(uint32_t packed) { return uint8_t((packed >> 16) & 0xFFu); }

// P0-5 (§3.3): 7-frame rolling median for m_encodeAvgNs. Breakdown point is 3 frames,
// so a 1-in-4 periodic spike (25% contamination, up to 2 spikes per 7-frame window) plus
// an isolated huge outlier produces 0 ms steady-state bias, while genuine sustained GPU
// overload tracks within 4 frames (~89 ms at 45 fps).
class EncodeAvgEstimator {
   public:
    static constexpr size_t kWindow = 7;

    int64_t Observe(int64_t encodeNs) {
        const int64_t clamped = encodeNs > 0 ? encodeNs : 0;
        m_samples[m_cursor] = clamped;
        m_cursor = (m_cursor + 1) % kWindow;
        if (m_count < kWindow) ++m_count;
        std::array<int64_t, kWindow> sorted{};
        for (size_t i = 0; i < m_count; ++i) sorted[i] = m_samples[i];
        std::sort(sorted.begin(), sorted.begin() + m_count);
        if ((m_count & 1u) != 0) {
            m_estimateNs = sorted[m_count / 2];
        } else {
            const int64_t lo = sorted[m_count / 2 - 1];
            const int64_t hi = sorted[m_count / 2];
            m_estimateNs = lo + (hi - lo) / 2;
        }
        return m_estimateNs;
    }

    int64_t EstimateNs() const { return m_estimateNs; }

    void Reset() {
        m_samples.fill(0);
        m_count = 0;
        m_cursor = 0;
        m_estimateNs = 0;
    }

   private:
    std::array<int64_t, kWindow> m_samples{};
    size_t m_count = 0;
    size_t m_cursor = 0;
    int64_t m_estimateNs = 0;
};

struct SlowFrameDiagSample {
    uint32_t seq = 0;
    double encodeMs = 0.0;
    uint32_t mapUs = 0;
    uint32_t submitUs = 0;
    uint32_t lockUs = 0;
    uint32_t otherUs = 0;
    uint8_t inputBufferIndex = 0;
    uint8_t outputBufferIndex = 0;
    uint8_t picType = 0;
};

// Formats the sparse slow-frames diagnostic line: keeps the leading
// "slow-frames seq=... enc=... ms" prefix byte-for-byte compatible and appends
// stage breakdown + slot/picType for up to the 3 slowest frames.
inline std::string FormatSlowFramesDiag(std::vector<SlowFrameDiagSample> frames, size_t maxFrames = 8,
                                        size_t maxBreakdown = 3) {
    if (frames.empty()) return {};
    std::stable_sort(frames.begin(), frames.end(),
                     [](const SlowFrameDiagSample& a, const SlowFrameDiagSample& b) {
                         return a.encodeMs > b.encodeMs;
                     });
    if (maxFrames > 0 && frames.size() > maxFrames) frames.resize(maxFrames);
    std::string seqs;
    std::string encs;
    char part[160];
    for (const auto& f : frames) {
        std::snprintf(part, sizeof(part), "%s%u", seqs.empty() ? "" : ",", f.seq);
        seqs += part;
        std::snprintf(part, sizeof(part), "%s%.1f", encs.empty() ? "" : ",", f.encodeMs);
        encs += part;
    }
    std::string line = "slow-frames seq=" + seqs + " enc=" + encs + " ms";
    const size_t detailCount = std::min(frames.size(), maxBreakdown);
    if (detailCount > 0) {
        line += " | top3=[";
        for (size_t i = 0; i < detailCount; ++i) {
            const auto& f = frames[i];
            std::snprintf(part, sizeof(part), "%s%u:map=%u/sub=%u/lock=%u/oth=%uus in=%u out=%u pic=%s",
                          i == 0 ? "" : "; ", f.seq, f.mapUs, f.submitUs, f.lockUs, f.otherUs,
                          unsigned(f.inputBufferIndex), unsigned(f.outputBufferIndex),
                          EncodePicTypeName(f.picType));
            line += part;
        }
        line += "]";
    }
    return line;
}

// The numbers the Media Foundation backend writes into its codec API and media type
// (mf_encoder.cpp Init). Derived here, verbatim, so the offline config sweep
// (TASK-COMBO-SWEEP-2026-11-21 §1.8) can construct them for every switch combination
// without a device or an MFT.
struct MfEncoderParams {
    uint32_t meanBitRate = 0;   // CODECAPI_AVEncCommonMeanBitRate / MF_MT_AVG_BITRATE
    uint32_t bufferSize = 0;    // CODECAPI_AVEncCommonBufferSize (one frame at the rate; desktop 2 frames)
    uint32_t frameRateNum = 0;  // MF_MT_FRAME_RATE numerator (x1000; denominator fixed 1000)
};

inline uint32_t SafeFrameRateNum(double safeFps) {
    constexpr double kMaxU32 = double(std::numeric_limits<uint32_t>::max());
    const double scaled = safeFps * 1000.0;
    if (!std::isfinite(scaled) || scaled <= 1.0) return 1u;
    if (scaled >= kMaxU32) return std::numeric_limits<uint32_t>::max();
    return uint32_t(std::llround(scaled));
}

inline MfEncoderParams DeriveMfParams(const EncoderConfig& c) {
    MfEncoderParams p;
    // A47: clamp to 4,000,000 kbps and keep a 64-bit intermediate so an abnormal ceiling
    // cannot wrap before narrowing into the MF UINT32 rate field.
    const uint32_t clampedKbps = std::min<uint32_t>(c.bitrateKbps, 4'000'000u);
    p.meanBitRate = uint32_t(uint64_t(clampedKbps) * 1000ULL);
    // A47: CODECAPI_AVEncCommonBufferSize is BYTES per frame, not bits. The old
    // kbps*1000/fps was bits/frame -> an 8x too-large VBV buffer (8 frames instead
    // of 1, 16 in desktop mode), raising rate-control latency and burst jitter.
    // safeFps removes the fps<=0 or non-finite divide-by-zero -> inf/uint32 UB.
    const double safeFps = (std::isfinite(c.fps) && c.fps > 0.0f) ? double(c.fps) : 72.0;
    const double rawBufferBytes = double(clampedKbps) * 1000.0 / 8.0 / safeFps * (c.desktop ? 2.0 : 1.0);
    constexpr double kMaxU32 = double(std::numeric_limits<uint32_t>::max());
    if (!std::isfinite(rawBufferBytes) || rawBufferBytes >= kMaxU32) {
        p.bufferSize = std::numeric_limits<uint32_t>::max();
    } else if (rawBufferBytes <= 0.0) {
        p.bufferSize = 0u;
    } else {
        p.bufferSize = uint32_t(rawBufferBytes);
    }
    // A47: round instead of truncate, so 59.94 fps -> 59940 (was 59939), using safeFps.
    p.frameRateNum = SafeFrameRateNum(safeFps);
    return p;
}

inline bool ValidateAndSanitizeEncoderConfig(EncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1u) != 0 || (config.height & 1u) != 0) {
        return false;
    }
    if (config.codec != rc::VideoCodec::H264 && config.codec != rc::VideoCodec::HEVC &&
        config.codec != rc::VideoCodec::AV1) {
        return false;
    }
    if (!std::isfinite(config.fps) || config.fps <= 0.0f) {
        config.fps = 60.0f;
    } else if (config.fps > 1'000'000.0f) {
        config.fps = 1'000'000.0f;
    }
    config.bitrateKbps = std::min<uint32_t>(config.bitrateKbps, 4'000'000u);
    if (config.codec == rc::VideoCodec::H264) config.tenBit = false;
    if (config.sliceCount < 1) {
        config.sliceCount = 1;
    } else if (config.sliceCount > 64) {
        config.sliceCount = 64;
    }
    if (config.vbrMinQp < -1) {
        config.vbrMinQp = -1;
    } else if (config.vbrMinQp > 255) {
        config.vbrMinQp = 255;
    }
    if (config.preset < 0 || config.preset > 7) config.preset = 0;
    if (config.tuning < 0 || config.tuning > 2) config.tuning = 0;
    if (config.vbrAveragePercent > 100u) config.vbrAveragePercent = 100u;
    return true;
}

struct AmfRateParams {
    int64_t targetBps = 0;       // Average target: equals peakBps unless capped VBR + vbrAveragePercent < 100.
    int64_t peakBps = 0;         // Hard bitrate ceiling (equals targetBps in CBR).
    int64_t vbvBufferBytes = 0;  // Stores BITS (matches AMF VBV_BUFFER_SIZE); kept name for test compatibility.
    uint32_t frameRateNum = 0;
};

inline AmfRateParams DeriveAmfParams(const EncoderConfig& c) {
    const double safeFps = (std::isfinite(c.fps) && c.fps > 0.0f) ? double(c.fps) : 60.0;
    const uint32_t clampedKbps = std::min<uint32_t>(c.bitrateKbps, 4'000'000u);
    const int64_t peakBps = int64_t(clampedKbps) * 1000LL;
    // Capped VBR keeps the average target at the ceiling by default (vbrAveragePercent = 0
    // resolves to the profile default of 100%, see stream_profile.h) and caps bursts at peakBps;
    // an explicit vbrAveragePercent override lowers only the average. CBR pins both to peakBps.
    const uint32_t avgPct = std::min<uint32_t>(
        c.cappedVbr ? (c.vbrAveragePercent ? c.vbrAveragePercent : 100u) : 100u, 100u);
    const int64_t bps = peakBps * int64_t(avgPct) / 100LL;
    constexpr double kMaxSafePerFrame = 2305843009213693952.0;  // 2^61, exact in double; *2 < INT64_MAX
    // VBV headroom always follows the ceiling (peakBps), never a lowered average target.
    const double rawPerFrame = double(peakBps) / safeFps;
    int64_t perFrame = 0;
    if (!std::isfinite(rawPerFrame) || rawPerFrame >= kMaxSafePerFrame) {
        perFrame = int64_t(kMaxSafePerFrame);
    } else if (rawPerFrame > 0.0) {
        perFrame = int64_t(rawPerFrame);
    }
    const int64_t vbv = std::max<int64_t>(1000LL, perFrame + (c.desktop ? perFrame : perFrame / 2LL));
    const uint32_t rateNum = SafeFrameRateNum(safeFps);
    return {bps, peakBps, vbv, rateNum};
}

class VideoEncoder {
   public:
    virtual ~VideoEncoder() = default;
#ifdef _WIN32
    virtual bool Init(ID3D11Device* device, const EncoderConfig& config) = 0;
    // Encodes `input` (same size/format as configured). Synchronous: returns
    // once the bitstream is available.
    virtual bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out) = 0;
#endif
    virtual void SetBitrate(uint32_t kbps) = 0;
    virtual void OnOversizeKeyframe() {}
    virtual bool LastEncodeNeededMoreInput() const { return false; }
    // Retune both the QP floor and the profile's VBV on the live session. False means
    // this backend cannot apply the profile in place; the caller keeps streaming and
    // reports the refusal. A later internal rebuild still uses the caller's live profile.
    virtual bool SetProfile(rc::StreamProfile /*profile*/) { return false; }
    // AUTO dynamic governor (rc/stream_governor.h): retune ONLY the QP floor in place,
    // without changing the profile rung (0 = drop the override and go back to the
    // profile's default floor). Same transaction the profile rung uses; backends that
    // cannot reconfigure in place return false and the caller keeps streaming.
    virtual bool SetQpFloor(uint32_t /*qpFloor*/) { return false; }
    // AUTO loop B: the rate gate lets the fill ladder rung go below FillFloorRung while
    // the path is calm. Backends that ignore it (no fill ladder) return false.
    virtual bool SetRateGate(bool /*open*/) { return false; }
    virtual bool LowerPreset() { return false; }
    virtual int Preset() const { return m_config.preset; }
    virtual const char* Name() const = 0;
    // The QP the last finished 5 s window actually ran at, -1 when unknown. Lets the
    // UI show "was the ceiling spent, and at what quality" without opening logs.
    virtual float AverageQp() const { return -1.0f; }
    // Lock/wait duration (ms) of the last successful Encode call when the backend tracks
    // it separately from reconfigure/register/memcpy overhead; < 0 means use wall clock.
    virtual double LastEncodeGpuWaitMs() const { return -1.0; }
    // Loss recovery without a keyframe: marks every frame encoded after `timestamp`
    // as unusable, so the next frame only references `timestamp` or older. Returns
    // false if that isn't possible (the caller then forces a keyframe).
    virtual bool InvalidateAfter(uint64_t /*timestamp*/) { return false; }
    // Side-by-side VR eyes: per-eye left, right, up, down tangents of the field of view.
    virtual void SetFoveation(const float /*fovTan*/[2][4]) {}
    // Dual-track dynamic foveation on an already Foveator-squeezed frame: maps the full-density
    // rectangle [a, a + foveaSize] into encoded-frame CTU coordinates and scales delta-QP by bitrate.
    virtual void SetDynamicFoveation(const float /*foveaStart*/[2][2], float /*foveaSize*/,
                                     float /*densityX*/, float /*densityY*/, uint32_t /*bitrateKbps*/) {}
    const EncoderConfig& Config() const { return m_config; }

   protected:
    EncoderConfig m_config;
};

struct EncoderCaps {
    std::string backend;  // nvenc | amf | mf; Linux: vaapi | nvenc | software; macOS: videotoolbox
    bool h264 = false;
    bool hevc = false;
    bool av1 = false;
    bool hevc10 = false;
    bool av110 = false;
    uint32_t maxWidth = 4096;
    uint32_t maxHeight = 4096;
    // A52: the adapter has a hardware encoder but it could not be opened (old driver, encoder
    // busy, GPU in a VM). We still stream on Media Foundation, but the user needs to know why
    // it feels slow - this is the difference between "my PC is weak" and "my driver is old".
    bool hwFallback = false;
    // r33 T2.4: the vendor encoder (NVIDIA/AMD) failed to open but a generic hardware MFT
    // (Intel QSV / another vendor's Media Foundation encoder) was found. The stream still runs on
    // hardware - distinct from hwFallback, which means no hardware encoder was found at all.
    bool vendorFallback = false;
    // NVENC RPI (NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) is codec-GUID scoped: the HEVC and
    // AV1 encoder GUIDs report it independently. AMF/MF stay false on both: there is no
    // InvalidateAfter override on those backends.
    bool hevcRpi = false;
    bool av1Rpi = false;
};

// hwFallback means "the caller wanted a vendor hardware encoder (NVIDIA/AMD) but no usable
// hardware encoder was found". MfProbe's FindEncoder enumerates MFT_ENUM_FLAG_HARDWARE only,
// so a successful MF probe already means a hardware encoder is available and must not be
// flagged as a software fallback.
inline bool ResolveHwFallback(bool wantedHardwareVendor, bool mfHardwareEncoderFound) {
    return wantedHardwareVendor && !mfHardwareEncoderFound;
}

// Rounds a dimension down to the nearest even pixel count (>= 2), or 0 when < 2.
inline uint32_t AlignEvenDimension(uint32_t v) { return v >= 2u ? (v & ~1u) : 0u; }

// NVENC reference-picture invalidation eligibility: disabled for H.264 (Android decoder
// frame-number gap issues), when multi-slice encoding is actually active (useSlices), and in
// dual-NVENC split-frame mode (splitFrame). Split + RPI has not been validated together on
// real hardware (r33 T2.4, conservative): split falls back to the loss-recovery keyframe
// path, same as multi-slice. Revisit after a real-device A/B.
inline bool NvencCanUseRefInvalidation(rc::VideoCodec codec, bool useSlices, bool splitFrame,
                                       bool driverSupportsRpi) {
    return codec != rc::VideoCodec::H264 && !useSlices && !splitFrame && driverSupportsRpi;
}

struct ResolvedCodec {
    rc::VideoCodec codec = rc::VideoCodec::H264;
    bool tenBit = false;
    bool downgraded = false;
};

// Guards a requested (codec, tenBit) pair against both the actual PC adapter's EncoderCaps
// and the headset's decoder caps, falling back cleanly AV1 -> HEVC -> H.264 and 10-bit -> 8-bit.
inline ResolvedCodec ResolveCodecForCaps(rc::VideoCodec requested, bool requestedTenBit, const EncoderCaps& pcCaps,
                                         bool clientHevc, bool clientAv1) {
    const bool av1Ok = pcCaps.av1 && clientAv1;
    const bool hevcOk = pcCaps.hevc && clientHevc;
    const bool h264Ok = pcCaps.h264;

    rc::VideoCodec chosen = requested;
    if (chosen == rc::VideoCodec::AV1 && !av1Ok) {
        if (hevcOk) chosen = rc::VideoCodec::HEVC;
        else if (h264Ok) chosen = rc::VideoCodec::H264;
    } else if (chosen == rc::VideoCodec::HEVC && !hevcOk) {
        if (h264Ok) chosen = rc::VideoCodec::H264;
        else if (av1Ok) chosen = rc::VideoCodec::AV1;
    } else if (chosen == rc::VideoCodec::H264 && !h264Ok) {
        if (hevcOk) chosen = rc::VideoCodec::HEVC;
        else if (av1Ok) chosen = rc::VideoCodec::AV1;
    } else if (chosen != rc::VideoCodec::AV1 && chosen != rc::VideoCodec::HEVC &&
               chosen != rc::VideoCodec::H264) {
        if (hevcOk) chosen = rc::VideoCodec::HEVC;
        else if (h264Ok) chosen = rc::VideoCodec::H264;
        else if (av1Ok) chosen = rc::VideoCodec::AV1;
        else chosen = rc::VideoCodec::H264;
    }

    bool tenBit = requestedTenBit;
    if (chosen == rc::VideoCodec::H264) tenBit = false;
    else if (chosen == rc::VideoCodec::HEVC && !pcCaps.hevc10) tenBit = false;
    else if (chosen == rc::VideoCodec::AV1 && !pcCaps.av110) tenBit = false;

    return {chosen, tenBit, chosen != requested || tenBit != requestedTenBit};
}

#ifdef _WIN32
// Probes what the adapter's hardware encoder supports.
EncoderCaps ProbeEncoderCaps(ID3D11Device* device, UINT vendorId);

// Creates the best encoder for the adapter: NVENC on NVIDIA, AMF on AMD,
// Media Foundation (Intel QSV and fallback) otherwise.
std::unique_ptr<VideoEncoder> CreateEncoder(ID3D11Device* device, UINT vendorId, const EncoderConfig& config);

std::unique_ptr<VideoEncoder> CreateNvencEncoder();
std::unique_ptr<VideoEncoder> CreateAmfEncoder();
std::unique_ptr<VideoEncoder> CreateMfEncoder();
bool NvencProbe(ID3D11Device* device, EncoderCaps& caps);
bool AmfProbe(ID3D11Device* device, EncoderCaps& caps);
bool MfProbe(ID3D11Device* device, EncoderCaps& caps);
#else
// What this GPU can encode: FFmpeg on Linux (VAAPI, NVENC; software as the last resort),
// VideoToolbox on macOS.
EncoderCaps ProbeEncoderCaps(UINT vendorId);
#endif

inline const char* CodecName(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return "H.264";
        case rc::VideoCodec::HEVC: return "HEVC";
        case rc::VideoCodec::AV1: return "AV1";
    }
    return "?";
}

}  // namespace rcs

