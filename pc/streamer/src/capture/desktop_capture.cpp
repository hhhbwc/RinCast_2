#include "desktop_capture.h"

#include <algorithm>
#include <cstring>

#include "../../../common/pipe_reconnect_policy.h"
#include "rc/platform.h"

namespace rcs {

namespace {

bool IsThreadOnInputDesktop() {
    HDESK inputDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!inputDesk) inputDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (!inputDesk) return true;  // Medium-IL cannot open Winlogon; let DXGI report ACCESS_LOST.
    wchar_t inName[256]{};
    wchar_t curName[256]{};
    DWORD n1 = 0, n2 = 0;
    const bool ok1 = GetUserObjectInformationW(inputDesk, UOI_NAME, inName, sizeof(inName), &n1) != FALSE;
    const bool ok2 =
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, curName, sizeof(curName), &n2) !=
        FALSE;
    CloseDesktop(inputDesk);
    if (!ok1 || !ok2) return true;
    return _wcsicmp(inName, curName) == 0;
}

bool QueryMonitorSdrWhiteLevel(const std::string& monitorId, float& outWhiteLevel) {
    if (monitorId.empty()) return false;
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 4; ++attempt) {
        rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (rc != ERROR_SUCCESS || pathCount == 0) return false;
        paths.resize(pathCount);
        modes.resize(modeCount);
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) break;
        if (rc != ERROR_INSUFFICIENT_BUFFER) return false;
    }
    if (rc != ERROR_SUCCESS) return false;
    paths.resize(pathCount);
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
        srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        srcName.header.size = sizeof(srcName);
        srcName.header.adapterId = path.sourceInfo.adapterId;
        srcName.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
        if (Narrow(srcName.viewGdiDeviceName) != monitorId) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
        wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        wl.header.size = sizeof(wl);
        wl.header.adapterId = path.targetInfo.adapterId;
        wl.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS && wl.SDRWhiteLevel >= 1000) {
            outWhiteLevel = std::clamp(float(wl.SDRWhiteLevel) / 1000.0f, 1.0f, 12.5f);
            return true;
        }
        // A matched path (e.g. the primary target of a mirrored/cloned display) may expose no
        // usable SDR white level; try the remaining paths instead of rejecting the monitor.
        continue;
    }
    return false;
}

}  // namespace

bool DesktopCapture::Init(ID3D11Device* device, const MonitorInfo& monitor, UINT outWidth, UINT outHeight) {
    Shutdown();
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
    if (!m_quad.Init(device)) {
        Shutdown();
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_outWidth;
    td.Height = m_outHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_output)) || !m_output) {
        Shutdown();
        return false;
    }
    if (FAILED(m_device->CreateRenderTargetView(m_output.Get(), nullptr, &m_outputRtv)) || !m_outputRtv) {
        Shutdown();
        return false;
    }
    const float black[4] = {0, 0, 0, 1};
    m_ctx->ClearRenderTargetView(m_outputRtv.Get(), black);
    if (CreateDuplication()) return true;
    // Allow Init() to succeed on transient secure-desktop / display-sleep E_ACCESSDENIED so
    // CaptureHost keeps the video pipe open and DesktopStream can wake displays and retry cleanly.
    if (m_monitorNotFound || FAILED(m_device->GetDeviceRemovedReason())) {
        Shutdown();
        return false;
    }
    return true;
}

void DesktopCapture::Shutdown() {
    if (m_dup) m_dup->ReleaseFrame();
    m_dup.Reset();
    m_desktopSrv.Reset();
    m_desktop.Reset();
    m_outputRtv.Reset();
    m_output.Reset();
    m_cursorColor.Reset();
    m_cursorInvert.Reset();
    m_cursorHasInvert = false;
    m_cursorVisible = false;
    m_cursorW = 0;
    m_cursorH = 0;
    m_cursorHotspot = {};
    m_cursorPos = {};
    m_shapeBuffer.clear();
    m_frameWidth = 0;
    m_frameHeight = 0;
    m_outWidth = 0;
    m_outHeight = 0;
    m_framePreRotated = false;
    m_desktopFormat = DXGI_FORMAT_UNKNOWN;
    m_dupFailures = 0;
    m_monitorNotFound = false;
    m_preferHdrFallback = false;
    m_lastDesktopCheckMs = 0;
    if (m_ctx) m_ctx->Flush();
    m_ctx.Reset();
    m_device.Reset();
    m_haveDesktop = false;
}

