#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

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

    enum class SubmitDecision { Accept, RejectStale, NeedKeyframe };

    SubmitDecision OnSubmit(uint32_t frameIndex, bool keyframe, bool recovery) {
        if (hadKeyframe && !keyframe && frameIndex <= lastFrameIndex) {
            return SubmitDecision::RejectStale;
        }
        if (keyframe) {
            hadKeyframe = true;
            seenKeyframe = true;
            needFullIdr = false;
        } else if (recovery && hadKeyframe && !needFullIdr && !requireFullIdrOnGap) {
            seenKeyframe = true;
        } else if (seenKeyframe && frameIndex != lastFrameIndex + 1) {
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
        lastFrameIndex = lastQueued;
    }

    void OnCodecQueued(uint32_t frameIndex) {
        lastQueued = frameIndex;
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
        return retiredCount >= reclaimLimit ? RetireAction::ReleaseNow : RetireAction::WaitRetryLater;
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

}  // namespace rv
