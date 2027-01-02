#include "vr_bridge_host.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#include "../settings.h"
#include "playspace_math.h"
#include "rc/platform.h"
#include "rc/protocol.h"
#include "rc/stream_profile.h"

namespace rcs {

namespace {

void AddClampedAtomic(std::atomic<double>& target, double delta, double minVal, double maxVal) {
    double cur = target.load(std::memory_order_relaxed);
    while (!target.compare_exchange_weak(cur, std::clamp(cur + delta, minVal, maxVal),
                                         std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

rcvr::ProducerKind ActiveProducerLocked(const rcvr::Shared* shared) {
    if (!shared) return rcvr::ProducerKind::None;
    if (rcvr::QpcNowNs() - shared->producerHeartbeatNs > 1'500'000'000LL) return rcvr::ProducerKind::None;
    return rcvr::ProducerKind(shared->producerKind);
}

}  // namespace

bool VrBridgeHost::Start(const rcvr::BridgeNames& names) {
    Stop();
    m_epochBaseNs = 0;
    m_pendingShiftNs.store(0.0, std::memory_order_relaxed);
    m_pendingSlipNs.store(0.0, std::memory_order_relaxed);
    m_driftNsPerS.store(0.0, std::memory_order_relaxed);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(rcvr::Shared),
                                        names.sharedMemory);
    if (!mapping) {
        RC_LOGE("VR bridge: CreateFileMapping failed (%lu)", GetLastError());
        return false;
    }
    const bool alreadyExists = (GetLastError() == ERROR_ALREADY_EXISTS);
    auto* shared = static_cast<rcvr::Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rcvr::Shared)));
    HANDLE frameEvent = nullptr;
    HANDLE trackingEvent = nullptr;
    auto cleanupLocals = [&] {
        if (trackingEvent) CloseHandle(trackingEvent);
        if (frameEvent) CloseHandle(frameEvent);
        if (shared) UnmapViewOfFile(shared);
        if (mapping) CloseHandle(mapping);
    };
    if (!shared) {
        cleanupLocals();
        return false;
    }
    const bool hadValidMagic =
        alreadyExists && shared->magic == rcvr::kMagic && shared->version == rcvr::kVersion;
    const LONG prevConfigGen = hadValidMagic ? shared->configGeneration : 0;
    if (hadValidMagic) {
        // Preserve seqlock-protected snapshots and slot atomic states while an
        // external producer may still map the shared memory; reset only host-owned
        // metadata fields.
        InterlockedExchange64(&shared->streamerHeartbeatNs, 0);
        InterlockedExchange(&shared->headsetConnected, 0);
        rcvr::WriteDisplayConfig(shared, rcvr::DisplayConfig{});
        std::memset(shared->textureNames, 0, sizeof(shared->textureNames));
        shared->textureWidth = 0;
        shared->textureHeight = 0;
        shared->textureFormat = 0;
        InterlockedExchange64(&shared->vsyncEpochNs, 0);
        InterlockedExchange(&shared->recenterCount, 0);
        // Single-instance consumer takeover: no reader from a dead streamer can still
        // hold a slot in kSlotReading, so reclaim them before CreateTextures runs.
        for (auto& slot : shared->slots) {
            InterlockedCompareExchange(&slot.state, rcvr::kSlotFree, rcvr::kSlotReading);
        }
        InterlockedExchange64(&shared->latestReadySlot, -1);
        InterlockedExchange64(&shared->trackingSeqlock, 0);
        InterlockedExchange64(&shared->bodySeqlock, 0);
        InterlockedExchange64(&shared->handSeqlock[0], 0);
        InterlockedExchange64(&shared->handSeqlock[1], 0);
        // Preserve monotonic configGeneration across Streamer restarts while an OpenVR
        // driver still holds the mapping open so texture generation never resets to match.
        shared->configGeneration =
            (prevConfigGen >= 0 && prevConfigGen < (std::numeric_limits<LONG>::max)())
                ? (prevConfigGen + 1)
                : 0;
        MemoryBarrier();
        shared->version = rcvr::kVersion;
        shared->magic = rcvr::kMagic;
    } else {
        std::memset(shared, 0, sizeof(rcvr::Shared));
        shared->latestReadySlot = -1;
        shared->configGeneration = 0;
        MemoryBarrier();
        shared->version = rcvr::kVersion;
        shared->magic = rcvr::kMagic;
    }
    frameEvent = CreateEventW(nullptr, FALSE, FALSE, names.frameReady);
    trackingEvent = CreateEventW(nullptr, FALSE, FALSE, names.trackingEvent);
    if (!frameEvent || !trackingEvent) {
        RC_LOGE("VR bridge: CreateEvent failed (%lu)", GetLastError());
        cleanupLocals();
        return false;
    }

