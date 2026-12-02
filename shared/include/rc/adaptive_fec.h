// Adaptive FEC controller with startup guard, micro-loss protection, and
// stepped hold/cooldown decay.
//
// Why this exists:
// At high-resolution 90 Hz VR (~8500 UDP fragments/s, ~95 fragments/frame), even
// 0.03%-0.5% random Wi-Fi fragment loss causes whole-frame loss and IDR stalls
// whenever FEC is 0%. A naive stateless threshold (`lossAvg > 0.04 ? 8 : base`)
// ignores sub-4% loss completely and drops straight back to 0% within <1 s after
// a burst, causing repeated freezes during SteamVR entry and steady play.
//
// Pure arithmetic on plain state with explicit `nowNs`, so offline closed-loop
// simulations can drive multi-second timelines deterministically without sleeping.
#pragma once

#include <algorithm>
#include <cstdint>

namespace rc {

constexpr int kAdaptiveFecStartupPercent = 5;
constexpr int kAdaptiveFecMicroPercent = 5;
constexpr int kAdaptiveFecMediumPercent = 8;
constexpr int kAdaptiveFecHeavyPercent = 12;

constexpr int64_t kAdaptiveFecStartupGuardNs = 8'000'000'000LL;   // 8 s SteamVR/stream-start burst guard
constexpr int64_t kAdaptiveFecMicroHoldNs = 15'000'000'000LL;     // 15 s hold after any loss
constexpr int64_t kAdaptiveFecMediumHoldNs = 12'000'000'000LL;    // 12 s hold at 8%
constexpr int64_t kAdaptiveFecHeavyHoldNs = 15'000'000'000LL;     // 15 s hold at 12%
constexpr int64_t kAdaptiveFecQuietBeforeDropNs = 8'000'000'000LL; // 8 s zero-loss quiet before stepping down
constexpr int64_t kAdaptiveFecStepDownIntervalNs = 5'000'000'000LL; // >=5 s between successive step-downs

struct AdaptiveFecState {
    int basePercent = 0;
    int currentPercent = 0;
    int64_t startNs = 0;
    int64_t holdUntilNs = 0;
    int64_t lastStepDownNs = 0;
    int64_t lastLossNs = 0;
    bool initialized = false;

    void Init(int baseFec, int64_t nowNs) {
        basePercent = std::clamp(baseFec, 0, 25);
        startNs = nowNs;
        // Start with at least 5% during the initial startup burst window (e.g. entering SteamVR).
        currentPercent = std::max(basePercent, kAdaptiveFecStartupPercent);
        holdUntilNs = nowNs + kAdaptiveFecStartupGuardNs;
        lastStepDownNs = 0;
        lastLossNs = 0;
        initialized = true;
    }
};

struct AdaptiveFecResult {
    int fecPercent = 0;
    bool changed = false;
};

constexpr int NextLowerAdaptiveFec(int current, int basePercent) {
    int next = basePercent;
    if (current > kAdaptiveFecMediumPercent) {
        next = kAdaptiveFecMediumPercent;
    } else if (current > kAdaptiveFecMicroPercent) {
        next = kAdaptiveFecMicroPercent;
    } else {
        next = basePercent;
    }
    return std::max(next, basePercent);
}

inline AdaptiveFecResult AdaptiveFecStep(AdaptiveFecState& state, double lossAvg, double windowLossRate,
                                         uint32_t windowFragmentsLost, uint32_t windowFramesLost, int64_t nowNs) {
    if (!state.initialized) state.Init(state.basePercent, nowNs);

    const int prev = state.currentPercent;
    const bool anyLoss = (windowFragmentsLost > 0) || (windowFramesLost > 0) || (windowLossRate > 0.0);
    if (anyLoss) state.lastLossNs = nowNs;

    int required = state.basePercent;
    int64_t holdNs = 0;

    if (lossAvg > 0.10 || windowLossRate > 0.12) {
        required = std::max(required, kAdaptiveFecHeavyPercent);
        holdNs = kAdaptiveFecHeavyHoldNs;
    } else if (lossAvg > 0.04 || windowLossRate > 0.05) {
        required = std::max(required, kAdaptiveFecMediumPercent);
        holdNs = kAdaptiveFecMediumHoldNs;
    } else if (lossAvg > 0.002 || anyLoss) {
        required = std::max(required, kAdaptiveFecMicroPercent);
        holdNs = kAdaptiveFecMicroHoldNs;
    }

    const bool inStartupGuard = (nowNs - state.startNs) < kAdaptiveFecStartupGuardNs;
    if (inStartupGuard) {
        required = std::max(required, kAdaptiveFecStartupPercent);
    }

    if (required > state.currentPercent) {
        // Immediate escalation with zero lag.
        state.currentPercent = required;
        if (holdNs > 0) state.holdUntilNs = std::max(state.holdUntilNs, nowNs + holdNs);
    } else if (required == state.currentPercent && holdNs > 0) {
        // Refresh hold timer while loss persists at the current rung.
        state.holdUntilNs = std::max(state.holdUntilNs, nowNs + holdNs);
    } else if (required < state.currentPercent) {
        // Stepped decay only after hold + quiet window + minimum step-down interval.
        const bool holdExpired = nowNs >= state.holdUntilNs;
        const bool quietEnough =
            (state.lastLossNs == 0) || ((nowNs - state.lastLossNs) >= kAdaptiveFecQuietBeforeDropNs);
        const bool stepReady =
            (state.lastStepDownNs == 0) || ((nowNs - state.lastStepDownNs) >= kAdaptiveFecStepDownIntervalNs);
        const bool avgLowEnough =
            (state.currentPercent > kAdaptiveFecMediumPercent) ? (lossAvg <= 0.03) : (lossAvg <= 0.002);

        if (holdExpired && quietEnough && stepReady && avgLowEnough) {
            const int stepped = std::max(NextLowerAdaptiveFec(state.currentPercent, state.basePercent), required);
            if (stepped < state.currentPercent) {
                state.currentPercent = stepped;
                state.lastStepDownNs = nowNs;
            }
        }
    }

    return {state.currentPercent, state.currentPercent != prev};
}

}  // namespace rc
