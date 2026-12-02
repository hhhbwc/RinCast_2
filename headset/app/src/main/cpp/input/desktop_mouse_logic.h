#pragma once

#include <utility>

namespace rv {

struct DesktopMouseButtonState {
    bool trigger = false;
    bool secondary = false;
    bool stickClick = false;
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

template <typename SendUpFn>
inline void ReleaseDesktopMouseButtons(DesktopMouseButtonState& st, SendUpFn&& sendUp) {
    // Only controller mode holds button 0 down on the PC; hand tracking emits instant clicks.
    if (st.trigger && !st.wasHand) sendUp(0);
    if (st.secondary) sendUp(1);
    if (st.stickClick) sendUp(2);
    st.trigger = false;
    st.secondary = false;
    st.stickClick = false;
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