    auto adapter = PreferredAdapter();
    auto gpu = DescribeAdapter(adapter.Get());
    auto device = CreateDevice(adapter.Get());
    if (!device) {
        cleanupLocals();
        return false;
    }
    rcvr::DisplayConfig initialConfig{};
    initialConfig.adapterLuid = gpu.luid;
    rcvr::WriteDisplayConfig(shared, initialConfig);
    InterlockedExchange64(&shared->streamerHeartbeatNs, rcvr::QpcNowNs());
    {
        std::lock_guard lock(m_mutex);
        m_mapping = mapping;
        m_shared = shared;
        m_frameEvent = frameEvent;
        m_trackingEvent = trackingEvent;
        m_gpu = std::move(gpu);
        m_device = std::move(device);
        m_hapticsRead = 0;
        m_hapticsWaitTicks = 0;
        m_hapticsWaitStartNs = 0;
    }

    // Restore the last headset configuration so SteamVR can start before a
    // headset connects (it then shows as "standby").
    std::vector<uint8_t> bytes;
    if (ReadFileBytes(DataDir() / L"display.json", bytes)) {
        try {
            const json j = json::parse(bytes.begin(), bytes.end());
            rcvr::DisplayConfig c{};
            c.eyeWidth = j.value("eyeWidth", 0u);
            c.eyeHeight = j.value("eyeHeight", 0u);
            c.refreshRate = j.value("refreshRate", 72.f);  // ROUND18 L4; saved value wins
            c.ipd = j.value("ipd", 0.063f);
            const auto fov = j.value("fov", json::array());
            if (fov.is_array()) {
                for (int e = 0; e < 2 && e < int(fov.size()); e++) {
                    if (!fov[e].is_array() || fov[e].size() < 4) continue;
                    for (int k = 0; k < 4; k++) c.fovTan[e][k] = fov[e][k].get<float>();
                }
            }
            strncpy_s(c.headsetModel, j.value("model", "Quest").c_str(), _TRUNCATE);
            c.renderEyeWidth = j.value("renderEyeWidth", 0u);
            c.renderEyeHeight = j.value("renderEyeHeight", 0u);
            if (c.eyeWidth && c.eyeHeight) Configure(c);
        } catch (...) {
        }
    }

    InterlockedExchange64(&shared->streamerHeartbeatNs, rcvr::QpcNowNs());
    {
        std::lock_guard lock(m_playspaceMutex);
        m_playspace = {};
        rcvr::WritePlayspace(shared, m_playspace);
    }
    m_running = true;
    m_thread = std::thread([this] { HeartbeatLoop(); });
    RC_LOGI("VR bridge ready on %s", m_gpu.name.c_str());
    return true;
}

void VrBridgeHost::Stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    {
        std::lock_guard lock(m_playspaceMutex);
        m_playspace = {};
        if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);
    }
    if (m_skipSharedReleaseOnStop.load(std::memory_order_relaxed)) {
        // A retired VrStream outlived the shutdown timeout; leave shared GPU/memory handles intact
        // until imminent process exit so the still-running thread cannot dereference freed memory.
        RC_LOGW("VR bridge stop: retired stream still alive; skipping shared resource release for safe exit");
        ClearTrackingCache();
        return;
    }
    {
        std::lock_guard lock(m_mutex);
        m_hapticsRead = 0;
        m_hapticsWaitTicks = 0;
        m_hapticsWaitStartNs = 0;
        for (auto& h : m_textureHandles)
            if (h) CloseHandle(h), h = nullptr;
        for (auto& t : m_textures) t.Reset();
        m_device.Reset();
        if (m_shared) UnmapViewOfFile(m_shared);
        if (m_mapping) CloseHandle(m_mapping);
        if (m_frameEvent) CloseHandle(m_frameEvent);
        if (m_trackingEvent) CloseHandle(m_trackingEvent);
        m_shared = nullptr;
        m_mapping = m_frameEvent = m_trackingEvent = nullptr;
        m_hasConfig = false;
    }
    ClearTrackingCache();
}

