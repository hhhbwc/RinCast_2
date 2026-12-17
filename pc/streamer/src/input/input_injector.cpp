#include "input_injector.h"
#include "pipe_reconnect_policy.h"
#include "rc/platform.h"
#include "util.h"

#include <objbase.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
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

void FillKeyInput(INPUT& in, unsigned short vk, bool down) {
    in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    const UINT vsc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    in.ki.wScan = WORD(vsc & 0xFFu);
    const bool extended = IsExtended(vk) || ((vsc & 0xFF00u) == 0xE000u);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
}

std::atomic<bool> g_blocked{false};
thread_local bool g_inReleaseAll = false;

std::vector<INPUT> BuildHeldReleaseBatchLocked() {
    std::set<int> buttons = std::move(g_buttonsDown);
    std::set<unsigned short> keys = std::move(g_keysDown);
    g_buttonsDown.clear();
    g_keysDown.clear();
    g_wheelX = 0.f;
    g_wheelY = 0.f;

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
        FillKeyInput(in, vk, false);
        out.push_back(in);
    }
    return out;
}

std::vector<INPUT> BuildHeldReleaseBatch() {
    std::lock_guard lock(g_mutex);
    return BuildHeldReleaseBatchLocked();
}

// Async CaptureHost sender: keeps the network receive thread completely non-blocking.
// Each worker thread owns its own shared_ptr<CapturePipeWorker> so a timed-out detach
// during ShutdownCaptureHost() can never touch destroyed static globals on process exit
// or clobber a subsequent worker's workerDone flag on ConfigureCaptureHost() re-entry.
struct CapturePipeWorker {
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
    bool stop = false;
    bool workerDone = false;
    uint64_t dropped = 0;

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

    static bool IsAbsoluteMoveOnlyInput(const INPUT& in) {
        if (in.type != INPUT_MOUSE) return false;
        const DWORD flags = in.mi.dwFlags;
        return (flags & MOUSEEVENTF_MOVE) != 0 && (flags & MOUSEEVENTF_ABSOLUTE) != 0 &&
               (flags & ~(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK)) == 0;
    }

    static bool HasReleaseEvent(const std::vector<INPUT>& b) {
        for (const INPUT& in : b) {
            if (in.type == INPUT_KEYBOARD && (in.ki.dwFlags & KEYEVENTF_KEYUP)) return true;
            if (in.type == INPUT_MOUSE &&
                (in.mi.dwFlags & (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP))) {
                return true;
            }
        }
        return false;
    }

    void EvictOneLocked(bool preferBackOnTie) {
        if (queue.empty()) return;
        auto it = std::find_if(queue.begin(), queue.end(), [](const std::vector<INPUT>& b) {
            return b.size() == 1 && IsAbsoluteMoveOnlyInput(b[0]);
        });
        if (it == queue.end()) {
            it = std::find_if(queue.begin(), queue.end(),
                              [](const std::vector<INPUT>& b) { return !HasReleaseEvent(b); });
        }
        if (it != queue.end()) {
            queue.erase(it);
        } else if (preferBackOnTie) {
            queue.pop_back();
        } else {
            queue.pop_front();
        }
        ++dropped;
    }

