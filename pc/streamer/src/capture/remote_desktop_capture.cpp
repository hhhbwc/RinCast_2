#include "remote_desktop_capture.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "../input/input_injector.h"
#include "../util.h"
#include "pipe_reconnect_policy.h"
#include "rc/platform.h"
#include "vr_bridge.h"

namespace rcs {

namespace {

bool WriteAll(HANDLE h, const void* buf, DWORD len) {
    if (h == INVALID_HANDLE_VALUE || !h) return false;
    const auto* p = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD w = 0;
        if (!WriteFile(h, p + total, len - total, &w, nullptr) || w == 0) return false;
        total += w;
    }
    return true;
}

bool ReadAll(HANDLE h, void* buf, DWORD len) {
    if (h == INVALID_HANDLE_VALUE || !h) return false;
    auto* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD r = 0;
        if (!ReadFile(h, p + total, len - total, &r, nullptr) || r == 0) return false;
        total += r;
    }
    return true;
}

bool ParseHex16(const std::wstring& hex, uint8_t out[16]) {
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

struct IoTrackState {
    std::atomic<uint32_t> ioInFlight{0};
    uint64_t ioGen = 0;  // protected by RemoteDesktopCapture::m_ioMutex
};

std::mutex g_ioTrackMutex;
std::unordered_map<const RemoteDesktopCapture*, std::shared_ptr<IoTrackState>> g_ioTracks;

std::shared_ptr<IoTrackState> EnsureIoTrack(const RemoteDesktopCapture* self) {
    std::lock_guard lock(g_ioTrackMutex);
    auto& slot = g_ioTracks[self];
    if (!slot) slot = std::make_shared<IoTrackState>();
    return slot;
}

std::shared_ptr<IoTrackState> LookupIoTrack(const RemoteDesktopCapture* self) {
    std::lock_guard lock(g_ioTrackMutex);
    const auto it = g_ioTracks.find(self);
    return it == g_ioTracks.end() ? nullptr : it->second;
}

void EraseIoTrack(const RemoteDesktopCapture* self) {
    std::lock_guard lock(g_ioTrackMutex);
    g_ioTracks.erase(self);
}

class IoInFlightGuard {
   public:
    IoInFlightGuard(std::mutex& ioMutex, const std::atomic<bool>& cancelled,
                    std::shared_ptr<IoTrackState> track)
        : m_track(std::move(track)) {
        if (!m_track) return;
        std::lock_guard lock(ioMutex);
        if (cancelled.load(std::memory_order_acquire)) {
            m_cancelled = true;
            return;
        }
        m_track->ioInFlight.fetch_add(1, std::memory_order_acq_rel);
        m_active = true;
    }
    ~IoInFlightGuard() { Exit(); }
    IoInFlightGuard(const IoInFlightGuard&) = delete;
    IoInFlightGuard& operator=(const IoInFlightGuard&) = delete;
    void Exit() {
        if (m_active && m_track) {
            m_active = false;
            m_track->ioInFlight.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    bool Cancelled() const { return m_cancelled; }

   private:
    std::shared_ptr<IoTrackState> m_track;
    bool m_active = false;
    bool m_cancelled = false;
};

void BindCurrentIoThread(const RemoteDesktopCapture* self, std::mutex& ioMutex, HANDLE& ioThread) {
    const DWORD tid = GetCurrentThreadId();
    std::shared_ptr<IoTrackState> track = EnsureIoTrack(self);
    std::lock_guard lock(ioMutex);
    if (ioThread && GetThreadId(ioThread) == tid) return;
    if (ioThread) {
        CloseHandle(ioThread);
        ioThread = nullptr;
    }
    HANDLE dup = nullptr;
    // CancelSynchronousIo needs THREAD_SET_CONTEXT, WaitForSingleObject needs SYNCHRONIZE, GetThreadId
    // needs THREAD_QUERY_LIMITED_INFORMATION; THREAD_TERMINATE is never issued and is dropped from the
    // duplicate access mask.
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                        THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                        FALSE, 0)) {
        ioThread = dup;
    }
    ++track->ioGen;
}

void SleepInterruptible(UINT totalMs, const std::atomic<bool>& cancelled) {
    UINT remaining = totalMs;
    while (remaining > 0 && !cancelled.load(std::memory_order_acquire)) {
        const UINT slice = std::min<UINT>(remaining, 20u);
        Sleep(slice);
        remaining -= slice;
    }
}

// The desktop ring acquires with key 1; the VR bridge's AcquireKeyedWithGate hardcodes key 0, so it
// cannot be reused here. Mirrors its budget split instead: take the shared device gate first, then
// the keyed-mutex acquire gets whatever budget remains. Abandoned ownership is released back with
// ReleaseSync(0), the same convention the existing desktop acquire path already uses.
struct DesktopKeyedGateAcquire {
    bool gateHeld = false;
    bool acquired = false;
    bool abandoned = false;
};

template <typename KeyedMutex>
DesktopKeyedGateAcquire AcquireDesktopKeyedWithGate(std::timed_mutex* gate, KeyedMutex* mutex,
                                                    DWORD budgetMs, HRESULT* outHr = nullptr) {
    DesktopKeyedGateAcquire out;
    if (!mutex) {
        out.acquired = true;
        return out;
    }
    const int64_t start = rcvr::QpcNowNs();
    if (gate) {
        out.gateHeld = gate->try_lock();
        if (!out.gateHeld) out.gateHeld = gate->try_lock_for(std::chrono::milliseconds(budgetMs));
        if (!out.gateHeld) return out;
    }
    const int64_t leftNs = int64_t(budgetMs) * 1'000'000LL - (rcvr::QpcNowNs() - start);
    const DWORD leftMs = leftNs > 0 ? DWORD(leftNs / 1'000'000LL) : 0;
    const rcvr::KeyedAcquire got = rcvr::ClassifyAcquire(mutex->AcquireSync(1, leftMs), outHr);
    if (got == rcvr::KeyedAcquire::Abandoned) {
        mutex->ReleaseSync(0);
        out.abandoned = true;
        return out;
    }
    out.acquired = got == rcvr::KeyedAcquire::Acquired;
    return out;
}

}  // namespace

