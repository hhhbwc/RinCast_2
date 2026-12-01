#include "input_injector.h"
#include "rc/platform.h"
#include "util.h"

#include <objbase.h>
#include <shellapi.h>
#include <windows.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <set>

namespace rcs::input {

namespace {

std::mutex g_mutex;
std::set<int> g_buttonsDown;
std::set<unsigned short> g_keysDown;
float g_wheelX = 0, g_wheelY = 0;

bool IsExtended(unsigned short vk) {
    switch (vk) {
        case VK_RMENU: case VK_RCONTROL: case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
        case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        case VK_NUMLOCK: case VK_SNAPSHOT: case VK_DIVIDE: case VK_LWIN: case VK_RWIN: case VK_APPS:
            return true;
    }
    return false;
}

std::atomic<bool> g_blocked{false};

UINT ForwardToCaptureHost(const INPUT* inputs, UINT count) {
    if (!inputs || count == 0 || count > 64) return 0;
    struct IpcHeader {
        uint32_t magic;
        uint32_t op;
        uint32_t count;
    };
    HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\RinCast.CaptureHost", GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 0;

    IpcHeader hdr{0x52434348u, 1u, uint32_t(count)};
    DWORD written = 0;
    uint32_t sent = 0;
    DWORD got = 0;
    const bool ok =
        WriteFile(pipe, &hdr, sizeof(hdr), &written, nullptr) && written == sizeof(hdr) &&
        WriteFile(pipe, inputs, DWORD(count * sizeof(INPUT)), &written, nullptr) &&
        written == DWORD(count * sizeof(INPUT)) &&
        ReadFile(pipe, &sent, sizeof(sent), &got, nullptr) && got == sizeof(sent);
    CloseHandle(pipe);
    return ok ? UINT(sent) : 0;
}

void Send(INPUT* inputs, UINT count) {
    static thread_local ULONGLONG lastCheckMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - lastCheckMs >= 100) {
        lastCheckMs = nowMs;
        SwitchThreadToInputDesktop();
    }
    UINT sent = SendInput(count, inputs, sizeof(INPUT));
    if (sent == 0) {
        lastCheckMs = nowMs;
        if (SwitchThreadToInputDesktop()) {
            sent = SendInput(count, inputs, sizeof(INPUT));
        }
    }
    if (sent == 0) {
        sent = ForwardToCaptureHost(inputs, count);
    }
    g_blocked.store(sent == 0, std::memory_order_relaxed);
}

}  // namespace

void MoveMouse(const MonitorInfo& monitor, float u, float v) {
    if (!std::isfinite(u) || !std::isfinite(v)) return;
    u = std::clamp(u, 0.f, 1.f);
    v = std::clamp(v, 0.f, 1.f);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const float monW = float(std::max<long>(1L, monitor.desktopRect.right - monitor.desktopRect.left - 1));
    const float monH = float(std::max<long>(1L, monitor.desktopRect.bottom - monitor.desktopRect.top - 1));
    const float px = float(monitor.desktopRect.left) + u * monW;
    const float py = float(monitor.desktopRect.top) + v * monH;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = LONG(std::lround((px - vx) * 65535.0 / std::max(vw - 1, 1)));
    in.mi.dy = LONG(std::lround((py - vy) * 65535.0 / std::max(vh - 1, 1)));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    Send(&in, 1);
}

void MouseButton(int button, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (button) {
        case 0: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        case 1: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 2: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        case 3:
        case 4:
            in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = button == 3 ? XBUTTON1 : XBUTTON2;
            break;
        default: return;
    }
    {
        std::lock_guard lock(g_mutex);
        if (down)
            g_buttonsDown.insert(button);
        else
            g_buttonsDown.erase(button);
    }
    Send(&in, 1);
}

