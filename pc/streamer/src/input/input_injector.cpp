#include "input_injector.h"
#include "pipe_reconnect_policy.h"
#include "queue_freshness.h"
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
std::atomic<uint64_t> g_rxMoves{0};
std::atomic<uint64_t> g_rxButtons{0};
std::atomic<uint64_t> g_rxWheels{0};
std::atomic<uint64_t> g_rxKeys{0};
std::atomic<uint64_t> g_txBatches{0};
std::atomic<uint64_t> g_txEvents{0};
std::atomic<uint64_t> g_txSent{0};
std::atomic<uint64_t> g_queueDrops{0};
std::atomic<ULONGLONG> g_lastDiagLogMs{0};
std::atomic<ULONGLONG> g_lastDropLogMs{0};
std::atomic<uint64_t> g_lastLoggedActivity{0};
thread_local bool g_inReleaseAll = false;

void NoteQueueDrop(uint64_t totalDrops, size_t cap) {
    const ULONGLONG now = GetTickCount64();
    ULONGLONG prev = g_lastDropLogMs.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < 10000) return;
    if (!g_lastDropLogMs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;
    RC_LOGW("InputInjector: CaptureHost input queue full (%zu); evicted old event(s) (totalDrops=%llu)",
            cap, static_cast<unsigned long long>(totalDrops));
}

// Logs a compact 30 s summary strictly when new input activity arrived, so stuck buttons or
// silent CaptureHost stalls show up in streamer.log without adding noise during VR-only play.
void MaybeLogInputStats() {
    const uint64_t moves = g_rxMoves.load(std::memory_order_relaxed);
    const uint64_t btns = g_rxButtons.load(std::memory_order_relaxed);
    const uint64_t wheels = g_rxWheels.load(std::memory_order_relaxed);
    const uint64_t keys = g_rxKeys.load(std::memory_order_relaxed);
    const uint64_t totalRx = moves + btns + wheels + keys;
    if (totalRx == 0 || totalRx == g_lastLoggedActivity.load(std::memory_order_relaxed)) return;
    const ULONGLONG now = GetTickCount64();
    ULONGLONG prev = g_lastDiagLogMs.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < 30000) return;
    if (!g_lastDiagLogMs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;
    g_lastLoggedActivity.store(totalRx, std::memory_order_relaxed);
    size_t heldBtns = 0;
    size_t heldKeys = 0;
    {
        std::lock_guard lock(g_mutex);
        heldBtns = g_buttonsDown.size();
        heldKeys = g_keysDown.size();
    }
    RC_LOGI("InputInjector stats: rx(move=%llu btn=%llu wheel=%llu key=%llu) tx(batches=%llu events=%llu sent=%llu) "
            "queueDrops=%llu held(btns=%zu keys=%zu)",
            static_cast<unsigned long long>(moves), static_cast<unsigned long long>(btns),
            static_cast<unsigned long long>(wheels), static_cast<unsigned long long>(keys),
            static_cast<unsigned long long>(g_txBatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_txEvents.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_txSent.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_queueDrops.load(std::memory_order_relaxed)),
            heldBtns, heldKeys);
}

// The one place where "Windows is not taking the headset's input" changes, so the log says when it
// began, why, and when it was over. The home page card follows the same flag.
void SetInputBlocked(bool blocked, const char* why) {
    if (g_blocked.exchange(blocked, std::memory_order_relaxed) == blocked) return;
    if (blocked) RC_LOGW("InputInjector: input refused (%s)", why);
    else RC_LOGI("InputInjector: input works again (%s)", why);
}

// A readable reason for SendInput() not getting through in Send().
std::string DescribeLocalRefusal(bool targetElevated, UINT sent, UINT count, bool captureHostConfigured) {
    std::string why = targetElevated ? "the window in front runs as administrator, and Windows drops input "
                                       "coming from a streamer that does not"
                                     : "Windows did not take the input";
    if (sent < count) why += rc::StrFormat("; SendInput accepted only %u of %u events", sent, count);
    if (!captureHostConfigured) why += "; RinCastService is not running, so there is no CaptureHost to go through";
    return why;
}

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

bool IsTargetWindowElevated(const INPUT* inputs, UINT count, bool* outActionable = nullptr);

