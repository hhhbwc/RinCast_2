// Anti-flap hysteresis and in-game hand-mode gating for OpenXR controller <-> hand switching.
#pragma once

#include <cstdint>

namespace rv {

struct HandSwitchConfig {
    // Grace period after recent controller input/movement during which a transient switch
    // to a hand profile (e.g. PICO OS oscillating between pico4_controller and hand_interaction_ext)
    // cannot enter hand mode.
    int64_t controllerIdleGraceNs = 2'000'000'000LL;  // 2.0 s
    // Continuous hand-only dwell required to switch from a previously-seen controller to hand mode.
    int64_t handEnterDebounceNs = 1'500'000'000LL;  // 1.5 s
    // Shorter dwell when no controller has ever been seen yet in the session (cold start bare hands).
    int64_t coldStartHandDebounceNs = 250'000'000LL;  // 0.25 s
    // Extended dwell after a rapid hand->controller bounce (flapping detected).
    int64_t flapCooldownDebounceNs = 3'000'000'000LL;  // 3.0 s
    // If controller returns within this window after entering hand mode, treat as a flap.
    int64_t flapDetectWindowNs = 5'000'000'000LL;  // 5.0 s
};

struct HandSwitchSample {
    int64_t nowNs = 0;
    bool explicitControllerProfile = false;  // runtime reports a known controller profile
    bool isControllerProfile = false;        // not a hand profile (controller or unknown/empty)
    bool isHandProfile = false;              // runtime reports ext/hand_interaction_ext or htc/hand_interaction
    bool poseActiveOrValid = false;          // active || aimValid || gripValid from OpenXR action set
    bool controllerInput = false;            // buttons/trigger/squeeze/stick/touch active (on controller profile)
    bool controllerMoved = false;            // controller pose moved beyond threshold (on controller profile)
    bool held = false;                       // simultaneous mode: hand is holding a controller
    bool simultaneous = false;               // XR_META_simultaneous_hands_and_controllers active
    bool handJointsActive = false;           // xrLocateHandJointsEXT returned active joints
};

struct HandSwitchDecision {
    bool useHand = false;              // true -> emit HandInput::isHand = true
    bool suppressHandProfile = false;  // true -> runtime is on isHandProfile, suppress to prevent flapping
};

struct HandSwitchState {
    bool inHandMode = false;
    bool controllerEverSeen = false;
    bool flapDetected = false;
    int64_t lastControllerActivityNs = 0;
    int64_t handCandidateSinceNs = 0;
    int64_t enteredHandModeNs = 0;

    void Reset() { *this = HandSwitchState{}; }

    // Fast pre-check before calling xrLocateHandJointsEXT: true when the physical controller
    // clearly owns this hand on the current frame.
    bool IsControllerBusy(const HandSwitchSample& s,
                          const HandSwitchConfig& cfg = HandSwitchConfig{}) const {
        const bool activeControllerPose = s.isControllerProfile && s.poseActiveOrValid;
        const int64_t effActivityNs =
            (activeControllerPose && (s.controllerInput || s.controllerMoved || lastControllerActivityNs == 0)) ||
                    (s.explicitControllerProfile && s.controllerInput)
                ? s.nowNs
                : lastControllerActivityNs;
        const bool recentControllerActivity =
            effActivityNs > 0 && s.nowNs >= effActivityNs &&
            (s.nowNs - effActivityNs) < cfg.controllerIdleGraceNs;
        return s.held ||
               (s.explicitControllerProfile && !s.simultaneous &&
                (s.poseActiveOrValid || s.controllerInput)) ||
               (activeControllerPose && (s.controllerInput || recentControllerActivity));
    }

