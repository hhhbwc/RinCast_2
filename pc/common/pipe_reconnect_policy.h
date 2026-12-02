#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace rc_ipc {

enum class ServiceSessionAction {
    Keep,
    Teardown,
    SwitchSession,
};

inline ServiceSessionAction EvaluateServiceSessionTransition(bool userLoggedIn, uint32_t activeSession,
                                                             const std::wstring& userSid, uint32_t currentSessionId,
                                                             const std::wstring& currentUserSid,
                                                             bool hasActiveResources) {
    if (!userLoggedIn) {
        if (hasActiveResources || currentSessionId != 0xFFFFFFFFu || !currentUserSid.empty()) {
            return ServiceSessionAction::Teardown;
        }
        return ServiceSessionAction::Keep;
    }
    if (activeSession != currentSessionId || userSid != currentUserSid) {
        return ServiceSessionAction::SwitchSession;
    }
    return ServiceSessionAction::Keep;
}

inline uint32_t NextPipeBackoffMs(uint32_t currentBackoffMs, bool configChanged, uint32_t initialMs = 250,
                                  uint32_t capMs = 1500) {
    if (configChanged) return initialMs;
    const uint32_t doubled = currentBackoffMs > capMs / 2 ? capMs : currentBackoffMs * 2;
    return std::clamp(doubled, initialMs, capMs);
}

inline uint32_t ComputePipeRetryDelayMs(uint32_t& backoffMs, bool configChanged, bool& fastRetryUsed,
                                        uint32_t initialMs = 250, uint32_t capMs = 1500) {
    if (configChanged && !fastRetryUsed) {
        fastRetryUsed = true;
        backoffMs = initialMs;
        return 0;
    }
    fastRetryUsed = false;
    const uint32_t delay = std::clamp(backoffMs, initialMs, capMs);
    backoffMs = NextPipeBackoffMs(backoffMs, false, initialMs, capMs);
    return delay;
}

inline int RotationDegreesFromDxgi(int dxgiRotation) {
    // Matches DXGI_MODE_ROTATION enum values: 1=IDENTITY, 2=ROTATE90, 3=ROTATE180, 4=ROTATE270.
    switch (dxgiRotation) {
        case 2: return 90;
        case 3: return 180;
        case 4: return 270;
        default: return 0;
    }
}

inline void SyncMonitorFromDuplicationDesc(int& width, int& height, int& rotation, uint32_t modeWidth,
                                           uint32_t modeHeight, int dxgiRotation) {
    rotation = RotationDegreesFromDxgi(dxgiRotation);
    if (modeWidth > 0 && modeHeight > 0) {
        width = int(modeWidth);
        height = int(modeHeight);
    }
}

}  // namespace rc_ipc