// Best-effort local SendInput for release events. Appends to outUnsent any events that cannot be
// confirmed delivered locally: either SendInput returned < n (e.g. Winlogon/UAC secure desktop)
// or the target window is elevated (where win32k UIPI silently drops Medium-IL SendInput despite
// returning sent == n).
void TryLocalReleaseInputs(const std::vector<INPUT>& inputs, std::vector<INPUT>& outUnsent) {
    if (inputs.empty()) return;
    g_inReleaseAll = true;
    for (size_t off = 0; off < inputs.size(); off += 64) {
        const UINT n = UINT(std::min<size_t>(64, inputs.size() - off));
        const INPUT* chunk = inputs.data() + off;
        const bool targetElevated = IsTargetWindowElevated(chunk, n);
        const UINT localSent = SendInput(n, const_cast<INPUT*>(chunk), sizeof(INPUT));
        if (targetElevated) {
            outUnsent.insert(outUnsent.end(), chunk, chunk + n);
        } else if (localSent < n) {
            outUnsent.insert(outUnsent.end(), chunk + localSent, chunk + n);
        }
    }
    g_inReleaseAll = false;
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
    static constexpr uint32_t kOpSendSas = 3;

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
    std::deque<QueuedInputBatch> queue;
    std::vector<INPUT> unsentReleases;
    std::wstring pipePath;
    uint8_t nonce[16]{};
    uint32_t expectedServerPid = 0;
    bool draining = false;
    bool batchInFlight = false;
    bool stop = false;
    bool workerDone = false;
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> connected{false};
    // P1-2: request time in GetTickCount64() ms, 0 = none. Requests older than kStaleSasMs
    // are dropped instead of opening the secure desktop late.
    std::atomic<uint64_t> sendSasRequestedMs{0};
    uint64_t dropped = 0;
    ULONGLONG lastDistinctReleaseWarnMs = 0;

    ~CapturePipeWorker() {
        if (stopEvent) {
            CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
    }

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

    static constexpr DWORD kIoTimeoutMs = 1000;

    static bool TransferAllWithTimeout(HANDLE h, void* buf, DWORD len, bool isWrite, HANDLE stopEv) {
        HANDLE ioEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEv) return false;
        auto* p = static_cast<uint8_t*>(buf);
        const ULONGLONG deadline = GetTickCount64() + kIoTimeoutMs;
        DWORD total = 0;
        bool ok = true;
        while (total < len) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                SetLastError(ERROR_SEM_TIMEOUT);
                ok = false;
                break;
            }
            ResetEvent(ioEv);
            OVERLAPPED ov{};
            ov.hEvent = ioEv;
            DWORD chunk = 0;
            const BOOL issued = isWrite ? WriteFile(h, p + total, len - total, &chunk, &ov)
                                        : ReadFile(h, p + total, len - total, &chunk, &ov);
            if (!issued) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    ok = false;
                    break;
                }
                const ULONGLONG cur = GetTickCount64();
                const DWORD remain = cur < deadline ? DWORD(deadline - cur) : 0;
                HANDLE waits[2]{ioEv, stopEv};
                const DWORD waitCount = stopEv ? 2u : 1u;
                const DWORD wr = WaitForMultipleObjects(waitCount, waits, FALSE, remain);
                if (wr != WAIT_OBJECT_0) {
                    CancelIoEx(h, &ov);
                    DWORD drained = 0;
                    // Wait until the kernel releases the stack-allocated OVERLAPPED before returning.
                    GetOverlappedResult(h, &ov, &drained, TRUE);
                    SetLastError(wr == WAIT_TIMEOUT ? ERROR_SEM_TIMEOUT
                                 : wr == WAIT_OBJECT_0 + 1 ? ERROR_OPERATION_ABORTED
                                                           : ERROR_GEN_FAILURE);
                    ok = false;
                    break;
                }
                if (!GetOverlappedResult(h, &ov, &chunk, FALSE)) {
                    ok = false;
                    break;
                }
            }
            if (chunk == 0) {
                SetLastError(ERROR_BROKEN_PIPE);
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEv);
        return ok;
    }

    static bool WriteAll(HANDLE h, const void* buf, DWORD len, HANDLE stopEv) {
        return TransferAllWithTimeout(h, const_cast<void*>(buf), len, true, stopEv);
    }

    static bool ReadAll(HANDLE h, void* buf, DWORD len, HANDLE stopEv) {
        return TransferAllWithTimeout(h, buf, len, false, stopEv);
    }

    static bool IsAbsoluteMoveOnlyInput(const INPUT& in) {
        if (in.type != INPUT_MOUSE) return false;
        const DWORD flags = in.mi.dwFlags;
        return (flags & MOUSEEVENTF_MOVE) != 0 && (flags & MOUSEEVENTF_ABSOLUTE) != 0 &&
               (flags & ~(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK)) == 0;
    }

    bool EvictOneLocked(bool /*preferBackOnTie*/) {
        if (queue.empty()) return false;
        // 1. Prefer dropping a single absolute pointer move.
        auto it = std::find_if(queue.begin(), queue.end(), [](const QueuedInputBatch& b) {
            return b.inputs.size() == 1 && IsAbsoluteMoveOnlyInput(b.inputs[0]);
        });
        if (it != queue.end()) {
            queue.erase(it);
            ++dropped;
            g_queueDrops.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // 2. Next prefer dropping an oldest batch that carries no release events.
        it = std::find_if(queue.begin(), queue.end(),
                          [](const QueuedInputBatch& b) { return !HasReleaseEvent(b.inputs); });
        if (it != queue.end()) {
            queue.erase(it);
            ++dropped;
            g_queueDrops.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // 3. All queued batches contain releases: strip non-releases from the oldest mixed batch.
        for (auto& b : queue) {
            const bool hasNonRelease = std::any_of(b.inputs.begin(), b.inputs.end(),
                                                   [](const INPUT& in) { return !IsReleaseInput(in); });
            if (!hasNonRelease) continue;
            std::vector<INPUT> onlyRel;
            onlyRel.reserve(b.inputs.size());
            for (const INPUT& in : b.inputs) {
                if (IsReleaseInput(in)) onlyRel.push_back(in);
            }
            if (!onlyRel.empty()) {
                b.inputs.swap(onlyRel);
                ++dropped;
                g_queueDrops.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        // 4. Deduplicate identical release events across pure-release batches.
        std::vector<INPUT> seen;
        for (auto qbIt = queue.begin(); qbIt != queue.end();) {
            for (size_t i = 0; i < qbIt->inputs.size();) {
                const INPUT& cur = qbIt->inputs[i];
                const bool dup = std::any_of(seen.begin(), seen.end(),
                                             [&](const INPUT& s) { return SameReleaseInput(s, cur); });
                if (dup) {
                    qbIt->inputs.erase(qbIt->inputs.begin() + ptrdiff_t(i));
                    if (qbIt->inputs.empty()) queue.erase(qbIt);
                    ++dropped;
                    g_queueDrops.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                seen.push_back(cur);
                ++i;
            }
            ++qbIt;
        }
        // 5. Never silently drop a distinct release event; allow the queue to exceed kQueueCap temporarily.
        const ULONGLONG now = GetTickCount64();
        if (lastDistinctReleaseWarnMs == 0 || now - lastDistinctReleaseWarnMs >= 10000) {
            lastDistinctReleaseWarnMs = now;
            RC_LOGW("InputInjector: CaptureHost queue holds %zu pure distinct release batches; refusing to drop UP events",
                    queue.size());
        }
        return false;
    }

    static void RunWorker(std::shared_ptr<CapturePipeWorker> state) {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        uint64_t seq = 0;
        uint32_t backoffMs = 250;
        ULONGLONG nextConnectMs = 0;
        bool fastRetryUsed = false;
        int connectFails = 0;
        ULONGLONG lastConnectLogMs = 0;
        int lastConnectLogErr = -1;

        auto isStale = [&]() -> bool {
            std::lock_guard lock(state->mutex);
            return state->stop;
        };

        auto releaseHeldOnDisconnect = [&] {
            if (isStale()) return;
            std::vector<INPUT> rel = BuildHeldReleaseBatch();
            // Always strip queued non-release events (down/move/wheel) on disconnect even if
            // held sets are currently empty, so a fast reconnect (<500 ms) cannot replay stale
            // DOWN events after local releases cleared g_keysDown/g_buttonsDown.
            {
                std::lock_guard lock(state->mutex);
                if (!state->stop) StripNonReleasesInQueue(state->queue);
            }
            if (rel.empty()) return;
            std::vector<INPUT> unsent;
            TryLocalReleaseInputs(rel, unsent);
            if (!unsent.empty()) {
                // Secure desktop, elevated UIPI target, or partial injection: prepend unsent
                // releases in chunks <= 64 so they are never dropped even under queue pressure.
                RC_LOGW("InputInjector: %zu of %zu key/mouse releases could not be confirmed locally after the pipe "
                        "broke; queueing for CaptureHost",
                        unsent.size(), rel.size());
                std::lock_guard lock(state->mutex);
                if (!state->stop) {
                    std::vector<std::vector<INPUT>> chunks;
                    for (size_t off = 0; off < unsent.size(); off += 64) {
                        const size_t n = std::min<size_t>(64, unsent.size() - off);
                        chunks.emplace_back(unsent.begin() + off, unsent.begin() + off + n);
                    }
                    for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) {
                        if (state->queue.size() >= kQueueCap) state->EvictOneLocked(true);
                        state->queue.push_front(QueuedInputBatch{std::move(*it), GetTickCount64()});
                    }
                }
            }
        };

        auto closePipe = [&](bool releaseHeld, const char* why) {
            state->connected.store(false, std::memory_order_release);
            if (pipe != INVALID_HANDLE_VALUE) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                if (isStale()) {
                    RC_LOGI("InputInjector: CaptureHost pipe closed (%s)", why);
                } else {
                    RC_LOGW("InputInjector: CaptureHost pipe closed (%s); held keys and buttons are released, input older than 0.5 s queued while the pipe is down is dropped, and the connection is retried",
                            why);
                }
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
                        if (j.contains("pid") && j["pid"].is_number_unsigned()) {
                            const uint64_t rawPid = j["pid"].get<uint64_t>();
                            if (rawPid > 0 && rawPid <= UINT32_MAX) newPid = static_cast<uint32_t>(rawPid);
                        }
                        std::lock_guard lock(state->mutex);
                        if (state->stop) return false;
                        const bool pipeChanged = newPath != state->pipePath;
                        const bool nonceChanged = std::memcmp(state->nonce, newNonce, 16) != 0;
                        const bool changed = pipeChanged || nonceChanged ||
                                             (newPid != 0 && newPid != state->expectedServerPid);
                        state->pipePath = newPath;
                        std::memcpy(state->nonce, newNonce, 16);
                        // A rotated pipe (or a fresh nonce written by a restarted service) with
                        // capturePid=0 is the service's initial write; drop the old CaptureHost PID
                        // instead of validating the new pipe against it.
                        if (newPid != 0 || pipeChanged || nonceChanged) state->expectedServerPid = newPid;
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

            // Said once per cause and then once a minute, so a long log still shows it was true
            // around the time something went wrong without a line every retry.
            auto noteConnectFail = [&](const char* why, DWORD err) {
                if (!why) return;
                const ULONGLONG t = GetTickCount64();
                if (int(err) == lastConnectLogErr && lastConnectLogMs != 0 && t - lastConnectLogMs < 60000) return;
                lastConnectLogMs = t;
                lastConnectLogErr = int(err);
                if (err != ERROR_SUCCESS) {
                    RC_LOGW("InputInjector: no CaptureHost connection (%s, err=%lu); until it is back, windows "
                            "running as administrator and the lock screen take no input",
                            why, err);
                } else {
                    RC_LOGW("InputInjector: no CaptureHost connection (%s); until it is back, windows running as "
                            "administrator and the lock screen take no input",
                            why);
                }
            };

            auto handleFail = [&](const char* why, DWORD err) {
                ++connectFails;
                noteConnectFail(why, err);
                const bool changed = reloadPipeInfo();
                const uint32_t delay = rc_ipc::ComputePipeRetryDelayMs(backoffMs, changed, fastRetryUsed, 250, 1500);
                nextConnectMs = now + delay;
            };

            if (path.empty()) {
                handleFail("RinCastService has not published its input pipe", ERROR_SUCCESS);
                return false;
            }

            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                handleFail("the CaptureHost input pipe is not open", err);
                return false;
            }
            if (expectedPidCopy == 0) {
                CloseHandle(h);
                handleFail("CaptureHost PID not yet published", ERROR_SUCCESS);
                return false;
            }
            ULONG serverPid = 0;
            if (!GetNamedPipeServerProcessId(h, &serverPid) || serverPid != expectedPidCopy) {
                RC_LOGW("InputInjector: unexpected pipe server pid=%lu (expected=%u); rejecting",
                        serverPid, expectedPidCopy);
                CloseHandle(h);
                handleFail(nullptr, ERROR_SUCCESS);
                return false;
            }

            IpcHandshake hs{kIpcMagic, kOpAuth, {}};
            std::memcpy(hs.nonce, nonceCopy, 16);
            uint32_t authReply = 0;
            const bool wroteHandshake = WriteAll(h, &hs, sizeof(hs), state->stopEvent);
            const bool gotReply = wroteHandshake && ReadAll(h, &authReply, sizeof(authReply), state->stopEvent);
            if (!gotReply || authReply != 1) {
                const DWORD err = GetLastError();
                CloseHandle(h);
                handleFail(gotReply ? "CaptureHost refused the handshake" : "the pipe broke during the handshake",
                           gotReply ? ERROR_SUCCESS : err);
                return false;
            }

            pipe = h;
            seq = 0;
            backoffMs = 250;
            fastRetryUsed = false;
            if (connectFails > 0) {
                RC_LOGI("InputInjector: CaptureHost pipe is back after %d failed connection attempts", connectFails);
            }
            connectFails = 0;
            lastConnectLogErr = -1;
            state->connected.store(true, std::memory_order_release);
            if (!isStale()) SetInputBlocked(false, "CaptureHost is connected");
            RC_LOGI("InputInjector: connected to CaptureHost input pipe");
            return true;
        };

        uint32_t releaseRetryStreak = 0;
        while (true) {
            // Proactively maintain the privileged CaptureHost connection so clicks/keys into
            // elevated (High IL) apps and Winlogon route through LocalSystem without UIPI drops.
            bool drainingNow = false;
            {
                std::lock_guard lock(state->mutex);
                if (state->stop) break;
                drainingNow = state->draining;
            }
            if (pipe == INVALID_HANDLE_VALUE && !drainingNow) {
                const ULONGLONG now = GetTickCount64();
                if (now >= nextConnectMs) {
                    ensureConnected();
                }
            }

            std::vector<INPUT> batch;
            uint64_t batchEnqueuedMs = 0;
            bool haveBatchEnqueued = false;
            bool haveNonReleaseEnqueued = false;
            size_t droppedStale = 0;
            uint64_t oldestDroppedAgeMs = 0;
            uint64_t sasRequestedMs = 0;
            {
                std::unique_lock lock(state->mutex);
                if (state->stop) break;
                if (pipe == INVALID_HANDLE_VALUE) {
                    if (state->draining) {
                        state->doneCv.notify_all();
                        break;
                    }
                    // Keeps the flag set only while queued input is still worth sending (fresh,
                    // or a release that never expires); not a change, so not logged: the pipe
                    // closing and reopening were, and a click on an ordinary window in between
                    // may have logged "works again" for the local route.
                    if (HasFreshQueuedInput(state->queue, GetTickCount64())) {
                        g_blocked.store(true, std::memory_order_relaxed);
                    }
                    const ULONGLONG now = GetTickCount64();
                    const ULONGLONG waitMs =
                        now < nextConnectMs ? std::min<ULONGLONG>(nextConnectMs - now, 250) : 0;
                    // Sleep through reconnect backoff without spinning even when queue is non-empty.
                    if (waitMs > 0) {
                        state->cv.wait_for(lock, std::chrono::milliseconds(waitMs),
                                           [&] { return state->stop || state->draining; });
                    }
                    if (state->stop) break;
                    continue;
                } else {
                    state->cv.wait(lock, [&] {
                        return state->stop || state->draining || !state->queue.empty() ||
                               state->sendSasRequestedMs.load(std::memory_order_acquire) != 0;
                    });
                }
                if (state->stop) break;
                if (state->queue.empty()) {
                    if (state->draining) {
                        state->doneCv.notify_all();
                        break;
                    }
                    const uint64_t pendingSasMs = state->sendSasRequestedMs.load(std::memory_order_acquire);
                    if (pendingSasMs != 0) {
                        sasRequestedMs = pendingSasMs;
                    } else {
                        continue;
                    }
                } else {
                    // P1-2: drop input that waited in the queue while the pipe was down. Releases
                    // (key-up / mouse-up) never expire; a stale mixed batch keeps only its releases.
                    const ULONGLONG dequeueMs = GetTickCount64();
                    auto takeFresh = [&]() {
                        QueuedInputBatch queued = std::move(state->queue.front());
                        state->queue.pop_front();
                        PrunedInputBatch pruned = PruneStaleBatch(queued, dequeueMs);
                        if (!pruned.inputs.empty()) {
                            const bool hasNonRelease =
                                std::any_of(pruned.inputs.begin(), pruned.inputs.end(),
                                            [](const INPUT& in) { return !IsReleaseInput(in); });
                            if (hasNonRelease) {
                                batchEnqueuedMs = haveNonReleaseEnqueued
                                                      ? std::min<uint64_t>(batchEnqueuedMs, queued.enqueuedMs)
                                                      : queued.enqueuedMs;
                                haveNonReleaseEnqueued = true;
                                haveBatchEnqueued = true;
                            } else if (!haveBatchEnqueued) {
                                batchEnqueuedMs = queued.enqueuedMs;
                                haveBatchEnqueued = true;
                            }
                        }
                        if (pruned.dropped > 0) {
                            droppedStale += pruned.dropped;
                            oldestDroppedAgeMs = std::max(oldestDroppedAgeMs, pruned.oldestDroppedAgeMs);
                        }
                        return pruned.inputs;
                    };
                    batch = takeFresh();
                    // Drain consecutive queued batches up to the 64-INPUT IPC limit to cut pipe round-trips.
                    while (!state->queue.empty() && batch.size() + state->queue.front().inputs.size() <= 64) {
                        std::vector<INPUT> next = takeFresh();
                        batch.insert(batch.end(), next.begin(), next.end());
                    }
                    if (!batch.empty() && batch.size() <= 64) {
                        state->batchInFlight = true;
                    }
                }
            }
            if (sasRequestedMs != 0) {
                if (!SasRequestFresh(sasRequestedMs, GetTickCount64())) {
                    uint64_t expected = sasRequestedMs;
                    if (state->sendSasRequestedMs.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                        RC_LOGW("InputInjector: Ctrl+Alt+Del request was older than 2 s; dropped");
                    }
                } else if (ensureConnected()) {
                    uint64_t expected = sasRequestedMs;
                    if (state->sendSasRequestedMs.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                        IpcInputHeader sasHdr{kIpcMagic, kOpSendSas, ++seq, 0};
                        uint32_t sasReply = 0;
                        if (!WriteAll(pipe, &sasHdr, sizeof(sasHdr), state->stopEvent) ||
                            !ReadAll(pipe, &sasReply, sizeof(sasReply), state->stopEvent)) {
                            const DWORD err = GetLastError();
                            RC_LOGW("InputInjector: Ctrl+Alt+Del was not delivered (the CaptureHost pipe failed, err=%lu)",
                                    err);
                            closePipe(true, "the Ctrl+Alt+Del request failed on the pipe");
                        } else if (sasReply == 0) {
                            RC_LOGW("InputInjector: CaptureHost reported Ctrl+Alt+Del failed (reply=0)");
                        } else {
                            RC_LOGI("InputInjector: Ctrl+Alt+Del sent through CaptureHost (reply=%u)", sasReply);
                        }
                    }
                }
                continue;
            }
            auto finishInFlight = [&] {
                std::lock_guard lock(state->mutex);
                state->batchInFlight = false;
                if (state->draining && state->queue.empty()) state->doneCv.notify_all();
            };
            if (droppedStale > 0) {
                RC_LOGI("InputInjector: dropped %zu input events queued while the CaptureHost pipe was down (oldest %llu ms)",
                        droppedStale, static_cast<unsigned long long>(oldestDroppedAgeMs));
            }
            if (batch.empty() || batch.size() > 64) {
                finishInFlight();
                continue;
            }
            if (!ensureConnected()) {
                bool stillActive = false;
                {
                    std::lock_guard lock(state->mutex);
                    state->batchInFlight = false;
                    stillActive = !state->stop;
                    if (stillActive) {
                        if (state->queue.size() < kQueueCap) {
                            state->queue.push_front(QueuedInputBatch{std::move(batch), batchEnqueuedMs});
                        } else if (HasReleaseEvent(batch)) {
                            state->EvictOneLocked(true);
                            state->queue.push_front(QueuedInputBatch{std::move(batch), batchEnqueuedMs});
                        } else {
                            ++state->dropped;
                        }
                    }
                    if (state->draining && state->queue.empty()) state->doneCv.notify_all();
                }
                if (stillActive) SetInputBlocked(true, "the CaptureHost pipe went away while input was on its way");
                continue;
            }
            IpcInputHeader hdr{kIpcMagic, kOpSendInput, ++seq, uint32_t(batch.size())};
            uint32_t sent = 0;
            if (!WriteAll(pipe, &hdr, sizeof(hdr), state->stopEvent) ||
                !WriteAll(pipe, batch.data(), DWORD(batch.size() * sizeof(INPUT)), state->stopEvent) ||
                !ReadAll(pipe, &sent, sizeof(sent), state->stopEvent)) {
                const DWORD err = GetLastError();
                // Preserve key-up / mouse-up events from the failed batch (their held state was
                // already removed before Send(), so BuildHeldReleaseBatch() will not emit them).
                std::vector<INPUT> failedUps;
                for (const INPUT& in : batch) {
                    if (IsReleaseInput(in)) failedUps.push_back(in);
                }
                closePipe(true, rc::StrFormat("sending input failed with err=%lu", err).c_str());
                if (!failedUps.empty()) {
                    std::vector<INPUT> remaining;
                    TryLocalReleaseInputs(failedUps, remaining);
                    if (!remaining.empty()) {
                        std::lock_guard lock(state->mutex);
                        if (!state->stop) {
                            if (state->queue.size() >= kQueueCap) state->EvictOneLocked(true);
                            state->queue.push_front(QueuedInputBatch{std::move(remaining), GetTickCount64()});
                        } else {
                            state->unsentReleases.insert(state->unsentReleases.end(), remaining.begin(),
                                                         remaining.end());
                        }
                    }
                }
                finishInFlight();
                if (!isStale()) SetInputBlocked(true, "the CaptureHost pipe broke while sending input");
                continue;
            }
            if (sent < batch.size()) {
                std::vector<INPUT> tailUps;
                for (size_t i = sent; i < batch.size(); ++i) {
                    if (IsReleaseInput(batch[i])) tailUps.push_back(batch[i]);
                }
                if (!tailUps.empty()) {
                    std::vector<INPUT> remaining;
                    TryLocalReleaseInputs(tailUps, remaining);
                    if (!remaining.empty()) {
                        if (releaseRetryStreak < 10) {
                            const uint32_t delayMs = std::min<uint32_t>(50u * (releaseRetryStreak + 1u), 250u);
                            ++releaseRetryStreak;
                            std::unique_lock lock(state->mutex);
                            state->cv.wait_for(lock, std::chrono::milliseconds(delayMs),
                                               [&] { return state->stop || state->draining; });
                            if (state->stop || state->draining) {
                                // Shutdown() is draining: hand the unsent releases over instead of
                                // re-queueing them and blocking the bounded drain window.
                                state->unsentReleases.insert(state->unsentReleases.end(), remaining.begin(),
                                                             remaining.end());
                            } else {
                                if (state->queue.size() >= kQueueCap) state->EvictOneLocked(true);
                                state->queue.push_front(QueuedInputBatch{std::move(remaining), GetTickCount64()});
                            }
                        } else {
                            RC_LOGW("InputInjector: %zu release event(s) could not be delivered after %u partial "
                                    "SendInput retries",
                                    remaining.size(), releaseRetryStreak);
                        }
                    } else {
                        releaseRetryStreak = 0;
                    }
                } else {
                    releaseRetryStreak = 0;
                }
            } else {
                releaseRetryStreak = 0;
            }
            finishInFlight();
            if (!isStale()) {
                g_txBatches.fetch_add(1, std::memory_order_relaxed);
                g_txEvents.fetch_add(batch.size(), std::memory_order_relaxed);
                g_txSent.fetch_add(sent, std::memory_order_relaxed);
                if (sent < batch.size()) {
                    SetInputBlocked(true, rc::StrFormat("CaptureHost injected only %u of %u input events", sent,
                                                        unsigned(batch.size())).c_str());
                } else {
                    SetInputBlocked(false, "CaptureHost is injecting input again");
                }
                MaybeLogInputStats();
            }
        }
        closePipe(false, "the streamer is stopping");
        {
            std::lock_guard lock(state->mutex);
            state->batchInFlight = false;
            state->workerDone = true;
        }
        state->doneCv.notify_all();
    }

    bool Enqueue(const INPUT* inputs, UINT count) {
        if (!inputs || count == 0 || count > 64) return false;
        const uint64_t enqueuedMs = GetTickCount64();
        bool evicted = false;
        uint64_t totalDrops = 0;
        {
            std::lock_guard lock(mutex);
            if (stop || draining) return false;
            // Coalesce consecutive absolute move-only events at the tail to avoid flooding the IPC queue.
            if (count == 1 && IsAbsoluteMoveOnlyInput(inputs[0]) && !queue.empty() &&
                queue.back().inputs.size() == 1 && IsAbsoluteMoveOnlyInput(queue.back().inputs[0])) {
                queue.back().inputs[0] = inputs[0];
                queue.back().enqueuedMs = enqueuedMs;  // the pointer that survived is the newest one
                cv.notify_one();
                return true;
            }
            if (queue.size() >= kQueueCap) {
                evicted = EvictOneLocked(false);
                if (evicted) totalDrops = g_queueDrops.load(std::memory_order_relaxed);
            }
            queue.push_back(QueuedInputBatch{std::vector<INPUT>(inputs, inputs + count), enqueuedMs});
            cv.notify_one();
        }
        if (evicted) NoteQueueDrop(totalDrops, kQueueCap);
        return true;
    }
};

struct CapturePipeState {
    std::mutex lifecycleMutex;
    std::mutex activeMutex;
    std::shared_ptr<CapturePipeWorker> active;
    std::thread worker;

    bool IsConfigured() {
        std::lock_guard lock(activeMutex);
        return active != nullptr;
    }

    bool IsConnected() {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        return w && w->connected.load(std::memory_order_acquire);
    }

    void StripQueuedNonReleases() {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        if (w) {
            std::lock_guard lock(w->mutex);
            if (!w->stop) StripNonReleasesInQueue(w->queue);
        }
    }

    void StripMatchingQueuedDowns(const INPUT& release) {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        if (w) {
            std::lock_guard lock(w->mutex);
            if (!w->stop) rcs::input::StripMatchingQueuedDowns(w->queue, release);
        }
    }

    void RequestSendSas() {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        if (w) {
            {
                std::lock_guard lock(w->mutex);
                if (w->stop || w->draining) return;
                const uint64_t nowMs = GetTickCount64();
                w->sendSasRequestedMs.store(nowMs ? nowMs : 1, std::memory_order_release);
            }
            w->cv.notify_one();
        }
    }

    bool Enqueue(const INPUT* inputs, UINT count) {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        return w && w->Enqueue(inputs, count);
    }

    void ShutdownLocked(std::vector<INPUT>* outCarryoverReleases = nullptr) {
        std::shared_ptr<CapturePipeWorker> oldWorker;
        std::thread oldThread;
        {
            std::lock_guard lock(activeMutex);
            oldWorker = std::move(active);
            oldThread = std::move(worker);
        }
        // Bounded FIFO drain before stopping: lets queued releases and any in-flight DOWN batch
        // complete on CaptureHost in order so local fallback never races an in-flight WriteAll(DOWN).
        if (oldWorker && oldWorker->connected.load(std::memory_order_acquire)) {
            {
                std::lock_guard lock(oldWorker->mutex);
                oldWorker->draining = true;
            }
            oldWorker->cv.notify_all();
            const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            std::unique_lock lock(oldWorker->mutex);
            oldWorker->doneCv.wait_until(lock, drainDeadline, [&] {
                return oldWorker->workerDone || !oldWorker->connected.load(std::memory_order_acquire) ||
                       (oldWorker->queue.empty() && !oldWorker->batchInFlight);
            });
        }
        if (oldWorker) {
            {
                std::lock_guard lock(oldWorker->mutex);
                oldWorker->stop = true;
            }
            if (oldWorker->stopEvent) SetEvent(oldWorker->stopEvent);
            oldWorker->cv.notify_all();
        }
        if (oldThread.joinable()) {
            bool finished = false;
            if (oldWorker) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (!finished) {
                    // Re-issue CancelSynchronousIo across wait slices in case the worker is blocked
                    // inside CreateFileW rather than overlapped ReadFile/WriteFile.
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
        std::vector<INPUT> carryover;
        if (oldWorker) {
            std::vector<INPUT> pendingReleases;
            {
                std::lock_guard lock(oldWorker->mutex);
                for (const auto& qb : oldWorker->queue) {
                    for (const INPUT& in : qb.inputs) {
                        if (IsReleaseInput(in)) pendingReleases.push_back(in);
                    }
                }
                oldWorker->queue.clear();
                pendingReleases.insert(pendingReleases.end(), oldWorker->unsentReleases.begin(),
                                       oldWorker->unsentReleases.end());
                oldWorker->unsentReleases.clear();
            }
            TryLocalReleaseInputs(pendingReleases, carryover);
        }
        if (!carryover.empty()) {
            if (outCarryoverReleases) {
                outCarryoverReleases->insert(outCarryoverReleases->end(), carryover.begin(), carryover.end());
            } else {
                RC_LOGW("InputInjector: %zu key/mouse release(s) could not be delivered during shutdown",
                        carryover.size());
            }
        }
    }
};

CapturePipeState g_capturePipe;

bool EnqueueAllToCapturePipe(const INPUT* inputs, UINT count) {
    for (UINT off = 0; off < count; off += 64) {
        const UINT n = std::min<UINT>(64, count - off);
        if (!g_capturePipe.Enqueue(inputs + off, n)) return false;
    }
    return true;
}

// Detects whether the target window (foreground for keyboard, cursor window for mouse) runs
// at a higher Integrity Level than this Medium-IL process (where SendInput returns sent == count
// while win32k UIPI silently drops the events).
bool IsProcessElevatedAboveSelf(DWORD pid) {
    if (pid == 0 || pid == GetCurrentProcessId() || IsElevated()) return false;
    static thread_local DWORD cachedPid = 0;
    static thread_local ULONGLONG cachedMs = 0;
    static thread_local bool cachedElevated = false;
    const ULONGLONG now = GetTickCount64();
    if (pid == cachedPid && now - cachedMs < 100) return cachedElevated;

    bool elevated = false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        elevated = (GetLastError() == ERROR_ACCESS_DENIED);
    } else {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
            elevated = (GetLastError() == ERROR_ACCESS_DENIED);
        } else {
            BYTE buf[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]{};
            DWORD needed = 0;
            if (GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof(buf), &needed)) {
                const auto* tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
                if (tml->Label.Sid) {
                    const PUCHAR countPtr = GetSidSubAuthorityCount(tml->Label.Sid);
                    if (countPtr && *countPtr > 0) {
                        const DWORD rid = *GetSidSubAuthority(tml->Label.Sid, DWORD(*countPtr - 1));
                        elevated = (rid > SECURITY_MANDATORY_MEDIUM_RID);
                    }
                }
            }
            CloseHandle(tok);
        }
        CloseHandle(proc);
    }
    cachedPid = pid;
    cachedMs = now;
    cachedElevated = elevated;
    return elevated;
}

bool IsTargetWindowElevated(const INPUT* inputs, UINT count, bool* outActionable) {
    if (outActionable) *outActionable = false;
    if (!inputs || count == 0) return false;
    bool hasKey = false;
    bool hasMouseAction = false;
    bool hasMouseRelease = false;
    for (UINT i = 0; i < count; ++i) {
        if (inputs[i].type == INPUT_KEYBOARD) {
            hasKey = true;
        } else if (inputs[i].type == INPUT_MOUSE) {
            if (inputs[i].mi.dwFlags &
                (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_MIDDLEDOWN | MOUSEEVENTF_XDOWN |
                 MOUSEEVENTF_WHEEL | MOUSEEVENTF_HWHEEL)) {
                hasMouseAction = true;
            }
            if (inputs[i].mi.dwFlags &
                (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP)) {
                hasMouseRelease = true;
            }
        }
    }
    if (outActionable) *outActionable = hasKey || hasMouseAction;
    if (IsElevated()) return false;
    auto isHwndElevated = [](HWND w) -> bool {
        if (!w) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        return IsProcessElevatedAboveSelf(pid);
    };
    if ((hasKey || hasMouseRelease) && isHwndElevated(GetForegroundWindow())) return true;
    if (hasMouseAction || hasMouseRelease) {
        POINT pt{};
        if (GetCursorPos(&pt)) {
            HWND target = WindowFromPoint(pt);
            if (target) {
                HWND root = GetAncestor(target, GA_ROOT);
                if (root) target = root;
                if (isHwndElevated(target)) return true;
            }
        }
    }
    return false;
}

bool IsSecureInputDesktopActive() {
    HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desk) {
        // Medium-IL Streamer gets ERROR_ACCESS_DENIED while Winlogon / UAC secure desktop is active.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    wchar_t name[256]{};
    DWORD needed = 0;
    const bool ok = GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(desk);
    return ok && _wcsicmp(name, L"Default") != 0;
}

void Send(INPUT* inputs, UINT count, bool* outEnqueuedToPipe = nullptr) {
    if (outEnqueuedToPipe) *outEnqueuedToPipe = false;
    if (!inputs || count == 0) return;
    // Primary path: when the privileged LocalSystem CaptureHost pipe is connected, route all
    // input through it directly. Medium-IL SendInput returns sent == count even when win32k
    // UIPI silently drops clicks/keys aimed at elevated (High IL / requireAdministrator) apps.
    if (!g_inReleaseAll && g_capturePipe.IsConnected()) {
        if (EnqueueAllToCapturePipe(inputs, count)) {
            if (outEnqueuedToPipe) *outEnqueuedToPipe = true;
            return;
        }
    }

    static thread_local ULONGLONG lastCheckMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - lastCheckMs >= 100) {
        lastCheckMs = nowMs;
        SwitchThreadToInputDesktop();
    }

    bool actionable = false;
    const bool targetElevated = IsTargetWindowElevated(inputs, count, &actionable);
    if (targetElevated && !g_inReleaseAll && g_capturePipe.IsConfigured()) {
        if (EnqueueAllToCapturePipe(inputs, count)) {
            if (outEnqueuedToPipe) *outEnqueuedToPipe = true;
            return;
        }
    }

    UINT sent = SendInput(count, inputs, sizeof(INPUT));
    if (sent < count) {
        lastCheckMs = nowMs;
        if (SwitchThreadToInputDesktop()) {
            sent += SendInput(count - sent, inputs + sent, sizeof(INPUT));
        }
    }
    if (sent < count && !g_inReleaseAll) {
        if (EnqueueAllToCapturePipe(inputs + sent, count - sent)) {
            if (outEnqueuedToPipe) *outEnqueuedToPipe = true;
            return;
        }
    }
    const bool blocked = (sent < count) || targetElevated;
    if (targetElevated && !g_capturePipe.IsConfigured()) {
        static std::atomic<ULONGLONG> lastWarnMs{0};
        ULONGLONG prev = lastWarnMs.load(std::memory_order_relaxed);
        if (nowMs - prev >= 30000 && lastWarnMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
            RC_LOGW("InputInjector: foreground/target window is elevated (High IL) and CaptureHost is not connected; "
                    "install/start RinCastService to control elevated apps and Lock Screen");
        }
    }
    // Only clear g_blocked on actionable key/click/wheel events so high-rate MoveMouse / button-up
    // events do not erase the elevated-window blocked indicator before App::Tick() observes it.
    if (blocked || actionable) {
        if (blocked == g_blocked.load(std::memory_order_relaxed)) return;
        SetInputBlocked(blocked, blocked ? DescribeLocalRefusal(targetElevated, sent, count,
                                                                g_capturePipe.IsConfigured()).c_str()
                                         : "the window in front takes input again");
    }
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
    g_rxMoves.fetch_add(1, std::memory_order_relaxed);
    Send(&in, 1);
    MaybeLogInputStats();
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
    g_rxButtons.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_mutex);
        if (down)
            g_buttonsDown.insert(button);
        else
            g_buttonsDown.erase(button);
        bool enqueuedToPipe = false;
        Send(&in, 1, &enqueuedToPipe);
        if (!down && !enqueuedToPipe && g_capturePipe.IsConfigured()) {
            g_capturePipe.StripMatchingQueuedDowns(in);
        }
    }
    MaybeLogInputStats();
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
    if (count) {
        g_rxWheels.fetch_add(1, std::memory_order_relaxed);
        Send(ins, count);
        MaybeLogInputStats();
    }
}

