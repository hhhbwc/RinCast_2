#pragma once

#include <cmath>
#include <utility>

namespace rv {

struct DesktopMouseButtonState {
    bool trigger = false;
    bool secondary = false;
    bool stickClick = false;
    bool stickClickDown = false;
    float stickClickHeld = 0.f;
    float secondaryHeld = 0.f;  // B or Y, to tell a press from the A+B chord
    bool chord = false;
    bool clickLocked = false;
    float clickLockTime = 0.f;
    float downU = 0.f;
    float downV = 0.f;
    // A pinch on a screen: release soon = click, move = scroll, hold still = right-click.
    enum class Pinch { Undecided, Scrolling, Done } pinch = Pinch::Undecided;
    float pinchTime = 0.f;
    float pinchStartV = 0.f;
    float pinchLastV = 0.f;
    bool wasHand = false;
};

// Stabilizes VR controller trigger clicks on a desktop monitor so wrist jitter during press
// and release is not misinterpreted as a mouse drag. Keeps the pointer locked at (downU, downV)
// through the release frame unless the user deliberately moves past the drag deadzone.
inline void ApplyDesktopClickStabilizer(DesktopMouseButtonState& st, bool triggerPressed, bool triggerDown,
                                        float dt, float aspect, float& sendU, float& sendV) {
    constexpr float kDragUnlockDist = 0.022f;      // ~2.2% of monitor width (~3 cm at 1.45 m)
    constexpr float kSlowDragTimeSec = 0.35f;      // deliberate hold-then-drag threshold
    constexpr float kSlowDragUnlockDist = 0.010f;  // smaller move unlocks after slow hold

    const float vScale = aspect > 0.1f ? aspect : 0.5625f;
    if (triggerPressed) {
        st.clickLocked = true;
        st.clickLockTime = 0.f;
        st.downU = sendU;
        st.downV = sendV;
        return;
    }
    if (st.clickLocked && triggerDown) {
        st.clickLockTime += dt;
        const float du = sendU - st.downU;
        const float dv = (sendV - st.downV) * vScale;
        const float dist = std::hypot(du, dv);
        const bool unlock = dist >= kDragUnlockDist ||
                            (st.clickLockTime >= kSlowDragTimeSec && dist >= kSlowDragUnlockDist);
        if (!unlock) {
            sendU = st.downU;
            sendV = st.downV;
        } else {
            st.clickLocked = false;
        }
        return;
    }
    if (st.clickLocked && !triggerDown) {
        // Release frame: keep the click-up at the exact press location so Windows registers a
        // clean click rather than a micro-drag from trigger-release recoil.
        sendU = st.downU;
        sendV = st.downV;
        st.clickLocked = false;
    }
}

template <typename SendUpFn>
inline void ReleaseDesktopMouseButtons(DesktopMouseButtonState& st, SendUpFn&& sendUp) {
    // Only controller mode holds button 0 down on the PC; hand tracking emits instant clicks.
    if (st.trigger && !st.wasHand) sendUp(0);
    if (st.secondary) sendUp(1);
    if (st.stickClick) sendUp(2);
    st.trigger = false;
    st.secondary = false;
    st.stickClick = false;
    st.stickClickDown = false;
    st.stickClickHeld = 0.f;
    st.secondaryHeld = 0.f;
    st.chord = false;
    st.clickLocked = false;
    st.clickLockTime = 0.f;
    st.pinch = DesktopMouseButtonState::Pinch::Undecided;
    st.pinchTime = 0.f;
}

template <typename SendUpFn>
inline void SyncDesktopMouseHands(DesktopMouseButtonState* states[2], int prevMouseHand, int nextMouseHand,
                                  bool nextIsHand, SendUpFn&& sendUp) {
    if (nextMouseHand < 0) {
        ReleaseDesktopMouseButtons(*states[0], sendUp);
        ReleaseDesktopMouseButtons(*states[1], sendUp);
        return;
    }
    const int other = 1 - nextMouseHand;
    ReleaseDesktopMouseButtons(*states[other], sendUp);
    if (prevMouseHand >= 0 && prevMouseHand != nextMouseHand && prevMouseHand != other) {
        ReleaseDesktopMouseButtons(*states[prevMouseHand], sendUp);
    }
    DesktopMouseButtonState& active = *states[nextMouseHand];
    if (active.wasHand != nextIsHand) {
        ReleaseDesktopMouseButtons(active, sendUp);
        active.wasHand = nextIsHand;
    }
}

// Defers controller middle-click (L3/R3) until release so pressing either stick first
// in an L3+R3 stats chord (or holding R3 to recenter) never leaks an unpaired MIDDLEDOWN
// to Windows. When longPressSec <= 0, no long-press timeout is applied.
template <typename EmitClickFn>
inline void StepDeferredMiddleClick(DesktopMouseButtonState& st, bool pressed, float dt,
                                    bool suppressed, float longPressSec, EmitClickFn&& emitClick) {
    if (pressed) {
        if (suppressed) {
            st.stickClickDown = false;
            st.stickClickHeld = 0.f;
        } else {
            st.stickClickDown = true;
            st.stickClickHeld += dt;
        }
        return;
    }
    if (st.stickClickDown && !suppressed && (longPressSec <= 0.f || st.stickClickHeld < longPressSec)) {
        emitClick();
    }
    st.stickClickDown = false;
    st.stickClickHeld = 0.f;
}

struct HandPinchSample {
    bool aimValid = false;
    float pinch = 0.f;
    float pinchMiddle = 0.f;
    float pinchRing = 0.f;
    float trigger = 0.f;
    bool menu = false;
};

template <typename H>
inline void ClearStaleHandPinch(H& out) {
    out.aimValid = false;
    out.pinch = 0.f;
    out.pinchMiddle = 0.f;
    out.pinchRing = 0.f;
    out.trigger = 0.f;
    out.menu = false;
}

}  // namespace rv
