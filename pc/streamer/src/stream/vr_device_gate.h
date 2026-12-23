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
    out.acquired = rcvr::AcquireKeyed(mutex, DWORD(leftNs / 1'000'000LL));
    return out;
}

}  // namespace rcs