void Key(unsigned short vk, bool down) {
    if (vk == 0 || vk > 254 || vk == VK_PACKET) return;
    INPUT in{};
    FillKeyInput(in, vk, down);
    bool triggerSas = false;
    g_rxKeys.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_mutex);
        if (down) {
            if (vk == VK_DELETE) {
                const bool ctrl = g_keysDown.count(VK_CONTROL) || g_keysDown.count(VK_LCONTROL) ||
                                  g_keysDown.count(VK_RCONTROL);
                const bool alt = g_keysDown.count(VK_MENU) || g_keysDown.count(VK_LMENU) ||
                                 g_keysDown.count(VK_RMENU);
                triggerSas = ctrl && alt;
            }
            if (triggerSas) {
                // Release held modifiers/keys before requesting SAS and skip forwarding
                // KEYDOWN(VK_DELETE) into Winlogon while Ctrl/Alt are held.
                g_capturePipe.StripQueuedNonReleases();
                std::vector<INPUT> rel = BuildHeldReleaseBatchLocked();
                for (size_t off = 0; off < rel.size(); off += 64) {
                    const UINT n = UINT(std::min<size_t>(64, rel.size() - off));
                    Send(rel.data() + off, n);
                }
                if (g_capturePipe.IsConfigured()) {
                    RC_LOGI("InputInjector: Ctrl+Alt+Del requested; sending it through CaptureHost");
                    g_capturePipe.RequestSendSas();
                } else {
                    RC_LOGW("InputInjector: Ctrl+Alt+Del cannot be sent: CaptureHost is not available "
                            "(is RinCastService running?)");
                }
            } else {
                g_keysDown.insert(vk);
                Send(&in, 1);
            }
        } else {
            g_keysDown.erase(vk);
            bool enqueuedToPipe = false;
            Send(&in, 1, &enqueuedToPipe);
            if (!enqueuedToPipe && g_capturePipe.IsConfigured()) {
                g_capturePipe.StripMatchingQueuedDowns(in);
            }
        }
    }
    MaybeLogInputStats();
}

