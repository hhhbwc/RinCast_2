// Anti-flap hysteresis and in-game hand-mode gating for OpenXR controller <-> hand switching.
#pragma once

#include <cstdint>

namespace rv {

struct HandSwitchConfig {
    // Grace period after recent controller input/movement during which a transient switch
    // to a hand profile (e.g. PICO OS oscillating between pico4_controller and hand_interaction_ext)
    // cannot enter hand mode. A held-still controller needs no longer grace: its profile
    // reappears every few seconds in the PICO flap and each reappearance refreshes the
    // activity stamp (a tracked controller counts as activity, even motionless).
    int64_t controllerIdleGraceNs = 2'000'000'000LL;  // 2.0 s
    // Continuous hand-only dwell required to switch from a previously-seen controller to hand mode.
    int64_t handEnterDebounceNs = 1'500'000'000LL;  // 1.5 s
    // Shorter dwell when no controller has ever been seen yet in the session (cold start bare hands).
    int64_t coldStartHandDebounceNs = 250'000'000LL;  // 0.25 s
    // Extended dwell after a rapid hand->controller bounce (flapping detected).
    int64_t flapCooldownDebounceNs = 3'000'000'000LL;  // 3.0 s
    // If controller returns within this window after entering hand mode, treat as a flap.
    int64_t flapDetectWindowNs = 5'000'000'000LL;  // 5.0 s
    // How long hand mode outlives its hand tracking. A hand that blinks out of the cameras'
    // view for a frame or two is still the hand that plays. Keeping it costs nothing where
    // ending hand mode would drop to where the controller was last seen, make the hand wait
    // out a whole dwell to come back, and switch SteamVR's devices (it rebinds every app, and
    // takes 0.1-0.45 s each time) twice over one lost frame.
    int64_t handLostHoldNs = 600'000'000LL;  // 0.6 s
    // A hand back this soon after such a dropout has already proved itself: a short dwell.
    int64_t handReenterDebounceNs = 400'000'000LL;  // 0.4 s
    int64_t handReenterWindowNs = 2'000'000'000LL;  // 2.0 s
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
    bool handLost = false;             // useHand while the joints aren't tracked: the hand riding out a dropout
    // True: a hand profile is active but the hand joints are not (PICO holding a controller
    // reports hand_interaction_ext). The controller is still there - emit its last good state
    // instead of clearing it to inactive, or both controllers vanish until the profile returns.
    bool holdController = false;
    // Hand mode just timed out with no controller to switch to. Do not replay the last controller
    // pose indefinitely; the packet must explicitly take the device offline until input returns.
    bool releaseController = false;
};

struct HandSwitchState {
    bool inHandMode = false;
    bool controllerEverSeen = false;
    bool flapDetected = false;
    int64_t lastControllerActivityNs = 0;
    int64_t handCandidateSinceNs = 0;
    int64_t enteredHandModeNs = 0;
    int64_t handLostSinceNs = 0;         // when the hand in hand mode stopped being tracked (0: it is tracked)
    int64_t handModeLostAtNs = 0;        // when hand mode last ended because tracking lost the hand
    bool handModeLostByDropout = false;  // ... and no controller has been seen since

    void Reset() { *this = HandSwitchState{}; }