    static void RunWorker(std::shared_ptr<CapturePipeWorker> state) {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        uint64_t seq = 0;
        uint32_t backoffMs = 250;
        ULONGLONG nextConnectMs = 0;
        bool fastRetryUsed = false;
        int connectFails = 0;

        auto isStale = [&]() -> bool {
            std::lock_guard lock(state->mutex);
            return state->stop;
        };

        auto releaseHeldOnDisconnect = [&] {
            if (isStale()) return;
            std::vector<INPUT> rel = BuildHeldReleaseBatch();
            if (rel.empty()) return;
            g_inReleaseAll = true;
            const UINT localSent = SendInput(UINT(rel.size()), rel.data(), sizeof(INPUT));
            g_inReleaseAll = false;
            if (localSent < rel.size()) {
                // Secure desktop or partial injection: prepend only unsent releases in chunks <= 64
                // so they are never dropped even under queue pressure.
                std::lock_guard lock(state->mutex);
                if (!state->stop) {
                    std::vector<std::vector<INPUT>> chunks;
                    for (size_t off = localSent; off < rel.size(); off += 64) {
                        const size_t n = std::min<size_t>(64, rel.size() - off);
                        chunks.emplace_back(rel.begin() + off, rel.begin() + off + n);
                    }
                    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
                        if (state->queue.size() >= kQueueCap) state->EvictOneLocked(true);
                        state->queue.push_front(std::move(*it));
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
            if (isStale()) return false;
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
                        std::lock_guard lock(state->mutex);
                        if (state->stop) return false;
                        const bool changed = (newPath != state->pipePath) ||
                                             (std::memcmp(state->nonce, newNonce, 16) != 0) ||
                                             (newPid != 0 && newPid != state->expectedServerPid);
                        state->pipePath = newPath;
                        std::memcpy(state->nonce, newNonce, 16);
                        state->expectedServerPid = newPid;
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
                std::lock_guard lock(state->mutex);
                if (state->stop) return false;
                path = state->pipePath;
                std::memcpy(nonceCopy, state->nonce, 16);
                expectedPidCopy = state->expectedServerPid;
            }
            if (expectedPidCopy == 0) {
                reloadPipeInfo();
                std::lock_guard lock(state->mutex);
                if (state->stop) return false;
                path = state->pipePath;
                std::memcpy(nonceCopy, state->nonce, 16);
                expectedPidCopy = state->expectedServerPid;
            }

            auto handleFail = [&] {
                ++connectFails;
                const bool changed = reloadPipeInfo();
                const uint32_t delay = rc_ipc::ComputePipeRetryDelayMs(backoffMs, changed, fastRetryUsed, 250, 1500);
                nextConnectMs = now + delay;
            };

            if (path.empty()) {
                handleFail();
                return false;
            }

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
                std::unique_lock lock(state->mutex);
                state->cv.wait(lock, [&] { return state->stop || !state->queue.empty(); });
                if (state->stop) break;
                if (pipe == INVALID_HANDLE_VALUE) {
                    const ULONGLONG now = GetTickCount64();
                    if (now < nextConnectMs) {
                        const ULONGLONG waitMs = std::min<ULONGLONG>(nextConnectMs - now, 250);
                        state->cv.wait_for(lock, std::chrono::milliseconds(waitMs), [&] { return state->stop; });
                        continue;
                    }
                }
                if (state->queue.empty()) continue;
                batch = std::move(state->queue.front());
                state->queue.pop_front();
                // Drain consecutive queued batches up to the 64-INPUT IPC limit to cut pipe round-trips.
                while (!state->queue.empty() && batch.size() + state->queue.front().size() <= 64) {
                    auto& next = state->queue.front();
                    batch.insert(batch.end(), next.begin(), next.end());
                    state->queue.pop_front();
                }
            }
            if (batch.empty() || batch.size() > 64) continue;
            if (!ensureConnected()) {
                bool stillActive = false;
                {
                    std::lock_guard lock(state->mutex);
                    stillActive = !state->stop;
                    if (stillActive) {
                        if (state->queue.size() < kQueueCap) {
                            state->queue.push_front(std::move(batch));
                        } else if (HasReleaseEvent(batch)) {
                            state->EvictOneLocked(true);
                            state->queue.push_front(std::move(batch));
                        } else {
                            ++state->dropped;
                        }
                    }
                }
                if (stillActive) g_blocked.store(true, std::memory_order_relaxed);
                continue;
            }
            IpcInputHeader hdr{kIpcMagic, kOpSendInput, ++seq, uint32_t(batch.size())};
            uint32_t sent = 0;
            if (!WriteAll(pipe, &hdr, sizeof(hdr)) ||
                !WriteAll(pipe, batch.data(), DWORD(batch.size() * sizeof(INPUT))) ||
                !ReadAll(pipe, &sent, sizeof(sent))) {
                // Preserve key-up / mouse-up events from the failed batch (their held state was
                // already removed before Send(), so BuildHeldReleaseBatch() will not emit them).
                std::vector<INPUT> failedUps;
                for (const INPUT& in : batch) {
                    const bool isKeyUp = (in.type == INPUT_KEYBOARD) && ((in.ki.dwFlags & KEYEVENTF_KEYUP) != 0);
                    const bool isMouseUp =
                        (in.type == INPUT_MOUSE) &&
                        ((in.mi.dwFlags &
                          (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP)) != 0);
                    if (isKeyUp || isMouseUp) failedUps.push_back(in);
                }
                closePipe(true);
                if (!failedUps.empty()) {
                    std::lock_guard lock(state->mutex);
                    if (!state->stop) {
                        if (state->queue.size() >= kQueueCap) state->EvictOneLocked(true);
                        state->queue.push_front(std::move(failedUps));
                    }
                }
                if (!isStale()) g_blocked.store(true, std::memory_order_relaxed);
                continue;
            }
            if (!isStale()) g_blocked.store(sent < batch.size(), std::memory_order_relaxed);
        }
        closePipe(false);
        {
            std::lock_guard lock(state->mutex);
            state->workerDone = true;
        }
        state->doneCv.notify_all();
    }

