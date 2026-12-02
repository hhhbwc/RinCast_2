#pragma once

#include <algorithm>
#include <cstdint>

namespace rv {

struct AudioRestartBackoff {
    int64_t minDelayNs = 500'000'000LL;
    int64_t maxDelayNs = 5'000'000'000LL;
    int64_t lastAttemptNs = 0;
    int failures = 0;
    bool retryPending = false;

    void Reset() {
        lastAttemptNs = 0;
        failures = 0;
        retryPending = false;
    }

    void Schedule() { retryPending = true; }

    int64_t CurrentDelayNs() const {
        const int shift = std::clamp(failures, 0, 4);
        const int64_t scaled = minDelayNs << shift;
        return std::min(maxDelayNs, scaled);
    }

    bool ShouldAttemptRestart(int64_t nowNs, bool streamRunning) const {
        if (!retryPending && streamRunning) return false;
        if (lastAttemptNs == 0) return true;
        if (nowNs < lastAttemptNs) return true;
        return (nowNs - lastAttemptNs) >= CurrentDelayNs();
    }

    void OnRestartResult(int64_t nowNs, bool ok) {
        lastAttemptNs = nowNs;
        if (ok) {
            failures = 0;
            retryPending = false;
        } else {
            failures = std::min(failures + 1, 16);
            retryPending = true;
        }
    }
};

enum class AudioSeqAction {
    Accept,
    DropLate,
    StreamRestart,
};

struct AudioSeqDecision {
    AudioSeqAction action = AudioSeqAction::Accept;
    uint32_t missingFrames = 0;
};

inline AudioSeqDecision ClassifyAudioSequence(uint32_t lastSeq, uint32_t incomingSeq) {
    if (lastSeq == 0) return {AudioSeqAction::Accept, 0};
    const int32_t ahead = int32_t(incomingSeq - lastSeq);
    if (ahead <= -500) return {AudioSeqAction::StreamRestart, 0};
    if (ahead <= 0) return {AudioSeqAction::DropLate, 0};
    const uint32_t missing = (ahead > 1 && ahead < 5) ? uint32_t(ahead - 1) : 0;
    return {AudioSeqAction::Accept, missing};
}

}  // namespace rv
