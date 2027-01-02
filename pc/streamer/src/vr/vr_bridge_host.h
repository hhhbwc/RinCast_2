// Streamer side of the VR bridge: owns the shared memory, the shared eye
// textures and the events that the SteamVR driver / OpenXR runtime use.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

#include "../gpu.h"
#include "vr_bridge.h"
#include "rc/tracking_cache.h"

namespace rcs {

// Determines whether a VR producer process is still alive.
// Under V2.2 asInvoker Streamer, an elevated SteamVR/game process makes
// OpenProcess(SYNCHRONIZE) fail with ERROR_ACCESS_DENIED; that means the process
// is alive (higher privilege), NOT dead — fall back to heartbeat freshness.
inline bool IsProducerProcessAlive(bool opened, DWORD openErr, DWORD waitResult,
                                   int64_t nowNs, int64_t heartbeatNs) {
    if (opened) return waitResult == WAIT_TIMEOUT;
    if (openErr == ERROR_ACCESS_DENIED) {
        return heartbeatNs <= 0 || (nowNs - heartbeatNs) <= 5'000'000'000LL;
    }
    return false;
}

class VrBridgeHost {
   public:
    using HapticHandler = std::function<void(const rcvr::HapticEvent&)>;

    bool Start(const rcvr::BridgeNames& names = {});
    void SetSkipSharedReleaseOnStop(bool skip) { m_skipSharedReleaseOnStop.store(skip, std::memory_order_relaxed); }
    void Stop();

    // Applies a headset display configuration. Recreates textures when the
    // resolution or pixel format changes. Returns true if SteamVR needs a restart to apply.
    // The three-argument form returns false only when the shared config or textures
    // could not be applied; needsRestart is then meaningful only on success.
    bool Configure(const rcvr::DisplayConfig& config, bool tenBit = false);
    bool Configure(const rcvr::DisplayConfig& config, bool tenBit, bool& needsRestart);
    // Takes effect when SteamVR next creates its controller devices.
    void SetTouchControllers(bool touch);
    void SetControllerProfiles(const std::string& left, const std::string& right);
    void SetHeadsetConnected(bool connected);
    void PublishTracking(const rcvr::TrackingSnapshot& snapshot);
    void PublishTracking(const rcvr::TrackingSnapshot& snapshot, bool clockValid);
    bool LookupTracking(uint64_t sequence, int64_t& targetDisplayPcNs, bool& clockValid) const;
    void PublishBody(const rcvr::BodySnapshot& snapshot);
    void PublishHand(int hand, const rcvr::HandSnapshot& snapshot);
    void SetPlayspaceOffset(const rcvr::PlayspaceOffset& offset);
    void AddPlayspaceDelta(float dx, float dy, float dz, float dYawRad);
    void ResetPlayspaceOffset();
    rcvr::PlayspaceOffset GetPlayspaceOffset() const;
    void Recenter();
    // Moves the driver's vsync by about half of shiftNs (+ = later), and learns the rate at
    // which the two clocks drift apart, from the headset's reports twice a second.
    void ShiftVsync(int64_t shiftNs);
    // Moves the driver's vsync later by slipNs, a little with every vsync (rc::kVrPhaseSlipRate):
    // the headset has frames waiting and shows them without getting new ones as fast, until
    // none wait, instead of skipping one.
    void SlipVsync(int64_t slipNs);
    // While SteamVR runs on our driver: how long a pose published at `atNs` waits until the
    // driver picks one up for its next frame (1 ms before its vsync), 0 to one period.
    bool PoseWaitNs(int64_t atNs, int64_t& waitNs, int64_t& periodNs) const;

    void SetHapticHandler(HapticHandler h);

    rcvr::Shared* Shared() const { return m_shared; }
#ifdef _WIN32
    HANDLE FrameEvent() const { return m_frameEvent; }
    ID3D11Device* Device() const { return m_device.Get(); }
#endif
    UINT VendorId() const { return m_gpu.vendorId; }
    // Shared texture for a slot (same device as Device()).
#ifdef _WIN32
    ComPtr<ID3D11Texture2D> SlotTexture(int slot) const {
        if (slot < 0 || slot >= rcvr::kFrameSlots) return nullptr;
        std::lock_guard lock(m_mutex);
        return m_textures[slot];
    }
    uint32_t TextureGeneration() const { return m_generation.load(std::memory_order_relaxed); }
    // One gate for every VrStream that uses this device, including a stream still
    // retiring after RestartVr. A per-stream mutex let the old encoder and the new
    // capture thread touch the same device at once.
    std::timed_mutex& DeviceGate() { return m_d3dGate; }
    // WAIT_ABANDONED left the shared surfaces inconsistent. Rebuild them and bump
    // configGeneration so the driver reopens the new names.
    bool RecreateSharedTextures();
#endif

    rcvr::ProducerKind ActiveProducer() const;
    std::string ApplicationName() const;
    bool HasConfig() const { return m_hasConfig; }
    // The size SteamVR renders each eye at, from its frames; false while it sends none.
    bool SteamVrEyeSize(uint32_t& width, uint32_t& height) const;
    rcvr::DisplayConfig LastConfig() const;

   private:
    void HeartbeatLoop();
    bool CreateTextures(uint32_t width, uint32_t height, bool tenBit);
    void RecoverFromDeadProducer();
    void ClearTrackingCache();

#ifdef _WIN32
    HANDLE m_mapping = nullptr;
    HANDLE m_frameEvent = nullptr;
    HANDLE m_trackingEvent = nullptr;
#endif
    rcvr::Shared* m_shared = nullptr;

#ifdef _WIN32
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11Texture2D> m_textures[rcvr::kFrameSlots];
    HANDLE m_textureHandles[rcvr::kFrameSlots] = {};
    std::atomic<uint32_t> m_generation{0};
#endif
    GpuInfo m_gpu;
    bool m_hasConfig = false;

    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_skipSharedReleaseOnStop{false};
    mutable std::mutex m_mutex;
    std::timed_mutex m_d3dGate;
    HapticHandler m_onHaptic;
    LONG m_hapticsRead = 0;
    uint32_t m_hapticsWaitTicks = 0;
    int64_t m_hapticsWaitStartNs = 0;
    int64_t m_epochBaseNs = 0;
    std::atomic<double> m_pendingShiftNs{0};  // for the heartbeat loop, which owns the phase
    std::atomic<double> m_driftNsPerS{0};
    std::atomic<double> m_pendingSlipNs{0};  // what is left of a slip

    mutable std::mutex m_trackingCacheMutex;
    rc::TrackingTargetCache m_trackingCache;

    mutable std::mutex m_playspaceMutex;
    rcvr::PlayspaceOffset m_playspace{};
};

}  // namespace rcs