    HandSwitchDecision Evaluate(const HandSwitchSample& s,
                                const HandSwitchConfig& cfg = HandSwitchConfig{}) {
        // 1. Track real controller presence & activity (never polluted by hand profiles).
        const bool activeControllerPose = s.isControllerProfile && s.poseActiveOrValid;
        if (s.explicitControllerProfile && (s.poseActiveOrValid || s.controllerInput)) {
            controllerEverSeen = true;
        }
        if (activeControllerPose &&
            (s.controllerInput || s.controllerMoved || lastControllerActivityNs == 0)) {
            lastControllerActivityNs = s.nowNs;
        } else if (s.explicitControllerProfile && s.controllerInput) {
            lastControllerActivityNs = s.nowNs;
        }

        // 2. Instant (0 ms) controller priority & recovery.
        const bool recentControllerActivity =
            lastControllerActivityNs > 0 && s.nowNs >= lastControllerActivityNs &&
            (s.nowNs - lastControllerActivityNs) < cfg.controllerIdleGraceNs;
        const bool controllerBusy =
            s.held ||
            (s.explicitControllerProfile && !s.simultaneous &&
             (s.poseActiveOrValid || s.controllerInput)) ||
            (activeControllerPose && (s.controllerInput || recentControllerActivity));

        if (controllerBusy) {
            if (inHandMode && enteredHandModeNs > 0 && s.nowNs >= enteredHandModeNs &&
                (s.nowNs - enteredHandModeNs) < cfg.flapDetectWindowNs) {
                flapDetected = true;
            }
            inHandMode = false;
            handCandidateSinceNs = 0;
            return {false, false};
        }

        // 3. Hand joints must actually be tracked to enter/stay in hand mode.
        if (!s.handJointsActive) {
            inHandMode = false;
            handCandidateSinceNs = 0;
            return {false, s.isHandProfile};
        }

        // 4. Already in hand mode: stay until controller recovers or joints drop.
        if (inHandMode) {
            return {true, false};
        }

        // 5. Debounce transition into hand mode so transient PICO OS profile flaps are ignored.
        if (controllerEverSeen && recentControllerActivity) {
            handCandidateSinceNs = 0;
            return {false, s.isHandProfile};
        }

        if (handCandidateSinceNs == 0) {
            handCandidateSinceNs = s.nowNs;
        }
        const int64_t requiredDwellNs = !controllerEverSeen
                                            ? cfg.coldStartHandDebounceNs
                                            : (flapDetected ? cfg.flapCooldownDebounceNs : cfg.handEnterDebounceNs);
        const int64_t elapsedNs = s.nowNs >= handCandidateSinceNs ? (s.nowNs - handCandidateSinceNs) : 0;
        if (elapsedNs >= requiredDwellNs) {
            inHandMode = true;
            enteredHandModeNs = s.nowNs;
            return {true, false};
        }
        return {false, s.isHandProfile};
    }
};

// Why hand mode just ended, in a few words for the log. Read after Evaluate(), on the sample
// that ended it; the order is the order Evaluate() itself decides in.
inline const char* HandModeLeftBecause(const HandSwitchSample& s, const HandSwitchState& st) {
    if (st.IsControllerBusy(s)) {
        if (s.held) return "a controller is held in that hand";
        if (s.explicitControllerProfile && !s.simultaneous && (s.poseActiveOrValid || s.controllerInput))
            return "its controller is tracked again";
        if (s.controllerInput) return "its controller was used (a button, trigger or stick)";
        return "its controller moved or was used a moment ago";
    }
    if (!s.handJointsActive) return "hand tracking lost the hand";
    return "the controller is back";
}

// What the log is to be told of a hand after one more sample: nothing, as a rule. Compare the
// state with what the log was last told (kept by the caller) and only a change comes out.
struct HandSwitchNote {
    bool enteredHand = false;
    bool leftHand = false;         // leftBecause says why
    bool flapped = false;          // the controller came back right after the hand took over
    const char* leftBecause = "";
    double dwellSec = 0.0;         // enteredHand: how long the hand had been tracked by then
};

inline HandSwitchNote DescribeHandSwitchChange(const HandSwitchState& now, bool loggedInHand, bool loggedFlap,
                                               const HandSwitchSample& s) {
    HandSwitchNote note;
    if (now.inHandMode && !loggedInHand) {
        note.enteredHand = true;
        note.dwellSec =
            now.enteredHandModeNs >= now.handCandidateSinceNs && now.handCandidateSinceNs > 0
                ? double(now.enteredHandModeNs - now.handCandidateSinceNs) / 1e9
                : 0.0;
    } else if (!now.inHandMode && loggedInHand) {
        note.leftHand = true;
        note.leftBecause = HandModeLeftBecause(s, now);
    }
    note.flapped = now.flapDetected && !loggedFlap;
    return note;
}

// Pure helper for VR pose packet controller/hand flag & fallback routing (used by app.cpp and unit tests).
struct VrHandPacketPolicy {
    bool emitHandTracked = false;     // set rc::kCtrlHandTracked
    bool holdLastController = false;  // ignore hand input/pose; hold last controller pose if available
    bool sendGameInput = false;       // forward trigger/grip/buttons/thumbstick to SteamVR
};

inline VrHandPacketPolicy DecideVrHandPacket(bool handActive, bool isHand, bool handsInGames,
                                             bool vrMode, bool handJointsLocated, bool vrOverlay) {
    VrHandPacketPolicy p{};
    if (!handActive) {
        p.holdLastController = true;
        return p;
    }
    const bool playingWithHand = isHand && handsInGames && vrMode && handJointsLocated;
    if (isHand && !playingWithHand) {
        // Bare hand is active (e.g. headset UI pinch or PICO OS hand takeover while handsInGames
        // is off, or hand joints failed to locate): never emit kCtrlHandTracked and never leak
        // hand pinches/poses into SteamVR as a controller. Hold last controller pose instead.
        p.holdLastController = true;
        return p;
    }
    p.emitHandTracked = playingWithHand;
    p.sendGameInput = vrMode && !vrOverlay;
    return p;
}

}  // namespace rv