void Text(const std::wstring& text) {
    if (text.empty()) return;
    const bool useVirtualKeys = IsSecureInputDesktopActive();
    if (useVirtualKeys) {
        // Never logs the text itself, and not more often than every 10 s.
        static std::atomic<ULONGLONG> lastNoteMs{0};
        const ULONGLONG now = GetTickCount64();
        ULONGLONG prev = lastNoteMs.load(std::memory_order_relaxed);
        if (now - prev >= 10000 && lastNoteMs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) {
            RC_LOGI("InputInjector: secure desktop is in front (lock screen or UAC prompt): typing key by key "
                    "instead of as text");
        }
    }
    const HWND fg = GetForegroundWindow();
    const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    HKL layout = GetKeyboardLayout(fgThread);
    if (!layout) layout = GetKeyboardLayout(0);
    const bool capsOn = (GetKeyState(VK_CAPITAL) & 1) != 0;
    auto batches = BuildTextInputBatches(text, 64, useVirtualKeys, layout, capsOn);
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
    if (toggled) {
        RC_LOGI("InputInjector: PC touch keyboard toggled");
        return;
    }
    std::wstring tabTipPath = L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
    wchar_t commonProgFiles[MAX_PATH]{};
    const DWORD cch = GetEnvironmentVariableW(L"CommonProgramFiles", commonProgFiles, MAX_PATH);
    if (cch > 0 && cch < MAX_PATH) {
        tabTipPath = std::wstring(commonProgFiles) + L"\\microsoft shared\\ink\\TabTip.exe";
    }
    RC_LOGI("InputInjector: PC touch keyboard did not answer; starting the on-screen keyboard instead");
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
    size_t released = 0;
    {
        std::lock_guard lock(g_mutex);
        // Strip queued non-release events first (preserving g_mutex -> activeMutex -> worker->mutex)
        // so a pending DOWN cannot replay after local UP events clear held sets.
        g_capturePipe.StripQueuedNonReleases();
        std::vector<INPUT> rel = BuildHeldReleaseBatchLocked();
        released = rel.size();
        for (size_t off = 0; off < rel.size(); off += 64) {
            const UINT n = UINT(std::min<size_t>(64, rel.size() - off));
            Send(rel.data() + off, n);
        }
    }
    if (released > 0) {
        RC_LOGI("InputInjector: released %zu held key/button event(s) on ReleaseAll", released);
    }
}

