#include "input_injector.h"
#include "pipe_reconnect_policy.h"
#include "rc/platform.h"
#include "util.h"

#include <objbase.h>
#include <shellapi.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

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
thread_local bool g_inReleaseAll = false;

std::vector<INPUT> BuildHeldReleaseBatch() {
    std::set<int> buttons;
    std::set<unsigned short> keys;
    {
        std::lock_guard lock(g_mutex);
        buttons = g_buttonsDown;
        keys = g_keysDown;
        g_buttonsDown.clear();
        g_keysDown.clear();
        g_wheelX = 0.f;
        g_wheelY = 0.f;
    }
    std::vector<INPUT> out;
    out.reserve(buttons.size() + keys.size());
    for (int b : buttons) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        switch (b) {
            case 0: in.mi.dwFlags = MOUSEEVENTF_LEFTUP; break;
            case 1: in.mi.dwFlags = MOUSEEVENTF_RIGHTUP; break;
            case 2: in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP; break;
            case 3:
            case 4:
                in.mi.dwFlags = MOUSEEVENTF_XUP;
                in.mi.mouseData = b == 3 ? XBUTTON1 : XBUTTON2;
                break;
            default: continue;
        }
        out.push_back(in);
    }
    for (unsigned short vk : keys) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) & 0xFF);
        in.ki.dwFlags = KEYEVENTF_KEYUP | (IsExtended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
        out.push_back(in);
    }
    return out;
}

// Async CaptureHost sender: keeps the network receive thread completely non-blocking.
struct CapturePipeState {
    static constexpr size_t kQueueCap = 256;
    static constexpr uint32_t kIpcMagic = 0x52434348u;
    static constexpr uint32_t kOpSendInput = 1;
    static constexpr uint32_t kOpAuth = 2;

#pragma pack(push, 1)
    struct IpcHandshake {
        uint32_t magic;
        uint32_t op;
        uint8_t nonce[16];
    };
    struct IpcInputHeader {
        uint32_t magic;
        uint32_t op;
        uint64_t seq;
        uint32_t count;
    };
#pragma pack(pop)

    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable doneCv;
    std::deque<std::vector<INPUT>> queue;
    std::wstring pipePath;
    uint8_t nonce[16]{};
    uint32_t expectedServerPid = 0;
    bool configured = false;
    bool stop = false;
    bool workerDone = true;
    uint64_t generation = 0;
    uint64_t dropped = 0;
    std::thread worker;

    static bool ParseHex16(const std::wstring& hex, uint8_t out[16]) {
        if (hex.size() != 32) return false;
        auto val = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
            if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
            return -1;
        };
        for (int i = 0; i < 16; ++i) {
            const int hi = val(hex[i * 2]);
            const int lo = val(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out[i] = uint8_t((hi << 4) | lo);
        }
        return true;
    }

    static bool WriteAll(HANDLE h, const void* buf, DWORD len) {
        const auto* p = static_cast<const uint8_t*>(buf);
        DWORD total = 0;
        while (total < len) {
            DWORD w = 0;
            if (!WriteFile(h, p + total, len - total, &w, nullptr) || w == 0) return false;
            total += w;
        }
        return true;
    }

    static bool ReadAll(HANDLE h, void* buf, DWORD len) {
        auto* p = static_cast<uint8_t*>(buf);
        DWORD total = 0;
        while (total < len) {
            DWORD r = 0;
            if (!ReadFile(h, p + total, len - total, &r, nullptr) || r == 0) return false;
            total += r;
        }
        return true;
    }

    void RunWorker(uint64_t myGen) {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        uint64_t seq = 0;
        DWORD backoffMs = 250;
        ULONGLONG nextConnectMs = 0;
        bool fastRetryUsed = false;
        int connectFails = 0;

        auto isStale = [&]() -> bool {
            std::lock_guard lock(mutex);
            return stop || generation != myGen;
        };

        auto releaseHeldOnDisconnect = [&] {
            if (isStale()) return;
            std::vector<INPUT> rel = BuildHeldReleaseBatch();
            if (rel.empty()) return;
            g_inReleaseAll = true;
            const UINT localSent = SendInput(UINT(rel.size()), rel.data(), sizeof(INPUT));
            g_inReleaseAll = false;
            if (localSent == 0) {
                // Likely on a secure desktop where local SendInput is blocked: prepend key-ups
                // in chunks <= 64 so they are never dropped even under queue pressure.
                std::lock_guard lock(mutex);
                if (!stop && generation == myGen) {
                    std::vector<std::vector<INPUT>> chunks;
                    for (size_t off = 0; off < rel.size(); off += 64) {
                        const size_t n = std::min<size_t>(64, rel.size() - off);
                        chunks.emplace_back(rel.begin() + off, rel.begin() + off + n);
                    }
                    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
                        if (queue.size() >= kQueueCap) queue.pop_back();
                        queue.push_front(std::move(*it));
                    }
                }
            }
        };

