#pragma once

#include <chrono>
#include <mutex>

#include "vr_bridge.h"

namespace rcs {

inline constexpr DWORD kVrDeviceGateBudgetMs = 100;

// Uncontended path is one try_lock. A timed wait runs only after that fails.
inline bool TryLockVrDeviceGate(std::timed_mutex& gate, DWORD budgetMs) {
    if (gate.try_lock()) return true;
    if (budgetMs == 0) return false;
    return gate.try_lock_for(std::chrono::milliseconds(budgetMs));
}

struct VrKeyedGateAcquire {
    bool gateHeld = false;
    bool acquired = false;
    bool abandoned = false;
};

// Capture holds the VR device gate only for the keyed-mutex acquire. The gate wait
// and AcquireSync share one budget. Remaining time is floored to whole milliseconds
// so the two waits cannot add a rounded-up extra millisecond past the budget.
// A leftover shorter than 1 ms still polls AcquireSync(0) once.
template <typename KeyedMutex>
inline VrKeyedGateAcquire AcquireKeyedWithGate(std::timed_mutex& gate, KeyedMutex* mutex, DWORD budgetMs) {
    VrKeyedGateAcquire out;
    if (!mutex) {
        out.acquired = true;
        return out;
    }
    const int64_t start = rcvr::QpcNowNs();
    out.gateHeld = TryLockVrDeviceGate(gate, budgetMs);
    if (!out.gateHeld) return out;
    const int64_t leftNs = int64_t(budgetMs) * 1'000'000LL - (rcvr::QpcNowNs() - start);
    if (leftNs <= 0) return out;
    const rcvr::KeyedAcquire got = rcvr::AcquireKeyedResult(mutex, DWORD(leftNs / 1'000'000LL), nullptr);
    if (got == rcvr::KeyedAcquire::Abandoned) {
        // Own the mutex long enough to hand it back, then tell the caller the
        // surface must be recreated. The gate stays held so the caller can unlock.
        mutex->ReleaseSync(0);
        out.abandoned = true;
        return out;
    }
    out.acquired = got == rcvr::KeyedAcquire::Acquired;
    return out;
}

inline constexpr int64_t kVrEncoderStallSelfHealNs = 3'000'000'000LL;
inline constexpr int64_t kVrEncoderSelfHealCooldownNs = 10'000'000'000LL;

// Tracks consecutive capture-side timeouts caused by the encoder holding DeviceGate
// for >100 ms. Requests an encoder self-heal once blocked continuously for 3 s,
// with a 10 s cooldown to prevent restart storms.
inline bool NoteVrEncoderGateTimeout(
    int64_t nowNs,
    int64_t& firstBlockedNs,
    int64_t& lastTriggerNs,
    uint32_t& consecutiveBlocked,
    int64_t* blockedMsOut = nullptr) {
    if (firstBlockedNs == 0) firstBlockedNs = nowNs;
    ++consecutiveBlocked;
    const int64_t blockedNs = nowNs >= firstBlockedNs ? nowNs - firstBlockedNs : 0;
    if (blockedMsOut) *blockedMsOut = blockedNs / 1'000'000LL;
    if (blockedNs < kVrEncoderStallSelfHealNs) return false;
    // A clock that stepped backwards (nowNs < lastTriggerNs) must not read as "still cooling
    // down" forever: that negative difference is < cooldown and would suppress self-heal.
    if (lastTriggerNs > 0 && nowNs >= lastTriggerNs && nowNs - lastTriggerNs < kVrEncoderSelfHealCooldownNs)
        return false;
    lastTriggerNs = nowNs;
    firstBlockedNs = nowNs;
    return true;
}

inline void ResetVrEncoderGateTimeout(int64_t& firstBlockedNs, uint32_t& consecutiveBlocked) {
    firstBlockedNs = 0;
    consecutiveBlocked = 0;
}

}  // namespace rcs
