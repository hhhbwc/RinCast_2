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

}  // namespace rv

