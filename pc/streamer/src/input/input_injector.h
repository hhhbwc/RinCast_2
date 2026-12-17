// Injects mouse and keyboard input from the headset with SendInput.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../capture/monitors.h"

namespace rcs {

namespace input {

// Accumulates fractional wheel notches and emits a bounded integer wheel step when |accum| >= 10.
// Prevents NaN/Inf or extreme deltas from permanently poisoning the accumulator or overflowing LONG.
// Called by MouseWheel() in input_injector.cpp and unit-tested by rincast-streamer-tests.
inline bool ConsumeWheelDelta(float& accum, float delta, int32_t& outStep, float wheelDelta = 120.f) {
    outStep = 0;
    if (!std::isfinite(accum)) accum = 0.f;
    if (!std::isfinite(delta)) return false;
    const float clampedNotches = std::clamp(delta, -64.f, 64.f);
    accum += clampedNotches * wheelDelta;
    if (!std::isfinite(accum)) {
        accum = 0.f;
        return false;
    }
    if (std::fabs(accum) < 10.f) return false;
    const float bounded = std::clamp(accum, -32760.f, 32760.f);
    outStep = int32_t(bounded);
    accum -= float(outStep);
    if (!std::isfinite(accum)) accum = 0.f;
    return outStep != 0;
}

// Maps normalized monitor coordinates (u, v in [0, 1]) to clamped [0, 65535]
// MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK coordinates, handling negative
// virtual-desktop origins (secondary monitors left/above primary) and stale rects.
inline bool ComputeVirtualDesktopCursor(const RECT& monitorRect, float u, float v, int vx, int vy, int vw, int vh,
                                        LONG& outDx, LONG& outDy) {
    if (!std::isfinite(u) || !std::isfinite(v) || vw <= 0 || vh <= 0) return false;
    if (monitorRect.right <= monitorRect.left || monitorRect.bottom <= monitorRect.top) return false;
    u = std::clamp(u, 0.f, 1.f);
    v = std::clamp(v, 0.f, 1.f);
    const double monW = double(std::max<long>(0L, monitorRect.right - monitorRect.left - 1));
    const double monH = double(std::max<long>(0L, monitorRect.bottom - monitorRect.top - 1));
    const double px = double(monitorRect.left) + double(u) * monW;
    const double py = double(monitorRect.top) + double(v) * monH;
    const double normX = vw > 1 ? (px - double(vx)) * 65535.0 / double(vw - 1) : 0.0;
    const double normY = vh > 1 ? (py - double(vy)) * 65535.0 / double(vh - 1) : 0.0;
    outDx = LONG(std::clamp(std::lround(normX), 0L, 65535L));
    outDy = LONG(std::clamp(std::lround(normY), 0L, 65535L));
    return true;
}

// u, v in [0, 1] across the monitor's logical area.
void MoveMouse(const MonitorInfo& monitor, float u, float v);
// button: 0 left, 1 right, 2 middle, 3 back, 4 forward
void MouseButton(int button, bool down);
// Wheel deltas in notches (1.0 = one detent). Fractions are accumulated.
void MouseWheel(float dx, float dy);
// Windows virtual key code. Extended keys (arrows, etc.) are detected automatically.
void Key(unsigned short vk, bool down);
void Text(const std::wstring& text);
// Builds ordered SendInput batches (<= maxBatch INPUTs each, preserving newline order)
// so long or multi-line text never reorders newlines or drops past CaptureHost's 64-INPUT limit.
inline std::vector<std::vector<INPUT>> BuildTextInputBatches(const std::wstring& text, size_t maxBatch = 64) {
    const size_t limit = std::max<size_t>(2, maxBatch);
    std::vector<std::vector<INPUT>> batches;
    std::vector<INPUT> cur;
    auto pushPair = [&](const INPUT& down, const INPUT& up) {
        if (cur.size() + 2 > limit && !cur.empty()) {
            batches.push_back(std::move(cur));
            cur.clear();
        }
        cur.push_back(down);
        cur.push_back(up);
    };
    const WORD retScan = WORD(MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC_EX) & 0xFF);
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'\r' || c == L'\n') {
            if (c == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;  // CRLF = single Return
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = VK_RETURN;
            down.ki.wScan = retScan;
            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_KEYUP;
            pushPair(down, up);
            continue;
        }
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = c;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags |= KEYEVENTF_KEYUP;
        pushPair(down, up);
    }
    if (!cur.empty()) batches.push_back(std::move(cur));
    return batches;
}
// Configures the authenticated random-named CaptureHost pipe (optional; when unset, local SendInput only).
void ConfigureCaptureHost(const std::wstring& pipeName, const std::wstring& nonceHex);
bool GetCaptureHostConfig(std::wstring& outPipePath, uint8_t outNonce[16]);
void ShutdownCaptureHost();
// Toggles the Windows touch keyboard (TabTip / ITipInvocation, fallback osk.exe).
void TogglePcKeyboard();
// Releases every button/key we may have left pressed (on disconnect).
void ReleaseAll();
// True when the last SendInput was refused (UIPI: higher-privilege window in front).
bool InputBlocked();

}  // namespace input

}  // namespace rcs

namespace rcs::input {
// Wakes sleeping displays (a 1-pixel nudge that returns the cursor) so DWM
// resumes composition and desktop duplication delivers frames.
void WakeDisplays();
}  // namespace rcs::input