        auto closePipe = [&](bool releaseHeld) {
            if (pipe != INVALID_HANDLE_VALUE) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                if (releaseHeld) releaseHeldOnDisconnect();
            }
        };

        auto reloadPipeInfo = [&]() -> bool {
            std::vector<uint8_t> bytes;
            if (!ReadFileBytes(DataDir() / L"capture-pipe.json", bytes)) return false;
            try {
                const json j = json::parse(bytes.begin(), bytes.end());
                if (j.is_object() && j.contains("pipe") && j["pipe"].is_string() && j.contains("nonce") &&
                    j["nonce"].is_string()) {
                    const std::wstring newPipe = Widen(j["pipe"].get<std::string>());
                    uint8_t newNonce[16]{};
                    if (!newPipe.empty() && ParseHex16(Widen(j["nonce"].get<std::string>()), newNonce)) {
                        const std::wstring newPath = L"\\\\.\\pipe\\" + newPipe;
                        uint32_t newPid = 0;
                        if (j.contains("pid") && j["pid"].is_number_unsigned()) newPid = j["pid"].get<uint32_t>();
                        std::lock_guard lock(mutex);
                        const bool changed = (newPath != pipePath) || (std::memcmp(nonce, newNonce, 16) != 0) ||
                                             (newPid != 0 && newPid != expectedServerPid);
                        pipePath = newPath;
                        std::memcpy(nonce, newNonce, 16);
                        expectedServerPid = newPid;
                        return changed;
                    }
                }
            } catch (...) {
            }
            return false;
        };

        auto ensureConnected = [&]() -> bool {
            if (pipe != INVALID_HANDLE_VALUE) return true;
            const ULONGLONG now = GetTickCount64();
            if (now < nextConnectMs) return false;

            std::wstring path;
            uint8_t nonceCopy[16]{};
            uint32_t expectedPidCopy = 0;
            {
                std::lock_guard lock(mutex);
                if (!configured || stop) return false;
                path = pipePath;
                std::memcpy(nonceCopy, nonce, 16);
                expectedPidCopy = expectedServerPid;
            }
            if (expectedPidCopy == 0) {
                reloadPipeInfo();
                std::lock_guard lock(mutex);
                path = pipePath;
                std::memcpy(nonceCopy, nonce, 16);
                expectedPidCopy = expectedServerPid;
            }

            auto handleFail = [&] {
                ++connectFails;
                const bool changed = reloadPipeInfo();
                const uint32_t delay = rc_ipc::ComputePipeRetryDelayMs(reinterpret_cast<uint32_t&>(backoffMs), changed,
                                                                        fastRetryUsed, 250, 1500);
                nextConnectMs = now + delay;
            };

            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                handleFail();
                return false;
            }
            if (expectedPidCopy != 0) {
                ULONG serverPid = 0;
                if (!GetNamedPipeServerProcessId(h, &serverPid) || serverPid != expectedPidCopy) {
                    RC_LOGW("InputInjector: unexpected pipe server pid=%lu (expected=%u); rejecting",
                            serverPid, expectedPidCopy);
                    CloseHandle(h);
                    handleFail();
                    return false;
                }
            }

            IpcHandshake hs{kIpcMagic, kOpAuth, {}};
            std::memcpy(hs.nonce, nonceCopy, 16);
            uint32_t authReply = 0;
            if (!WriteAll(h, &hs, sizeof(hs)) || !ReadAll(h, &authReply, sizeof(authReply)) || authReply != 1) {
                CloseHandle(h);
                handleFail();
                return false;
            }

            pipe = h;
            seq = 0;
            backoffMs = 250;
            fastRetryUsed = false;
            connectFails = 0;
            return true;
        };

        while (true) {
            std::vector<INPUT> batch;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return stop || generation != myGen || !queue.empty(); });
                if (stop || generation != myGen) break;
                if (pipe == INVALID_HANDLE_VALUE) {
                    const ULONGLONG now = GetTickCount64();
                    if (now < nextConnectMs) {
                        const ULONGLONG waitMs = std::min<ULONGLONG>(nextConnectMs - now, 250);
                        cv.wait_for(lock, std::chrono::milliseconds(waitMs),
                                    [&] { return stop || generation != myGen; });
                        continue;
                    }
                }
                if (queue.empty()) continue;
                batch = std::move(queue.front());
                queue.pop_front();
            }
            if (batch.empty() || batch.size() > 64) continue;
            if (!ensureConnected()) {
                {
                    std::lock_guard lock(mutex);
                    if (!stop && generation == myGen && queue.size() < kQueueCap) {
                        queue.push_front(std::move(batch));
                    }
                }
                g_blocked.store(true, std::memory_order_relaxed);
                continue;
            }
            IpcInputHeader hdr{kIpcMagic, kOpSendInput, ++seq, uint32_t(batch.size())};
            uint32_t sent = 0;
            if (!WriteAll(pipe, &hdr, sizeof(hdr)) ||
                !WriteAll(pipe, batch.data(), DWORD(batch.size() * sizeof(INPUT))) ||
                !ReadAll(pipe, &sent, sizeof(sent))) {
                closePipe(true);
                g_blocked.store(true, std::memory_order_relaxed);
                continue;
            }
            g_blocked.store(sent == 0, std::memory_order_relaxed);
        }
        closePipe(false);
        {
            std::lock_guard lock(mutex);
            workerDone = true;
        }
        doneCv.notify_all();
    }

    bool Enqueue(const INPUT* inputs, UINT count) {
        if (!inputs || count == 0 || count > 64) return false;
        std::lock_guard lock(mutex);
        if (!configured || stop) return false;
        if (queue.size() >= kQueueCap) {
            queue.pop_front();
            ++dropped;
        }
        queue.emplace_back(inputs, inputs + count);
        cv.notify_one();
        return true;
    }
};