    bool Enqueue(const INPUT* inputs, UINT count) {
        if (!inputs || count == 0 || count > 64) return false;
        std::lock_guard lock(mutex);
        if (stop) return false;
        // Coalesce consecutive absolute move-only events at the tail to avoid flooding the IPC queue.
        if (count == 1 && IsAbsoluteMoveOnlyInput(inputs[0]) && !queue.empty() && queue.back().size() == 1 &&
            IsAbsoluteMoveOnlyInput(queue.back()[0])) {
            queue.back()[0] = inputs[0];
            cv.notify_one();
            return true;
        }
        if (queue.size() >= kQueueCap) {
            EvictOneLocked(false);
        }
        queue.emplace_back(inputs, inputs + count);
        cv.notify_one();
        return true;
    }
};

struct CapturePipeState {
    std::mutex lifecycleMutex;
    std::mutex activeMutex;
    std::shared_ptr<CapturePipeWorker> active;
    std::thread worker;

    bool Enqueue(const INPUT* inputs, UINT count) {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        return w && w->Enqueue(inputs, count);
    }

    void ShutdownLocked() {
        std::shared_ptr<CapturePipeWorker> oldWorker;
        std::thread oldThread;
        {
            std::lock_guard lock(activeMutex);
            oldWorker = std::move(active);
            oldThread = std::move(worker);
        }
        if (oldWorker) {
            {
                std::lock_guard lock(oldWorker->mutex);
                oldWorker->stop = true;
                oldWorker->queue.clear();
            }
            oldWorker->cv.notify_all();
        }
        if (oldThread.joinable()) {
            bool finished = false;
            if (oldWorker) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (!finished) {
                    // Re-issue CancelSynchronousIo across wait slices in case the worker entered
                    // ReadFile/WriteFile right after the first cancellation attempt.
                    CancelSynchronousIo(reinterpret_cast<HANDLE>(oldThread.native_handle()));
                    std::unique_lock lock(oldWorker->mutex);
                    if (oldWorker->workerDone) {
                        finished = true;
                        break;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) break;
                    const auto sliceEnd = std::min(deadline, now + std::chrono::milliseconds(100));
                    finished = oldWorker->doneCv.wait_until(lock, sliceEnd, [&] { return oldWorker->workerDone; });
                }
            } else {
                CancelSynchronousIo(reinterpret_cast<HANDLE>(oldThread.native_handle()));
            }
            if (finished) {
                oldThread.join();
            } else {
                oldThread.detach();
            }
        }
    }
};

CapturePipeState g_capturePipe;

void Send(INPUT* inputs, UINT count) {
    if (!inputs || count == 0) return;
    static thread_local ULONGLONG lastCheckMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - lastCheckMs >= 100) {
        lastCheckMs = nowMs;
        SwitchThreadToInputDesktop();
    }
    UINT sent = SendInput(count, inputs, sizeof(INPUT));
    if (sent < count) {
        lastCheckMs = nowMs;
        if (SwitchThreadToInputDesktop()) {
            sent += SendInput(count - sent, inputs + sent, sizeof(INPUT));
        }
    }
    if (sent < count && !g_inReleaseAll) {
        bool allEnqueued = true;
        for (UINT off = sent; off < count; off += 64) {
            const UINT n = std::min<UINT>(64, count - off);
            if (!g_capturePipe.Enqueue(inputs + off, n)) {
                allEnqueued = false;
                break;
            }
        }
        if (allEnqueued) return;
    }
    g_blocked.store(sent < count, std::memory_order_relaxed);
}

}  // namespace