bool InputBlocked() { return g_blocked.load(std::memory_order_relaxed); }

void ConfigureCaptureHost(const std::wstring& pipeName, const std::wstring& nonceHex) {
    uint8_t nonce[16]{};
    if (pipeName.empty() || !CapturePipeWorker::ParseHex16(nonceHex, nonce)) return;
    std::lock_guard lifecycleLock(g_capturePipe.lifecycleMutex);
    std::vector<INPUT> carryoverReleases;
    g_capturePipe.ShutdownLocked(&carryoverReleases);
    auto state = std::make_shared<CapturePipeWorker>();
    state->pipePath = L"\\\\.\\pipe\\" + pipeName;
    std::memcpy(state->nonce, nonce, 16);
    state->expectedServerPid = 0;
    state->stop = false;
    state->workerDone = false;
    if (!carryoverReleases.empty()) {
        const uint64_t nowMs = GetTickCount64();
        for (size_t off = 0; off < carryoverReleases.size(); off += 64) {
            const size_t n = std::min<size_t>(64, carryoverReleases.size() - off);
            if (state->queue.size() >= CapturePipeWorker::kQueueCap) state->EvictOneLocked(false);
            state->queue.push_back(QueuedInputBatch{
                std::vector<INPUT>(carryoverReleases.begin() + off, carryoverReleases.begin() + off + n), nowMs});
        }
    }
    RC_LOGI("InputInjector: CaptureHost configured; connecting to its input pipe");
    {
        std::lock_guard activeLock(g_capturePipe.activeMutex);
        g_capturePipe.active = state;
        g_capturePipe.worker = std::thread([state] { CapturePipeWorker::RunWorker(state); });
    }
}

