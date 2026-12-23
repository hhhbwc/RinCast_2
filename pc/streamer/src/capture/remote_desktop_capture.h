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

class RemoteDesktopCapture {
   public:
    ~RemoteDesktopCapture() { Shutdown(); }

    bool Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight);
    void Shutdown();
    // Cancels any blocking synchronous pipe ReadFile/WriteFile from another thread (e.g. DesktopStream::Stop).
    void CancelIo();

    DesktopCapture::Result Capture(UINT timeoutMs);
    void Recompose();

    ID3D11Texture2D* Output() const { return m_localTex.Get(); }
    POINT CursorPosition() const { return m_cursorPos; }
    bool HasDesktop() const { return m_hasDesktop; }

   private:
    bool ConnectAndInit();
    void Disconnect();
    bool ReloadPipeInfoFromDisk();

    MonitorInfo m_monitor;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<ID3D11Texture2D> m_localTex;
    ComPtr<ID3D11Texture2D> m_ringTex[ipc::kVideoRingSlots];
    ComPtr<IDXGIKeyedMutex> m_ringMutex[ipc::kVideoRingSlots];
    std::mutex m_ioMutex;
    std::atomic<bool> m_cancelled{false};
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
    void CancelIo();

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
    // capture pipeline nobody is going to stop again.
    bool m_cancelled = false;
    std::shared_ptr<DesktopCapture> m_local;
    std::shared_ptr<RemoteDesktopCapture> m_remote;
};

}  // namespace rcs