bool RemoteDesktopCapture::Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight,
                                const std::atomic<bool>* stopFlag) {
    Shutdown();
    m_stopFlag = stopFlag;
    // A parent-side cancel that landed before this Init must not be wiped: bail out before clearing
    // our own flag, and let the source-level latch close the race.
    if (stopFlag && stopFlag->load(std::memory_order_acquire)) return false;
    m_cancelled.store(false, std::memory_order_release);
    const UINT evenW = outWidth & ~1u;
    const UINT evenH = outHeight & ~1u;
    if (!device || evenW < 2 || evenH < 2 || monitor.width <= 0 || monitor.height <= 0) return false;
    m_device = device;
    m_device->GetImmediateContext(&m_ctx);
    if (!m_ctx) {
        Shutdown();
        return false;
    }
    m_monitor = monitor;
    m_outWidth = evenW;
    m_outHeight = evenH;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_outWidth;
    td.Height = m_outHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const HRESULT texHr = m_device->CreateTexture2D(&td, nullptr, &m_localTex);
    if (FAILED(texHr) || !m_localTex) {
        RC_LOGE("RemoteDesktopCapture: CreateTexture2D %ux%u failed: %s", m_outWidth, m_outHeight,
                HResultString(texHr).c_str());
        Shutdown();
        return false;
    }

    ComPtr<ID3D11RenderTargetView> rtv;
    if (SUCCEEDED(m_device->CreateRenderTargetView(m_localTex.Get(), nullptr, &rtv)) && rtv) {
        const float black[4] = {0, 0, 0, 1};
        m_ctx->ClearRenderTargetView(rtv.Get(), black);
    }

    BindCurrentIoThread(this, m_ioMutex, m_ioThread);

    if (!input::GetCaptureHostConfig(m_pipeBasePath, m_nonce)) {
        if (!ReloadPipeInfoFromDisk()) {
            Shutdown();
            return false;
        }
    }
    if (CancelRequested()) {
        Shutdown();
        return false;
    }
    if (!ConnectAndInit()) {
        Shutdown();
        return false;
    }
    if (CancelRequested()) {
        Shutdown();
        return false;
    }
    return true;
}

bool RemoteDesktopCapture::CancelRequested() const {
    if (m_cancelled.load(std::memory_order_acquire)) return true;
    return m_stopFlag != nullptr && m_stopFlag->load(std::memory_order_acquire);
}

