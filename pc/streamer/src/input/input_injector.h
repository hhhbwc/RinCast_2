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
    const double monW = double(monitorRect.right) - double(monitorRect.left) - 1.0;
    const double monH = double(monitorRect.bottom) - double(monitorRect.top) - 1.0;
    const double px = double(monitorRect.left) + double(u) * monW;
    const double py = double(monitorRect.top) + double(v) * monH;
    const double normX = vw > 1 ? (px - double(vx)) * 65535.0 / double(vw - 1) : 0.0;
    const double normY = vh > 1 ? (py - double(vy)) * 65535.0 / double(vh - 1) : 0.0;
    // Clamp in double before rounding: lround of an out-of-range value is unspecified.
    outDx = LONG(std::lround(std::clamp(normX, 0.0, 65535.0)));
    outDy = LONG(std::lround(std::clamp(normY, 0.0, 65535.0)));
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
// When useVirtualKeys is true (Windows Lock Screen / LogonUI.exe and UAC secure desktop),
// printable ASCII (0x20..0x7E) uses real virtual-key + hardware scan codes (with Shift/Ctrl/Alt
// modifiers from VkKeyScanExW) so password/PIN fields accept them instead of dropping KEYEVENTF_UNICODE.
// When useVirtualKeys is false (normal Default desktop), text uses KEYEVENTF_UNICODE so CJK IMEs
// (e.g. Microsoft Pinyin / Japanese / Korean) never hijack ASCII input into composition buffers.
inline std::vector<std::vector<INPUT>> BuildTextInputBatches(const std::wstring& text, size_t maxBatch = 64,
                                                             bool useVirtualKeys = false, HKL hkl = nullptr,
                                                             bool capsLockOn = false) {
    const size_t limit = std::max<size_t>(8, maxBatch);
    const HKL layout = hkl ? hkl : GetKeyboardLayout(0);
    std::vector<std::vector<INPUT>> batches;
    std::vector<INPUT> cur;
    auto pushAtomic = [&](const std::vector<INPUT>& seq) {
        if (seq.empty()) return;
        if (cur.size() + seq.size() > limit && !cur.empty()) {
            batches.push_back(std::move(cur));
            cur.clear();
        }
        cur.insert(cur.end(), seq.begin(), seq.end());
    };
    auto makeVkInput = [&](WORD vk, bool down) -> INPUT {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        const UINT vsc = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, layout);
        in.ki.wScan = WORD(vsc & 0xFFu);
        const bool ext = (vsc & 0xFF00u) == 0xE000u || vk == VK_RMENU || vk == VK_RCONTROL ||
                         vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END ||
                         vk == VK_PRIOR || vk == VK_NEXT || vk == VK_LEFT || vk == VK_RIGHT ||
                         vk == VK_UP || vk == VK_DOWN || vk == VK_DIVIDE;
        in.ki.dwFlags = (down ? 0u : KEYEVENTF_KEYUP) | (ext ? KEYEVENTF_EXTENDEDKEY : 0u);
        return in;
    };
    std::vector<INPUT> seq;
    seq.reserve(8);
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        seq.clear();
        if (c == L'\r' || c == L'\n') {
            if (c == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;  // CRLF = single Return
            seq.push_back(makeVkInput(VK_RETURN, true));
            seq.push_back(makeVkInput(VK_RETURN, false));
            pushAtomic(seq);
            continue;
        }
        if (c == L'\t') {
            seq.push_back(makeVkInput(VK_TAB, true));
            seq.push_back(makeVkInput(VK_TAB, false));
            pushAtomic(seq);
            continue;
        }
        if (useVirtualKeys && c >= 0x20 && c <= 0x7E) {
            const SHORT vkScan = VkKeyScanExW(c, layout);
            const BYTE vk = LOBYTE(vkScan);
            BYTE mods = HIBYTE(vkScan);
            if (vkScan != -1 && vk != 0 && vk != 0xFF && (mods & ~0x07u) == 0) {
                if (capsLockOn && ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'))) {
                    mods ^= 0x01u;  // Invert Shift so ASCII letter case is exact even when CapsLock is active.
                }
                if (mods & 0x02u) seq.push_back(makeVkInput(VK_LCONTROL, true));
                if (mods & 0x04u) seq.push_back(makeVkInput(VK_LMENU, true));
                if (mods & 0x01u) seq.push_back(makeVkInput(VK_LSHIFT, true));
                seq.push_back(makeVkInput(vk, true));
                seq.push_back(makeVkInput(vk, false));
                if (mods & 0x01u) seq.push_back(makeVkInput(VK_LSHIFT, false));
                if (mods & 0x04u) seq.push_back(makeVkInput(VK_LMENU, false));
                if (mods & 0x02u) seq.push_back(makeVkInput(VK_LCONTROL, false));
                pushAtomic(seq);
                continue;
            }
        }
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = c;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags |= KEYEVENTF_KEYUP;
        seq.push_back(down);
        seq.push_back(up);
        pushAtomic(seq);
    }
    if (!cur.empty()) batches.push_back(std::move(cur));
    return batches;
}
// Configures the authenticated random-named CaptureHost pipe (optional; when unset, local SendInput only).
void ConfigureCaptureHost(const std::wstring& pipeName, const std::wstring& nonceHex);
// Discovers capture-pipe.json written by RinCastService (verifying the pipe is live when not service-supervised).
bool TryConfigureCaptureHostFromDisk(bool supervisedByService);
bool GetCaptureHostConfig(std::wstring& outPipePath, uint8_t outNonce[16]);
bool IsCaptureHostConnected();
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