bool TryConfigureCaptureHostFromDisk(bool supervisedByService) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(DataDir() / L"capture-pipe.json", bytes)) return false;
    std::wstring pipeName;
    std::wstring nonceHex;
    uint8_t nonce[16]{};
    try {
        const json j = json::parse(bytes.begin(), bytes.end());
        if (!j.is_object() || !j.contains("pipe") || !j["pipe"].is_string() || !j.contains("nonce") ||
            !j["nonce"].is_string()) {
            return false;
        }
        pipeName = Widen(j["pipe"].get<std::string>());
        nonceHex = Widen(j["nonce"].get<std::string>());
    } catch (...) {
        return false;
    }
    if (pipeName.empty() || !CapturePipeWorker::ParseHex16(nonceHex, nonce)) return false;

    const std::wstring fullPath = L"\\\\.\\pipe\\" + pipeName;
    if (!supervisedByService) {
        // Standalone manual launch: only attach to CaptureHost if its named pipe is actually live
        // (avoids binding to a stale capture-pipe.json left behind by a stopped/crashed service).
        if (!WaitNamedPipeW(fullPath.c_str(), NMPWAIT_NOWAIT)) {
            const DWORD err = GetLastError();
            if (err != ERROR_SEM_TIMEOUT && err != ERROR_PIPE_BUSY) {
                // Asked again every few ticks while it stays this way: said once a minute.
                static std::atomic<ULONGLONG> lastNoteMs{0};
                const ULONGLONG now = GetTickCount64();
                ULONGLONG prev = lastNoteMs.load(std::memory_order_relaxed);
                if (now - prev >= 60000 && lastNoteMs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) {
                    RC_LOGW("InputInjector: RinCastService left its input pipe behind but none is listening "
                            "(err=%lu); it is not running or still starting",
                            err);
                }
                return false;
            }
        }
    }

    std::wstring curPath;
    uint8_t curNonce[16]{};
    if (GetCaptureHostConfig(curPath, curNonce) && curPath == fullPath && std::memcmp(curNonce, nonce, 16) == 0) {
        return true;
    }
    ConfigureCaptureHost(pipeName, nonceHex);
    return true;
}

bool IsCaptureHostConnected() { return g_capturePipe.IsConnected(); }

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