void RemoteDesktopCapture::SetDeviceGate(std::timed_mutex* gate) {
    m_deviceGate = gate;
}

void RemoteDesktopCapture::CancelIo(bool waitForExit) {
    m_cancelled.store(true, std::memory_order_release);
    std::shared_ptr<IoTrackState> track = LookupIoTrack(this);
    std::unique_lock lock(m_ioMutex);
    if (m_pipe != INVALID_HANDLE_VALUE) CancelIoEx(m_pipe, nullptr);
    if (!m_ioThread || !track || track->ioInFlight.load(std::memory_order_acquire) == 0 ||
        GetThreadId(m_ioThread) == GetCurrentThreadId()) {
        return;
    }
    const uint64_t gen = track->ioGen;
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), m_ioThread, GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS) ||
        !dup) {
        return;
    }
    struct HandleCloser {
        HANDLE h = nullptr;
        ~HandleCloser() {
            if (h) CloseHandle(h);
        }
    } dupGuard{dup};
    CancelSynchronousIo(dup);
    // Quiet() stays "flags + wake-ups only": waitForExit=false issues this single wake-up and
    // returns immediately, so the caller's capture mutex is never held across the 3 s slice
    // budget below. The bounded wait itself is retained for Shutdown() and other join paths.
    if (!waitForExit) return;
    // IPC-1 (r32): that first cancel can land before the blocked read/write enters its
    // wait. Re-issue it over bounded slices so a handshake that stalls cannot hang
    // Shutdown() forever. The waits must NOT hold m_ioMutex: the I/O thread finishes
    // its own cleanup under that same lock, so holding it would deadlock.
    constexpr auto kBudget = std::chrono::seconds(3);
    const auto deadline = std::chrono::steady_clock::now() + kBudget;
    for (int i = 0; i < 600 && std::chrono::steady_clock::now() < deadline; ++i) {
        if (track->ioInFlight.load(std::memory_order_acquire) == 0 || track->ioGen != gen) break;
        lock.unlock();
        const DWORD waitRc = WaitForSingleObject(dup, 5);
        if (waitRc == WAIT_OBJECT_0 || track->ioInFlight.load(std::memory_order_acquire) == 0) return;
        lock.lock();
        if (track->ioInFlight.load(std::memory_order_acquire) == 0 || track->ioGen != gen || !m_ioThread) break;
        CancelSynchronousIo(dup);
    }
}

void RemoteDesktopCapture::Shutdown() {
    CancelIo();
    Disconnect();
    std::shared_ptr<IoTrackState> track = LookupIoTrack(this);
    {
        std::lock_guard lock(m_ioMutex);
        if (m_ioThread) {
            CloseHandle(m_ioThread);
            m_ioThread = nullptr;
        }
        if (track) ++track->ioGen;
    }
    EraseIoTrack(this);
    m_localTex.Reset();
    m_ctx.Reset();
    m_device.Reset();
    m_outWidth = 0;
    m_outHeight = 0;
    m_hasDesktop = false;
    m_cursorPos = {-1, -1};
    m_pipeBasePath.clear();
    std::memset(m_nonce, 0, sizeof(m_nonce));
    m_expectedServerPid = 0;
    m_connectFails = 0;
    m_backoffMs = 250;
    m_nextReconnectMs = 0;
    m_fastRetryUsed = false;
}

void RemoteDesktopCapture::Disconnect() {
    // R32 P1-8: closed inside m_ioMutex. CancelIo() cancels m_pipe under the same lock, so the
    // handle can no longer be closed (and its value recycled to another component) between the
    // swap and the close, where a late cancel would have hit an unrelated handle.
    std::lock_guard lock(m_ioMutex);
    if (m_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(m_pipe);
        m_pipe = INVALID_HANDLE_VALUE;
    }
    for (uint32_t i = 0; i < ipc::kVideoRingSlots; ++i) {
        m_ringMutex[i].Reset();
        m_ringTex[i].Reset();
    }
    m_hasDesktop = false;
    m_cursorPos = {-1, -1};
}

