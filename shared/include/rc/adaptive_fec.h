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
//
// `basePercent` is the user's setting and is the FLOOR of the loss ladder - but not an
// absolute one. Parity costs wire bytes (5% => one datagram in twenty = 4.9% of billed wire
// at the user's operating point: 9 parity datagrams of 1,368 B against 249,837 B billed for a
// 174-fragment frame, derived from the source formulas 2026-12-09), and on a link aimed at
// 100% of its ceiling that is exactly the margin the queue is missing. So a
// second, slower path may take the controller below the setting when the feedback proves
// the parity is not doing anything: a long run of windows with no loss AND no fragment
// recovered via FEC. Escalation stays instant, so a link that starts losing gets its
// protection back on the next report.
#pragma once

#include <algorithm>
#include <cstdint>

namespace rc {

constexpr int kAdaptiveFecStartupPercent = 5;
constexpr int kAdaptiveFecMicroPercent = 5;
constexpr int kAdaptiveFecMediumPercent = 8;
constexpr int kAdaptiveFecHeavyPercent = 12;
// The rung the decay stops at between the micro step and the floor. Parity that provably
// never fires is a pure bandwidth tax, and the tax is what the saturated link is short of: at
// 5% the group is 20 datagrams (one parity per 20), so 5% of the frames' fragments are
// overhead. Coming down therefore pauses here for one interval instead of landing on the floor
// in one move (base 0: 8 -> 5 -> 2 -> 0), so a link that starts losing mid-decay keeps a cheap
// guard on the way down. For a base of 0 or 1 that pause is the one case where a step down
// sits ABOVE the user's number for one interval; it never exceeds the rung it came from, and
// the next step lands on the floor.
//
// From a high base this doubles as the entry point for descending BELOW it, which is a
// separate and deliberately harder trigger: kAdaptiveFecIdleParityNs needs 30 s of windows
// reporting neither a lost fragment NOR a fragment the parity actually reassembled - at
// ~95 fragments/frame that is well over 100k flawless datagrams with no rescue to show.
// Parity that cannot produce that in 100k fragments is not protecting this link, whatever it
// was set for, and escalation back up stays instant.
constexpr int kAdaptiveFecIdleParityPercent = 2;

constexpr int64_t kAdaptiveFecStartupGuardNs = 8'000'000'000LL;   // 8 s SteamVR/stream-start burst guard
constexpr int64_t kAdaptiveFecMicroHoldNs = 15'000'000'000LL;     // 15 s hold after any loss
constexpr int64_t kAdaptiveFecMediumHoldNs = 12'000'000'000LL;    // 12 s hold at 8%
constexpr int64_t kAdaptiveFecHeavyHoldNs = 15'000'000'000LL;     // 15 s hold at 12%
constexpr int64_t kAdaptiveFecQuietBeforeDropNs = 8'000'000'000LL; // 8 s zero-loss quiet before stepping down
constexpr int64_t kAdaptiveFecStepDownIntervalNs = 5'000'000'000LL; // >=5 s between successive step-downs
// How long the path must be BOTH lossless and parity-unused before the controller may
// go below the setting the user asked for. Deliberately far above the 8 s quiet window:
// `basePercent` is an explicit user choice, so overriding it needs stronger evidence
// than "loss looked low lately" - it needs the FEC itself to report that it did nothing.
constexpr int64_t kAdaptiveFecIdleParityNs = 30'000'000'000LL;

struct AdaptiveFecState {
    int basePercent = 0;
    int currentPercent = 0;
    int64_t startNs = 0;
    int64_t holdUntilNs = 0;
    int64_t lastStepDownNs = 0;
    int64_t lastLossNs = 0;
    // Start of the current run of windows that reported neither loss NOR a parity
    // recovery. 0 = never armed. Any loss, or any fragment the FEC actually reassembled,
    // restarts it, so a link that only LOOKS clean because the window is short cannot
    // walk below the user's floor.
    int64_t idleParitySinceNs = 0;
    bool initialized = false;

