#pragma once

#include <algorithm>
#include <cstdint>

#include "decoder_watchdog.h"

namespace rv {

// Grace window after returning from Desktop (Mode 2 -> 3) or Android onResume
// so the first keyframe can reach ImageReader without tripping stall=3.
inline constexpr int64_t kDecoderResumeGraceNs = 2'000'000'000LL;

// Wraps DecideDecoderStall with pause/resume awareness:
// - While suspended (Mode 2 Desktop or onPause), the watchdog never fires.
// - During [resumedNs, resumedNs + resumeGraceNs), the watchdog waits for the first frame.
// - After the grace window, elapsed time is anchored at max(lastReadableNs, resumedNs)
//   so modeTime / background duration is never counted into elapsedMs.
inline DecoderStallVerdict DecideDecoderStallWithResume(
    const DecoderStallState& s,
    bool suspended,
    int64_t resumedNs,
    int64_t resumeGraceNs = kDecoderResumeGraceNs) {
    if (suspended) return {};
    if (resumedNs > 0 && s.nowNs >= resumedNs && s.nowNs - resumedNs < resumeGraceNs) {
        return {};
    }
    DecoderStallState adjusted = s;
    if (resumedNs > 0) {
        if (adjusted.configuredNs < resumedNs) adjusted.configuredNs = resumedNs;
        if (adjusted.queuedSinceNs > 0 && adjusted.queuedSinceNs < resumedNs) {
            adjusted.queuedSinceNs = resumedNs;
        }
        if (adjusted.lastProgressNs > 0 && adjusted.lastProgressNs < resumedNs) {
            adjusted.lastProgressNs = resumedNs;
        }
        if (adjusted.lastReadableNs > 0 && adjusted.lastReadableNs < resumedNs) {
            adjusted.lastReadableNs = resumedNs;
        }
        if (adjusted.firstPollNs > 0 && adjusted.firstPollNs < resumedNs) {
            adjusted.firstPollNs = resumedNs;
        }
        if (adjusted.unreadableSinceNs > 0 && adjusted.unreadableSinceNs < resumedNs) {
            adjusted.unreadableSinceNs = resumedNs;
        }
    }
    return DecideDecoderStall(adjusted);
}

}  // namespace rv

