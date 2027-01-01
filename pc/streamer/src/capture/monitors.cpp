#include "monitors.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <map>

#include "../util.h"

namespace rcs {

struct DisplayConfigInfo {
    std::wstring friendlyName;
    double refreshHz = 60.0;
    float sdrWhiteLevel = 1.0f;
};

// Maps GDI device names (\\.\DISPLAY1) to the monitor's friendly name,
// refresh rate, and HDR SDR white level using the DisplayConfig API.
static void QueryDisplayConfig(std::map<std::wstring, DisplayConfigInfo>& out) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    UINT32 pathCount = 0, modeCount = 0;
    LONG status = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && status == ERROR_INSUFFICIENT_BUFFER; attempt++) {
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0 || modeCount == 0) return;
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = ::QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    }
    if (status != ERROR_SUCCESS) return;
    for (UINT32 i = 0; i < pathCount; i++) {
        const auto& path = paths[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        std::wstring friendly;
        if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS) friendly = target.monitorFriendlyDeviceName;
        const auto& rr = path.targetInfo.refreshRate;
        const double hz = SanitizeRefreshHz(rr.Numerator, rr.Denominator);
        float sdrWhiteLevel = 1.0f;
        DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
        whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        whiteLevel.header.size = sizeof(whiteLevel);
        whiteLevel.header.adapterId = path.targetInfo.adapterId;
        whiteLevel.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel >= 1000) {
            sdrWhiteLevel = std::clamp(float(whiteLevel.SDRWhiteLevel) / 1000.0f, 1.0f, 12.5f);
        }
        auto [it, inserted] = out.emplace(source.viewGdiDeviceName, DisplayConfigInfo{friendly, hz, sdrWhiteLevel});
        if (!inserted) {
            if (it->second.friendlyName.empty() && !friendly.empty()) it->second.friendlyName = friendly;
            if (hz > it->second.refreshHz) it->second.refreshHz = hz;
            if (it->second.sdrWhiteLevel <= 1.0f && sdrWhiteLevel > 1.0f) it->second.sdrWhiteLevel = sdrWhiteLevel;
        }
    }
}

std::vector<MonitorInfo> EnumerateMonitors() {
    std::vector<MonitorInfo> monitors;
    std::map<std::wstring, DisplayConfigInfo> names;
    QueryDisplayConfig(names);

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return monitors;
    for (UINT a = 0;; a++) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 ad{};
        if (FAILED(adapter->GetDesc1(&ad))) continue;
        for (UINT o = 0;; o++) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(o, &output)) || !output) break;
            DXGI_OUTPUT_DESC od{};
            if (FAILED(output->GetDesc(&od)) || !od.AttachedToDesktop) continue;
            MonitorInfo m;
            m.id = Narrow(od.DeviceName);
            m.desktopRect = od.DesktopCoordinates;
            m.adapterLuid = ad.AdapterLuid;
            switch (od.Rotation) {
                case DXGI_MODE_ROTATION_ROTATE90: m.rotation = 90; break;
                case DXGI_MODE_ROTATION_ROTATE180: m.rotation = 180; break;
                case DXGI_MODE_ROTATION_ROTATE270: m.rotation = 270; break;
                default: m.rotation = 0; break;
            }
            m.width = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
            m.height = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
            if (m.width <= 0 || m.height <= 0) continue;
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (od.Monitor && GetMonitorInfoW(od.Monitor, &mi)) m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            if (auto it = names.find(od.DeviceName); it != names.end()) {
                m.name = Narrow(it->second.friendlyName);
                m.refreshHz = it->second.refreshHz;
                m.sdrWhiteLevel = it->second.sdrWhiteLevel;
            }
            if (m.name.empty()) m.name = m.primary ? "Primary display" : "Display";
            monitors.push_back(m);
        }
    }
    std::stable_sort(monitors.begin(), monitors.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.desktopRect.left != b.desktopRect.left) return a.desktopRect.left < b.desktopRect.left;
        return a.desktopRect.top < b.desktopRect.top;
    });
    for (size_t i = 0; i < monitors.size(); i++) monitors[i].index = int(i);
    return monitors;
}

}  // namespace rcs
