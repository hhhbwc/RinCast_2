// Queue freshness policy for the async CaptureHost input pipe (P1-2).
//
// While the pipe is down, input batches wait in the queue for the reconnect. Clicks or
// keys queued seconds earlier must not fire late into whatever window is in front after
// the reconnect, and a Ctrl+Alt+Del from the same outage must not open the secure desktop
// seconds late. Key-up / mouse-up events never expire, so no key or button can stay stuck.
#pragma once

#include <windows.h>

#include <cstdint>
#include <deque>
#include <vector>

namespace rcs::input {

inline constexpr uint64_t kStaleInputMs = 500;  // queued input older than this is dropped
inline constexpr uint64_t kStaleSasMs = 2000;   // Ctrl+Alt+Del request older than this is dropped

inline bool IsReleaseInput(const INPUT& in) {
    if (in.type == INPUT_KEYBOARD) return (in.ki.dwFlags & KEYEVENTF_KEYUP) != 0;
    if (in.type == INPUT_MOUSE)
        return (in.mi.dwFlags & (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP |
                                 MOUSEEVENTF_XUP)) != 0;
    return false;
}

inline bool HasReleaseEvent(const std::vector<INPUT>& batch) {
    for (const INPUT& in : batch)
        if (IsReleaseInput(in)) return true;
    return false;
}

struct QueuedInputBatch {
    std::vector<INPUT> inputs;
    uint64_t enqueuedMs = 0;
};

// A batch without a release event expires once it is older than kStaleInputMs. Batches
// carrying a key-up / mouse-up never expire as a whole: releases are never dropped.
inline bool BatchExpired(const QueuedInputBatch& batch, uint64_t nowMs) {
    if (HasReleaseEvent(batch.inputs)) return false;
    return nowMs > batch.enqueuedMs && (nowMs - batch.enqueuedMs) > kStaleInputMs;
}

struct PrunedInputBatch {
    std::vector<INPUT> inputs;  // what may still be sent
    size_t dropped = 0;         // events dropped as stale
    uint64_t oldestDroppedAgeMs = 0;
};

// Fresh batch: kept intact. Stale batch: without release events it is dropped whole; with
// release events only the releases are kept (they never expire).
inline PrunedInputBatch PruneStaleBatch(const QueuedInputBatch& batch, uint64_t nowMs) {
    PrunedInputBatch out;
    const uint64_t age = nowMs > batch.enqueuedMs ? nowMs - batch.enqueuedMs : 0;
    if (age <= kStaleInputMs) {
        out.inputs = batch.inputs;
        return out;
    }
    out.inputs.reserve(batch.inputs.size());
    for (const INPUT& in : batch.inputs) {
        if (IsReleaseInput(in)) out.inputs.push_back(in);
        else ++out.dropped;
    }
    if (out.dropped > 0) out.oldestDroppedAgeMs = age;
    return out;
}

// True when the queue still holds at least one batch the worker would inject (fresh, or
// carrying a release event that never expires). Keeps the "input refused" card from being
// forced on merely because expired batches are still sitting in the queue.
inline bool HasFreshQueuedInput(const std::deque<QueuedInputBatch>& queue, uint64_t nowMs) {
    for (const auto& batch : queue) {
        if (HasReleaseEvent(batch.inputs)) return true;
        if (!BatchExpired(batch, nowMs)) return true;
    }
    return false;
}

// Ctrl+Alt+Del requests carry their request time: one that waited for the pipe longer
// than kStaleSasMs is dropped with a warning instead of opening the secure desktop late.
inline bool SasRequestFresh(uint64_t requestedMs, uint64_t nowMs) {
    if (requestedMs == 0) return false;
    const uint64_t age = nowMs > requestedMs ? nowMs - requestedMs : 0;
    return age <= kStaleSasMs;
}

inline bool SameReleaseInput(const INPUT& a, const INPUT& b) {
    if (a.type != b.type || !IsReleaseInput(a) || !IsReleaseInput(b)) return false;
    if (a.type == INPUT_KEYBOARD) {
        return a.ki.wVk == b.ki.wVk &&
               (a.ki.dwFlags & (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY)) ==
                   (b.ki.dwFlags & (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
    }
    if (a.type == INPUT_MOUSE) {
        const DWORD mask = MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP;
        if ((a.mi.dwFlags & mask) != (b.mi.dwFlags & mask)) return false;
        if ((a.mi.dwFlags & MOUSEEVENTF_XUP) != 0 && a.mi.mouseData != b.mi.mouseData) return false;
        return true;
    }
    return false;
}

inline bool IsMatchingDownForRelease(const INPUT& candidate, const INPUT& release) {
    if (candidate.type != release.type || !IsReleaseInput(release) || IsReleaseInput(candidate)) return false;
    if (release.type == INPUT_KEYBOARD) {
        return candidate.ki.wVk == release.ki.wVk && (candidate.ki.dwFlags & KEYEVENTF_KEYUP) == 0;
    }
    if (release.type == INPUT_MOUSE) {
        const DWORD rf = release.mi.dwFlags;
        const DWORD cf = candidate.mi.dwFlags;
        if ((rf & MOUSEEVENTF_LEFTUP) != 0) return (cf & MOUSEEVENTF_LEFTDOWN) != 0;
        if ((rf & MOUSEEVENTF_RIGHTUP) != 0) return (cf & MOUSEEVENTF_RIGHTDOWN) != 0;
        if ((rf & MOUSEEVENTF_MIDDLEUP) != 0) return (cf & MOUSEEVENTF_MIDDLEDOWN) != 0;
        if ((rf & MOUSEEVENTF_XUP) != 0) {
            return (cf & MOUSEEVENTF_XDOWN) != 0 && candidate.mi.mouseData == release.mi.mouseData;
        }
    }
    return false;
}

// Removes all non-release events (presses/moves/wheels) from queued batches while keeping
// every release event intact. Returns the number of stripped non-release events.
inline size_t StripNonReleasesInQueue(std::deque<QueuedInputBatch>& queue) {
    size_t stripped = 0;
    std::deque<QueuedInputBatch> onlyReleases;
    for (auto& qb : queue) {
        std::vector<INPUT> kept;
        kept.reserve(qb.inputs.size());
        for (const INPUT& in : qb.inputs) {
            if (IsReleaseInput(in)) kept.push_back(in);
            else ++stripped;
        }
        if (!kept.empty()) {
            onlyReleases.push_back(QueuedInputBatch{std::move(kept), qb.enqueuedMs});
        }
    }
    queue.swap(onlyReleases);
    return stripped;
}

// Removes queued DOWN events that match a release delivered locally so a subsequent pipe
// reconnect cannot replay the older DOWN after its UP.
inline size_t StripMatchingQueuedDowns(std::deque<QueuedInputBatch>& queue, const INPUT& release) {
    if (!IsReleaseInput(release)) return 0;
    size_t stripped = 0;
    std::deque<QueuedInputBatch> updated;
    for (auto& qb : queue) {
        std::vector<INPUT> kept;
        kept.reserve(qb.inputs.size());
        for (const INPUT& in : qb.inputs) {
            if (IsMatchingDownForRelease(in, release)) ++stripped;
            else kept.push_back(in);
        }
        if (!kept.empty()) {
            updated.push_back(QueuedInputBatch{std::move(kept), qb.enqueuedMs});
        }
    }
    queue.swap(updated);
    return stripped;
}

}  // namespace rcs::input