bool VrBridgeHost::CreateTextures(uint32_t width, uint32_t height, bool tenBit) {
    if (!m_device || !m_shared) return false;
    const DXGI_FORMAT format = tenBit ? DXGI_FORMAT_R10G10B10A2_TYPELESS : DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const uint32_t generation = m_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    static std::atomic<uint32_t> s_globalTexSeq{0};
    const uint32_t uniq = (uint32_t(rcvr::QpcNowNs()) ^ (s_globalTexSeq.fetch_add(1, std::memory_order_relaxed) + 1u)) & 0xFFFFFu;
    ComPtr<ID3D11Texture2D> newTextures[rcvr::kFrameSlots];
    HANDLE newHandles[rcvr::kFrameSlots] = {};
    wchar_t newNames[rcvr::kFrameSlots][64] = {};
    auto cleanupNew = [&] {
        for (HANDLE& h : newHandles) {
            if (h) {
                CloseHandle(h);
                h = nullptr;
            }
        }
    };
    for (int i = 0; i < rcvr::kFrameSlots; i++) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        // Typeless so producers can render through an sRGB or UNORM view to
        // match their source, while we always read gamma-encoded UNORM.
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &newTextures[i]);
        if (FAILED(hr)) {
            const HRESULT remHr = m_device->GetDeviceRemovedReason();
            RC_LOGE("VR bridge: texture creation failed %s (deviceRemoved=%s)", HResultString(hr).c_str(),
                    HResultString(remHr).c_str());
            cleanupNew();
            return false;
        }
        swprintf_s(newNames[i], L"Local\\RinCastVRTex.%u.%lu.%x.%d", generation, GetCurrentProcessId(), uniq, i);
        ComPtr<IDXGIResource1> res;
        hr = newTextures[i].As(&res);
        if (FAILED(hr) || !res) {
            RC_LOGE("VR bridge: QueryInterface(IDXGIResource1) failed %s", HResultString(hr).c_str());
            cleanupNew();
            return false;
        }
        hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, newNames[i],
                                     &newHandles[i]);
        if (FAILED(hr)) {
            RC_LOGE("VR bridge: CreateSharedHandle failed %s", HResultString(hr).c_str());
            cleanupNew();
            return false;
        }
    }
    for (int i = 0; i < rcvr::kFrameSlots; i++) {
        wcscpy_s(m_shared->textureNames[i], newNames[i]);
    }
    MemoryBarrier();
    m_shared->textureWidth = width;
    m_shared->textureHeight = height;
    m_shared->textureFormat = format;
    MemoryBarrier();
    for (int i = 0; i < rcvr::kFrameSlots; i++) {
        if (m_textureHandles[i]) CloseHandle(m_textureHandles[i]);
        m_textureHandles[i] = newHandles[i];
        m_textures[i] = std::move(newTextures[i]);
        // A reader that already took this slot must finish against the old texture.
        // Clearing Reading here lets a new producer publish, and the old reader's
        // later free then wipes that publish.
        for (;;) {
            const LONG cur = m_shared->slots[i].state;
            if (cur == rcvr::kSlotReading) break;
            if (InterlockedCompareExchange(&m_shared->slots[i].state, rcvr::kSlotFree, cur) == cur) break;
        }
    }
    InterlockedExchange64(&m_shared->latestReadySlot, -1);
    return true;
}

bool VrBridgeHost::RecreateSharedTextures() {
    std::lock_guard lock(m_mutex);
    if (!m_shared || !m_device || m_shared->textureWidth == 0 || m_shared->textureHeight == 0) return false;
    const bool tenBit = m_shared->textureFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (!CreateTextures(m_shared->textureWidth, m_shared->textureHeight, tenBit)) return false;
    MemoryBarrier();
    InterlockedIncrement(&m_shared->configGeneration);
    RC_LOGW("VR bridge: shared textures recreated after an abandoned keyed mutex");
    return true;
}

bool VrBridgeHost::Configure(const rcvr::DisplayConfig& config, bool tenBit) {
    bool needsRestart = false;
    return Configure(config, tenBit, needsRestart) && needsRestart;
}

