// DXGI Desktop Duplication of one monitor, composed with the mouse cursor
// and scaled into an encoder-ready BGRA texture.
#pragma once

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <vector>

#include "../gpu.h"
#include "monitors.h"

namespace rcs {

// Validates DXGI pointer-shape dimensions, pitch, and buffer size before indexing the shape buffer.
// Prevents heap out-of-bounds reads when a display driver reports a truncated or malformed cursor shape.
// Called by DesktopCapture::UpdateCursorShape() in desktop_capture.cpp and tested by rincast-streamer-tests.
inline bool IsValidCursorShapeBounds(uint32_t shapeType, uint32_t width, uint32_t height, uint32_t pitch,
                                     size_t bufferSize) {
    if (width == 0 || height == 0 || width > 1024 || height > 2048 || pitch == 0) return false;
    if (shapeType == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        if ((height & 1u) != 0) return false;
        const size_t minRowBytes = (size_t(width) + 7u) / 8u;
        if (size_t(pitch) < minRowBytes) return false;
        const size_t rows = size_t(height);
        return size_t(pitch) <= bufferSize / rows;
    }
    if (shapeType == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ||
        shapeType == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        if (height > 1024) return false;
        const size_t minRowBytes = size_t(width) * 4u;
        if (size_t(pitch) < minRowBytes) return false;
        const size_t rows = size_t(height);
        return size_t(pitch) <= bufferSize / rows;
    }
    return false;
}

// Desktop Duplication surface formats supported by DesktopCapture::Capture and Compose.
inline bool IsSupportedDesktopCaptureFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// Detects drivers (e.g., IDD/virtual displays) that deliver a 90/270-rotated desktop
// frame already rotated to ModeDesc.Width x ModeDesc.Height rather than unrotated.
inline bool IsPreRotatedDesktopFrame(int rotation, UINT modeW, UINT modeH, UINT frameW, UINT frameH) {
    if (rotation != 90 && rotation != 270) return false;
    if (modeW == 0 || modeH == 0 || modeW == modeH) return false;
    return frameW == modeW && frameH == modeH;
}

// Progressive retry backoff for transient Desktop Duplication rebuild failures
// (e.g. Alt-Tab mode switches or UAC desktop transitions): starts fast (20 ms for the
// first 3 failures), steps to 50 ms (failures 4..10), and caps at 100 ms on sustained
// unavailability (display sleep / prolonged lock screen) to keep idle CPU low.
inline UINT ComputeDuplicationRetryDelayMs(uint32_t consecutiveFailures, UINT timeoutMs) {
    UINT baseMs = 100u;
    if (consecutiveFailures <= 3u) baseMs = 20u;
    else if (consecutiveFailures <= 10u) baseMs = 50u;
    return std::max<UINT>(timeoutMs, baseMs);
}

class DesktopCapture {
   public:
    enum class Result { NewFrame, NoChange, Lost, Error };

    // `device` must live on the monitor's adapter.
    ~DesktopCapture() { Shutdown(); }
    bool Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight);
    void Shutdown();

    // Waits up to timeoutMs for a desktop or cursor update.
    Result Capture(UINT timeoutMs);
    // Re-renders the last frame (used to produce a keyframe without changes).
    void Recompose();

    ID3D11Texture2D* Output() const { return m_output.Get(); }
    UINT Width() const { return m_outWidth; }
    UINT Height() const { return m_outHeight; }
    // Cursor in output pixels, (-1, -1) when hidden.
    POINT CursorPosition() const;
    const MonitorInfo& Monitor() const { return m_monitor; }
    bool HasDesktop() const { return m_haveDesktop; }

   private:
    bool CreateDuplication();
    void UpdateCursorShape(const DXGI_OUTDUPL_FRAME_INFO& info);
    void Compose();

    MonitorInfo m_monitor;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<IDXGIOutputDuplication> m_dup;
    DXGI_OUTDUPL_DESC m_dupDesc{};
    UINT m_frameWidth = 0, m_frameHeight = 0;  // the duplicated frames' size (unrotated)
    QuadRenderer m_quad;

    ComPtr<ID3D11Texture2D> m_desktop;  // last full desktop image (source orientation)
    ComPtr<ID3D11ShaderResourceView> m_desktopSrv;
    DXGI_FORMAT m_desktopFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool m_framePreRotated = false;
    ComPtr<ID3D11Texture2D> m_output;
    ComPtr<ID3D11RenderTargetView> m_outputRtv;
    UINT m_outWidth = 0, m_outHeight = 0;
    bool m_haveDesktop = false;
    bool m_monitorNotFound = false;
    bool m_preferHdrFallback = false;
    uint32_t m_dupFailures = 0;
    ULONGLONG m_lastDesktopCheckMs = 0;

    // Cursor
    ComPtr<ID3D11ShaderResourceView> m_cursorColor;   // BGRA with alpha
    ComPtr<ID3D11ShaderResourceView> m_cursorInvert;  // white where pixels invert
    bool m_cursorHasInvert = false;
    int m_cursorW = 0, m_cursorH = 0;
    POINT m_cursorHotspot{};
    POINT m_cursorPos{};   // monitor-local desktop pixels (top-left of shape)
    bool m_cursorVisible = false;
    std::vector<uint8_t> m_shapeBuffer;
};

}  // namespace rcs