bool DesktopCapture::CreateDuplication() {
    m_dup.Reset();
    m_desktopSrv.Reset();
    m_desktop.Reset();
    m_haveDesktop = false;
    m_cursorColor.Reset();
    m_cursorInvert.Reset();
    m_cursorHasInvert = false;
    m_cursorVisible = false;
    m_cursorW = 0;
    m_cursorH = 0;
    m_cursorHotspot = {};
    m_cursorPos = {};

    if (!m_device || FAILED(m_device->GetDeviceRemovedReason())) {
        return false;
    }

    SwitchThreadToInputDesktop();
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(m_device.As(&dxgiDevice)) || !dxgiDevice ||
        FAILED(dxgiDevice->GetAdapter(&adapter)) || !adapter) {
        return false;
    }
    ComPtr<IDXGIOutput> output;
    for (UINT i = 0;; i++) {
        ComPtr<IDXGIOutput> candidate;
        if (FAILED(adapter->EnumOutputs(i, &candidate)) || !candidate) break;
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(candidate->GetDesc(&od)) && Narrow(od.DeviceName) == m_monitor.id) {
            output = std::move(candidate);
            break;
        }
    }
    if (!output) {
        m_monitorNotFound = true;
        RC_LOGE("Monitor %s not found on capture adapter", m_monitor.id.c_str());
        return false;
    }
    m_monitorNotFound = false;
    ComPtr<IDXGIOutput5> output5;
    HRESULT hr = E_FAIL;
    const char* dupMode = "DuplicateOutput";
    if (SUCCEEDED(output.As(&output5))) {
        const DXGI_FORMAT sdrOnly[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        const DXGI_FORMAT hdrFallback[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                           DXGI_FORMAT_R10G10B10A2_UNORM};
        if (m_preferHdrFallback) {
            // Remembered HDR-capable output: skip the guaranteed-to-fail SDR-only probe on rebuilds.
            // hdrFallback includes B8G8R8A8_UNORM first, so it still works seamlessly if HDR is later disabled.
            hr = output5->DuplicateOutput1(m_device.Get(), 0, 3, hdrFallback, &m_dup);
            if (SUCCEEDED(hr)) dupMode = "DuplicateOutput1(HDR-fallback)";
        } else {
            hr = output5->DuplicateOutput1(m_device.Get(), 0, 1, sdrOnly, &m_dup);
            if (SUCCEEDED(hr)) {
                dupMode = "DuplicateOutput1(SDR)";
            } else {
                hr = output5->DuplicateOutput1(m_device.Get(), 0, 3, hdrFallback, &m_dup);
                if (SUCCEEDED(hr)) {
                    dupMode = "DuplicateOutput1(HDR-fallback)";
                    m_preferHdrFallback = true;
                }
            }
        }
    }
    if (FAILED(hr)) {
        ComPtr<IDXGIOutput1> output1;
        if (SUCCEEDED(output.As(&output1))) hr = output1->DuplicateOutput(m_device.Get(), &m_dup);
    }
    if (FAILED(hr)) {
        // E_ACCESSDENIED happens on the secure desktop (UAC, lock screen); caller retries.
        // The first two logged occurrences are routine startup transients - triage used to
        // flag them as FIRST FAILURE. Sustained failure past ~100 retries is a real problem.
        const int attempt = ++m_dupFailures;
        if (attempt % 50 == 1) {
            if (attempt > 100)
                RC_LOGW("DuplicateOutput failed for %s: %s (retrying)", m_monitor.id.c_str(), HResultString(hr).c_str());
            else
                RC_LOGI("DuplicateOutput failed for %s: %s (retrying)", m_monitor.id.c_str(), HResultString(hr).c_str());
        }
        return false;
    }
    m_dup->GetDesc(&m_dupDesc);
    m_dupFailures = 0;
    rc_ipc::SyncMonitorFromDuplicationDesc(m_monitor.width, m_monitor.height, m_monitor.rotation,
                                           m_dupDesc.ModeDesc.Width, m_dupDesc.ModeDesc.Height, int(m_dupDesc.Rotation));
    float sdrWhite = 0.0f;
    if (QueryMonitorSdrWhiteLevel(m_monitor.id, sdrWhite)) {
        m_monitor.sdrWhiteLevel = sdrWhite;
    }
    // ModeDesc is the desktop's size as it appears, rotated, but the frames come unrotated: a
    // portrait monitor (rotated 90 or 270) sends them landscape. Comparing against ModeDesc
    // turned every frame of one away, and the monitor never showed.
    const bool sideways =
        m_dupDesc.Rotation == DXGI_MODE_ROTATION_ROTATE90 || m_dupDesc.Rotation == DXGI_MODE_ROTATION_ROTATE270;
    m_frameWidth = sideways ? m_dupDesc.ModeDesc.Height : m_dupDesc.ModeDesc.Width;
    m_frameHeight = sideways ? m_dupDesc.ModeDesc.Width : m_dupDesc.ModeDesc.Height;
    if (m_frameWidth == 0 || m_frameHeight == 0) {
        m_dup.Reset();
        return false;
    }

    m_desktopFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    m_framePreRotated = false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_frameWidth;
    td.Height = m_frameHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = m_desktopFormat;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_desktop)) || !m_desktop ||
        FAILED(m_device->CreateShaderResourceView(m_desktop.Get(), nullptr, &m_desktopSrv)) || !m_desktopSrv) {
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_dup.Reset();
        return false;
    }
    const bool hdrMode = (m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                          m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    RC_LOGI("DesktopCapture %s: %s mode=%ux%u fmt=%d hdr=%d rot=%d adapterLuid=%08lx:%08lx", m_monitor.id.c_str(),
            dupMode, m_dupDesc.ModeDesc.Width, m_dupDesc.ModeDesc.Height, int(m_dupDesc.ModeDesc.Format),
            int(hdrMode), m_monitor.rotation, static_cast<unsigned long>(m_monitor.adapterLuid.HighPart),
            static_cast<unsigned long>(m_monitor.adapterLuid.LowPart));
    m_haveDesktop = false;
    return true;
}