bool VrBridgeHost::Configure(const rcvr::DisplayConfig& config, bool tenBit, bool& needsRestart) {
    needsRestart = false;
    if (config.eyeWidth == 0 || config.eyeHeight == 0 ||
        config.eyeWidth > (std::numeric_limits<uint32_t>::max)() / 2)
        return false;
    rcvr::DisplayConfig c = config;
    if (!std::isfinite(c.refreshRate) || c.refreshRate < 0.f ||
        (c.refreshRate > 0.f && (c.refreshRate < 30.f || c.refreshRate > 240.f)))
        return false;
    if (c.refreshRate == 0.f) c.refreshRate = 72.f;
    if (!std::isfinite(c.ipd) || c.ipd < 0.f || (c.ipd > 0.f && (c.ipd < 0.040f || c.ipd > 0.090f)))
        return false;
    if (c.ipd == 0.f) c.ipd = 0.063f;
    for (int e = 0; e < 2; e++) {
        for (int k = 0; k < 4; k++) {
            const float v = c.fovTan[e][k];
            if (!std::isfinite(v) || v < 0.f || (v > 0.f && (v < 0.1f || v > 10.f))) return false;
            if (v == 0.f) c.fovTan[e][k] = 1.0f;
        }
    }
    {
        std::lock_guard lock(m_mutex);
        if (!m_shared) return false;
        m_driftNsPerS = 0;  // another session, maybe another headset: learn its drift afresh
        c.adapterLuid = m_gpu.luid;
        c.touchControllers = SettingsStore::Get().Snapshot().controllerMode == "touch" ? 1u : 0u;
        const rcvr::DisplayConfig old = m_shared->config;
        const DXGI_FORMAT desiredFormat = tenBit ? DXGI_FORMAT_R10G10B10A2_TYPELESS : DXGI_FORMAT_R8G8B8A8_TYPELESS;
        const bool resolutionChanged = !m_hasConfig || old.eyeWidth != c.eyeWidth || old.eyeHeight != c.eyeHeight;
        const bool formatChanged = !m_hasConfig || m_shared->textureFormat != desiredFormat;
        // What SteamVR renders at, which it only takes on when it starts.
        const auto renderSize = [](const rcvr::DisplayConfig& d) {
            return std::make_pair(d.renderEyeWidth ? d.renderEyeWidth : d.eyeWidth, d.renderEyeHeight ? d.renderEyeHeight : d.eyeHeight);
        };
        const bool renderSizeChanged = !m_hasConfig || renderSize(old) != renderSize(c);
        const bool displayChanged = resolutionChanged || old.refreshRate != c.refreshRate || old.ipd != c.ipd ||
                                    std::memcmp(old.fovTan, c.fovTan, sizeof(c.fovTan)) != 0;
        const bool texturesRecreated = (resolutionChanged || formatChanged);
        if (texturesRecreated && !CreateTextures(c.eyeWidth * 2, c.eyeHeight, tenBit)) return false;
        // Seqlock write: the driver and the OpenXR runtime read the config with ReadDisplayConfig.
        rcvr::WriteDisplayConfig(m_shared, c);
        if (!m_hasConfig || displayChanged || formatChanged) {
            InterlockedIncrement(&m_shared->configGeneration);
            // A bump means every in-flight producer frame is void, and CreateTextures used to be
            // the only thing that cleared kSlotWriting. Refresh-rate / IPD / FOV changes bump
            // without it: the driver's own guard returns the slots it took, but a producer that
            // died mid-frame (SteamVR restart, driver crash) strands kSlotWriting forever, and
            // three stranded slots stop every later producer. Only after the heartbeat says the
            // producer is gone, so a live one is never stolen from (P1-2, host half).
            const int reclaimed = rcvr::ReclaimStaleWritingSlots(m_shared, 1'500'000'000LL);
            if (reclaimed) {
                // latestReadySlot is left alone on purpose: a Ready frame the streamer has not
                // taken yet belongs to the consumer, not to the dead producer.
                RC_LOGW("VR bridge: reclaimed %d frame slot(s) a dead producer left writing", reclaimed);
            }
        }
        m_hasConfig = true;
        // A running SteamVR keeps the resolution it started with; refresh rate, field of view,
        // IPD and the stream's size are applied live by our driver (it watches configGeneration).
        needsRestart = renderSizeChanged && ActiveProducerLocked(m_shared) == rcvr::ProducerKind::SteamVR;
    }

    json fov = json::array();
    for (int e = 0; e < 2; e++) fov.push_back({c.fovTan[e][0], c.fovTan[e][1], c.fovTan[e][2], c.fovTan[e][3]});
    const std::string model(c.headsetModel, strnlen(c.headsetModel, sizeof(c.headsetModel)));
    WriteFileAtomic(DataDir() / L"display.json",
                    json{{"eyeWidth", c.eyeWidth}, {"eyeHeight", c.eyeHeight}, {"refreshRate", c.refreshRate},
                         {"ipd", c.ipd}, {"fov", fov}, {"model", model},
                         {"renderEyeWidth", c.renderEyeWidth}, {"renderEyeHeight", c.renderEyeHeight}}
                        .dump());
    return true;
}

bool VrBridgeHost::SteamVrEyeSize(uint32_t& width, uint32_t& height) const {
    std::lock_guard lock(m_mutex);
    if (ActiveProducerLocked(m_shared) != rcvr::ProducerKind::SteamVR) return false;
    width = uint32_t(m_shared->renderedEyeWidth);
    height = uint32_t(m_shared->renderedEyeHeight);
    return width >= 256 && height >= 256;
}

rcvr::DisplayConfig VrBridgeHost::LastConfig() const {
    std::lock_guard lock(m_mutex);
    return m_shared ? m_shared->config : rcvr::DisplayConfig{};
}

void VrBridgeHost::SetHeadsetConnected(bool connected) {
    std::lock_guard lock(m_mutex);
    if (!m_shared) return;
    InterlockedExchange(&m_shared->headsetConnected, connected ? 1 : 0);
    if (!connected) {
        // The next headset brings its own controller identities and tracking: nothing of the
        // old one may linger in the bridge while nobody is connected.
        rcvr::DisplayConfig config{};
        rcvr::ReadDisplayConfig(m_shared, config);
        std::memset(config.controllerProfiles, 0, sizeof(config.controllerProfiles));
        rcvr::WriteDisplayConfig(m_shared, config);
        rcvr::WriteTracking(m_shared, rcvr::TrackingSnapshot{});
        for (int hand = 0; hand < 2; ++hand) rcvr::WriteHand(m_shared, hand, rcvr::HandSnapshot{});
        rcvr::WriteBody(m_shared, rcvr::BodySnapshot{});
    }
}

void VrBridgeHost::SetControllerProfiles(const std::string& left, const std::string& right) {
    std::lock_guard lock(m_mutex);
    if (!m_shared) return;
    const std::string profiles[] = {left, right};
    rcvr::DisplayConfig config{};
    rcvr::ReadDisplayConfig(m_shared, config);
    bool changed = false;
    for (int hand = 0; hand < 2; ++hand)
        if (profiles[hand] != config.controllerProfiles[hand]) {
            std::snprintf(config.controllerProfiles[hand], sizeof(config.controllerProfiles[hand]), "%s", profiles[hand].c_str());
            changed = true;
            RC_LOGI("Headset controller profile (%s): %s", hand == 0 ? "left" : "right", profiles[hand].c_str());
        }
    if (changed) rcvr::WriteDisplayConfig(m_shared, config);
}

void VrBridgeHost::SetTouchControllers(bool touch) {
    std::lock_guard lock(m_mutex);
    if (!m_shared) return;
    rcvr::DisplayConfig config{};
    rcvr::ReadDisplayConfig(m_shared, config);
    config.touchControllers = touch ? 1u : 0u;
    rcvr::WriteDisplayConfig(m_shared, config);
}

void VrBridgeHost::PublishTracking(const rcvr::TrackingSnapshot& snapshot) {
    // Official main's call shape carries no clock flag; the cache only gates our fork's
    // LookupTracking, which receives the flag through the two-argument form.
    PublishTracking(snapshot, true);
}

void VrBridgeHost::PublishTracking(const rcvr::TrackingSnapshot& snapshot, bool clockValid) {
    {
        std::lock_guard lock(m_trackingCacheMutex);
        m_trackingCache.Put(snapshot.sequence, snapshot.targetDisplayPcNs, clockValid);
    }
    std::lock_guard lock(m_mutex);
    if (!m_shared) return;
    rcvr::WriteTracking(m_shared, snapshot);
    if (m_trackingEvent) SetEvent(m_trackingEvent);
}

bool VrBridgeHost::LookupTracking(uint64_t sequence, int64_t& targetDisplayPcNs, bool& clockValid) const {
    std::lock_guard lock(m_trackingCacheMutex);
    return m_trackingCache.Get(sequence, targetDisplayPcNs, clockValid);
}

void VrBridgeHost::ClearTrackingCache() {
    std::lock_guard lock(m_trackingCacheMutex);
    m_trackingCache.Clear();
}

void VrBridgeHost::PublishBody(const rcvr::BodySnapshot& snapshot) {
    std::lock_guard lock(m_mutex);
    if (m_shared) rcvr::WriteBody(m_shared, snapshot);
}

void VrBridgeHost::PublishHand(int hand, const rcvr::HandSnapshot& snapshot) {
    std::lock_guard lock(m_mutex);
    if (m_shared) rcvr::WriteHand(m_shared, hand, snapshot);
}

void VrBridgeHost::SetPlayspaceOffset(const rcvr::PlayspaceOffset& offset) {
    const rcvr::PlayspaceOffset clean = rcvr::SanitizePlayspaceOffset(offset);
    std::lock_guard lock(m_playspaceMutex);
    m_playspace = clean;
    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);
}

