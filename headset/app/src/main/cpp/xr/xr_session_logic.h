#pragma once

#include <algorithm>
#include <cmath>

namespace rv {

// Tracks continuous non-running VR time inside a VR session so brief "waiting" blips
// or prior VR sessions never accumulate toward exiting back to desktop.
struct VrIdleExitTracker {
    float idleSeconds = 0.0f;

    void Reset() { idleSeconds = 0.0f; }

    bool Update(bool inVrMode, bool xrRunning, bool streamRunning, float modeTime, float dt) {
        if (!inVrMode || !xrRunning || streamRunning || modeTime <= 3.0f) {
            idleSeconds = 0.0f;
            return false;
        }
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

}  // namespace rv