DesktopCapture::Result DesktopCapture::Capture(UINT timeoutMs) {
    if (!m_device || !m_ctx || !m_outputRtv) return Result::Error;
    if (FAILED(m_device->GetDeviceRemovedReason())) {
        m_haveDesktop = false;
        m_dup.Reset();
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_cursorVisible = false;
        return Result::Error;
    }
    if (!m_dup) {
        if (!CreateDuplication()) {
            if (FAILED(m_device->GetDeviceRemovedReason())) return Result::Error;
            Sleep(m_monitorNotFound ? std::max<UINT>(timeoutMs, 100u)
                                    : ComputeDuplicationRetryDelayMs(m_dupFailures, timeoutMs));
            return Result::Lost;
        }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = m_dup->AcquireNextFrame(timeoutMs, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - m_lastDesktopCheckMs >= 250) {
            m_lastDesktopCheckMs = nowMs;
            if (!IsThreadOnInputDesktop()) {
                m_haveDesktop = false;
                m_dup.Reset();
                m_desktopSrv.Reset();
                m_desktop.Reset();
                m_cursorVisible = false;
                return Result::Lost;
            }
        }
        return Result::NoChange;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
        const HRESULT remHr = m_device->GetDeviceRemovedReason();
        if (FAILED(remHr)) {
            RC_LOGW("DesktopCapture %s: AcquireNextFrame lost (%s), deviceRemoved=%s", m_monitor.id.c_str(),
                    HResultString(hr).c_str(), HResultString(remHr).c_str());
        }
        m_haveDesktop = false;
        m_dup.Reset();
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_cursorVisible = false;
        return FAILED(remHr) ? Result::Error : Result::Lost;
    }
    if (FAILED(hr)) {
        const HRESULT remHr = m_device->GetDeviceRemovedReason();
        RC_LOGW("DesktopCapture %s: AcquireNextFrame error=%s deviceRemoved=%s", m_monitor.id.c_str(),
                HResultString(hr).c_str(), HResultString(remHr).c_str());
        m_haveDesktop = false;
        m_dup.Reset();
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_cursorVisible = false;
        return Result::Error;
    }

    bool changed = false;
    if (info.LastPresentTime.QuadPart != 0 && resource) {
        ComPtr<ID3D11Texture2D> frame;
        if (SUCCEEDED(resource.As(&frame)) && frame) {
            D3D11_TEXTURE2D_DESC fd{};
            frame->GetDesc(&fd);
            if (IsSupportedDesktopCaptureFormat(fd.Format) && fd.Width > 0 && fd.Height > 0) {
                if (fd.Format != m_desktopFormat || fd.Width != m_frameWidth || fd.Height != m_frameHeight ||
                    !m_desktop || !m_desktopSrv) {
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = fd.Width;
                    td.Height = fd.Height;
                    td.MipLevels = 1;
                    td.ArraySize = 1;
                    td.Format = fd.Format;
                    td.SampleDesc.Count = 1;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    ComPtr<ID3D11Texture2D> newDesktop;
                    ComPtr<ID3D11ShaderResourceView> newSrv;
                    if (FAILED(m_device->CreateTexture2D(&td, nullptr, &newDesktop)) || !newDesktop ||
                        FAILED(m_device->CreateShaderResourceView(newDesktop.Get(), nullptr, &newSrv)) || !newSrv) {
                        RC_LOGW("Desktop frame %ux%u format %d staging allocation failed; recreating duplication",
                                fd.Width, fd.Height, int(fd.Format));
                        frame.Reset();
                        resource.Reset();
                        m_haveDesktop = false;
                        m_dup->ReleaseFrame();
                        m_dup.Reset();
                        m_desktopSrv.Reset();
                        m_desktop.Reset();
                        m_cursorVisible = false;
                        return FAILED(m_device->GetDeviceRemovedReason()) ? Result::Error : Result::Lost;
                    }
                    m_desktop = std::move(newDesktop);
                    m_desktopSrv = std::move(newSrv);
                    m_desktopFormat = fd.Format;
                    m_frameWidth = fd.Width;
                    m_frameHeight = fd.Height;
                    m_framePreRotated = IsPreRotatedDesktopFrame(m_monitor.rotation, m_dupDesc.ModeDesc.Width,
                                                                 m_dupDesc.ModeDesc.Height, fd.Width, fd.Height);
                    RC_LOGI("Adapted desktop capture %s to %ux%u format %d%s", m_monitor.id.c_str(), fd.Width,
                            fd.Height, int(fd.Format), m_framePreRotated ? " (pre-rotated)" : "");
                    if (fd.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
                        (m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                         m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)) {
                        RC_LOGI("DesktopCapture %s: HDR desktop delivered R10G10B10A2_UNORM (PQ10); PQ10->SDR "
                                "tonemapper enabled",
                                m_monitor.id.c_str());
                    }
                } else if (!m_haveDesktop) {
                    m_framePreRotated = IsPreRotatedDesktopFrame(m_monitor.rotation, m_dupDesc.ModeDesc.Width,
                                                                 m_dupDesc.ModeDesc.Height, fd.Width, fd.Height);
                }
                m_ctx->CopyResource(m_desktop.Get(), frame.Get());
                if (!m_haveDesktop) RC_LOGI("Capturing %s (%ux%u)", m_monitor.id.c_str(), fd.Width, fd.Height);
                m_haveDesktop = true;
                changed = true;
            } else {
                RC_LOGW("Desktop frame %ux%u unsupported format %d; recreating duplication", fd.Width, fd.Height,
                        int(fd.Format));
                frame.Reset();
                resource.Reset();
                m_haveDesktop = false;
                m_dup->ReleaseFrame();
                m_dup.Reset();
                m_desktopSrv.Reset();
                m_desktop.Reset();
                m_cursorVisible = false;
                return Result::Lost;
            }
        }
        frame.Reset();
    }
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        const bool visible = info.PointerPosition.Visible != FALSE;
        if (visible != m_cursorVisible ||
            (visible && (info.PointerPosition.Position.x != m_cursorPos.x ||
                         info.PointerPosition.Position.y != m_cursorPos.y))) {
            changed = true;
        }
        m_cursorVisible = visible;
        if (visible) m_cursorPos = info.PointerPosition.Position;
    }
    if (info.PointerShapeBufferSize != 0) {
        UpdateCursorShape(info);
        if (m_cursorVisible) changed = true;
    }

    // DXGI requires all references to the acquired desktop resource to be released before ReleaseFrame().
    resource.Reset();
    const HRESULT releaseHr = m_dup->ReleaseFrame();
    if (releaseHr == DXGI_ERROR_ACCESS_LOST || releaseHr == DXGI_ERROR_INVALID_CALL) {
        const HRESULT remHr = m_device->GetDeviceRemovedReason();
        if (FAILED(remHr)) {
            RC_LOGW("DesktopCapture %s: ReleaseFrame lost (%s), deviceRemoved=%s", m_monitor.id.c_str(),
                    HResultString(releaseHr).c_str(), HResultString(remHr).c_str());
        }
        m_haveDesktop = false;
        m_dup.Reset();
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_cursorVisible = false;
        return FAILED(remHr) ? Result::Error : Result::Lost;
    }
    if (FAILED(releaseHr)) {
        const HRESULT remHr = m_device->GetDeviceRemovedReason();
        RC_LOGW("DesktopCapture %s: ReleaseFrame error=%s deviceRemoved=%s", m_monitor.id.c_str(),
                HResultString(releaseHr).c_str(), HResultString(remHr).c_str());
        m_haveDesktop = false;
        m_dup.Reset();
        m_desktopSrv.Reset();
        m_desktop.Reset();
        m_cursorVisible = false;
        return FAILED(remHr) ? Result::Error : Result::Lost;
    }
    if (!changed || !m_haveDesktop) return Result::NoChange;
    Compose();
    return Result::NewFrame;
}