void VrBridgeHost::AddPlayspaceDelta(float dx, float dy, float dz, float dYawRad) {
    if (!std::isfinite(dx)) dx = 0.f;
    if (!std::isfinite(dy)) dy = 0.f;
    if (!std::isfinite(dz)) dz = 0.f;
    if (!std::isfinite(dYawRad)) dYawRad = 0.f;
    std::lock_guard lock(m_playspaceMutex);
    // Sanitize stored state before std::clamp: std::clamp(NaN, lo, hi) returns NaN
    // unchanged, so an already-corrupted member would otherwise stay NaN forever.
    m_playspace = rcvr::SanitizePlayspaceOffset(m_playspace);
    // Clamp after accumulating so a stuck key or a runaway hold can never grow
    // the offset unbounded; ResetPlayspaceOffset still zeroes it instantly.
    const float delta[3] = {dx, dy, dz};
    for (int i = 0; i < 3; i++) {
        m_playspace.offset[i] = std::clamp(m_playspace.offset[i] + delta[i],
                                           -rcvr::kPlayspaceMaxOffsetM,
                                           rcvr::kPlayspaceMaxOffsetM);
    }
    m_playspace.yawRad = rcvr::NormalizeYawRad(m_playspace.yawRad + dYawRad);
    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);
}