    // Fast pre-check before calling xrLocateHandJointsEXT: true when the physical controller
    // clearly owns this hand on the current frame.
    bool IsControllerBusy(const HandSwitchSample& s,
                          const HandSwitchConfig& cfg = HandSwitchConfig{}) const {
        const bool activeControllerPose = s.isControllerProfile && s.poseActiveOrValid;
        // A tracked controller counts as activity even when it sits still: a held-still wand
        // must not lose the input to the hand profile once the idle grace expires. PICO's
        // profile flapping guarantees the controller profile reappears every few seconds, so
        // each reappearance keeps a physically held controller "busy" here.
        const int64_t effActivityNs = activeControllerPose ? s.nowNs : lastControllerActivityNs;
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
        // Same rule as IsControllerBusy: a tracked-but-still controller is activity. Without
        // this, holding the wand motionless for the idle grace lets the hand profile take over
        // and ship pinch-as-trigger to the game - the chicken claw.
        if (activeControllerPose || (s.explicitControllerProfile && s.controllerInput)) {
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
            handLostSinceNs = 0;
            handModeLostByDropout = false;
            return {false, false};
        }

        // 3. Hand joints must actually be tracked to enter/stay in hand mode - bar a brief
        // dropout while already in hand mode, which the hand rides out (no joints this frame).
        if (!s.handJointsActive) {
            if (inHandMode) {
                if (handLostSinceNs == 0) handLostSinceNs = s.nowNs;
                const int64_t lostNs = s.nowNs >= handLostSinceNs ? s.nowNs - handLostSinceNs : 0;
                if (lostNs < cfg.handLostHoldNs) return {true, false, true};
                inHandMode = false;
                handModeLostAtNs = s.nowNs;
                handModeLostByDropout = true;
            }
            handLostSinceNs = 0;
            handCandidateSinceNs = 0;
            // Hand profile with no hand joints: the runtime may have taken the controllers' pose
            // actions away while one is still held, so hold the last good controller. Once hand
            // mode itself timed out, that explanation is no longer evidence of a live controller:
            // replaying the same frozen pose indefinitely leaves a ghost controller in SteamVR.
            if (s.isHandProfile && controllerEverSeen && !handModeLostByDropout)
                return {false, false, false, true};
            return {false, s.isHandProfile, false, false, handModeLostByDropout};
        }
        handLostSinceNs = 0;

        // 4. Already in hand mode: stay until controller recovers or joints drop (for good).
        if (inHandMode) {
            return {true, false};
        }

        // 5. Debounce transition into hand mode so transient PICO OS profile flaps are ignored.
        if (controllerEverSeen && recentControllerActivity) {
            handCandidateSinceNs = 0;
            if (s.isHandProfile) return {false, false, false, true};
            return {false, s.isHandProfile};
        }

        if (handCandidateSinceNs == 0) {
            handCandidateSinceNs = s.nowNs;
        }
        // Back soon after tracking lost it: that hand needs no long proof, the controller isn't
        // in it (a controller seen since clears this).
        const bool quickReturn = handModeLostByDropout && handModeLostAtNs > 0 && s.nowNs >= handModeLostAtNs &&
                                 (s.nowNs - handModeLostAtNs) < cfg.handReenterWindowNs;
        const int64_t requiredDwellNs =
            !controllerEverSeen
                ? cfg.coldStartHandDebounceNs
                : (flapDetected ? cfg.flapCooldownDebounceNs
                                : (quickReturn ? cfg.handReenterDebounceNs : cfg.handEnterDebounceNs));
        const int64_t elapsedNs = s.nowNs >= handCandidateSinceNs ? (s.nowNs - handCandidateSinceNs) : 0;
        if (elapsedNs >= requiredDwellNs) {
            inHandMode = true;
            enteredHandModeNs = s.nowNs;
            handModeLostByDropout = false;
            return {true, false};
        }
        if (s.isHandProfile && controllerEverSeen) return {false, false, false, true};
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
    bool handLost = false;            // emitHandTracked with no joints this frame: last hand pose, neutral input
    bool releaseController = false;   // clear connected/valid flags instead of holding the last controller pose
};

// handHeld: hand mode riding out a brief loss of the hand (handJointsLocated is false then).
inline VrHandPacketPolicy DecideVrHandPacket(bool handActive, bool isHand, bool handsInGames, bool vrMode,
                                             bool handJointsLocated, bool vrOverlay, bool handHeld = false,
                                             bool releaseController = false) {
    VrHandPacketPolicy p{};
    if (releaseController) {
        p.releaseController = true;
        return p;
    }
    if (!handActive) {
        p.holdLastController = true;
        return p;
    }
    const bool playingWithHand = isHand && handsInGames && vrMode && (handJointsLocated || handHeld);
    if (isHand && !playingWithHand) {
        // Bare hand is active (e.g. headset UI pinch or PICO OS hand takeover while handsInGames
        // is off, or hand joints failed to locate): never emit kCtrlHandTracked and never leak
        // hand pinches/poses into SteamVR as a controller. Hold last controller pose instead.
        p.holdLastController = true;
        return p;
    }
    p.emitHandTracked = playingWithHand;
    p.handLost = playingWithHand && !handJointsLocated;
    p.sendGameInput = vrMode && !vrOverlay;
    return p;
}

}  // namespace rv