void DesktopCapture::UpdateCursorShape(const DXGI_OUTDUPL_FRAME_INFO& info) {
    constexpr UINT kMaxShapeBytes = 8u << 20;
    if (info.PointerShapeBufferSize == 0 || info.PointerShapeBufferSize > kMaxShapeBytes) return;
    m_shapeBuffer.resize(info.PointerShapeBufferSize);
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
    UINT required = 0;
    HRESULT hr = m_dup->GetFramePointerShape(UINT(m_shapeBuffer.size()), m_shapeBuffer.data(), &required, &shape);
    if (hr == DXGI_ERROR_MORE_DATA && required > m_shapeBuffer.size() && required <= kMaxShapeBytes) {
        m_shapeBuffer.resize(required);
        hr = m_dup->GetFramePointerShape(UINT(m_shapeBuffer.size()), m_shapeBuffer.data(), &required, &shape);
    }
    if (FAILED(hr)) return;
    const size_t validBytes = std::min(size_t(required), m_shapeBuffer.size());
    if (!IsValidCursorShapeBounds(shape.Type, shape.Width, shape.Height, shape.Pitch, validBytes)) return;

    int w = int(shape.Width);
    int h = int(shape.Height);
    if (shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        if (h < 2 || (h & 1) != 0) return;
        h /= 2;
    }
    if (w <= 0 || h <= 0) return;
    std::vector<uint32_t> color(size_t(w) * size_t(h), 0);
    std::vector<uint32_t> invert(size_t(w) * size_t(h), 0);
    bool hasInvert = false;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t& c = color[size_t(y) * size_t(w) + size_t(x)];
            uint32_t& inv = invert[size_t(y) * size_t(w) + size_t(x)];
            switch (shape.Type) {
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR: {
                    std::memcpy(&c, &m_shapeBuffer[size_t(y) * shape.Pitch + size_t(x) * 4], sizeof(uint32_t));
                    break;
                }
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR: {
                    uint32_t px = 0;
                    std::memcpy(&px, &m_shapeBuffer[size_t(y) * shape.Pitch + size_t(x) * 4], sizeof(uint32_t));
                    if ((px >> 24) == 0) {
                        c = px | 0xFF000000u;  // opaque replace
                    } else if (px & 0x00FFFFFFu) {
                        inv = 0xFFFFFFFFu;  // XOR with non-black: approximate as invert
                        hasInvert = true;
                    }
                    break;
                }
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME: {
                    const uint8_t mask = uint8_t(0x80 >> (x % 8));
                    const bool andBit = (m_shapeBuffer[size_t(y) * shape.Pitch + size_t(x) / 8] & mask) != 0;
                    const bool xorBit = (m_shapeBuffer[size_t(y + h) * shape.Pitch + size_t(x) / 8] & mask) != 0;
                    if (!andBit) {
                        c = xorBit ? 0xFFFFFFFFu : 0xFF000000u;
                    } else if (xorBit) {
                        inv = 0xFFFFFFFFu;
                        hasInvert = true;
                    }
                    break;
                }
            }
        }
    }

    auto makeSrv = [&](const std::vector<uint32_t>& pixels, ComPtr<ID3D11ShaderResourceView>& out) -> bool {
        if (out && m_ctx && w == m_cursorW && h == m_cursorH) {
            ComPtr<ID3D11Resource> res;
            out->GetResource(&res);
            if (res) {
                m_ctx->UpdateSubresource(res.Get(), 0, nullptr, pixels.data(), UINT(w * 4), 0);
                return true;
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = UINT(w);
        td.Height = UINT(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{pixels.data(), UINT(w * 4), 0};
        ComPtr<ID3D11Texture2D> tex;
        out.Reset();
        if (SUCCEEDED(m_device->CreateTexture2D(&td, &init, &tex)) && tex &&
            SUCCEEDED(m_device->CreateShaderResourceView(tex.Get(), nullptr, &out)) && out) {
            return true;
        }
        out.Reset();
        return false;
    };
    if (!makeSrv(color, m_cursorColor)) {
        m_cursorInvert.Reset();
        m_cursorHasInvert = false;
        m_cursorW = 0;
        m_cursorH = 0;
        return;
    }
    if (hasInvert) {
        m_cursorHasInvert = makeSrv(invert, m_cursorInvert);
    } else {
        m_cursorHasInvert = false;
        m_cursorInvert.Reset();
    }
    m_cursorW = w;
    m_cursorH = h;
    m_cursorHotspot = {LONG(shape.HotSpot.x), LONG(shape.HotSpot.y)};
}

void DesktopCapture::Compose() {
    if (!m_haveDesktop || !m_ctx || !m_desktopSrv || !m_outputRtv) return;
    // Turning the frame back: a monitor rotated 90 degrees has its top-left in the frame's
    // bottom-left corner, which the quad's UVs reach turned the other way (270), and so on.
    const int uvRot = m_framePreRotated ? 0 : (360 - m_monitor.rotation) % 360;
    const bool hdrMode = (m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                          m_dupDesc.ModeDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    const QuadRenderer::HdrInput hdrInput =
        m_desktopFormat == DXGI_FORMAT_R16G16B16A16_FLOAT
            ? QuadRenderer::HdrInput::ScRgbFp16
            : (m_desktopFormat == DXGI_FORMAT_R10G10B10A2_UNORM && hdrMode ? QuadRenderer::HdrInput::Pq10
                                                                           : QuadRenderer::HdrInput::None);
    m_quad.Draw(m_ctx.Get(), m_desktopSrv.Get(), m_outputRtv.Get(), m_outWidth, m_outHeight, 0, 0, float(m_outWidth),
                float(m_outHeight), QuadRenderer::Blend::Opaque, uvRot, 0, 0, 1, 1, hdrInput, m_monitor.sdrWhiteLevel);
    if (m_cursorVisible && m_cursorColor && m_monitor.width > 0 && m_monitor.height > 0) {
        // Cursor coordinates are in logical (rotated) monitor space.
        const float sx = float(m_outWidth) / float(m_monitor.width);
        const float sy = float(m_outHeight) / float(m_monitor.height);
        const float x = float(m_cursorPos.x) * sx;
        const float y = float(m_cursorPos.y) * sy;
        const float w = float(m_cursorW) * sx;
        const float h = float(m_cursorH) * sy;
        m_quad.Draw(m_ctx.Get(), m_cursorColor.Get(), m_outputRtv.Get(), m_outWidth, m_outHeight, x, y, w, h,
                    QuadRenderer::Blend::Alpha);
        if (m_cursorHasInvert && m_cursorInvert)
            m_quad.Draw(m_ctx.Get(), m_cursorInvert.Get(), m_outputRtv.Get(), m_outWidth, m_outHeight, x, y, w, h,
                        QuadRenderer::Blend::Invert);
    }
}

void DesktopCapture::Recompose() { Compose(); }

POINT DesktopCapture::CursorPosition() const {
    if (!m_cursorVisible || m_monitor.width <= 0 || m_monitor.height <= 0) return {-1, -1};
    const float sx = float(m_outWidth) / float(m_monitor.width);
    const float sy = float(m_outHeight) / float(m_monitor.height);
    return {LONG((m_cursorPos.x + m_cursorHotspot.x) * sx), LONG((m_cursorPos.y + m_cursorHotspot.y) * sy)};
}

}  // namespace rcs