void VrBridgeHost::ResetPlayspaceOffset() {
    std::lock_guard lock(m_playspaceMutex);
    m_playspace = {};
    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);
}

rcvr::PlayspaceOffset VrBridgeHost::GetPlayspaceOffset() const {
    std::lock_guard lock(m_playspaceMutex);
    return m_playspace;
}

void VrBridgeHost::Recenter() {
    std::lock_guard lock(m_mutex);
    if (m_shared) InterlockedIncrement(&m_shared->recenterCount);
}

void VrBridgeHost::ShiftVsync(int64_t shiftNs) {
    const double s = std::clamp(double(shiftNs), -10e6, 10e6);
    // Proportional for the offset, integral for the drift; settles in a few seconds.
    m_pendingShiftNs.fetch_add(0.5 * s);
    AddClampedAtomic(m_driftNsPerS, 0.2 * s, -2e6, 2e6);
}

void VrBridgeHost::SlipVsync(int64_t slipNs) {
    if (slipNs <= 0) return;
    // A few frames at most: more than that waiting is no longer a matter of timing.
    AddClampedAtomic(m_pendingSlipNs, double(slipNs), 0.0, 50e6);
}

bool VrBridgeHost::PoseWaitNs(int64_t atNs, int64_t& waitNs, int64_t& periodNs) const {
    float rate = 0.f;
    int64_t epoch = 0;
    {
        std::lock_guard lock(m_mutex);
        if (ActiveProducerLocked(m_shared) != rcvr::ProducerKind::SteamVR) return false;
        rate = m_shared->config.refreshRate;
        epoch = m_shared->vsyncEpochNs;
    }
    if (!rc::PlausibleRefreshRate(rate) || !epoch) return false;
    // As the driver's TrackingLoop counts: vsyncs at epoch + k * period, poses read 1 ms before.
    periodNs = int64_t(1e9 / rate);
    const int64_t pickup = epoch - 1'000'000;
    waitNs = ((pickup - atNs) % periodNs + periodNs) % periodNs;
    return true;
}

void VrBridgeHost::SetHapticHandler(HapticHandler h) {
    std::lock_guard lock(m_mutex);
    m_onHaptic = std::move(h);
}

rcvr::ProducerKind VrBridgeHost::ActiveProducer() const {
    std::lock_guard lock(m_mutex);
    return ActiveProducerLocked(m_shared);
}

std::string VrBridgeHost::ApplicationName() const {
    char name[sizeof(m_shared->applicationName)];
    {
        std::lock_guard lock(m_mutex);
        if (!m_shared) return {};
        std::memcpy(name, m_shared->applicationName, sizeof(name));
    }
    name[sizeof(name) - 1] = 0;
    size_t len = std::strlen(name);
    // If truncated inside a multi-byte UTF-8 sequence, trim trailing incomplete bytes so json::dump() never throws.
    if (len > 0) {
        size_t i = len;
        while (i > 0 && (uint8_t(name[i - 1]) & 0xC0u) == 0x80u) --i;
        if (i > 0) {
            const uint8_t lead = uint8_t(name[i - 1]);
            size_t seqLen = 1;
            if ((lead & 0xE0u) == 0xC0u) seqLen = 2;
            else if ((lead & 0xF0u) == 0xE0u) seqLen = 3;
            else if ((lead & 0xF8u) == 0xF0u) seqLen = 4;
            if (i - 1 + seqLen > len) len = i - 1;
        }
    }
    return std::string(name, len);
}