bool RemoteDesktopCapture::ReloadPipeInfoFromDisk() {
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
                const bool pipeChanged = newPath != m_pipeBasePath;
                const bool nonceChanged = std::memcmp(m_nonce, newNonce, 16) != 0;
                const bool changed = pipeChanged || nonceChanged ||
                                     (newPid != 0 && newPid != m_expectedServerPid);
                m_pipeBasePath = newPath;
                std::memcpy(m_nonce, newNonce, 16);
                if (newPid != 0 || pipeChanged || nonceChanged) m_expectedServerPid = newPid;
                return changed;
            }
        }
    } catch (...) {
    }
    return false;
}

bool RemoteDesktopCapture::ConnectAndInit() {
    Disconnect();
    if (CancelRequested()) return false;
    if (!m_device || FAILED(m_device->GetDeviceRemovedReason()) || !m_ctx || !m_localTex || m_pipeBasePath.empty())
        return false;
    if (m_expectedServerPid == 0) ReloadPipeInfoFromDisk();

    ComPtr<ID3D11Device1> dev1;
    if (FAILED(m_device.As(&dev1)) || !dev1) return false;

    const std::wstring videoPipe = m_pipeBasePath + L".video";
    IoInFlightGuard ioGuard(m_ioMutex, m_cancelled, EnsureIoTrack(this));
    if (ioGuard.Cancelled()) return false;
    // Bound the busy-instance wait: CreateFileW on an occupied named pipe blocks with no upper
    // limit, so pre-wait with a short bounded WaitNamedPipe before opening the pipe.
    if (!WaitNamedPipeW(videoPipe.c_str(), 2000)) {
        ioGuard.Exit();
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }
    HANDLE h = CreateFileW(videoPipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        ioGuard.Exit();
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }
    // Bounded auth/init handshake: named pipes honor COMMTIMEOUTS, so a stalled server cannot leave
    // WriteAll/ReadAll blocked indefinitely. A timeout here falls through to the existing
    // ++m_connectFails backoff path below.
    COMMTIMEOUTS pipeTimeouts{};
    pipeTimeouts.ReadIntervalTimeout = 1000;
    pipeTimeouts.ReadTotalTimeoutConstant = 5000;
    pipeTimeouts.ReadTotalTimeoutMultiplier = 0;
    pipeTimeouts.WriteTotalTimeoutConstant = 5000;
    pipeTimeouts.WriteTotalTimeoutMultiplier = 0;
    SetCommTimeouts(h, &pipeTimeouts);
    if (CancelRequested()) {
        CloseHandle(h);
        return false;
    }
    if (m_expectedServerPid == 0) {
        ioGuard.Exit();
        CloseHandle(h);
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }
    ULONG serverPid = 0;
    if (!GetNamedPipeServerProcessId(h, &serverPid) || serverPid != m_expectedServerPid) {
        ioGuard.Exit();
        RC_LOGW("RemoteDesktopCapture: unexpected pipe server pid=%lu (expected=%u); rejecting",
                serverPid, m_expectedServerPid);
        CloseHandle(h);
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }

    ipc::VideoAuthReq authReq{ipc::kVideoIpcMagic, ipc::kOpVideoAuth, {}};
    std::memcpy(authReq.nonce, m_nonce, 16);
    ipc::VideoAuthReply authReply{};
    if (!WriteAll(h, &authReq, sizeof(authReq)) || !ReadAll(h, &authReply, sizeof(authReply)) || authReply.ok != 1) {
        ioGuard.Exit();
        CloseHandle(h);
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }

    if (CancelRequested()) {
        CloseHandle(h);
        return false;
    }
    ipc::VideoInitReq initReq{};
    initReq.magic = ipc::kVideoIpcMagic;
    initReq.op = ipc::kOpVideoInit;
    initReq.adapterLuidHigh = m_monitor.adapterLuid.HighPart;
    initReq.adapterLuidLow = m_monitor.adapterLuid.LowPart;
    initReq.outWidth = m_outWidth;
    initReq.outHeight = m_outHeight;
    initReq.monitorWidth = m_monitor.width;
    initReq.monitorHeight = m_monitor.height;
    initReq.rotation = m_monitor.rotation;
    strncpy_s(initReq.monitorId, sizeof(initReq.monitorId), m_monitor.id.c_str(), _TRUNCATE);

    ipc::VideoInitReply initReply{};
    if (!WriteAll(h, &initReq, sizeof(initReq)) || !ReadAll(h, &initReply, sizeof(initReply)) || initReply.ok != 1) {
        ioGuard.Exit();
        CloseHandle(h);
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }
    ioGuard.Exit();

    bool openedAll = true;
    for (uint32_t i = 0; i < ipc::kVideoRingSlots; ++i) {
        HANDLE peerHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(initReply.peerHandles[i]));
        if (!peerHandle || peerHandle == INVALID_HANDLE_VALUE) {
            openedAll = false;
            continue;
        }
        const HRESULT hrOpen = dev1->OpenSharedResource1(peerHandle, IID_PPV_ARGS(&m_ringTex[i]));
        CloseHandle(peerHandle);
        if (FAILED(hrOpen) || !m_ringTex[i]) {
            RC_LOGW("RemoteDesktopCapture: OpenSharedResource1 slot %u failed: %s", i, HResultString(hrOpen).c_str());
            openedAll = false;
            continue;
        }
        D3D11_TEXTURE2D_DESC rdesc{};
        m_ringTex[i]->GetDesc(&rdesc);
        if (rdesc.Width != m_outWidth || rdesc.Height != m_outHeight) {
            RC_LOGW("RemoteDesktopCapture: OpenSharedResource1 slot %u size mismatch (%ux%u != %ux%u)", i,
                    rdesc.Width, rdesc.Height, m_outWidth, m_outHeight);
            openedAll = false;
            continue;
        }
        const HRESULT hrMutex = m_ringTex[i].As(&m_ringMutex[i]);
        if (FAILED(hrMutex) || !m_ringMutex[i]) {
            RC_LOGW("RemoteDesktopCapture: OpenSharedResource1 slot %u failed: %s", i,
                    HResultString(hrMutex).c_str());
            openedAll = false;
        }
    }
    if (!openedAll) {
        CloseHandle(h);
        Disconnect();
        ++m_connectFails;
        if (ReloadPipeInfoFromDisk()) m_fastRetryUsed = false;
        return false;
    }

    bool cancelled = false;
    {
        std::lock_guard lock(m_ioMutex);
        cancelled = CancelRequested();
        if (!cancelled) m_pipe = h;
    }
    if (cancelled) {
        CloseHandle(h);
        Disconnect();
        return false;
    }
    m_connectFails = 0;
    m_backoffMs = 250;
    m_fastRetryUsed = false;
    RC_LOGI("RemoteDesktopCapture: connected to CaptureHost video pipe for %s (%ux%u)", m_monitor.id.c_str(), m_outWidth,
            m_outHeight);
    return true;
}

