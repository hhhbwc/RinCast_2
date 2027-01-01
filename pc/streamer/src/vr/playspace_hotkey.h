// Global low-level keyboard hook (WH_KEYBOARD_LL) for PC-side Space Drag / Space Turn.
// Runs without admin privileges on a dedicated message-pump thread when enabled.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include "playspace_math.h"

namespace rcs {

enum class PlayspaceModifier : int {
    CtrlAlt = 0,
    CtrlShift = 1,
    AltShift = 2,
};

struct PlayspaceHotkeyConfig {
    bool enabled = false;
    PlayspaceModifier modifier = PlayspaceModifier::CtrlAlt;
    float moveSpeedMps = 1.5f;
    float turnSpeedDegPerSec = 90.0f;
};

struct PlayspaceDelta {
    float dx = 0.f;
    float dy = 0.f;
    float dz = 0.f;
    float dYawRad = 0.f;
    bool NonZero() const {
        return std::fabs(dx) > 1e-7f || std::fabs(dy) > 1e-7f ||
               std::fabs(dz) > 1e-7f || std::fabs(dYawRad) > 1e-7f;
    }
};

// Pure state machine for WH_KEYBOARD_LL key tracking, modifier gating, focus-loss
// recovery, and stale-key timeout auto-stop. Tested offline without Win32 hooks.
class PlayspaceHotkeyState {
   public:
    static constexpr int64_t kStaleKeyTimeoutNs = 2'000'000'000LL;  // 2 s without key event -> auto-stop
    static constexpr double kMaxTickDtSec = 0.1;

    static constexpr uint32_t kVkControl = 0x11;
    static constexpr uint32_t kVkLControl = 0xA2;
    static constexpr uint32_t kVkRControl = 0xA3;
    static constexpr uint32_t kVkMenu = 0x12;
    static constexpr uint32_t kVkLMenu = 0xA4;
    static constexpr uint32_t kVkRMenu = 0xA5;
    static constexpr uint32_t kVkShift = 0x10;
    static constexpr uint32_t kVkLShift = 0xA0;
    static constexpr uint32_t kVkRShift = 0xA1;
    static constexpr uint32_t kVkLeft = 0x25;
    static constexpr uint32_t kVkRight = 0x27;

    void Configure(const PlayspaceHotkeyConfig& cfg) {
        m_cfg = cfg;
        m_cfg.moveSpeedMps = std::clamp(std::isfinite(cfg.moveSpeedMps) ? cfg.moveSpeedMps : 1.5f, 0.1f, 10.0f);
        m_cfg.turnSpeedDegPerSec =
            std::clamp(std::isfinite(cfg.turnSpeedDegPerSec) ? cfg.turnSpeedDegPerSec : 90.0f, 15.0f, 360.0f);
        if (!m_cfg.enabled) ResetKeys();
    }

    void ResetKeys() {
        m_ctrl = m_alt = m_shift = false;
        m_w = m_s = m_a = m_d = m_q = m_e = m_left = m_right = false;
        m_lastKeyEventNs = 0;
        m_lastTickNs = 0;
    }

    void OnFocusLost() { ResetKeys(); }

    // Returns true if the hook should swallow this key event.
    // Never swallows key-up, modifier keys, or any key while disabled / modifier not held.
    bool OnKeyEvent(uint32_t vk, bool isDown, int64_t nowNs) {
        if (!m_cfg.enabled) return false;

        if (vk == kVkControl || vk == kVkLControl || vk == kVkRControl) {
            m_ctrl = isDown;
            if (!isDown && !ModifierHeld()) ClearActions();
            return false;
        }
        if (vk == kVkMenu || vk == kVkLMenu || vk == kVkRMenu) {
            m_alt = isDown;
            if (!isDown && !ModifierHeld()) ClearActions();
            return false;
        }
        if (vk == kVkShift || vk == kVkLShift || vk == kVkRShift) {
            m_shift = isDown;
            if (!isDown && !ModifierHeld()) ClearActions();
            return false;
        }

        bool* slot = ActionSlot(vk);
        if (!slot) return false;

        if (!isDown) {
            *slot = false;
            return false;  // Never swallow key-up so foreground apps never see stuck keys
        }

        if (!ModifierHeld()) {
            // Modifier not held: pass normal key straight through to foreground app.
            return false;
        }

        const bool wasActive = AnyActionHeld();
        *slot = true;
        m_lastKeyEventNs = nowNs;
        if (!wasActive) m_lastTickNs = nowNs;
        return true;  // Swallow action key-down only while modifier is held
    }

