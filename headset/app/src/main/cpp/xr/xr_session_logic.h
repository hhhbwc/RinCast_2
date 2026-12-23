#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rv {

// Tracks continuous non-running VR time inside a VR session so brief "waiting" blips
// or prior VR sessions never accumulate toward exiting back to desktop.
struct VrIdleExitTracker {
    float idleSeconds = 0.0f;

    void Reset() { idleSeconds = 0.0f; }

    bool Update(bool inVrMode, bool xrRunning, bool streamRunning, float modeTime, float dt) {
        if (!inVrMode || !xrRunning || streamRunning || !std::isfinite(modeTime) || modeTime <= 3.0f) {
            idleSeconds = 0.0f;
            return false;
        }
        if (!std::isfinite(idleSeconds) || idleSeconds < 0.0f) idleSeconds = 0.0f;
        if (std::isfinite(dt) && dt > 0.0f) idleSeconds += dt;
        if (idleSeconds > 2.0f) {
            idleSeconds = 0.0f;
            return true;
        }
        return false;
    }
};

struct PassthroughTransition {
    bool nextActive = false;
    bool rollbackPause = false;
};

inline PassthroughTransition ComputePassthroughTransition(bool currentActive, bool enable,
                                                          bool startOk, bool resumeOk,
                                                          bool pauseLayerOk, bool pauseOk) {
    if (enable == currentActive) return {currentActive, false};
    if (enable) {
        if (startOk && resumeOk) return {true, false};
        return {false, startOk && !resumeOk};
    }
    return {!(pauseLayerOk && pauseOk), false};
}

inline bool IsGlDepthOrStencilFormat(int64_t fmt) {
    switch (fmt) {
        case 0x1901:  // GL_STENCIL_INDEX
        case 0x1902:  // GL_DEPTH_COMPONENT
        case 0x81A5:  // GL_DEPTH_COMPONENT16
        case 0x81A6:  // GL_DEPTH_COMPONENT24
        case 0x81A7:  // GL_DEPTH_COMPONENT32
        case 0x84F9:  // GL_DEPTH_STENCIL
        case 0x88F0:  // GL_DEPTH24_STENCIL8
        case 0x8CAC:  // GL_DEPTH_COMPONENT32F
        case 0x8CAD:  // GL_DEPTH32F_STENCIL8
        case 0x8D46:  // GL_STENCIL_INDEX1
        case 0x8D47:  // GL_STENCIL_INDEX4
        case 0x8D48:  // GL_STENCIL_INDEX8
        case 0x8D49:  // GL_STENCIL_INDEX16
            return true;
        default:
            return false;
    }
}

// Selects the best color swapchain format from xrEnumerateSwapchainFormats without
// accidentally picking a depth/stencil format when sRGB/RGBA8 are absent.
inline int64_t SelectColorSwapchainFormat(const std::vector<int64_t>& formats, int64_t glSrgb8Alpha8,
                                          int64_t glRgba8, int64_t glRgba16f, int64_t glRgb10A2,
                                          int64_t glRgb8, int64_t glSrgb8, bool& outIsSrgb) {
    const auto has = [&](int64_t target) {
        return target > 0 && std::find(formats.begin(), formats.end(), target) != formats.end();
    };
    if (has(glSrgb8Alpha8)) {
        outIsSrgb = true;
        return glSrgb8Alpha8;
    }
    if (has(glRgba8)) {
        outIsSrgb = false;
        return glRgba8;
    }
    for (int64_t pref : {glRgba16f, glRgb10A2, glRgb8, glSrgb8}) {
        if (has(pref)) {
            outIsSrgb = (pref == glSrgb8);
            return pref;
        }
    }
    for (int64_t f : formats) {
        if (f > 0 && !IsGlDepthOrStencilFormat(f)) {
            outIsSrgb = (f == glSrgb8Alpha8 || f == glSrgb8 || f == 0x8C40 || f == 0x8C42);
            return f;
        }
    }
    outIsSrgb = true;
    return glSrgb8Alpha8;
}