DesktopCapture::Result RemoteDesktopCapture::Capture(UINT timeoutMs) {
    if (m_cancelled.load(std::memory_order_acquire)) return DesktopCapture::Result::Lost;
    if (!m_device || !m_ctx || !m_localTex) return DesktopCapture::Result::Error;
    if (FAILED(m_device->GetDeviceRemovedReason())) {
        Disconnect();
        return DesktopCapture::Result::Error;
    }
    BindCurrentIoThread(this, m_ioMutex, m_ioThread);

    HANDLE pipe = INVALID_HANDLE_VALUE;
    {
        std::lock_guard lock(m_ioMutex);
        pipe = m_pipe;
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        const ULONGLONG now = GetTickCount64();
        const UINT waitMs = std::clamp<UINT>(timeoutMs, 100u, 250u);
        if (now >= m_nextReconnectMs) {
            // Pick up any rotated pipe/nonce from input_injector or disk immediately.
            std::wstring prevPipe = m_pipeBasePath;
            uint8_t prevNonce[16]{};
            std::memcpy(prevNonce, m_nonce, 16);
            input::GetCaptureHostConfig(m_pipeBasePath, m_nonce);
            if (m_pipeBasePath != prevPipe || std::memcmp(m_nonce, prevNonce, 16) != 0)
                m_expectedServerPid = 0;
            const bool diskChanged = ReloadPipeInfoFromDisk();
            const bool cfgChanged = diskChanged || (m_pipeBasePath != prevPipe) ||
                                    (std::memcmp(m_nonce, prevNonce, 16) != 0);
            if (cfgChanged) {
                m_backoffMs = 250;
                m_fastRetryUsed = false;
            }
            if (!ConnectAndInit()) {
                if (FAILED(m_device->GetDeviceRemovedReason())) {
                    Disconnect();
                    return DesktopCapture::Result::Error;
                }
                const bool postFailDiskChanged =
                    (m_pipeBasePath != prevPipe) || (std::memcmp(m_nonce, prevNonce, 16) != 0);
                uint32_t backoff = static_cast<uint32_t>(m_backoffMs);
                const uint32_t delay = rc_ipc::ComputePipeRetryDelayMs(
                    backoff, postFailDiskChanged, m_fastRetryUsed, 250, 1500);
                m_backoffMs = backoff;
                m_nextReconnectMs = now + delay;
                SleepInterruptible(waitMs, m_cancelled);
                return DesktopCapture::Result::Lost;
            }
            {
                std::lock_guard lock(m_ioMutex);
                pipe = m_pipe;
            }
            if (pipe == INVALID_HANDLE_VALUE) return DesktopCapture::Result::Lost;
        } else {
            SleepInterruptible(waitMs, m_cancelled);
            return DesktopCapture::Result::Lost;
        }
    }

    ipc::VideoCaptureReq req{ipc::kVideoIpcMagic, ipc::kOpVideoCapture, std::min<uint32_t>(timeoutMs, 250u)};
    ipc::VideoCaptureReply reply{};
    bool ioOk = false;
    {
        IoInFlightGuard ioGuard(m_ioMutex, m_cancelled, EnsureIoTrack(this));
        if (!ioGuard.Cancelled()) ioOk = WriteAll(pipe, &req, sizeof(req)) && ReadAll(pipe, &reply, sizeof(reply));
    }
    if (!ioOk) {
        if (m_cancelled.load(std::memory_order_acquire)) {
            Disconnect();
            return DesktopCapture::Result::Lost;
        }
        RC_LOGW("RemoteDesktopCapture: video pipe disconnected for %s; reconnecting", m_monitor.id.c_str());
        Disconnect();
        m_nextReconnectMs = GetTickCount64() + m_backoffMs;
        return DesktopCapture::Result::Lost;
    }

    m_hasDesktop = (reply.hasDesktop != 0);
    m_cursorPos = {LONG(reply.cursorX), LONG(reply.cursorY)};

    if (reply.result == ipc::kCapResultNewFrame) {
        if (reply.slot < 0 || reply.slot >= int32_t(ipc::kVideoRingSlots) || !m_ringMutex[reply.slot] ||
            !m_ringTex[reply.slot]) {
            Disconnect();
            m_nextReconnectMs = GetTickCount64() + m_backoffMs;
            return DesktopCapture::Result::Lost;
        }
        HRESULT hr = S_OK;
        const DesktopKeyedGateAcquire gateAcquire = AcquireDesktopKeyedWithGate(
            m_deviceGate, m_ringMutex[reply.slot].Get(), kDesktopDeviceGateBudgetMs, &hr);
        if (gateAcquire.gateHeld && m_deviceGate) m_deviceGate->unlock();
        if (gateAcquire.acquired) {
            m_ctx->CopyResource(m_localTex.Get(), m_ringTex[reply.slot].Get());
            m_ctx->Flush();
            m_ringMutex[reply.slot]->ReleaseSync(0);
            return DesktopCapture::Result::NewFrame;
        }
        // Abandoned ownership was already released back inside AcquireDesktopKeyedWithGate; releasing
        // here too would double-release the keyed mutex, so the caller must not call ReleaseSync(0).
        RC_LOGW("RemoteDesktopCapture: KeyedMutex acquire failed (hr=0x%08lX) on slot %d; rebuilding ring",
                static_cast<unsigned long>(hr), reply.slot);
        Disconnect();
        m_nextReconnectMs = GetTickCount64() + m_backoffMs;
        return DesktopCapture::Result::Lost;
    }
    if (reply.result == ipc::kCapResultNoChange) return DesktopCapture::Result::NoChange;
    if (reply.result == ipc::kCapResultLost) return DesktopCapture::Result::Lost;
    Disconnect();
    m_nextReconnectMs = GetTickCount64() + m_backoffMs;
    return DesktopCapture::Result::Error;
}

