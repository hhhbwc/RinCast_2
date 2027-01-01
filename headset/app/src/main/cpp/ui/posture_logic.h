// Reclined-posture detection for window and keyboard placement.
//
// Pure logic on purpose: no Android, GL, OpenXR or gfx/math include, so it compiles and is
// unit-tested on the host (tools/headset-tests and .patchwork/ux_impl_b/pure_test.cpp) exactly
// as it runs on the headset.
//
// Why this exists: the placement frame used to switch on the gaze pitch alone (`steep`, see
// UpdateSteepHysteresis in ui/window.cpp). A user lying on their side looks straight ahead, so
// the pitch stays small, `steep` stays false, and every panel was placed with the WORLD up -
// which put the keyboard and the menu rotated 90 degrees against a rolled head, and the text had
// to be read with the neck twisted. "Reclined" adds the missing half of the test: the head's own
// up vector far from the world's up, whatever the gaze pitch is.
#pragma once

namespace rv {

// Entering the reclined frame needs the head's up vector more than 55 degrees away from the
// world's up: cos(55 deg). Below that a standing user tilting or turning their head does not
// move the placement frame.
inline constexpr float kReclinedEnterDot = 0.57357644f;

// Leaving it needs the head back inside 45 degrees: cos(45 deg). The gap between the two
// thresholds is the deadband that keeps a head resting near either angle from flipping the
// frame every frame - the same reason UpdateSteepHysteresis has one.
inline constexpr float kReclinedExitDot = 0.70710678f;

// The carried-over part of the decision. Callers keep one of these (or share the one behind
// SharedPlaceReclined() in ui/window.h) and feed it back in, so the deadband works.
struct ReclinedState {
    bool reclined = false;
};

// Advances the reclined decision by one sample.
//
// `headUpDotWorldUp` is Dot(head.orientation.Rotate({0, 1, 0}), {0, 1, 0}) - the cosine of the
// angle between the head's up and the world's up. 1 is upright, 0 is a 90 degree roll or pitch,
// negative is upside down. It is passed in as a plain float so this header stays free of the
// pose and quaternion types.
//
// A non-finite sample (a lost or not-yet-valid pose) changes nothing: both comparisons are false
// for NaN, and an infinite value only ever takes the branch it would take if it were a very
// large or very small number, so the state can never be corrupted by one bad frame.
inline ReclinedState UpdateReclinedHysteresis(float headUpDotWorldUp, ReclinedState prev) {
    ReclinedState next = prev;
    if (prev.reclined) {
        if (headUpDotWorldUp > kReclinedExitDot) next.reclined = false;
    } else {
        if (headUpDotWorldUp < kReclinedEnterDot) next.reclined = true;
    }
    return next;
}

// The one decision every placement makes: use the head's own frame (its up vector, and the gaze
// direction unflattened) instead of the world's. Looking steeply up or down does it, and so does
// reclining - either one on its own is enough, which is what makes lying on a side work.
inline bool PlaceInHeadFrame(bool steep, bool reclined) { return steep || reclined; }

}  // namespace rv