void MouseWheel(float dx, float dy) {
    std::lock_guard lock(g_mutex);
    INPUT ins[2]{};
    UINT count = 0;
    int32_t stepY = 0;
    if (ConsumeWheelDelta(g_wheelY, dy, stepY, float(WHEEL_DELTA))) {
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
        ins[count].mi.mouseData = DWORD(LONG(stepY));
        count++;
    }
    int32_t stepX = 0;
    if (ConsumeWheelDelta(g_wheelX, dx, stepX, float(WHEEL_DELTA))) {
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_HWHEEL;
        ins[count].mi.mouseData = DWORD(LONG(stepX));
        count++;
    }
    if (count) Send(ins, count);
}

void Key(unsigned short vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) & 0xFF);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (IsExtended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    {
        std::lock_guard lock(g_mutex);
        if (down)
            g_keysDown.insert(vk);
        else
            g_keysDown.erase(vk);
    }
    Send(&in, 1);
}

void Text(const std::wstring& text) {
    std::vector<INPUT> ins;
    ins.reserve(text.size() * 2);
    for (wchar_t c : text) {
        if (c == L'\n' || c == L'\r') {
            Key(VK_RETURN, true);
            Key(VK_RETURN, false);
            continue;
        }
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = c;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags |= KEYEVENTF_KEYUP;
        ins.push_back(down);
        ins.push_back(up);
    }
    if (!ins.empty()) Send(ins.data(), UINT(ins.size()));
}

void TogglePcKeyboard() {
    if (IsServiceChildMode() || IsRunningAsSystem()) {
        RC_LOGW("Refusing TogglePcKeyboard ShellExecute under SYSTEM service context");
        return;
    }
    const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool needUninit = SUCCEEDED(hrInit);
    bool toggled = false;
    static constexpr GUID kClsidUiHostNoLaunch = {
        0x4CE576FA, 0x83DC, 0x4F88, {0x95, 0x1C, 0x9D, 0x07, 0x82, 0xB4, 0xE3, 0x76}};
    static constexpr GUID kIidITipInvocation = {
        0x37C994E7, 0x432B, 0x4834, {0xA2, 0xF7, 0xDC, 0xE1, 0xF1, 0x3B, 0x83, 0x4B}};
    struct ITipInvocation : public IUnknown {
        virtual HRESULT STDMETHODCALLTYPE Toggle(HWND hwnd) = 0;
    };
    ITipInvocation* tip = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidUiHostNoLaunch, nullptr, CLSCTX_INPROC_HANDLER | CLSCTX_LOCAL_SERVER,
                                   kIidITipInvocation, reinterpret_cast<void**>(&tip))) &&
        tip) {
        toggled = SUCCEEDED(tip->Toggle(GetDesktopWindow()));
        tip->Release();
    }
    if (needUninit) CoUninitialize();
    if (toggled) return;
    const HINSTANCE r1 = ShellExecuteW(
        nullptr, L"open", L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe",
        nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(r1) > 32) return;
    ShellExecuteW(nullptr, L"open", L"osk.exe", nullptr, nullptr, SW_SHOWNORMAL);
}

void ReleaseAll() {
    std::set<int> buttons;
    std::set<unsigned short> keys;
    {
        std::lock_guard lock(g_mutex);
        buttons = g_buttonsDown;
        keys = g_keysDown;
        g_wheelX = 0.f;
        g_wheelY = 0.f;
    }
    for (int b : buttons) MouseButton(b, false);
    for (unsigned short k : keys) Key(k, false);
}

bool InputBlocked() { return g_blocked.load(std::memory_order_relaxed); }

}  // namespace rcs::input

namespace rcs::input {

void WakeDisplays() {
    SetThreadExecutionState(ES_DISPLAY_REQUIRED);
    INPUT ins[2]{};
    ins[0].type = ins[1].type = INPUT_MOUSE;
    ins[0].mi.dx = 1;
    ins[0].mi.dwFlags = MOUSEEVENTF_MOVE;
    ins[1].mi.dx = -1;
    ins[1].mi.dwFlags = MOUSEEVENTF_MOVE;
    Send(ins, 2);
}

}  // namespace rcs::input
