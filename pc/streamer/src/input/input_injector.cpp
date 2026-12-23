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
thread_local bool g_inReleaseAll = false;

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

bool IsReleaseInput(const INPUT& in) {
    if (in.type == INPUT_KEYBOARD) return (in.ki.dwFlags & KEYEVENTF_KEYUP) != 0;
    if (in.type == INPUT_MOUSE) {
        return (in.mi.dwFlags &
                (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP)) != 0;
    }
    return false;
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
    bool stop = false;
    bool workerDone = false;
    std::atomic<bool> connected{false};
    // P1-2: request time in GetTickCount64() ms, 0 = none. Requests older than kStaleSasMs
    // are dropped instead of opening the secure desktop late.
    std::atomic<uint64_t> sendSasRequestedMs{0};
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

    void EvictOneLocked(bool preferBackOnTie) {
        if (queue.empty()) return;
        auto it = std::find_if(queue.begin(), queue.end(), [](const QueuedInputBatch& b) {
            return b.inputs.size() == 1 && IsAbsoluteMoveOnlyInput(b.inputs[0]);
        });
        if (it == queue.end()) {
            it = std::find_if(queue.begin(), queue.end(),
                              [](const QueuedInputBatch& b) { return !HasReleaseEvent(b.inputs); });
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
        ULONGLONG lastConnectLogMs = 0;
        int lastConnectLogErr = -1;

        auto isStale = [&]() -> bool {
            std::lock_guard lock(state->mutex);
            return state->stop;
        };

        auto releaseHeldOnDisconnect = [&] {
            if (isStale()) return;
            std::vector<INPUT> rel = BuildHeldReleaseBatch();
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
                                   SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                handleFail("the CaptureHost input pipe is not open", err);
                return false;
            }
            if (expectedPidCopy != 0) {
                ULONG serverPid = 0;
                if (!GetNamedPipeServerProcessId(h, &serverPid) || serverPid != expectedPidCopy) {
                    RC_LOGW("InputInjector: unexpected pipe server pid=%lu (expected=%u); rejecting",
                            serverPid, expectedPidCopy);
                    CloseHandle(h);
                    handleFail(nullptr, ERROR_SUCCESS);
                    return false;
                }
            }

            IpcHandshake hs{kIpcMagic, kOpAuth, {}};
            std::memcpy(hs.nonce, nonceCopy, 16);
            uint32_t authReply = 0;
            const bool wroteHandshake = WriteAll(h, &hs, sizeof(hs));
            const bool gotReply = wroteHandshake && ReadAll(h, &authReply, sizeof(authReply));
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

        while (true) {
            // Proactively maintain the privileged CaptureHost connection so clicks/keys into
            // elevated (High IL) apps and Winlogon route through LocalSystem without UIPI drops.
            if (pipe == INVALID_HANDLE_VALUE && !isStale()) {
                const ULONGLONG now = GetTickCount64();
                if (now >= nextConnectMs) {
                    ensureConnected();
                }
            }
            const uint64_t sasRequestedMs = state->sendSasRequestedMs.load(std::memory_order_acquire);
            if (sasRequestedMs != 0) {
                if (!SasRequestFresh(sasRequestedMs, GetTickCount64())) {
                    // P1-2: a Ctrl+Alt+Del queued through a pipe outage must not open the
                    // secure desktop seconds later, when the user is no longer expecting it.
                    uint64_t expected = sasRequestedMs;
                    if (state->sendSasRequestedMs.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                        RC_LOGW("InputInjector: Ctrl+Alt+Del request was older than 2 s; dropped");
                    }
                } else if (ensureConnected()) {
                    uint64_t expected = sasRequestedMs;
                    if (state->sendSasRequestedMs.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                        IpcInputHeader sasHdr{kIpcMagic, kOpSendSas, ++seq, 0};
                        uint32_t sasReply = 0;
                        if (!WriteAll(pipe, &sasHdr, sizeof(sasHdr)) ||
                            !ReadAll(pipe, &sasReply, sizeof(sasReply))) {
                            const DWORD err = GetLastError();
                            RC_LOGW("InputInjector: Ctrl+Alt+Del was not delivered (the CaptureHost pipe failed, err=%lu)",
                                    err);
                            closePipe(true, "the Ctrl+Alt+Del request failed on the pipe");
                        } else {
                            RC_LOGI("InputInjector: Ctrl+Alt+Del sent through CaptureHost (reply=%u)", sasReply);
                        }
                    }
                }
            }

            std::vector<INPUT> batch;
            uint64_t batchEnqueuedMs = 0;
            bool haveBatchEnqueued = false;
            size_t droppedStale = 0;
            uint64_t oldestDroppedAgeMs = 0;
            {
                std::unique_lock lock(state->mutex);
                if (state->stop) break;
                if (pipe == INVALID_HANDLE_VALUE) {
                    // Keeps the flag set only while queued input is still worth sending (fresh,
                    // or a release that never expires); not a change, so not logged: the pipe
                    // closing and reopening were, and a click on an ordinary window in between
                    // may have logged "works again" for the local route.
                    if (HasFreshQueuedInput(state->queue, GetTickCount64())) {
                        g_blocked.store(true, std::memory_order_relaxed);
                    }
                    const ULONGLONG now = GetTickCount64();
                    const ULONGLONG waitMs =
                        now < nextConnectMs ? std::min<ULONGLONG>(nextConnectMs - now, 250) : 250;
                    // Sleep through reconnect backoff without spinning even when queue is non-empty.
                    state->cv.wait_for(lock, std::chrono::milliseconds(waitMs), [&] { return state->stop; });
                    if (state->stop) break;
                    continue;
                } else {
                    state->cv.wait(lock, [&] {
                        return state->stop || !state->queue.empty() ||
                               state->sendSasRequestedMs.load(std::memory_order_acquire) != 0;
                    });
                }
                if (state->stop) break;
                if (state->queue.empty()) continue;
                // P1-2: drop input that waited in the queue while the pipe was down. Releases
                // (key-up / mouse-up) never expire; a stale mixed batch keeps only its releases.
                const ULONGLONG dequeueMs = GetTickCount64();
                auto takeFresh = [&]() {
                    QueuedInputBatch queued = std::move(state->queue.front());
                    state->queue.pop_front();
                    PrunedInputBatch pruned = PruneStaleBatch(queued, dequeueMs);
                    if (!pruned.inputs.empty() && !haveBatchEnqueued) {
                        batchEnqueuedMs = queued.enqueuedMs;
                        haveBatchEnqueued = true;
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
            }
            if (droppedStale > 0) {
                RC_LOGI("InputInjector: dropped %zu input events queued while the CaptureHost pipe was down (oldest %llu ms)",
                        droppedStale, static_cast<unsigned long long>(oldestDroppedAgeMs));
            }
            if (batch.empty() || batch.size() > 64) continue;
            if (!ensureConnected()) {
                bool stillActive = false;
                {
                    std::lock_guard lock(state->mutex);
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
                }
                if (stillActive) SetInputBlocked(true, "the CaptureHost pipe went away while input was on its way");
                continue;
            }
            IpcInputHeader hdr{kIpcMagic, kOpSendInput, ++seq, uint32_t(batch.size())};
            uint32_t sent = 0;
            if (!WriteAll(pipe, &hdr, sizeof(hdr)) ||
                !WriteAll(pipe, batch.data(), DWORD(batch.size() * sizeof(INPUT))) ||
                !ReadAll(pipe, &sent, sizeof(sent))) {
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
                if (!isStale()) SetInputBlocked(true, "the CaptureHost pipe broke while sending input");
                continue;
            }
            if (!isStale()) {
                if (sent < batch.size()) {
                    SetInputBlocked(true, rc::StrFormat("CaptureHost injected only %u of %u input events", sent,
                                                        unsigned(batch.size())).c_str());
                } else {
                    SetInputBlocked(false, "CaptureHost is injecting input again");
                }
            }
        }
        closePipe(false, "the streamer is stopping");
        {
            std::lock_guard lock(state->mutex);
            state->workerDone = true;
        }
        state->doneCv.notify_all();
    }

    bool Enqueue(const INPUT* inputs, UINT count) {
        if (!inputs || count == 0 || count > 64) return false;
        const uint64_t enqueuedMs = GetTickCount64();
        std::lock_guard lock(mutex);
        if (stop) return false;
        // Coalesce consecutive absolute move-only events at the tail to avoid flooding the IPC queue.
        if (count == 1 && IsAbsoluteMoveOnlyInput(inputs[0]) && !queue.empty() &&
            queue.back().inputs.size() == 1 && IsAbsoluteMoveOnlyInput(queue.back().inputs[0])) {
            queue.back().inputs[0] = inputs[0];
            queue.back().enqueuedMs = enqueuedMs;  // the pointer that survived is the newest one
            cv.notify_one();
            return true;
        }
        if (queue.size() >= kQueueCap) {
            EvictOneLocked(false);
        }
        queue.push_back(QueuedInputBatch{std::vector<INPUT>(inputs, inputs + count), enqueuedMs});
        cv.notify_one();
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

    void RequestSendSas() {
        std::shared_ptr<CapturePipeWorker> w;
        {
            std::lock_guard lock(activeMutex);
            w = active;
        }
        if (w) {
            {
                std::lock_guard lock(w->mutex);
                if (w->stop) return;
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
        std::vector<INPUT> carryover;
        if (oldWorker) {
            std::vector<INPUT> pendingReleases;
            {
                std::lock_guard lock(oldWorker->mutex);
                oldWorker->stop = true;
                for (const auto& qb : oldWorker->queue) {
                    for (const INPUT& in : qb.inputs) {
                        if (IsReleaseInput(in)) pendingReleases.push_back(in);
                    }
                }
                oldWorker->queue.clear();
            }
            oldWorker->cv.notify_all();
            TryLocalReleaseInputs(pendingReleases, carryover);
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
                if (oldWorker) {
                    std::lock_guard lock(oldWorker->mutex);
                    carryover.insert(carryover.end(), oldWorker->unsentReleases.begin(),
                                     oldWorker->unsentReleases.end());
                    oldWorker->unsentReleases.clear();
                }
            } else {
                oldThread.detach();
            }
        }
        if (outCarryoverReleases && !carryover.empty()) {
            outCarryoverReleases->insert(outCarryoverReleases->end(), carryover.begin(), carryover.end());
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

void Send(INPUT* inputs, UINT count) {
    if (!inputs || count == 0) return;
    // Primary path: when the privileged LocalSystem CaptureHost pipe is connected, route all
    // input through it directly. Medium-IL SendInput returns sent == count even when win32k
    // UIPI silently drops clicks/keys aimed at elevated (High IL / requireAdministrator) apps.
    if (!g_inReleaseAll && g_capturePipe.IsConnected()) {
        if (EnqueueAllToCapturePipe(inputs, count)) return;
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
        if (EnqueueAllToCapturePipe(inputs, count)) return;
    }

    UINT sent = SendInput(count, inputs, sizeof(INPUT));
    if (sent < count) {
        lastCheckMs = nowMs;
        if (SwitchThreadToInputDesktop()) {
            sent += SendInput(count - sent, inputs + sent, sizeof(INPUT));
        }
    }
    if (sent < count && !g_inReleaseAll) {
        if (EnqueueAllToCapturePipe(inputs + sent, count - sent)) return;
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
    bool triggerSas = false;
    std::lock_guard lock(g_mutex);
    if (down) {
        if (vk == VK_DELETE) {
            const bool ctrl = g_keysDown.count(VK_CONTROL) || g_keysDown.count(VK_LCONTROL) ||
                              g_keysDown.count(VK_RCONTROL);
            const bool alt = g_keysDown.count(VK_MENU) || g_keysDown.count(VK_LMENU) ||
                             g_keysDown.count(VK_RMENU);
            triggerSas = ctrl && alt;
        }
        g_keysDown.insert(vk);
    } else {
        g_keysDown.erase(vk);
    }
    if (triggerSas) {
        if (g_capturePipe.IsConfigured()) {
            RC_LOGI("InputInjector: Ctrl+Alt+Del requested; sending it through CaptureHost");
            g_capturePipe.RequestSendSas();
        } else {
            RC_LOGW("InputInjector: Ctrl+Alt+Del cannot be sent: CaptureHost is not available "
                    "(is RinCastService running?)");
        }
    }
    Send(&in, 1);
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

