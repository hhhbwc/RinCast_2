// Remote cross-desktop capture client for RinCast Streamer (asInvoker) talking to
// RinCast Capture.exe (LocalSystem) over \\.\pipe\<pipeName>.video + double-buffered
// SHARED_NTHANDLE / KeyedMutex textures, plus a unified DesktopCaptureSource adapter
// that falls back to in-process DesktopCapture when not running under RinCastService.
#pragma once

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "../../../common/capture_video_ipc.h"
#include "desktop_capture.h"

namespace rcs {

// Shared budget (ms) for the desktop device gate wait + the keyed-mutex acquire, matching the
// VR pipeline's kVrDeviceGateBudgetMs: the gate wait and the AcquireSync cannot stack two
// independent 100 ms waits.
inline constexpr DWORD kDesktopDeviceGateBudgetMs = 100;

class RemoteDesktopCapture {
   public:
    ~RemoteDesktopCapture() { Shutdown(); }

    bool Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight,
              const std::atomic<bool>* stopFlag = nullptr);
    void Shutdown();
    // Binds the shared D3D device gate for the keyed-mutex acquire (see Capture()). Null restores
    // the bare acquire path.
    void SetDeviceGate(std::timed_mutex* gate);
    // Cancels any blocking synchronous pipe ReadFile/WriteFile from another thread (e.g. DesktopStream::Stop).
    // waitForExit=false issues the non-blocking cancel only (one wake-up) and returns immediately; the
    // bounded 3 s wait for the worker to finish is kept for the shutdown/join paths that default to true.
    void CancelIo(bool waitForExit = true);

    DesktopCapture::Result Capture(UINT timeoutMs);
    void Recompose();

    ID3D11Texture2D* Output() const { return m_localTex.Get(); }
    POINT CursorPosition() const { return m_cursorPos; }
    bool HasDesktop() const { return m_hasDesktop; }

   private:
    bool ConnectAndInit();
    void Disconnect();
    bool ReloadPipeInfoFromDisk();
    // True if either this object's own cancel flag or the parent source's stop flag is set.
    bool CancelRequested() const;

    MonitorInfo m_monitor;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<ID3D11Texture2D> m_localTex;
    ComPtr<ID3D11Texture2D> m_ringTex[ipc::kVideoRingSlots];
    ComPtr<IDXGIKeyedMutex> m_ringMutex[ipc::kVideoRingSlots];
    std::mutex m_ioMutex;
    std::atomic<bool> m_cancelled{false};
    const std::atomic<bool>* m_stopFlag = nullptr;
    std::timed_mutex* m_deviceGate = nullptr;
    HANDLE m_pipe = INVALID_HANDLE_VALUE;
    HANDLE m_ioThread = nullptr;
    UINT m_outWidth = 0;
    UINT m_outHeight = 0;
    bool m_hasDesktop = false;
    POINT m_cursorPos{-1, -1};
    std::wstring m_pipeBasePath;
    uint8_t m_nonce[16]{};
    uint32_t m_expectedServerPid = 0;
    int m_connectFails = 0;
    ULONGLONG m_nextReconnectMs = 0;
    DWORD m_backoffMs = 250;
    bool m_fastRetryUsed = false;
};

// Selects RemoteDesktopCapture when CaptureHost is configured (service-supervised mode),
// or local in-process DesktopCapture otherwise (standalone developer mode).
class DesktopCaptureSource {
   public:
    bool Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight);
    void Shutdown();
    void CancelIo(bool waitForExit = true);
    // Forwards the shared D3D device gate to the remote capture backend (re-applied on each rebuild).
    void SetDeviceGate(std::timed_mutex* gate);

    DesktopCapture::Result Capture(UINT timeoutMs);
    void Recompose();

    ID3D11Texture2D* Output() const;
    POINT CursorPosition() const;
    bool HasDesktop() const;

   private:
    // R32 P1-8: CancelIo() is the one entry another thread has here - DesktopStream::Quiet calls it
    // from the teardown thread while the capture worker may be replacing the whole pipeline after a
    // device loss. The objects are shared_ptr and m_ownerMutex guards the members, so the cancelling
    // thread works on a reference of its own and can never touch a freed capture object.
    std::shared_ptr<RemoteDesktopCapture> Remote() const;
    std::shared_ptr<DesktopCapture> Local() const;

    mutable std::mutex m_ownerMutex;
    bool m_useRemote = false;
    // Latched by CancelIo: an Init that starts after the stream was quieted must not rebuild a
    // capture pipeline nobody is going to stop again. Atomic so the remote backend can poll it
    // without holding m_ownerMutex (written under the lock, read lock-free).
    std::atomic<bool> m_cancelled{false};
    std::timed_mutex* m_deviceGate = nullptr;
    std::shared_ptr<DesktopCapture> m_local;
    std::shared_ptr<RemoteDesktopCapture> m_remote;
};

}  // namespace rcs
