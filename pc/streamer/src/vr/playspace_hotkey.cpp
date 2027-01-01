#include "playspace_hotkey.h"

#include <windows.h>

#include "rc/platform.h"

namespace rcs {

namespace {

std::atomic<PlayspaceHotkey*> g_activeHotkey{nullptr};

}  // namespace

PlayspaceHotkey::~PlayspaceHotkey() { Stop(); }

void PlayspaceHotkey::SetDeltaCallback(DeltaCallback onDelta, YawProvider getYaw) {
    std::lock_guard lock(m_mutex);
    m_onDelta = std::move(onDelta);
    m_getYaw = std::move(getYaw);
}

void PlayspaceHotkey::Configure(const PlayspaceHotkeyConfig& cfg) {
    std::lock_guard lock(m_mutex);
    m_cfg = cfg;
    m_state.Configure(cfg);
    if (cfg.enabled) {
        if (!m_running.load(std::memory_order_acquire)) StartThreadLocked();
    } else {
        if (m_running.load(std::memory_order_acquire)) StopThreadLocked();
    }
}

void PlayspaceHotkey::Stop() {
    std::lock_guard lock(m_mutex);
    m_cfg.enabled = false;
    m_state.Configure(m_cfg);
    StopThreadLocked();
}

void PlayspaceHotkey::StartThreadLocked() {
    if (m_thread.joinable()) m_thread.join();
    m_running.store(true, std::memory_order_release);
    m_threadId.store(0, std::memory_order_release);
    m_thread = std::thread([this] { HookThreadMain(); });
}

void PlayspaceHotkey::StopThreadLocked() {
    m_running.store(false, std::memory_order_release);
    const uint32_t tid = m_threadId.load(std::memory_order_acquire);
    if (tid != 0) PostThreadMessageW(DWORD(tid), WM_QUIT, 0, 0);
    std::thread toJoin = std::move(m_thread);
    // Release m_mutex while joining so the hook callback cannot deadlock on m_mutex.
    m_mutex.unlock();
    if (toJoin.joinable()) toJoin.join();
    m_mutex.lock();
    m_threadId.store(0, std::memory_order_release);
}

LRESULT CALLBACK PlayspaceHotkey::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam != 0) {
        auto* self = g_activeHotkey.load(std::memory_order_acquire);
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        // Ignore synthetic/injected events (e.g. from desktop input_injector) to avoid loops.
        if (self && kb && !(kb->flags & LLKHF_INJECTED)) {
            const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (isDown || isUp) {
                bool swallow = false;
                {
                    std::lock_guard lock(self->m_mutex);
                    swallow = self->m_state.OnKeyEvent(kb->vkCode, isDown, rcvr::QpcNowNs());
                }
                if (swallow) return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void PlayspaceHotkey::HookThreadMain() {
    // Ensure a message queue exists before exposing our thread ID to StopThreadLocked().
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    m_threadId.store(uint32_t(GetCurrentThreadId()), std::memory_order_release);

    if (!m_running.load(std::memory_order_acquire)) return;

    g_activeHotkey.store(this, std::memory_order_release);
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
    if (!hook) {
        RC_LOGW("Playspace hotkey: SetWindowsHookExW(WH_KEYBOARD_LL) failed (%lu)", GetLastError());
        g_activeHotkey.store(nullptr, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        return;
    }

    // ~60 Hz timer for smooth Space Drag / Space Turn interpolation and focus-loss checks.
    const UINT_PTR timerId = SetTimer(nullptr, 0, 16, nullptr);
    HWND lastForeground = GetForegroundWindow();

    while (m_running.load(std::memory_order_acquire)) {
        const BOOL res = GetMessageW(&msg, nullptr, 0, 0);
        if (res <= 0) break;  // WM_QUIT or error
        if (msg.message == WM_TIMER) {
            const HWND fg = GetForegroundWindow();
            PlayspaceDelta delta{};
            DeltaCallback cb;
            {
                std::lock_guard lock(m_mutex);
                if (fg != lastForeground) {
                    lastForeground = fg;
                    m_state.OnFocusLost();
                } else {
                    const float yaw = m_getYaw ? m_getYaw() : 0.f;
                    delta = m_state.Tick(rcvr::QpcNowNs(), yaw);
                    cb = m_onDelta;
                }
            }
            if (delta.NonZero() && cb) {
                cb(delta.dx, delta.dy, delta.dz, delta.dYawRad);
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (timerId != 0) KillTimer(nullptr, timerId);
    UnhookWindowsHookEx(hook);
    g_activeHotkey.store(nullptr, std::memory_order_release);
    {
        std::lock_guard lock(m_mutex);
        m_state.ResetKeys();
    }
}

}  // namespace rcs
