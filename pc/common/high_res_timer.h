#pragma once

#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace rc {

// Win10 1803+ high-resolution waitable timer with graceful unavailability fallback.
// Use one instance per thread or owner: SetWaitableTimerEx cancels the pending arming
// on the same handle, so sharing a handle across threads lets one cancel another's sleep.
class HighResTimer {
public:
    HighResTimer() {
#ifdef _WIN32
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
    }
    ~HighResTimer() {
#ifdef _WIN32
        if (m_timer) CloseHandle(m_timer);
#endif
    }
    HighResTimer(const HighResTimer&) = delete;
    HighResTimer& operator=(const HighResTimer&) = delete;

    bool Valid() const {
#ifdef _WIN32
        return m_timer != nullptr;
#else
        return false;
#endif
    }

#ifdef _WIN32
    HANDLE Handle() const { return m_timer; }

    bool ArmRelativeNs(int64_t delayNs) {
        if (!m_timer || delayNs <= 0) return false;
        LARGE_INTEGER due{};
        due.QuadPart = -(delayNs / 100);
        if (due.QuadPart >= 0) due.QuadPart = -1;
        return SetWaitableTimerEx(m_timer, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE;
    }
#endif

private:
#ifdef _WIN32
    HANDLE m_timer = nullptr;
#endif
};

}  // namespace rc