    bool ModifierHeld() const {
        switch (m_cfg.modifier) {
            case PlayspaceModifier::CtrlAlt:   return m_ctrl && m_alt;
            case PlayspaceModifier::CtrlShift: return m_ctrl && m_shift;
            case PlayspaceModifier::AltShift:  return m_alt && m_shift;
        }
        return false;
    }

    bool AnyActionHeld() const {
        return m_w || m_s || m_a || m_d || m_q || m_e || m_left || m_right;
    }

    PlayspaceDelta Tick(int64_t nowNs, float currentYawRad) {
        PlayspaceDelta delta{};
        if (!m_cfg.enabled || !ModifierHeld() || !AnyActionHeld()) {
            if (!ModifierHeld()) ClearActions();
            m_lastTickNs = nowNs;
            return delta;
        }
        if (m_lastKeyEventNs > 0 && (nowNs - m_lastKeyEventNs) > kStaleKeyTimeoutNs) {
            ResetKeys();
            return delta;
        }
        const double rawDt = m_lastTickNs > 0 ? double(nowNs - m_lastTickNs) / 1e9 : 0.0;
        m_lastTickNs = nowNs;
        const float dt = float(std::clamp(rawDt, 0.0, kMaxTickDtSec));
        if (dt <= 0.f) return delta;

        const float fwd = (m_w ? 1.f : 0.f) - (m_s ? 1.f : 0.f);
        const float right = (m_d ? 1.f : 0.f) - (m_a ? 1.f : 0.f);
        const float up = (m_q ? 1.f : 0.f) - (m_e ? 1.f : 0.f);
        const float turn = (m_left ? 1.f : 0.f) - (m_right ? 1.f : 0.f);

        const float moveStep = m_cfg.moveSpeedMps * dt;
        // Local horizontal axes: forward = (0, 0, -1), right = (1, 0, 0), rotated by currentYawRad.
        const float localMove[3] = {right * moveStep, up * moveStep, -fwd * moveStep};
        float worldMove[3];
        rcvr::RotateVecY(localMove, currentYawRad, worldMove);
        delta.dx = worldMove[0];
        delta.dy = worldMove[1];
        delta.dz = worldMove[2];
        delta.dYawRad = turn * (m_cfg.turnSpeedDegPerSec * (rcvr::kPlayspacePi / 180.f)) * dt;
        return delta;
    }

   private:
    bool* ActionSlot(uint32_t vk) {
        switch (vk) {
            case 'W': return &m_w;
            case 'S': return &m_s;
            case 'A': return &m_a;
            case 'D': return &m_d;
            case 'Q': return &m_q;
            case 'E': return &m_e;
            case kVkLeft: return &m_left;
            case kVkRight: return &m_right;
            default: return nullptr;
        }
    }

    void ClearActions() {
        m_w = m_s = m_a = m_d = m_q = m_e = m_left = m_right = false;
    }

    PlayspaceHotkeyConfig m_cfg{};
    bool m_ctrl = false, m_alt = false, m_shift = false;
    bool m_w = false, m_s = false, m_a = false, m_d = false;
    bool m_q = false, m_e = false, m_left = false, m_right = false;
    int64_t m_lastKeyEventNs = 0;
    int64_t m_lastTickNs = 0;
};

class PlayspaceHotkey {
   public:
    using DeltaCallback = std::function<void(float dx, float dy, float dz, float dYawRad)>;
    using YawProvider = std::function<float()>;

    PlayspaceHotkey() = default;
    ~PlayspaceHotkey();

    PlayspaceHotkey(const PlayspaceHotkey&) = delete;
    PlayspaceHotkey& operator=(const PlayspaceHotkey&) = delete;

    void SetDeltaCallback(DeltaCallback onDelta, YawProvider getYaw = nullptr);
    void Configure(const PlayspaceHotkeyConfig& cfg);
    void Stop();

   private:
    void StartThreadLocked();
    void StopThreadLocked();
    void HookThreadMain();
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);

    mutable std::mutex m_mutex;
    PlayspaceHotkeyState m_state;
    PlayspaceHotkeyConfig m_cfg{};
    DeltaCallback m_onDelta;
    YawProvider m_getYaw;

    std::thread m_thread;
    std::atomic<uint32_t> m_threadId{0};
    std::atomic<bool> m_running{false};
};

}  // namespace rcs
