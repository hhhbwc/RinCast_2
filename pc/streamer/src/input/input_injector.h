// Injects mouse and keyboard input from the headset with SendInput.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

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

// u, v in [0, 1] across the monitor's logical area.
void MoveMouse(const MonitorInfo& monitor, float u, float v);
// button: 0 left, 1 right, 2 middle, 3 back, 4 forward
void MouseButton(int button, bool down);
// Wheel deltas in notches (1.0 = one detent). Fractions are accumulated.
void MouseWheel(float dx, float dy);
// Windows virtual key code. Extended keys (arrows, etc.) are detected automatically.
void Key(unsigned short vk, bool down);
void Text(const std::wstring& text);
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