// A producer (vrserver or a game) that dies mid-frame leaves a slot in the
// "writing" state and possibly a keyed mutex it owned. Reset everything and
// hand out fresh textures so the next producer starts clean.
void VrBridgeHost::RecoverFromDeadProducer() {
    std::lock_guard lock(m_mutex);
    if (!m_shared) return;
    const DWORD pid = DWORD(m_shared->producerPid);
    if (pid == 0 && m_shared->producerKind == LONG(rcvr::ProducerKind::None) &&
        m_shared->producerHeartbeatNs == 0) {
        return;
    }
    if (pid) {
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        const DWORD openErr = process ? ERROR_SUCCESS : GetLastError();
        const DWORD waitRes = process ? WaitForSingleObject(process, 0) : WAIT_FAILED;
        if (process) CloseHandle(process);
        if (IsProducerProcessAlive(process != nullptr, openErr, waitRes, rcvr::QpcNowNs(),
                                   m_shared->producerHeartbeatNs)) {
            return;
        }
    }
    RC_LOGW("VR producer (pid %ld) exited; resetting the VR bridge", m_shared->producerPid);
    const uint32_t w = m_shared->textureWidth, h = m_shared->textureHeight;
    const bool tenBit = (m_shared->textureFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS);
    if (w && h) CreateTextures(w, h, tenBit);
    InterlockedExchange64(&m_shared->latestReadySlot, -1);
    // CreateTextures resets every slot, so on the normal path there is nothing left to do here.
    // Without a configured size it is never called, and a slot the dead producer was holding would
    // stay in kSlotWriting for the rest of the session (P1-2): the producer's own guard cannot
    // return a slot from a process that no longer exists.
    if (const int stranded = rcvr::ReclaimWritingSlots(m_shared)) {
        RC_LOGW("VR bridge: reclaimed %d frame slot(s) the dead producer left writing", stranded);
    }
    m_hapticsRead = m_shared->hapticsWrite;
    m_hapticsWaitTicks = 0;
    m_hapticsWaitStartNs = 0;
    m_shared->renderedEyeWidth = m_shared->renderedEyeHeight = 0;
    std::memset(m_shared->applicationName, 0, sizeof(m_shared->applicationName));
    m_shared->producerKind = LONG(rcvr::ProducerKind::None);
    InterlockedExchange64(&m_shared->producerHeartbeatNs, 0);
    MemoryBarrier();
    InterlockedIncrement(&m_shared->configGeneration);
    MemoryBarrier();
    InterlockedExchange(&m_shared->producerPid, 0);
}