// Selects a runtime-supported default environment blend mode (preferring OPAQUE, else
// ALPHA_BLEND, else the first advertised mode) and reports whether ALPHA_BLEND is supported.
inline int SelectEnvironmentBlendMode(const std::vector<int>& modes, int opaqueMode, int alphaBlendMode,
                                      bool& outAlphaBlend) {
    outAlphaBlend = std::find(modes.begin(), modes.end(), alphaBlendMode) != modes.end();
    if (std::find(modes.begin(), modes.end(), opaqueMode) != modes.end()) return opaqueMode;
    if (outAlphaBlend) return alphaBlendMode;
    return modes.empty() ? opaqueMode : modes.front();
}

// ROUND32 H2 (review C-2): the policy behind "xrWaitSwapchainImage did not come back with
// XR_SUCCESS", as a function so the offline tests can drive it. The call site used XR_INFINITE_DURATION,
// which turns a compositor that never satisfies the fence into a render thread parked inside the
// driver: no dropped frame, no log, no recovery - and on the release path it re-entered the same
// infinite wait, so the strand was permanent. Everything here is bounded, and the worst case is a
// dropped frame turning into a swapchain rebuild.
//
// 250 ms cannot be mistaken for a normal frame boundary: the fastest panel rate we render at is
// 120 Hz (8.3 ms a frame), so a wait longer than a quarter second is tens of frames of the
// compositor holding the image - a fence that is not coming, not a slow frame.
inline constexpr int64_t kSwapchainWaitNs = 250'000'000LL;
// Consecutive failed waits for the same acquired image before the swapchain is declared unusable.
// Three covers one slow-but-recovering compositor (up to 750 ms of dropped frames) without letting a
// genuinely dead one run the loop forever.
inline constexpr int kSwapchainWaitFailLimit = 3;

enum class SwapchainWait : uint8_t {
    Waited = 0,     // XR_SUCCESS: the image may be drawn into and released
    RetryLater,     // still acquired, wait again next frame (a dropped frame, nothing more)
    Rebuild,        // the wait stopped being satisfiable: destroy this swapchain and make a new one
};

// `failedStreak` is the count of consecutive failures *before* this one.
inline SwapchainWait DecideSwapchainWait(bool waitSucceeded, int failedStreak,
                                         int failLimit = kSwapchainWaitFailLimit) {
    if (waitSucceeded) return SwapchainWait::Waited;
    const int streak = failedStreak < 0 ? 0 : failedStreak;
    return streak + 1 >= (failLimit > 0 ? failLimit : 1) ? SwapchainWait::Rebuild : SwapchainWait::RetryLater;
}

// A swapchain image may only be released after a successful wait (XR_ERROR_CALL_ORDER_INVALID
// otherwise), so a timed-out wait leaves the image held. The one case where a caller may destroy the
// swapchain with the image still held is a wait that gave up: the rebuild drops the whole swapchain,
// which is the only way the runtime gives the buffer back.
inline bool MayDestroyWithImageHeld(bool imageAcquired, bool waitGaveUp) {
    return !imageAcquired || waitGaveUp;
}

// The give-up flag is not permanent. Swapchains the app rebuilds clear it by being destroyed and
// created again; the ones nobody rebuilds (the session's own eye images, which live as long as the
// session does) would otherwise stay dead until the runtime restarts the session. Every `ttlNs` the
// flag expires and the bounded wait is tried once more, so a compositor that recovers is followed
// without help - at the cost of one bounded wait every two seconds, never a parked thread.
inline constexpr int64_t kSwapchainRecheckNs = 2'000'000'000LL;
inline bool SwapchainGiveUpExpired(int64_t gaveUpNs, int64_t nowNs, int64_t ttlNs = kSwapchainRecheckNs) {
    return gaveUpNs > 0 && nowNs - gaveUpNs >= ttlNs;
}

}  // namespace rv