void MoveMouse(const MonitorInfo& monitor, float u, float v) {
    if (!std::isfinite(u) || !std::isfinite(v)) return;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    LONG dx = 0, dy = 0;
    if (!ComputeVirtualDesktopCursor(monitor.desktopRect, u, v, vx, vy, vw, vh, dx, dy)) return;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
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
    std::lock_guard lock(g_mutex);
    if (down)
        g_buttonsDown.insert(button);
    else
        g_buttonsDown.erase(button);
    Send(&in, 1);
}

void MouseWheel(float dx, float dy) {
    if (!std::isfinite(dx)) dx = 0.f;
    if (!std::isfinite(dy)) dy = 0.f;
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
    if (vk == 0 || vk > 254 || vk == VK_PACKET) return;
    INPUT in{};
    FillKeyInput(in, vk, down);
    std::lock_guard lock(g_mutex);
    if (down)
        g_keysDown.insert(vk);
    else
        g_keysDown.erase(vk);
    Send(&in, 1);
}

void Text(const std::wstring& text) {
    if (text.empty()) return;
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
    std::wstring tabTipPath = L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
    wchar_t commonProgFiles[MAX_PATH]{};
    const DWORD cch = GetEnvironmentVariableW(L"CommonProgramFiles", commonProgFiles, MAX_PATH);
    if (cch > 0 && cch < MAX_PATH) {
        tabTipPath = std::wstring(commonProgFiles) + L"\\microsoft shared\\ink\\TabTip.exe";
    }
    const HINSTANCE r1 = ShellExecuteW(nullptr, L"open", tabTipPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(r1) > 32) return;
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring oskPath = std::wstring(sysDir) + L"\\osk.exe";
        ShellExecuteW(nullptr, L"open", oskPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void ReleaseAll() {
    std::lock_guard lock(g_mutex);
    std::vector<INPUT> rel = BuildHeldReleaseBatchLocked();
    for (size_t off = 0; off < rel.size(); off += 64) {
        const UINT n = UINT(std::min<size_t>(64, rel.size() - off));
        Send(rel.data() + off, n);
    }
}

bool InputBlocked() { return g_blocked.load(std::memory_order_relaxed); }

void ConfigureCaptureHost(const std::wstring& pipeName, const std::wstring& nonceHex) {
    uint8_t nonce[16]{};
    if (pipeName.empty() || !CapturePipeWorker::ParseHex16(nonceHex, nonce)) return;
    std::lock_guard lifecycleLock(g_capturePipe.lifecycleMutex);
    g_capturePipe.ShutdownLocked();
    auto state = std::make_shared<CapturePipeWorker>();
    state->pipePath = L"\\\\.\\pipe\\" + pipeName;
    std::memcpy(state->nonce, nonce, 16);
    state->expectedServerPid = 0;
    state->stop = false;
    state->workerDone = false;
    {
        std::lock_guard activeLock(g_capturePipe.activeMutex);
        g_capturePipe.active = state;
        g_capturePipe.worker = std::thread([state] { CapturePipeWorker::RunWorker(state); });
    }
}

void ShutdownCaptureHost() {
    std::lock_guard lifecycleLock(g_capturePipe.lifecycleMutex);
    g_capturePipe.ShutdownLocked();
}

bool GetCaptureHostConfig(std::wstring& outPipePath, uint8_t outNonce[16]) {
    std::shared_ptr<CapturePipeWorker> state;
    {
        std::lock_guard activeLock(g_capturePipe.activeMutex);
        state = g_capturePipe.active;
    }
    if (!state) return false;
    std::lock_guard lock(state->mutex);
    if (state->stop || state->pipePath.empty()) return false;
    outPipePath = state->pipePath;
    std::memcpy(outNonce, state->nonce, 16);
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