CapturePipeState g_capturePipe;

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
    if (sent == 0 && !g_inReleaseAll && g_capturePipe.Enqueue(inputs, count)) {
        return;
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
    INPUT ins[2]{};
    UINT count = 0;
    {
        std::lock_guard lock(g_mutex);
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
    }
    if (count) Send(ins, count);
}

void Key(unsigned short vk, bool down) {
    if (vk == 0 || vk > 254) return;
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
    auto batches = BuildTextInputBatches(text, 64);
    for (auto& batch : batches) {
        if (!batch.empty()) Send(batch.data(), UINT(batch.size()));
    }
}

void TogglePcKeyboard() {
    if (IsRunningAsSystem()) {
        RC_LOGW("Refusing TogglePcKeyboard ShellExecute under SYSTEM context");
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
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring oskPath = std::wstring(sysDir) + L"\\osk.exe";
        ShellExecuteW(nullptr, L"open", oskPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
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

void ConfigureCaptureHost(const std::wstring& pipeName, const std::wstring& nonceHex) {
    uint8_t nonce[16]{};
    if (pipeName.empty() || !CapturePipeState::ParseHex16(nonceHex, nonce)) return;
    ShutdownCaptureHost();
    uint64_t gen = 0;
    {
        std::lock_guard lock(g_capturePipe.mutex);
        g_capturePipe.pipePath = L"\\\\.\\pipe\\" + pipeName;
        std::memcpy(g_capturePipe.nonce, nonce, 16);
        g_capturePipe.expectedServerPid = 0;
        g_capturePipe.configured = true;
        g_capturePipe.stop = false;
        g_capturePipe.workerDone = false;
        g_capturePipe.queue.clear();
        gen = ++g_capturePipe.generation;
    }
    g_capturePipe.worker = std::thread([gen] { g_capturePipe.RunWorker(gen); });
}

void ShutdownCaptureHost() {
    {
        std::lock_guard lock(g_capturePipe.mutex);
        g_capturePipe.stop = true;
        g_capturePipe.configured = false;
        ++g_capturePipe.generation;
        g_capturePipe.queue.clear();
    }
    g_capturePipe.cv.notify_all();
    if (g_capturePipe.worker.joinable()) {
        // Cancel any blocking synchronous pipe ReadFile/WriteFile so shutdown never hangs.
        CancelSynchronousIo(reinterpret_cast<HANDLE>(g_capturePipe.worker.native_handle()));
        std::unique_lock lock(g_capturePipe.mutex);
        const bool finished = g_capturePipe.doneCv.wait_for(
            lock, std::chrono::seconds(3), [&] { return g_capturePipe.workerDone; });
        lock.unlock();
        if (finished) {
            g_capturePipe.worker.join();
        } else {
            g_capturePipe.worker.detach();
        }
    }
}

bool GetCaptureHostConfig(std::wstring& outPipePath, uint8_t outNonce[16]) {
    std::lock_guard lock(g_capturePipe.mutex);
    if (!g_capturePipe.configured || g_capturePipe.pipePath.empty()) return false;
    outPipePath = g_capturePipe.pipePath;
    std::memcpy(outNonce, g_capturePipe.nonce, 16);
    return true;
}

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
