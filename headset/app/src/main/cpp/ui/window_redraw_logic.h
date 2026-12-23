// Canvas redraw & stationary-hover debounce logic shared by WindowManager::RenderCanvases
// (window.cpp) and headless tests.
#pragma once

#include <cmath>

namespace rv {

struct PointerActivityState {
    bool initialized = false;
    bool hovering = false;
    float posX = 0.f;
    float posY = 0.f;
};

struct PointerSample {
    bool hovering = false;
    float posX = 0.f;
    float posY = 0.f;
    bool down = false;
    bool pressed = false;
    bool released = false;
    float scroll = 0.f;
};

// Returns true when a pointer sample represents meaningful user activity that should keep the
// canvas lively (button/scroll input, hover enter/exit, or hover movement >= moveThresholdPx
// from the last acknowledged anchor position). Stationary hover jitter below moveThresholdPx
// returns false without moving the anchor, so slow cumulative drift still triggers once it
// reaches moveThresholdPx while resting jitter settles to the window's idle poll cadence.
inline bool UpdatePointerActivity(PointerActivityState& prev, const PointerSample& cur,
                                  float moveThresholdPx = 0.5f) {
    const bool buttonOrScroll =
        cur.down || cur.pressed || cur.released || std::fabs(cur.scroll) > 1e-4f;
    const bool hoverChanged = prev.initialized ? (cur.hovering != prev.hovering) : cur.hovering;
    bool moved = false;
    if (cur.hovering) {
        if (!prev.initialized || !prev.hovering) {
            moved = true;
        } else if (!std::isfinite(cur.posX) || !std::isfinite(cur.posY) ||
                   !std::isfinite(prev.posX) || !std::isfinite(prev.posY)) {
            moved = true;
        } else {
            const float dx = cur.posX - prev.posX;
            const float dy = cur.posY - prev.posY;
            moved = (dx * dx + dy * dy) >= (moveThresholdPx * moveThresholdPx);
        }
    }
    const bool active = buttonOrScroll || hoverChanged || moved;
    if (!prev.initialized) {
        prev.initialized = true;
        prev.hovering = cur.hovering;
        prev.posX = cur.posX;
        prev.posY = cur.posY;
    } else if (active) {
        prev.hovering = cur.hovering;
        if (cur.hovering) {
            prev.posX = cur.posX;
            prev.posY = cur.posY;
        }
    }
    return active;
}

// Decides whether a UI window canvas should redraw this frame.
// idlePollSec <= 0 disables periodic idle polling (event/dirty-driven only, e.g. keyboard).
inline bool ShouldRedrawCanvas(bool resized, bool needsRedraw, float time, float lastPointedTime,
                               float lastRedrawTime, float appear, bool visible,
                               float idlePollSec, float livelyTailSec = 0.2f) {
    const bool lively = (time - lastPointedTime) < livelyTailSec || appear < 0.995f || !visible;
    if (resized || needsRedraw || lively) return true;
    if (idlePollSec <= 0.f) return false;
    return (time - lastRedrawTime) >= idlePollSec;
}

}  // namespace rv