void RemoteDesktopCapture::Recompose() {
    // m_localTex already holds the last composed BGRA frame (including cursor), so
    // heartbeat/refining frames read it directly without waking CaptureHost.
}

std::shared_ptr<RemoteDesktopCapture> DesktopCaptureSource::Remote() const {
    std::lock_guard lock(m_ownerMutex);
    return m_remote;
}

std::shared_ptr<DesktopCapture> DesktopCaptureSource::Local() const {
    std::lock_guard lock(m_ownerMutex);
    return m_local;
}

bool DesktopCaptureSource::Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight) {
    Shutdown();
    std::wstring pipePath;
    uint8_t nonce[16]{};
    const bool useRemote = input::GetCaptureHostConfig(pipePath, nonce);
    // Built first, published second: a Quiet() that lands while the handshake runs finds the object
    // (it is the reason the publish is not simply done inside the make_unique below), and a Quiet()
    // that already happened ends the rebuild instead of starting a stream nobody will stop again.
    std::shared_ptr<RemoteDesktopCapture> remote;
    std::shared_ptr<DesktopCapture> local;
    if (useRemote)
        remote = std::make_shared<RemoteDesktopCapture>();
    else
        local = std::make_shared<DesktopCapture>();
    {
        std::lock_guard lock(m_ownerMutex);
        if (m_cancelled.load(std::memory_order_acquire)) return false;
        m_useRemote = useRemote;
        m_remote = remote;
        m_local = local;
        if (m_remote) m_remote->SetDeviceGate(m_deviceGate);
    }
    bool ok = remote ? remote->Init(device, monitor, outWidth, outHeight, &m_cancelled)
                     : local->Init(device, monitor, outWidth, outHeight);
    {
        // A Quiet() that raced the handshake: RemoteDesktopCapture re-checks its own flag before it
        // publishes the pipe handle, and this closes the one window left between that publish and
        // the source-level latch, so a stopped stream never keeps a live pipe.
        std::lock_guard lock(m_ownerMutex);
        if (m_cancelled.load(std::memory_order_acquire)) ok = false;
    }
    if (!ok) Shutdown();
    return ok;
}

