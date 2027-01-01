#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rv {

// Pure state machine tracking admitted vs codec-queued frames and guarding against
// stale `kVideoRecovery` P-frames after a decoder input-queue eviction/drop.
struct DecoderChainState {
    bool hadKeyframe = false;
    bool seenKeyframe = false;
    bool needFullIdr = false;
    bool requireFullIdrOnGap = false;  // legacy OMX decoders corrupt DPB on non-IDR ref-pic invalidation
    uint32_t lastFrameIndex = 0;  // last frame accepted into the contiguous chain (or reset to lastQueued on eviction)
    uint32_t lastQueued = 0;      // last frame actually queued into MediaCodec / V4L2
    bool hasQueued = false;       // true once OnCodecQueued has recorded a frame for the active sequence

    enum class SubmitDecision { Accept, RejectStale, NeedKeyframe };

    // Wrap-safe serial-number comparison (RFC 1982 half-space): returns true when
    // `frameIndex` is equal to or behind `referenceIndex` modulo 2^32.
    static constexpr bool IsStaleOrDuplicateFrame(uint32_t frameIndex, uint32_t referenceIndex) {
        const uint32_t diff = frameIndex - referenceIndex;
        return diff == 0u || diff >= 0x80000000u;
    }

    SubmitDecision OnSubmit(uint32_t frameIndex, bool keyframe, bool recovery) {
        if (hadKeyframe && !keyframe && IsStaleOrDuplicateFrame(frameIndex, lastFrameIndex)) {
            return SubmitDecision::RejectStale;
        }
        if (keyframe) {
            if ((hasQueued || lastQueued != 0u) && IsStaleOrDuplicateFrame(frameIndex, lastQueued)) {
                hasQueued = false;
                lastQueued = 0u;
            }
            hadKeyframe = true;
            seenKeyframe = true;
            needFullIdr = false;
        } else if (recovery && hadKeyframe && !needFullIdr && !requireFullIdrOnGap) {
            seenKeyframe = true;
        } else if (seenKeyframe && frameIndex != lastFrameIndex + 1u) {
            seenKeyframe = false;
            if (requireFullIdrOnGap) needFullIdr = true;
        }
        if (!seenKeyframe) return SubmitDecision::NeedKeyframe;
        lastFrameIndex = frameIndex;
        return SubmitDecision::Accept;
    }

    // Invoked whenever frames already accepted into m_queue are discarded before entering the codec
    // (backlog clear, input-buffer stall, or oversized bitstream). Forces a full IDR before resuming
    // so an in-flight kVideoRecovery targeting one of the discarded frames cannot poison DPB.
    void OnQueueEviction() {
        seenKeyframe = false;
        needFullIdr = true;
        if (hasQueued || lastQueued != 0u) {
            lastFrameIndex = lastQueued;
        } else {
            hadKeyframe = false;
            lastFrameIndex = 0u;
        }
    }

    void OnCodecQueued(uint32_t frameIndex) {
        lastQueued = frameIndex;
        hasQueued = true;
    }

    uint32_t LastGoodFrame() const {
        return (hadKeyframe && !needFullIdr && !requireFullIdrOnGap) ? lastFrameIndex : 0u;
    }

    void Reset() { *this = {}; }
};

// Pure policy for retiring GPU-sampled decoded images without prematurely freeing a surface
// whose GLsync fence has not yet signaled on tiled mobile GPUs (Adreno UBWC corruption).
enum class RetireAction { WaitRetryLater, ReleaseNow, FinishAndRelease };

inline RetireAction DecideImageRetireAction(size_t retiredCount, int maxImages, bool hasFence,
                                            bool fenceSignaled) {
    const size_t reclaimLimit = maxImages > 2 ? size_t(maxImages - 2) : 1u;
    const size_t hardLimit = maxImages > 1 ? size_t(maxImages - 1) : 1u;
    if (!hasFence) {
        return retiredCount >= reclaimLimit ? RetireAction::FinishAndRelease : RetireAction::WaitRetryLater;
    }
    if (fenceSignaled) return RetireAction::ReleaseNow;
    if (retiredCount >= hardLimit) return RetireAction::FinishAndRelease;
    return RetireAction::WaitRetryLater;
}

inline int64_t ImageRetireWaitNs(size_t retiredCount, int maxImages) {
    const size_t reclaimLimit = maxImages > 2 ? size_t(maxImages - 2) : 1u;
    const size_t hardLimit = maxImages > 1 ? size_t(maxImages - 1) : 1u;
    if (retiredCount >= hardLimit) return 25'000'000LL;
    if (retiredCount >= reclaimLimit) return 8'000'000LL;
    return 0LL;
}

// Fallback catch-up drop policy for decoded frames held behind the active reader image:
// when 1 frame is held, drop it so the next decode lands fresh; when >=2 are held, drop
// all stale frames except the newest so HandOver() queues the newest frame immediately
// instead of starving the next VSync into a repeated-frame stutter.
inline size_t CatchUpDropCount(size_t heldCount) {
    return heldCount > 1 ? heldCount - 1 : heldCount;
}

// Classifies Android MediaCodec component names that execute in software across QCOM,
// MediaTek, Exynos, Rockchip, and generic AOSP builds.
inline bool IsSoftwareDecoderName(const char* name) {
    if (!name || !*name) return true;
    std::string lower(name);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : char(c);
    });
    if (lower.rfind("c2.android.", 0) == 0 || lower.rfind("omx.google.", 0) == 0 ||
        lower.rfind("c2.google.", 0) == 0 || lower.rfind("omx.ffmpeg.", 0) == 0 ||
        lower.rfind("c2.vda.", 0) == 0 || lower.rfind("omx.ittiam.", 0) == 0) {
        return true;
    }
    if (lower.find(".sw.") != std::string::npos || lower.find("_sw.") != std::string::npos) return true;
    if (lower.size() >= 3 && (lower.compare(lower.size() - 3, 3, "_sw") == 0 ||
                              lower.compare(lower.size() - 3, 3, ".sw") == 0)) {
        return true;
    }
    return false;
}

// Runtime codec fallback ladder when a hardware decoder fails to configure or decode:
// AV1 (2) -> "hevc", HEVC (1) -> "h264", H264 (0) -> nullptr (baseline reached).
inline const char* NextFallbackCodecName(int codecEnumValue) {
    switch (codecEnumValue) {
        case 2: return "hevc";
        case 1: return "h264";
        default: return nullptr;
    }
}

struct FallbackCodecTarget {
    const char* codec = nullptr;
    bool tenBit = false;
};

// r17 (codec, tenBit) fallback ladder: tries HEVC 8-bit before dropping all the way to H.264.
// AV1 (2, t) -> HEVC (t); HEVC (1, true) -> HEVC (false); HEVC (1, false) -> H264 (false); H264 -> none.
inline FallbackCodecTarget NextFallbackCodec(int codecEnumValue, bool tenBit) {
    switch (codecEnumValue) {
        case 2: return {"hevc", tenBit};
        case 1: return tenBit ? FallbackCodecTarget{"hevc", false} : FallbackCodecTarget{"h264", false};
        default: return {nullptr, false};
    }
}

}  // namespace rv