void VrBridgeHost::HeartbeatLoop() {
    // Haptics are latency sensitive: poll at 1 kHz-ish, heartbeat at 10 Hz.
    int64_t lastBeat = 0;
    int64_t lastProducerCheck = 0;
    int64_t lastPhase = rcvr::QpcNowNs();
    double phaseNs = 0;
    if (!m_epochBaseNs) m_epochBaseNs = lastPhase;
    while (m_running) {
        const int64_t now = rcvr::QpcNowNs();
        const int64_t dtNs = std::max<int64_t>(0, now - lastPhase);
        // The driver's vsyncs fall on vsyncEpochNs + k * period.
        phaseNs += m_pendingShiftNs.exchange(0) + m_driftNsPerS.load() * double(dtNs) / 1e9;
        // A slip in small steps, so no vsync comes much later than the one before: games see a
        // frame rate a few percent lower for a moment, not a frame missing.
        if (const double slip = m_pendingSlipNs.load(); slip > 0) {
            const double step = std::min(slip, rc::kVrPhaseSlipRate * double(dtNs));
            phaseNs += step;
            m_pendingSlipNs.fetch_sub(step);
        }
        lastPhase = now;
        InterlockedExchange64(&m_shared->vsyncEpochNs, m_epochBaseNs + int64_t(phaseNs));
        if (now - lastBeat > 100'000'000LL) {
            InterlockedExchange64(&m_shared->streamerHeartbeatNs, now);
            rcvr::PlayspaceOffset psCopy{};
            {
                std::lock_guard psLock(m_playspaceMutex);
                psCopy = m_playspace;
            }
            rcvr::WritePlayspace(m_shared, psCopy);
            lastBeat = now;
        }
        if (now - lastProducerCheck > 500'000'000LL) {
            lastProducerCheck = now;
            if (const DWORD pid = DWORD(m_shared->producerPid)) {
                HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
                const DWORD openErr = process ? ERROR_SUCCESS : GetLastError();
                const DWORD waitRes = process ? WaitForSingleObject(process, 0) : WAIT_FAILED;
                if (process) CloseHandle(process);
                const bool alive = IsProducerProcessAlive(process != nullptr, openErr, waitRes, now,
                                                          m_shared->producerHeartbeatNs);
                if (!alive) RecoverFromDeadProducer();
            }
        }
        static constexpr uint32_t kMaxHapticsWaitTicks = 50;
        static constexpr int64_t kMaxHapticsWaitNs = 50'000'000LL;
        std::unique_lock hapticsLock(m_mutex);
        LONG write = m_shared ? m_shared->hapticsWrite : 0;
        const int32_t initialPending = int32_t(uint32_t(write) - uint32_t(m_hapticsRead));
        if (m_shared && (initialPending < 0 || initialPending > rcvr::kHapticsRing)) {
            m_hapticsRead = (initialPending < 0) ? write : LONG(uint32_t(write) - uint32_t(rcvr::kHapticsRing));
            m_hapticsWaitTicks = 0;
            m_hapticsWaitStartNs = 0;
        }
        uint32_t hapticsBudget = uint32_t(rcvr::kHapticsRing) * 2u;
        while (m_running && m_shared && hapticsBudget-- > 0 && int32_t(uint32_t(write) - uint32_t(m_hapticsRead)) > 0) {
            const uint32_t expectedSeq = uint32_t(m_hapticsRead) + 1u;
            const volatile rcvr::HapticEvent& slot =
                m_shared->haptics[uint32_t(m_hapticsRead) % uint32_t(rcvr::kHapticsRing)];
            const uint32_t seq1 = slot.sequence;
            if (seq1 != expectedSeq) {
                const LONG writeNow = m_shared->hapticsWrite;
                const int32_t pendingNow = int32_t(uint32_t(writeNow) - uint32_t(m_hapticsRead));
                if (pendingNow < 0 || pendingNow > rcvr::kHapticsRing) {
                    m_hapticsRead = (pendingNow < 0) ? writeNow : LONG(uint32_t(writeNow) - uint32_t(rcvr::kHapticsRing));
                    m_hapticsWaitTicks = 0;
                    m_hapticsWaitStartNs = 0;
                    write = writeNow;
                    continue;
                }
                const int64_t waitNow = rcvr::QpcNowNs();
                if (m_hapticsWaitTicks == 0) m_hapticsWaitStartNs = waitNow;
                m_hapticsWaitTicks++;
                if (m_hapticsWaitTicks <= kMaxHapticsWaitTicks &&
                    (waitNow - m_hapticsWaitStartNs) < kMaxHapticsWaitNs) {
                    break;
                }
                m_hapticsRead++;
                m_hapticsWaitTicks = 0;
                m_hapticsWaitStartNs = 0;
                continue;
            }
            MemoryBarrier();
            rcvr::HapticEvent copy{};
            copy.sequence = seq1;
            copy.hand = slot.hand;
            copy.durationS = slot.durationS;
            copy.frequency = slot.frequency;
            copy.amplitude = slot.amplitude;
            MemoryBarrier();
            const LONG writeAfter = m_shared->hapticsWrite;
            const int32_t pendingAfter = int32_t(uint32_t(writeAfter) - uint32_t(m_hapticsRead));
            if (slot.sequence != expectedSeq || pendingAfter < 0 || pendingAfter > rcvr::kHapticsRing) {
                if (pendingAfter < 0 || pendingAfter > rcvr::kHapticsRing) {
                    m_hapticsRead = (pendingAfter < 0) ? writeAfter : LONG(uint32_t(writeAfter) - uint32_t(rcvr::kHapticsRing));
                    write = writeAfter;
                } else {
                    m_hapticsRead++;
                }
                m_hapticsWaitTicks = 0;
                m_hapticsWaitStartNs = 0;
                continue;
            }
            m_hapticsRead++;
            m_hapticsWaitTicks = 0;
            m_hapticsWaitStartNs = 0;
            HapticHandler handler = m_onHaptic;
            if (handler) {
                hapticsLock.unlock();
                handler(copy);
                hapticsLock.lock();
                if (!m_shared) break;
                write = m_shared->hapticsWrite;
            }
        }
        hapticsLock.unlock();
        Sleep(1);
    }
}

}  // namespace rcs