void DesktopCaptureSource::Shutdown() {
    std::shared_ptr<RemoteDesktopCapture> remote;
    std::shared_ptr<DesktopCapture> local;
    {
        std::lock_guard lock(m_ownerMutex);
        remote = std::move(m_remote);
        local = std::move(m_local);
        m_useRemote = false;
    }
    // Outside the lock: a teardown can wait on the pipe, and CancelIo() must stay prompt.
    if (remote) remote->Shutdown();
    if (local) local->Shutdown();
}

void DesktopCaptureSource::SetDeviceGate(std::timed_mutex* gate) {
    std::lock_guard lock(m_ownerMutex);
    m_deviceGate = gate;
    if (m_remote) m_remote->SetDeviceGate(gate);
}

void DesktopCaptureSource::CancelIo(bool waitForExit) {
    std::shared_ptr<RemoteDesktopCapture> remote;
    {
        std::lock_guard lock(m_ownerMutex);
        m_cancelled.store(true, std::memory_order_release);
        remote = m_remote;
    }
    // The reference outlives the call, so a concurrent Init cannot free this object mid-cancel.
    if (remote) remote->CancelIo(waitForExit);
}

DesktopCapture::Result DesktopCaptureSource::Capture(UINT timeoutMs) {
    if (auto remote = Remote()) return remote->Capture(timeoutMs);
    if (auto local = Local()) return local->Capture(timeoutMs);
    return DesktopCapture::Result::Error;
}

void DesktopCaptureSource::Recompose() {
    if (auto remote = Remote()) remote->Recompose();
    else if (auto local = Local()) local->Recompose();
}

ID3D11Texture2D* DesktopCaptureSource::Output() const {
    if (auto remote = Remote()) return remote->Output();
    if (auto local = Local()) return local->Output();
    return nullptr;
}

POINT DesktopCaptureSource::CursorPosition() const {
    if (auto remote = Remote()) return remote->CursorPosition();
    if (auto local = Local()) return local->CursorPosition();
    return {-1, -1};
}

bool DesktopCaptureSource::HasDesktop() const {
    if (auto remote = Remote()) return remote->HasDesktop();
    if (auto local = Local()) return local->HasDesktop();
    return false;
}

}  // namespace rcs