    void Init(int baseFec, int64_t nowNs) {
        basePercent = std::clamp(baseFec, 0, 25);
        startNs = nowNs;
        // Start with at least 5% during the initial startup burst window (e.g. entering SteamVR).
        currentPercent = std::max(basePercent, kAdaptiveFecStartupPercent);
        holdUntilNs = nowNs + kAdaptiveFecStartupGuardNs;
        lastStepDownNs = 0;
        lastLossNs = 0;
        idleParitySinceNs = 0;
        initialized = true;
    }
};

struct AdaptiveFecResult {
    int fecPercent = 0;
    bool changed = false;
};

// `floorPercent` is how far down this step may go. Callers that only have the loss
// signal pass basePercent (the user's explicit floor); the idle-parity path passes a
// lower floor once it has the evidence that the parity is doing nothing.
constexpr int NextLowerAdaptiveFec(int current, int floorPercent) {
    int next = floorPercent;
    if (current > kAdaptiveFecMediumPercent) {
        next = kAdaptiveFecMediumPercent;
    } else if (current > kAdaptiveFecMicroPercent) {
        next = kAdaptiveFecMicroPercent;
    } else if (current > kAdaptiveFecIdleParityPercent) {
        next = std::max(kAdaptiveFecIdleParityPercent, floorPercent);
    } else {
        next = floorPercent;
    }
    return std::max(next, floorPercent);
}

inline AdaptiveFecResult AdaptiveFecStep(AdaptiveFecState& state, double lossAvg, double windowLossRate,
                                         uint32_t windowFragmentsLost, uint32_t windowFramesLost,
                                         uint32_t windowFragmentsRecovered, int64_t nowNs) {
    // Snapshot before the lazy Init so the 0 -> startupPercent transition is reported
    // as changed (callers reconfigure the packetizer on changed).
    const int prev = state.currentPercent;
    if (!state.initialized) state.Init(state.basePercent, nowNs);

    // Rebase timestamps on clock rollback so startup guard, holds, and decay timers cannot stall.
    if (nowNs < state.startNs) state.startNs = nowNs;
    if (state.lastLossNs > nowNs) state.lastLossNs = nowNs;
    if (state.lastStepDownNs > nowNs) state.lastStepDownNs = nowNs;
    if (state.idleParitySinceNs > nowNs) state.idleParitySinceNs = nowNs;
    if (state.holdUntilNs > 0 && nowNs < state.holdUntilNs - kAdaptiveFecHeavyHoldNs) {
        state.holdUntilNs = nowNs;
    }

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

    // The idle-parity run, evaluated BEFORE the branch chain: with the loss ladder quiet,
    // `required` already equals `current` equals the user's floor, so a decay that lives
    // only inside the "required < current" branch could never be entered at all.
    // A window reporting no loss AND no fragment the FEC actually reassembled is the
    // evidence that the parity is not earning its bytes - the recovery counter matters even
    // when the headline loss rounds to 0.0% in the log, so it restarts the clock.
    if (state.idleParitySinceNs == 0 || anyLoss || windowFragmentsRecovered > 0) {
        state.idleParitySinceNs = nowNs;
    }
    // Deliberately only the clock + lossAvg gate: the reset above is what makes a lossy or a
    // recovery-bearing window break the run, while `lossAvg <= 0.002` prevents sparse feedback
    // with an elevated EMA from suppressing loss-ladder escalation.
    const bool parityIdle = !inStartupGuard && lossAvg <= 0.002 && state.idleParitySinceNs != 0 &&
                            (nowNs - state.idleParitySinceNs) >= kAdaptiveFecIdleParityNs;
    // Only an idle path may fall through the user's floor, and it does so one rung at a
    // time. Any non-zero base keeps at least a 2% canary floor (capped at basePercent) so
    // parity stays alive (fragmentsRecovered can still rescue isolated drops and snap back to base).
    const int idleFloor =
        state.basePercent > 0 ? std::min(state.basePercent, kAdaptiveFecIdleParityPercent) : 0;
    const int decayFloor = parityIdle ? idleFloor : state.basePercent;
    const int effRequired = parityIdle && required > decayFloor ? decayFloor : required;

    if (effRequired > state.currentPercent) {
        // Immediate escalation with zero lag.
        state.currentPercent = effRequired;
        if (holdNs > 0) state.holdUntilNs = std::max(state.holdUntilNs, nowNs + holdNs);
    } else if (effRequired == state.currentPercent && holdNs > 0) {
        // Refresh hold timer while loss persists at the current rung.
        state.holdUntilNs = std::max(state.holdUntilNs, nowNs + holdNs);
    } else if (effRequired < state.currentPercent) {
        // Stepped decay only after hold + quiet window + minimum step-down interval.
        const bool holdExpired = nowNs >= state.holdUntilNs;
        const bool quietEnough =
            (state.lastLossNs == 0) || ((nowNs - state.lastLossNs) >= kAdaptiveFecQuietBeforeDropNs);
        const bool stepReady =
            (state.lastStepDownNs == 0) || ((nowNs - state.lastStepDownNs) >= kAdaptiveFecStepDownIntervalNs);
        const bool avgLowEnough =
            (state.currentPercent > kAdaptiveFecMediumPercent) ? (lossAvg <= 0.03) : (lossAvg <= 0.002);

        if (holdExpired && quietEnough && stepReady && avgLowEnough) {
            const int stepped = std::max(NextLowerAdaptiveFec(state.currentPercent, decayFloor), effRequired);
            if (stepped < state.currentPercent) {
                state.currentPercent = stepped;
                state.lastStepDownNs = nowNs;
            }
        }
    }

    return {state.currentPercent, state.currentPercent != prev};
}

}  // namespace rc
