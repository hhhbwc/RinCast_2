// RinCast SteamVR driver.
//
// Exposes the streamed headset to SteamVR as an HMD ("virtual display": SteamVR
// composites and hands us the final side-by-side backbuffer) plus two tracked
// controllers using SteamVR's native Pico or Oculus input profiles and models.
// Everything is exchanged
// with the RinCast Streamer through the shared-memory VR bridge.
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <timeapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "controller_models.h"
#include "hand_poses.h"
#include "high_res_timer.h"
#include "layer_reproj.h"
#include "native_model_cache.h"
#include "nlohmann/json.hpp"
#include "openvr/openvr_driver.h"
#include "playspace_math.h"
#include "vr_bridge.h"
#include "driver_timing.h"
#include "rc/battery.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "winmm.lib")

using Microsoft::WRL::ComPtr;

namespace {

using namespace rincast::controllers;

// Battery levels are last-reported telemetry, not a pose: shown on the device in SteamVR.
class BatteryProperties {
   public:
    void Reset() { m_flags = ~0u; }
    void Update(uint32_t id, rc::BatteryState state) {
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        state = rc::SanitizeBattery(state);
        if (m_flags == state.flags && m_level == state.level) return;
        auto* properties = vr::VRProperties();
        const auto container = properties->TrackedDeviceToPropertyContainer(id);
        if (state.flags & rc::kBatteryValid) {
            properties->SetFloatProperty(container, vr::Prop_DeviceBatteryPercentage_Float, state.level);
            if (state.flags & rc::kBatteryChargingKnown)
                properties->SetBoolProperty(container, vr::Prop_DeviceIsCharging_Bool, (state.flags & rc::kBatteryCharging) != 0);
            else properties->EraseProperty(container, vr::Prop_DeviceIsCharging_Bool);
            properties->SetBoolProperty(container, vr::Prop_DeviceProvidesBatteryStatus_Bool, true);
        } else {
            properties->SetBoolProperty(container, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
            properties->EraseProperty(container, vr::Prop_DeviceBatteryPercentage_Float);
            properties->EraseProperty(container, vr::Prop_DeviceIsCharging_Bool);
        }
        m_flags = state.flags;
        m_level = state.level;
    }
   private:
    uint32_t m_flags = ~0u;
    float m_level = 0;
};

rc::BatteryState LiveBattery(const rcvr::TrackingSnapshot& tracking, int device, bool connected) {
    const auto age = rcvr::QpcNowNs() - tracking.receivedPcNs;
    // A sleeping headset stops tracking while its network session stays alive.
    // Battery state is last-reported telemetry, not a pose: retain it until a
    // new sample invalidates it or the headset/session disconnects.
    if (!connected || tracking.receivedPcNs <= 0 || age < 0) return {};
    return {tracking.battery[device].level, tracking.battery[device].flags};
}

void Log(const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (vr::VRDriverLog()) {
        std::string line = std::string("[RinCast] ") + buf + "\n";
        vr::VRDriverLog()->Log(line.c_str());
    }
}

// For what can go wrong on every frame: each reason at most once every 5 seconds, with how
// often it happened since it was last logged, so a stuck picture shows up in vrserver.txt
// without flooding it.
void LogEvery5s(const char* reason) {
    static std::mutex mutex;
    static std::map<const char*, std::pair<int64_t, uint32_t>> seen;  // last logged, count since
    std::lock_guard lock(mutex);
    auto& [last, count] = seen[reason];
    count++;
    const int64_t now = rcvr::QpcNowNs();
    if (last && now - last < 5'000'000'000LL) return;
    Log("%s (%u times)", reason, count);
    last = now;
    count = 0;
}

// Once per condition, for a state that is permanent for the life of the process (a texture
// that will never carry a keyed mutex, a runtime that never hands us a sync handle): silent is
// not an option, and per-frame would be noise. The caller owns the flag.
void LogOnce(bool& printed, const char* fmt, ...) {
    if (printed) return;
    printed = true;
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    Log("%s", buf);
}

inline LONG ReadSharedLong(const volatile LONG& value) {
    return value;
}

inline int64_t ReadSharedInt64(const volatile int64_t& value) {
    return value;
}

// Bounded copy from shared memory: never scans past SrcN or triggers wcscpy_s's
// invalid-parameter abort if a concurrent writer tears the null terminator.
template <size_t DstN, size_t SrcN>
void CopySharedTextureName(wchar_t (&dst)[DstN], const wchar_t (&src)[SrcN]) {
    static_assert(DstN > 0, "Destination buffer must be non-empty");
    constexpr size_t kCopy = (DstN - 1) < SrcN ? (DstN - 1) : SrcN;
    std::memcpy(dst, src, kCopy * sizeof(wchar_t));
    dst[kCopy] = L'\0';
}

// High-resolution waitable timer up to 0.3 ms before targetNs, then a short spin tail.
// Falls back to the coarse Sleep + spin path if high-resolution timers are unavailable.
// spinMarginNs is retained for fallback callers; per-thread handles cannot cancel each other.
void SleepUntilNs(int64_t targetNs, int64_t spinMarginNs, const std::atomic<bool>* running = nullptr) {
    static thread_local rc::HighResTimer timer;
    constexpr int64_t kTailSpinNs = 300'000;
    if (timer.Valid()) {
        while (!running || running->load(std::memory_order_acquire)) {
            const int64_t rem = targetNs - rcvr::QpcNowNs();
            if (rem <= kTailSpinNs) break;
            if (!timer.ArmRelativeNs(rem - kTailSpinNs)) break;
            const DWORD timeoutMs = DWORD(rem / 1'000'000) + 2u;
            WaitForSingleObject(timer.Handle(), timeoutMs);
        }
    } else {
        const int64_t now = rcvr::QpcNowNs();
        const int64_t coarse = targetNs - spinMarginNs;
        if (coarse > now) {
            const int64_t sleepMs = (coarse - now) / 1'000'000;
            if (sleepMs > 0) Sleep(DWORD(sleepMs));
        }
    }
    while ((!running || running->load(std::memory_order_acquire)) && rcvr::QpcNowNs() < targetNs) {
        YieldProcessor();
    }
}

// Without a universe and room setup, SteamVR has no standing or play space and OpenXR games
// lose their stage space. The Quest keeps its own boundary, so this is a default 2 m square
// around the floor origin that is never drawn. SteamVR keeps any room setup already saved for
// this universe. The id only has to differ from other drivers', whose rooms these are not.
constexpr uint64_t kUniverseId = 38710;

std::string DefaultChaperoneJson() {
    return R"({"jsonid":"chaperone_info","version":5,"time":"2026-11-04T00:00:00.000Z","universes":[{)"
           R"("collision_bounds":[[[1,0,1],[1,2,1],[-1,2,1],[-1,0,1]],[[-1,0,1],[-1,2,1],[-1,2,-1],[-1,0,-1]],)"
           R"([[-1,0,-1],[-1,2,-1],[1,2,-1],[1,0,-1]],[[1,0,-1],[1,2,-1],[1,2,1],[1,0,1]]],)"
           R"("play_area":[2,2],"seated":{"translation":[0,0,0],"yaw":0},"standing":{"translation":[0,0,0],"yaw":0},)"
           R"("setup_standing2":{"translation":[0,0,0],"yaw":0},"universeID":)" +
           std::to_string(kUniverseId) + "}]}";
}

// ---------------------------------------------------------------------------
// Math helpers
// ---------------------------------------------------------------------------
// Quat, RigidPose, GripToDevice, FromEuler, AimInDevice and ModelNames come from
// controller_models.h (rincast::controllers), shared with the controller tests.

// One place for the scalar sanitising this driver used to hand-write six times (Controller::Update,
// UpdateControllerSkeleton, HandDevice::Update). NaN/Inf and anything outside [lo,hi] fall back to
// the nearest in-range value - the fallback is 0 clamped into the range rather than a bare 0, so a
// future range such as [0.1,1] cannot be handed an out-of-range value by a NaN. RinCastModule.cs
// already had exactly this shape; the C++ side now matches.
inline float ClampScalar(float v, float lo = 0.f, float hi = 1.f) {
    if (lo > hi) std::swap(lo, hi);
    const float fallback = std::min(std::max(0.f, lo), hi);
    return std::isfinite(v) ? std::min(std::max(v, lo), hi) : fallback;
}

// Physical ceilings for what SteamVR extrapolates from. Everything else this driver forwards is
// range-checked; velocity was the one thing that only got a NaN test, so a finite but absurd sample
// from the headset (1e6 m/s) went straight through and threw a hand or the head across the room.
constexpr double kMaxLinearVelocity = 30.0;   // m/s
constexpr double kMaxAngularVelocity = 40.0;  // rad/s
inline double ClampVelocity(double v, double limit) {
    return (std::isfinite(v) && std::fabs(v) <= limit) ? v : 0.0;
}

vr::DriverPose_t MakePose(const rcvr::BridgePose& p, bool valid, bool connected, double timeOffset, bool withVelocity,
                          const Quat* localRot = nullptr, const double* localPos = nullptr) {
    vr::DriverPose_t pose{};
    pose.qWorldFromDriverRotation.w = 1;
    pose.qDriverFromHeadRotation.w = 1;
    Quat q{p.orientation[3], p.orientation[0], p.orientation[1], p.orientation[2]};
    const bool qFinite = std::isfinite(q.w) && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
    const double qNormSq = qFinite ? (q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z) : 0.0;
    if (qNormSq > 1e-12) {
        const double invNorm = 1.0 / std::sqrt(qNormSq);
        q = {q.w * invNorm, q.x * invNorm, q.y * invNorm, q.z * invNorm};
    } else {
        q = {1.0, 0.0, 0.0, 0.0};
        valid = false;
    }
    double pos[3] = {p.position[0], p.position[1], p.position[2]};
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
        pos[0] = pos[1] = pos[2] = 0.0;
        valid = false;
    }
    double localOffset[3]{};
    if (localPos) {
        Rotate(q, localPos, localOffset);
        pos[0] += localOffset[0];
        pos[1] += localOffset[1];
        pos[2] += localOffset[2];
    }
    if (localRot) q = Mul(q, *localRot);
    pose.qRotation = {q.w, q.x, q.y, q.z};
    // A device held away from the grip turns around it: its linear velocity is the grip's plus
    // the offset's share of the angular velocity (official main), clamped like everything else.
    const auto velocity = OffsetLinearVelocity(p, localOffset);
    for (int i = 0; i < 3; i++) {
        pose.vecPosition[i] = pos[i];
        pose.vecVelocity[i] = withVelocity ? ClampVelocity(velocity[i], kMaxLinearVelocity) : 0;
        pose.vecAngularVelocity[i] = withVelocity ? ClampVelocity(p.angularVelocity[i], kMaxAngularVelocity) : 0;
    }
    pose.poseTimeOffset = std::isfinite(timeOffset) ? timeOffset : 0.0;
    pose.poseIsValid = valid;
    pose.deviceIsConnected = connected;
    pose.result = valid ? vr::TrackingResult_Running_OK : vr::TrackingResult_Running_OutOfRange;
    pose.willDriftInYaw = false;
    pose.shouldApplyHeadModel = false;
    return pose;
}

// ---------------------------------------------------------------------------
// Shared state between devices
// ---------------------------------------------------------------------------
struct PlayspaceHistoryEntry {
    uint64_t sequence = 0;
    float pivot[3]{};
    rcvr::PlayspaceOffset playspace{};
};

struct Shared {
    rcvr::BridgeClient bridge;
    std::mutex mutex;
    rcvr::TrackingSnapshot frameTracking{};  // newest tracking handed to SteamVR (with playspace applied)
    // The last poses handed to SteamVR: a submitted frame says which head pose it was
    // rendered with, and is matched against these to find its tracking sample.
    std::deque<rcvr::TrackingSnapshot> history;
    // Parallel playspace history keyed by tracking sequence so Present() can invert
    // the playspace offset back into raw headset space for headset ATW.
    std::deque<PlayspaceHistoryEntry> playspaceHistory;
    rcvr::PlayspaceOffset latestPlayspace{};
    float latestPivot[3]{};
    bool haveTracking = false;
};
Shared* g_shared = nullptr;

// Normalized lerp along the shorter way: the bones only ever move a little per step, and this
// is called for 2 * 31 bones per controller per frame.
vr::VRBoneTransform_t BlendBones(const vr::VRBoneTransform_t& a, const vr::VRBoneTransform_t& b, float t) {
    vr::VRBoneTransform_t r{};
    for (int i = 0; i < 3; i++) r.position.v[i] = a.position.v[i] + (b.position.v[i] - a.position.v[i]) * t;
    r.position.v[3] = 1;
    const auto& p = a.orientation;
    const auto& q = b.orientation;
    const float sign = p.w * q.w + p.x * q.x + p.y * q.y + p.z * q.z < 0 ? -1.f : 1.f;
    const float w = p.w + (sign * q.w - p.w) * t, x = p.x + (sign * q.x - p.x) * t, y = p.y + (sign * q.y - p.y) * t,
                z = p.z + (sign * q.z - p.z) * t;
    const float n = std::sqrt(w * w + x * x + y * y + z * z);
    r.orientation = n > 0 ? vr::HmdQuaternionf_t{w / n, x / n, y / n, z / n} : p;
    return r;
}

// ---------------------------------------------------------------------------
// Local native model resources
// ---------------------------------------------------------------------------
std::optional<std::string> PrepareNativePicoModel(int hand, const std::string& sourceModel) {
    namespace fs = std::filesystem;
    rcvr::TrackingSnapshot tracking{};
    if (hand < 0 || hand > 1 || !g_shared || !g_shared->bridge.shared() || !rcvr::ReadTracking(g_shared->bridge.shared(), tracking) ||
        !tracking.controllers[hand].aimValid)
        return {};
    try {
        const auto sourceName = sourceModel.substr(sourceModel.find('}') + 1);
        const auto resource = "{vrlink}/rendermodels/" + sourceName + "/" + sourceName + ".json";
        char sourcePath[4096]{}, cachePath[4096]{};
        auto* resources = vr::VRResources();
        const auto sourceSize = resources->GetResourceFullPath(resource.c_str(), "", sourcePath, sizeof(sourcePath));
        const auto cacheSize = resources->GetResourceFullPath("{rincast_native}/rendermodels", "", cachePath, sizeof(cachePath));
        if (!sourceSize || sourceSize > sizeof(sourcePath) || !cacheSize || cacheSize > sizeof(cachePath) || !*sourcePath || !*cachePath) {
            LogEvery5s("Native Pico resources unavailable; register RinCast and restart SteamVR");
            return {};
        }
        const auto source = fs::path(std::u8string(reinterpret_cast<const char8_t*>(sourcePath)));
        const auto root = fs::path(std::u8string(reinterpret_cast<const char8_t*>(cachePath)));
        const auto name = CacheNativeModel(source, root, hand, tracking.controllers[hand]);
        Log("Native PICO model calibrated from headset grip and aim: %s", name.c_str());
        return "{rincast_native}" + name;
    } catch (const std::exception& error) {
        Log("Native PICO model preparation failed: %s", error.what());
        return {};
    }
}

// ---------------------------------------------------------------------------
// Controller
// ---------------------------------------------------------------------------
void ToBones(const rcvr::HandSnapshot& h, vr::VRBoneTransform_t* bones) {
    for (int i = 0; i < rcvr::kHandBones; i++) {
        const auto& b = h.bones[i];
        const float px = std::isfinite(b.position[0]) ? b.position[0] : 0.f;
        const float py = std::isfinite(b.position[1]) ? b.position[1] : 0.f;
        const float pz = std::isfinite(b.position[2]) ? b.position[2] : 0.f;
        bones[i].position = {px, py, pz, 1};
        const float qw = b.orientation[3], qx = b.orientation[0], qy = b.orientation[1], qz = b.orientation[2];
        const float lenSq = qw * qw + qx * qx + qy * qy + qz * qz;
        if (std::isfinite(lenSq) && lenSq > 1e-12f) {
            const float inv = 1.f / std::sqrt(lenSq);
            bones[i].orientation = {qw * inv, qx * inv, qy * inv, qz * inv};
        } else {
            bones[i].orientation = {1.f, 0.f, 0.f, 0.f};
        }
    }
    bones[0] = {{0, 0, 0, 1}, {1, 0, 0, 0}};
}

// The controller's identity comes from the profile the headset reports (ModelNames, native PICO
// models calibrated from the headset's aim, battery, aim pose); what this fork added on top is
// the sanitising, the cached inputs with their neutral release, the transient-hand hold and the
// streamer's playspace offset.
class Controller : public vr::ITrackedDeviceServerDriver {
   public:
    Controller(int hand, std::string serial, ModelNames names)
        : m_hand(hand), m_serial(std::move(serial)), m_names(std::move(names)) {}

    // Native PICO models are calibrated from the headset's live grip and aim before SteamVR sees
    // the device: one that cannot be prepared keeps the controller from being added.
    bool PrepareResources() { return !m_names.pico || ApplyNativeModel(); }

    vr::EVRInitError Activate(uint32_t id) override {
        if (m_names.pico && !ApplyNativeModel()) return vr::VRInitError_Driver_Failed;
        m_battery.Reset();
        auto* props = vr::VRProperties();
        const auto c = props->TrackedDeviceToPropertyContainer(id);
        const bool left = m_hand == 0;
        ApplyIdentity(c);
        props->SetInt32Property(c, vr::Prop_ControllerRoleHint_Int32,
                                left ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        props->SetInt32Property(c, vr::Prop_DeviceClass_Int32, vr::TrackedDeviceClass_Controller);
        props->SetUint64Property(c, vr::Prop_CurrentUniverseId_Uint64, kUniverseId);
        props->SetBoolProperty(c, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
        // Above HandDevice (-1), so SteamVR keeps physical controllers active when both exist.
        props->SetInt32Property(c, vr::Prop_ControllerHandSelectionPriority_Int32, 1);

        auto* in = vr::VRDriverInput();
        auto boolean = [&](const char* path) {
            vr::VRInputComponentHandle_t h{};
            in->CreateBooleanComponent(c, path, &h);
            return h;
        };
        auto scalar = [&](const char* path, vr::EVRScalarUnits units) {
            vr::VRInputComponentHandle_t h{};
            in->CreateScalarComponent(c, path, &h, vr::VRScalarType_Absolute, units);
            return h;
        };
        m_system = boolean("/input/system/click");
        m_systemTouch = boolean("/input/system/touch");
        m_btn1 = boolean(left ? "/input/x/click" : "/input/a/click");
        m_btn1Touch = boolean(left ? "/input/x/touch" : "/input/a/touch");
        m_btn2 = boolean(left ? "/input/y/click" : "/input/b/click");
        m_btn2Touch = boolean(left ? "/input/y/touch" : "/input/b/touch");
        m_triggerClick = boolean("/input/trigger/click");
        m_triggerTouch = boolean("/input/trigger/touch");
        m_trigger = scalar("/input/trigger/value", vr::VRScalarUnits_NormalizedOneSided);
        m_gripClick = boolean("/input/grip/click");
        m_gripTouch = boolean("/input/grip/touch");
        m_grip = scalar("/input/grip/value", vr::VRScalarUnits_NormalizedOneSided);
        m_stickX = scalar("/input/joystick/x", vr::VRScalarUnits_NormalizedTwoSided);
        m_stickY = scalar("/input/joystick/y", vr::VRScalarUnits_NormalizedTwoSided);
        m_stickClick = boolean("/input/joystick/click");
        m_stickTouch = boolean("/input/joystick/touch");
        // The native PICO profile has no thumbrest; it gets the model's pose components instead.
        if (!m_names.pico) m_thumbrest = boolean("/input/thumbrest/touch");
        in->CreateHapticComponent(c, "/output/haptic", &m_haptic);
        if (m_names.pico) {
            CreateNativePoseComponents(c);
            UpdateAim(nullptr, nullptr);
        }
        // Estimated, as Touch controllers are: the fingers come from what the buttons feel.
        // VRChat reads Partial as Index controllers (fingers curl with the grip, no fist,
        // its Touch gestures off) and only uses a skeleton itself when it's Full, which the
        // tracked hands are, on devices of their own (HandDevice).
        in->CreateSkeletonComponent(c, left ? "/input/skeleton/left" : "/input/skeleton/right",
                                    left ? "/skeleton/hand/left" : "/skeleton/hand/right", "/pose/raw",
                                    vr::VRSkeletalTracking_Estimated, nullptr, 0, &m_skeleton);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = MakePose(rcvr::BridgePose{}, false, false, 0.0, false);
        }
        m_hasPushedPose = false;
        m_lastConnected = false;
        m_inputsInitialized = false;
        m_skelInitialized = false;
        m_skelWasTracked = false;
        // Games that read the skeleton before the first pose would otherwise get a frozen hand.
        UpdateControllerSkeleton({});
        m_id.store(id, std::memory_order_release);
        return vr::VRInitError_None;
    }

    void Deactivate() override {
        m_id.store(vr::k_unTrackedDeviceIndexInvalid, std::memory_order_release);
        m_profileKey.clear();
    }
    void EnterStandby() override {}
    void* GetComponent(const char*) override { return nullptr; }
    void DebugRequest(const char*, char* response, uint32_t size) override {
        if (size) response[0] = 0;
    }
    vr::DriverPose_t GetPose() override {
        std::lock_guard lock(m_poseMutex);
        return m_lastPose;
    }

    uint32_t Id() const { return m_id.load(std::memory_order_acquire); }
    vr::VRInputComponentHandle_t HapticHandle() const { return m_haptic; }

    // The headset reported a different input profile or Touch compatibility (official main): the
    // identity, the components and the PICO native model follow it. Runs on the tracking thread,
    // like Update, just before it.
    void SelectReportedProfile(const rcvr::DisplayConfig& config) {
        if (m_id.load(std::memory_order_acquire) == vr::k_unTrackedDeviceIndexInvalid) return;
        const std::string key = std::string(config.controllerProfiles[m_hand]) + (config.touchControllers ? ":touch" : ":native");
        if (key == m_profileKey) return;
        const auto names = ControllerNamesFor(config.headsetModel, config.controllerProfiles[m_hand], config.touchControllers != 0);
        m_profileKnown = names.has_value();
        if (!names) {
            m_profileKey = key;
            Log("Unsupported controller profile reported by headset: %s", config.controllerProfiles[m_hand]);
            return;
        }
        m_names = *names;
        if (m_names.pico && !ApplyNativeModel()) {
            m_profileKnown = false;
            return;
        }
        m_profileKey = key;
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        auto* props = vr::VRProperties();
        const auto c = props->TrackedDeviceToPropertyContainer(id);
        ApplyIdentity(c);
        auto* input = vr::VRDriverInput();
        if (m_names.pico && !m_tipPose) {
            CreateNativePoseComponents(c);
        }
        if (!m_names.pico && !m_thumbrest) input->CreateBooleanComponent(c, "/input/thumbrest/touch", &m_thumbrest);
        if (m_tipPose) UpdateAim(nullptr, nullptr);
        // Components may have appeared and the model's bone frame changed: push every input again
        // and republish the skeleton with the new model's rebasing on the next Update.
        m_inputsInitialized = false;
        m_skelInitialized = false;
    }

    void UpdateBattery(const rcvr::TrackingSnapshot& t, bool connected) {
        const auto flags = t.controllers[m_hand].flags;
        m_battery.Update(m_id.load(std::memory_order_acquire), LiveBattery(t, m_hand + 1, connected && (flags & 1) && !(flags & 4)));
    }

    void Update(const rcvr::TrackingSnapshot& t, const rcvr::HandSnapshot* tracked, bool headsetConnected, double timeOffset,
                const float pivot[3], const rcvr::PlayspaceOffset& playspace, bool playspaceMoving,
                bool holdConnectedDuringTransientHand = false) {
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        const auto& s = t.controllers[m_hand];
        // OpenXR grip pose -> the selected SteamVR model's raw pose.
        const RigidPose l = GripToDevice(m_hand, m_names.pico);
        // Suppress transient or skeletonless kCtrlHandTracked bursts without disconnecting
        // the physical controller (disconnecting would let SteamVR hijack bindings to rincast_hand).
        if (holdConnectedDuringTransientHand && headsetConnected) {
            if (!m_hasPushedPose || !m_lastConnected) return;
            vr::DriverPose_t heldPose;
            {
                std::lock_guard lock(m_poseMutex);
                rcvr::BridgePose rawHeld = m_lastRawPose;
                rcvr::ApplyPlayspaceOffset(rawHeld, pivot, playspace, true);
                m_lastPose = MakePose(rawHeld, m_lastValid, true, 0.0, false, &l.q, l.t);
                heldPose = m_lastPose;
            }
            vr::VRServerDriverHost()->TrackedDevicePoseUpdated(id, heldPose, sizeof(heldPose));
            // The headset sends neutral buttons/trigger during a hand-tracking transition. Without
            // pushing those neutrals here, m_cachedInputs and the synthetic skeleton stay at the
            // last pressed value for the whole hold window - a brief chicken claw + dead buttons
            // on every PICO profile oscillation. Pose stays connected; only inputs go neutral.
            NeutralizeInputs();
            return;
        }
        // While the hand is tracked instead, the hand's own device stands in (VRChat's advice
        // for streaming drivers: one device per kind of input, switched by connected/valid).
        // A profile the headset reported but that has no model yet is not connected either.
        const bool connected = headsetConnected && m_profileKnown && (s.flags & 1) && !(s.flags & 4);
        const bool valid = connected && (s.flags & 2);
        if (!connected && m_hasPushedPose && !m_lastConnected) return;
        // OpenXR grip pose -> SteamVR device ("raw") pose, then the streamer's playspace offset.
        rcvr::BridgePose ctrlPose = s.pose;
        rcvr::ApplyPlayspaceOffset(ctrlPose, pivot, playspace, playspaceMoving);
        const vr::DriverPose_t pose = MakePose(ctrlPose, valid, connected, timeOffset, !playspaceMoving, &l.q, l.t);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastRawPose = s.pose;
            m_lastValid = valid;
            m_lastPose = pose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(id, pose, sizeof(pose));
        m_hasPushedPose = true;
        m_lastConnected = connected;

        auto* in = vr::VRDriverInput();
        auto setBool = [&](vr::VRInputComponentHandle_t h, bool& cache, bool v) {
            if (!m_inputsInitialized || cache != v) {
                cache = v;
                in->UpdateBooleanComponent(h, v, 0);
            }
        };
        auto setScalar = [&](vr::VRInputComponentHandle_t h, float& cache, float v, float lo = 0.f, float hi = 1.f) {
            v = ClampScalar(v, lo, hi);
            if (!m_inputsInitialized || cache != v) {
                cache = v;
                in->UpdateScalarComponent(h, v, 0);
            }
        };
        if (!connected) {
            NeutralizeInputs();
            return;
        }
        if (m_names.pico) UpdateAim(valid && s.aimValid ? &s : nullptr, &l);
        const uint32_t b = s.buttons;
        const bool left = m_hand == 0;
        auto bit = [&](uint32_t mask) { return (b & mask) != 0; };
        setBool(m_system, m_cachedInputs.system, left && bit(1u << 4));  // menu button on left = system
        setBool(m_systemTouch, m_cachedInputs.systemTouch, left && bit(1u << 4));
        setBool(m_btn1, m_cachedInputs.btn1, bit(left ? 1u << 2 : 1u << 0));
        setBool(m_btn1Touch, m_cachedInputs.btn1Touch, bit(left ? 1u << 18 : 1u << 16));
        setBool(m_btn2, m_cachedInputs.btn2, bit(left ? 1u << 3 : 1u << 1));
        setBool(m_btn2Touch, m_cachedInputs.btn2Touch, bit(left ? 1u << 19 : 1u << 17));
        const float trigger = ClampScalar(s.trigger);
        const float grip = ClampScalar(s.grip);
        setScalar(m_trigger, m_cachedInputs.trigger, trigger);
        setBool(m_triggerClick, m_cachedInputs.triggerClick, trigger > 0.85f);
        setBool(m_triggerTouch, m_cachedInputs.triggerTouch, bit(1u << 21) || trigger > 0.05f);
        setScalar(m_grip, m_cachedInputs.grip, grip);
        setBool(m_gripClick, m_cachedInputs.gripClick, grip > 0.85f);
        setBool(m_gripTouch, m_cachedInputs.gripTouch, grip > 0.1f);
        setScalar(m_stickX, m_cachedInputs.stickX, s.thumbstick[0], -1.f, 1.f);
        setScalar(m_stickY, m_cachedInputs.stickY, s.thumbstick[1], -1.f, 1.f);
        setBool(m_stickClick, m_cachedInputs.stickClick, bit(1u << 6));
        setBool(m_stickTouch, m_cachedInputs.stickTouch, bit(1u << 20) || bit(1u << 6));
        if (m_thumbrest) setBool(m_thumbrest, m_cachedInputs.thumbrest, bit(1u << 22));
        m_inputsInitialized = true;
        if (tracked) UpdateTrackedSkeleton(*tracked);
        else UpdateControllerSkeleton(s);
    }

    // The tracking stream stalled while the streamer is still alive, so Update() never runs:
    // SteamVR keeps extrapolating the last pose (the controller flies off, its dashboard ray
    // vanishes) and every input stays at its last value. Push a zero-velocity pose to stop the
    // extrapolation, then release every input and the skeleton to neutral through the normal
    // disconnected path; the next good sample resumes updates.
    void ReleaseStalled() {
        if (!m_hasPushedPose || !m_lastConnected) return;
        vr::DriverPose_t held;
        {
            std::lock_guard lock(m_poseMutex);
            for (int i = 0; i < 3; i++) {
                m_lastPose.vecVelocity[i] = 0.0;
                m_lastPose.vecAngularVelocity[i] = 0.0;
            }
            m_lastPose.poseTimeOffset = 0.0;
            held = m_lastPose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(m_id.load(std::memory_order_acquire), held, sizeof(held));
        m_cachedInputs = {};
        m_inputsInitialized = false;
        const rcvr::TrackingSnapshot neutral{};
        const rcvr::PlayspaceOffset noPs{};
        const float noPivot[3] = {0.f, 0.f, 0.f};
        Update(neutral, nullptr, false, 0.0, noPivot, noPs, false);
    }

   private:
    void ApplyIdentity(vr::PropertyContainerHandle_t c) {
        auto* props = vr::VRProperties();
        const bool left = m_hand == 0;
        props->SetStringProperty(c, vr::Prop_TrackingSystemName_String, m_names.pico ? "pico" : "oculus");
        props->SetStringProperty(c, vr::Prop_ManufacturerName_String, m_names.pico ? "PICO" : "Oculus");
        props->SetStringProperty(c, vr::Prop_ModelNumber_String,
                                 (m_names.hmd + (left ? " (Left Controller)" : " (Right Controller)")).c_str());
        props->SetStringProperty(c, vr::Prop_SerialNumber_String, m_serial.c_str());
        props->SetStringProperty(c, vr::Prop_RegisteredDeviceType_String, ((m_names.pico ? "pico/" : "oculus/") + m_serial).c_str());
        props->SetStringProperty(c, vr::Prop_RenderModelName_String, (left ? m_names.controllerLeft : m_names.controllerRight).c_str());
        props->SetStringProperty(c, vr::Prop_ControllerType_String, m_names.pico ? "pico_controller" : "oculus_touch");
        props->SetStringProperty(c, vr::Prop_InputProfilePath_String,
                                 m_names.pico ? "{rincast}/input/rincast_pico_profile.json" : "{oculus}/input/touch_profile.json");
        if (m_names.pico) {
            const std::string icon =
                std::string("{vrlink}/icons/") + (left ? "left_" : "right_") + (m_names.picoUltra ? "pico4u_" : "pico4_");
            props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceOff_String, (icon + "off.png").c_str());
            props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceReady_String, (icon + "ready.png").c_str());
            props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceSearching_String, (icon + "searching.gif").c_str());
        } else {
            props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceOff_String,
                                     left ? "{oculus}/icons/cb_left_controller_off.png" : "{oculus}/icons/cb_right_controller_off.png");
            props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceReady_String,
                                     left ? "{oculus}/icons/cb_left_controller_ready.png" : "{oculus}/icons/cb_right_controller_ready.png");
            props->SetStringProperty(
                c, vr::Prop_NamedIconPathDeviceSearching_String,
                left ? "{oculus}/icons/cb_left_controller_searching.gif" : "{oculus}/icons/cb_right_controller_searching.gif");
        }
    }

    // A private calibrated copy of the PICO model in LocalAppData (native_model_cache.h), cached
    // per source model; the registered name is what SteamVR then loads.
    bool ApplyNativeModel() {
        const auto source = m_hand == 0 ? m_names.controllerLeft : m_names.controllerRight;
        if (!m_nativeModel.empty() && source == m_nativeModel) return true;
        if (source != m_sourceModel) {
            const auto prepared = PrepareNativePicoModel(m_hand, source);
            if (!prepared) return false;
            m_sourceModel = source;
            m_nativeModel = *prepared;
        }
        m_names.controllerLeft = m_names.controllerRight = m_nativeModel;
        return true;
    }

    void CreateNativePoseComponents(vr::PropertyContainerHandle_t container) {
        auto* input = vr::VRDriverInput();
        input->CreatePoseComponent(container, "/pose/tip", &m_tipPose);
        input->CreatePoseComponent(container, "/pose/openxr_aim", &m_aimPose);
        input->CreatePoseComponent(container, "/pose/grip", &m_gripPose);
        input->CreatePoseComponent(container, "/pose/openxr_grip", &m_openxrGripPose);
        input->CreatePoseComponent(container, "/pose/handgrip", &m_handgripPose);
    }

    // Shared by the disconnected path and the transient hand hold: pushes every input component
    // to neutral and releases the synthetic skeleton so no button or finger pose can stay frozen
    // across a hand/controller switch or a stream stall.
    void NeutralizeInputs() {
        auto* in = vr::VRDriverInput();
        auto setBool = [&](vr::VRInputComponentHandle_t h, bool& cache) {
            if (!m_inputsInitialized || cache) {
                cache = false;
                in->UpdateBooleanComponent(h, false, 0);
            }
        };
        auto setScalar = [&](vr::VRInputComponentHandle_t h, float& cache) {
            if (!m_inputsInitialized || cache != 0.f) {
                cache = 0.f;
                in->UpdateScalarComponent(h, 0.f, 0);
            }
        };
        setBool(m_system, m_cachedInputs.system);
        setBool(m_systemTouch, m_cachedInputs.systemTouch);
        setBool(m_btn1, m_cachedInputs.btn1);
        setBool(m_btn1Touch, m_cachedInputs.btn1Touch);
        setBool(m_btn2, m_cachedInputs.btn2);
        setBool(m_btn2Touch, m_cachedInputs.btn2Touch);
        setScalar(m_trigger, m_cachedInputs.trigger);
        setBool(m_triggerClick, m_cachedInputs.triggerClick);
        setBool(m_triggerTouch, m_cachedInputs.triggerTouch);
        setScalar(m_grip, m_cachedInputs.grip);
        setBool(m_gripClick, m_cachedInputs.gripClick);
        setBool(m_gripTouch, m_cachedInputs.gripTouch);
        setScalar(m_stickX, m_cachedInputs.stickX);
        setScalar(m_stickY, m_cachedInputs.stickY);
        setBool(m_stickClick, m_cachedInputs.stickClick);
        setBool(m_stickTouch, m_cachedInputs.stickTouch);
        if (m_thumbrest) setBool(m_thumbrest, m_cachedInputs.thumbrest);
        m_inputsInitialized = true;
        UpdateControllerSkeleton({});
    }

    void Publish(const vr::VRBoneTransform_t* withController, const vr::VRBoneTransform_t* withoutController) {
        if (!m_skeleton) return;
        auto* in = vr::VRDriverInput();
        // A native PICO model's raw frame is the model's own handgrip, not Touch's: the Touch
        // parent-child transforms have to be rebased onto it or the fingers sit off the model.
        vr::VRBoneTransform_t nativeWith[rcvr::kHandBones], nativeWithout[rcvr::kHandBones];
        if (m_names.pico) {
            RebaseControllerBones(withController, nativeWith, m_hand);
            RebaseControllerBones(withoutController, nativeWithout, m_hand);
            withController = nativeWith;
            withoutController = nativeWithout;
        }
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithController, withController, rcvr::kHandBones);
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithoutController, withoutController, rcvr::kHandBones);
    }

    // Real fingers around the controller ("Finger tracking with controllers"), for games that
    // read the skeleton themselves.
    void UpdateTrackedSkeleton(const rcvr::HandSnapshot& h) {
        vr::VRBoneTransform_t bones[rcvr::kHandBones];
        ToBones(h, bones);
        Publish(bones, bones);
        m_skelInitialized = true;
        m_skelWasTracked = true;
    }

    // The fingers the controller can feel: thumb on a surface, index on the trigger, the rest on the grip.
    void UpdateControllerSkeleton(const rcvr::BridgeController& raw) {
        // Two clamped locals instead of copying the whole 88-byte BridgeController per controller
        // per frame just to clamp two floats: HeldPose only ever reads trigger and grip, and buttons
        // is read straight from raw. Same shape Controller::Update already used.
        const float trigger = ClampScalar(raw.trigger);
        const float grip = ClampScalar(raw.grip);
        constexpr uint32_t kThumb = (1u << 16) | (1u << 17) | (1u << 18) | (1u << 19) | (1u << 20) | (1u << 22);
        const bool thumb = (raw.buttons & kThumb) != 0, index = (raw.buttons & (1u << 21)) != 0 || trigger > 0;
        const bool unchanged = m_skelInitialized && !m_skelWasTracked && m_lastThumb == thumb && m_lastIndex == index &&
                               m_thumbProgress == 0.f && m_indexProgress == 0.f && trigger == m_lastSkelTrigger &&
                               grip == m_lastSkelGrip;
        if (unchanged) return;
        auto advance = [](bool& last, bool current, float& progress) {
            progress = last == current ? 0 : progress + 1.f / 15;
            if (progress > 1) {
                progress = 0;
                last = current;
            }
        };
        advance(m_lastThumb, thumb, m_thumbProgress);
        advance(m_lastIndex, index, m_indexProgress);
        vr::VRBoneTransform_t with[rcvr::kHandBones], without[rcvr::kHandBones];
        HeldPose(true, trigger, grip, thumb, index, with);
        HeldPose(false, trigger, grip, thumb, index, without);
        Publish(with, without);
        m_lastSkelTrigger = trigger;
        m_lastSkelGrip = grip;
        m_skelInitialized = true;
        m_skelWasTracked = false;
    }

    // trigger and grip arrive already clamped by UpdateControllerSkeleton, which is what keeps the
    // BlendBones weights inside [0,1] below.
    void HeldPose(bool withController, float trigger, float grip, bool thumb, bool index,
                  vr::VRBoneTransform_t* out) const {
        const bool left = m_hand == 0;
        vr::VRBoneTransform_t a[rcvr::kHandBones], b[rcvr::kHandBones];
        out[0] = {{0, 0, 0, 1}, {1, 0, 0, 0}};
        out[1] = left ? vr::VRBoneTransform_t{{-0.034038f, 0.036503f, 0.164722f, 1}, {-0.055147f, -0.078608f, -0.920279f, 0.379296f}}
                      : vr::VRBoneTransform_t{{0.034038f, 0.036503f, 0.164722f, 1}, {-0.055147f, -0.078608f, 0.920279f, -0.379296f}};
        hand_poses::GetThumbBoneTransform(withController, left, m_lastThumb, a);
        hand_poses::GetThumbBoneTransform(withController, left, thumb, b);
        for (int i = 2; i < 6; i++) out[i] = BlendBones(a[i], b[i], m_thumbProgress);
        if (trigger > 0) {
            hand_poses::GetTriggerBoneTransform(withController, left, true, 0, a);
            hand_poses::GetTriggerBoneTransform(withController, left, true, 1, b);
            for (int i = 6; i < rcvr::kHandBones; i++) out[i] = BlendBones(a[i], b[i], trigger);
        } else {
            hand_poses::GetTriggerBoneTransform(withController, left, m_lastIndex, 0, a);
            hand_poses::GetTriggerBoneTransform(withController, left, index, 0, b);
            for (int i = 6; i < rcvr::kHandBones; i++) out[i] = BlendBones(a[i], b[i], m_indexProgress);
        }
        if (grip > 0) {
            hand_poses::GetGripClickBoneTransform(withController, left, b);
            for (int i = 11; i < 26; i++) out[i] = BlendBones(out[i], b[i], grip);
            for (int i = 28; i < rcvr::kHandBones; i++) out[i] = BlendBones(out[i], b[i], grip);
        }
    }

    // The native PICO model's tip and aim: the headset's own OpenXR aim pose mapped into the
    // model, or the stock model offsets while there is none (old headset builds, lost aim).
    void UpdateAim(const rcvr::BridgeController* controller, const RigidPose* deviceInGrip) {
        RigidPose tip, aim;
        if (controller && deviceInGrip) {
            tip = aim = AimInDevice(controller->pose, controller->aim, *deviceInGrip);
            if (!m_receivedAim) {
                Log("Using headset OpenXR aim pose for native PICO %s controller", m_hand == 0 ? "left" : "right");
                m_receivedAim = true;
            }
        } else {
            // Old headset builds and lost aim tracking retain the stock model offsets.
            tip.q = FromEuler(m_names.picoUltra ? -30.382 : -37.4, m_names.picoUltra ? (m_hand == 0 ? -8 : 8) : 0, 0);
            tip.t[0] = m_names.picoUltra ? 0 : (m_hand == 0 ? 0.016694 : -0.016694);
            tip.t[1] = m_names.picoUltra ? -0.04 : -0.02522;
            tip.t[2] = m_names.picoUltra ? 0.02 : 0.024687;
            aim = tip;
            if (!m_names.picoUltra) {
                aim.q = FromEuler(-39.4, 0, 0);
                aim.t[0] = m_hand == 0 ? 0.007 : -0.007;
                aim.t[1] = -0.03894766;
                aim.t[2] = 0.00949694;
            }
        }
        const auto tipMatrix = PoseMatrix(tip), aimMatrix = PoseMatrix(aim);
        const auto gripMatrix = PoseMatrix(Invert(GripToDevice(m_hand, m_names.pico)));
        auto* input = vr::VRDriverInput();
        if (m_tipPose) input->UpdatePoseComponent(m_tipPose, &tipMatrix, 0);
        if (m_aimPose) input->UpdatePoseComponent(m_aimPose, &aimMatrix, 0);
        for (const auto component : {m_gripPose, m_openxrGripPose, m_handgripPose})
            if (component) input->UpdatePoseComponent(component, &gripMatrix, 0);
    }

    struct CachedInputs {
        bool system = false, systemTouch = false, btn1 = false, btn1Touch = false, btn2 = false, btn2Touch = false,
             triggerClick = false, triggerTouch = false, gripClick = false, gripTouch = false, stickClick = false,
             stickTouch = false, thumbrest = false;
        float trigger = 0.f, grip = 0.f, stickX = 0.f, stickY = 0.f;
    };

    int m_hand;
    std::string m_serial;
    ModelNames m_names;
    BatteryProperties m_battery;
    std::atomic<uint32_t> m_id{vr::k_unTrackedDeviceIndexInvalid};
    mutable std::mutex m_poseMutex;
    vr::DriverPose_t m_lastPose{};
    vr::VRInputComponentHandle_t m_system{}, m_systemTouch{}, m_btn1{}, m_btn1Touch{}, m_btn2{}, m_btn2Touch{},
        m_triggerClick{}, m_triggerTouch{}, m_trigger{}, m_gripClick{}, m_gripTouch{}, m_grip{}, m_stickX{},
        m_stickY{}, m_stickClick{}, m_stickTouch{}, m_thumbrest{}, m_haptic{}, m_skeleton{}, m_tipPose{}, m_aimPose{},
        m_gripPose{}, m_openxrGripPose{}, m_handgripPose{};
    CachedInputs m_cachedInputs{};
    rcvr::BridgePose m_lastRawPose{};
    bool m_lastValid = false;
    bool m_hasPushedPose = false, m_lastConnected = false, m_inputsInitialized = false;
    bool m_lastThumb = false, m_lastIndex = false, m_skelInitialized = false, m_skelWasTracked = false;
    bool m_receivedAim = false;
    bool m_profileKnown = true;
    std::string m_profileKey;
    std::string m_sourceModel, m_nativeModel;
    float m_thumbProgress = 0, m_indexProgress = 0, m_lastSkelTrigger = 0.f, m_lastSkelGrip = 0.f;
};

// A hand the headset tracks without a controller, as its own device: VRChat (and SteamVR's
// own guidance for streaming drivers) wants one device per kind of input. Its fingers are
// measured, so the skeleton is Full: VRChat then animates them as they are, makes its gestures
// from them (a fist is a fist) and does its own pinches. Pinch and fist are also a trigger and
// a grip, which games made for Touch controllers get through resources/input's remapping.
// Connected only while the hand is the input; the controller is the rest of the time.
class HandDevice : public vr::ITrackedDeviceServerDriver {
   public:
    HandDevice(int hand, std::string serial) : m_hand(hand), m_serial(std::move(serial)) {}

    vr::EVRInitError Activate(uint32_t id) override {
        auto* props = vr::VRProperties();
        const auto c = props->TrackedDeviceToPropertyContainer(id);
        const bool left = m_hand == 0;
        // The controllers' tracking system: the same space, for Space Calibrator too.
        props->SetStringProperty(c, vr::Prop_TrackingSystemName_String, "oculus");
        props->SetStringProperty(c, vr::Prop_ManufacturerName_String, "RinCast");
        props->SetStringProperty(c, vr::Prop_ModelNumber_String, left ? "RinCast Hand (Left)" : "RinCast Hand (Right)");
        props->SetStringProperty(c, vr::Prop_SerialNumber_String, m_serial.c_str());
        props->SetStringProperty(c, vr::Prop_RegisteredDeviceType_String, ("rincast/" + m_serial).c_str());
        props->SetStringProperty(c, vr::Prop_RenderModelName_String, "{rincast}rincast_hand");
        props->SetStringProperty(c, vr::Prop_ControllerType_String, "rincast_hand");
        props->SetStringProperty(c, vr::Prop_InputProfilePath_String, "{rincast}/input/rincast_hand_profile.json");
        props->SetInt32Property(c, vr::Prop_ControllerRoleHint_Int32,
                                left ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        props->SetInt32Property(c, vr::Prop_DeviceClass_Int32, vr::TrackedDeviceClass_Controller);
        props->SetUint64Property(c, vr::Prop_CurrentUniverseId_Uint64, kUniverseId);
        props->SetBoolProperty(c, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
        // Below the controller, for when both happen to be connected at once.
        props->SetInt32Property(c, vr::Prop_ControllerHandSelectionPriority_Int32, -1);

        auto* in = vr::VRDriverInput();
        in->CreateBooleanComponent(c, "/input/system/click", &m_system);
        in->CreateBooleanComponent(c, "/input/trigger/click", &m_triggerClick);
        in->CreateScalarComponent(c, "/input/trigger/value", &m_trigger, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
        in->CreateBooleanComponent(c, "/input/grip/click", &m_gripClick);
        in->CreateScalarComponent(c, "/input/grip/value", &m_grip, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
        in->CreateHapticComponent(c, "/output/haptic", &m_haptic);
        in->CreateSkeletonComponent(c, left ? "/input/skeleton/left" : "/input/skeleton/right",
                                    left ? "/skeleton/hand/left" : "/skeleton/hand/right", "/pose/raw",
                                    vr::VRSkeletalTracking_Full, nullptr, 0, &m_skeleton);
        rcvr::BridgePose none{};
        none.orientation[3] = 1;
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = MakePose(none, false, false, 0, false);
        }
        m_hasPushedPose = false;
        m_lastConnected = false;
        m_inputsInitialized = false;
        m_id.store(id, std::memory_order_release);
        return vr::VRInitError_None;
    }

    void Deactivate() override { m_id.store(vr::k_unTrackedDeviceIndexInvalid, std::memory_order_release); }
    void EnterStandby() override {}
    void* GetComponent(const char*) override { return nullptr; }
    void DebugRequest(const char*, char* response, uint32_t size) override {
        if (size) response[0] = 0;
    }
    vr::DriverPose_t GetPose() override {
        std::lock_guard lock(m_poseMutex);
        return m_lastPose;
    }

    vr::VRInputComponentHandle_t HapticHandle() const { return m_haptic; }

    void Update(const rcvr::TrackingSnapshot& t, const rcvr::HandSnapshot* bones, bool headsetConnected, double timeOffset,
                const float pivot[3], const rcvr::PlayspaceOffset& playspace, bool allowHandMode = true) {
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        const auto& s = t.controllers[m_hand];
        const bool connected = headsetConnected && allowHandMode && (s.flags & 1) && (s.flags & 4);
        const bool valid = connected && (s.flags & 2);
        if (!connected && m_hasPushedPose && !m_lastConnected) return;
        // The pose is already where a controller in that hand would be: see rc::HandDevicePose.
        rcvr::BridgePose handPose = s.pose;
        rcvr::ApplyPlayspaceOffset(handPose, pivot, playspace, true);
        const vr::DriverPose_t pose = MakePose(handPose, valid, connected, timeOffset, false);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = pose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(id, pose, sizeof(pose));
        m_hasPushedPose = true;
        m_lastConnected = connected;

        auto* in = vr::VRDriverInput();
        auto setBool = [&](vr::VRInputComponentHandle_t h, bool& cache, bool v) {
            if (!m_inputsInitialized || cache != v) {
                cache = v;
                in->UpdateBooleanComponent(h, v, 0);
            }
        };
        auto setScalar = [&](vr::VRInputComponentHandle_t h, float& cache, float v, float lo = 0.f, float hi = 1.f) {
            // Same clamp as the Controller's setScalar: two near-identical lambdas that behave
            // differently is how the next "fixed one, missed one" happens.
            v = ClampScalar(v, lo, hi);
            if (!m_inputsInitialized || cache != v) {
                cache = v;
                in->UpdateScalarComponent(h, v, 0);
            }
        };
        if (!connected) {
            setBool(m_system, m_cachedInputs.system, false);
            setScalar(m_trigger, m_cachedInputs.trigger, 0.f);
            setBool(m_triggerClick, m_cachedInputs.triggerClick, false);
            setScalar(m_grip, m_cachedInputs.grip, 0.f);
            setBool(m_gripClick, m_cachedInputs.gripClick, false);
            m_inputsInitialized = true;
            // Same release as the Controller: a hand cut off mid-pinch must not leave the
            // skeleton frozen around it.
            PublishOpenHand();
            return;
        }
        setBool(m_system, m_cachedInputs.system, m_hand == 0 && (s.buttons & (1u << 4)));
        if (!bones) {
            // The hand-bone stream has stalled (packets >200 ms old) while kCtrlHandTracked
            // still says the hand is the input. Holding the last tracked skeleton froze
            // VRChat's hand in whatever pinch it was in when the stream died - the "chicken
            // claw" - with every gesture dead, and the stale synthesized pinch kept the
            // trigger held. Release the synthesized inputs and publish the open-hand pose;
            // the next good packet takes over from there.
            setScalar(m_trigger, m_cachedInputs.trigger, 0.f);
            setBool(m_triggerClick, m_cachedInputs.triggerClick, false);
            setScalar(m_grip, m_cachedInputs.grip, 0.f);
            setBool(m_gripClick, m_cachedInputs.gripClick, false);
            m_inputsInitialized = true;
            PublishOpenHand();
            return;
        }
        const float trigger = ClampScalar(s.trigger);
        const float grip = ClampScalar(s.grip);
        setScalar(m_trigger, m_cachedInputs.trigger, trigger);
        setBool(m_triggerClick, m_cachedInputs.triggerClick, trigger > 0.85f);
        setScalar(m_grip, m_cachedInputs.grip, grip);
        setBool(m_gripClick, m_cachedInputs.gripClick, grip > 0.85f);
        m_inputsInitialized = true;
        vr::VRBoneTransform_t b[rcvr::kHandBones];
        ToBones(*bones, b);
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithController, b, rcvr::kHandBones);
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithoutController, b, rcvr::kHandBones);
    }

    // See Controller::ReleaseStalled: same stall release for the hand device.
    void ReleaseStalled() {
        if (!m_hasPushedPose || !m_lastConnected) return;
        vr::DriverPose_t held;
        {
            std::lock_guard lock(m_poseMutex);
            for (int i = 0; i < 3; i++) {
                m_lastPose.vecVelocity[i] = 0.0;
                m_lastPose.vecAngularVelocity[i] = 0.0;
            }
            m_lastPose.poseTimeOffset = 0.0;
            held = m_lastPose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(m_id.load(std::memory_order_acquire), held, sizeof(held));
        m_cachedInputs = {};
        m_inputsInitialized = false;
        const rcvr::TrackingSnapshot neutral{};
        const rcvr::PlayspaceOffset noPs{};
        const float noPivot[3] = {0.f, 0.f, 0.f};
        Update(neutral, nullptr, false, 0.0, noPivot, noPs, false);
    }

   private:
    // The open-hand variant of the Touch poses hand_poses ships (no thumb touch, no trigger
    // touch, no click). Not a resting hand, but unambiguously not a pinch, which is what a
    // stalled bone stream must stop looking like.
    void PublishOpenHand() {
        const bool left = m_hand == 0;
        vr::VRBoneTransform_t open[rcvr::kHandBones];
        open[0] = {{0, 0, 0, 1}, {1, 0, 0, 0}};
        open[1] = left ? vr::VRBoneTransform_t{{-0.034038f, 0.036503f, 0.164722f, 1}, {-0.055147f, -0.078608f, -0.920279f, 0.379296f}}
                       : vr::VRBoneTransform_t{{0.034038f, 0.036503f, 0.164722f, 1}, {-0.055147f, -0.078608f, 0.920279f, -0.379296f}};
        hand_poses::GetThumbBoneTransform(false, left, false, open);
        hand_poses::GetTriggerBoneTransform(false, left, false, 0, open);
        auto* in = vr::VRDriverInput();
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithController, open, rcvr::kHandBones);
        in->UpdateSkeletonComponent(m_skeleton, vr::VRSkeletalMotionRange_WithoutController, open, rcvr::kHandBones);
    }

    struct CachedInputs {
        bool system = false, triggerClick = false, gripClick = false;
        float trigger = 0.f, grip = 0.f;
    };

    int m_hand;
    std::string m_serial;
    std::atomic<uint32_t> m_id{vr::k_unTrackedDeviceIndexInvalid};
    mutable std::mutex m_poseMutex;
    vr::DriverPose_t m_lastPose{};
    vr::VRInputComponentHandle_t m_system{}, m_triggerClick{}, m_trigger{}, m_gripClick{}, m_grip{}, m_haptic{}, m_skeleton{};
    CachedInputs m_cachedInputs{};
    bool m_hasPushedPose = false, m_lastConnected = false, m_inputsInitialized = false;
};

// ---------------------------------------------------------------------------
// HMD (direct mode)
// ---------------------------------------------------------------------------
static const char* kBlitShader = rcvr::kBlitShader;

// One frame's worth of cross-process ownership: SteamVR's sync texture, RinCast Streamer's
// destination texture, and the frame slot. Present() used to release each of them by hand on
// every early-return branch; a branch that forgot (or an exception thrown by the per-frame
// containers on the way) left a keyed mutex acquired for the rest of the session, which is
// exactly what makes vrcompositor log "AcquireSync FAILED with WAIT_TIMEOUT" followed by
// "ReleaseSync FAILED with unknown hr 0x887a0001" (it force-releases a mutex it never owned),
// and left the slot stuck in kSlotWriting until all three were gone.
//
// The guard owns ComPtr references of its own, so it is safe whatever the destruction order
// of the locals around it is. Release order is the strict reverse of acquisition
// (dst -> sync -> slot); the acquisition order itself (sync -> dst) is unchanged.
class FrameLockGuard {
   public:
    FrameLockGuard(rcvr::BridgeClient* bridge, int slot) : m_bridge(bridge), m_slot(slot) {}
    FrameLockGuard(const FrameLockGuard&) = delete;
    FrameLockGuard& operator=(const FrameLockGuard&) = delete;

    // Call once the acquire for a mutex reported KeyedAcquire::Acquired.
    void HoldSync(IDXGIKeyedMutex* mutex) { m_sync = mutex; }
    void HoldDst(IDXGIKeyedMutex* mutex) { m_dst = mutex; }
    // Hand the frame slot over (published, or taken back by the host): the guard must stop
    // touching it.
    void DisownSlot() { m_slot = -1; }

    // Releases the keyed mutexes. Present calls this right after Flush() so SteamVR gets its
    // texture back before the frame metadata is written; the destructor is the safety net and
    // is a no-op in that case.
    void ReleaseLocks() {
        // A failed ReleaseSync means the peer released a mutex it did not own (the streamer's
        // unconditional release at vr_stream.cpp is exactly that) or the device went away. Only
        // ever visible in vrcompositor's log today; one line here names the driver side of it.
        static bool warnedDst = false;
        static bool warnedSync = false;
        if (m_dst) {
            const HRESULT hr = m_dst->ReleaseSync(0);
            if (FAILED(hr)) {
                LogOnce(warnedDst, "Releasing the streamer's frame texture failed (0x%08lX): "
                                  "its holder already released our lock",
                        static_cast<unsigned long>(hr));
            }
            m_dst.Reset();
        }
        if (m_sync) {
            const HRESULT hr = m_sync->ReleaseSync(0);
            if (FAILED(hr)) {
                LogOnce(warnedSync, "Releasing SteamVR's sync texture failed (0x%08lX): "
                                    "someone else released our lock",
                        static_cast<unsigned long>(hr));
            }
            m_sync.Reset();
        }
    }
    ~FrameLockGuard() {
        ReleaseLocks();
        // The last unowned exit: a slot this Present claimed but never published goes back to
        // Free here. Present disowns the slot on the one path that hands it to the streamer, so
        // reaching it with m_slot >= 0 always means "this frame is void".
        if (m_slot >= 0 && m_bridge) m_bridge->AbandonSlot(m_slot);
    }

   private:
    rcvr::BridgeClient* m_bridge;
    int m_slot;
    ComPtr<IDXGIKeyedMutex> m_sync;
    ComPtr<IDXGIKeyedMutex> m_dst;
};

// One line per reason per 5 s, carrying the raw HRESULT: every acquire outcome that was not
// "acquired" used to be indistinguishable in the log (and WAIT_TIMEOUT/WAIT_ABANDONED are
// SEVERITY_SUCCESS codes, so FAILED(hr) never reported them either), which made a semantic
// inversion here invisible in the field. Present() runs on SteamVR's single submit thread, so
// the counters need no lock (same assumption as the graphics caches below).
void LogAcquireFailure(const char* who, rcvr::KeyedAcquire state, HRESULT hr) {
    static int64_t lastNs[5] = {};
    static uint32_t counts[5] = {};
    const int i = static_cast<int>(state);
    if (i < 0 || i > 4) return;
    counts[i]++;
    const int64_t now = rcvr::QpcNowNs();
    if (lastNs[i] && now - lastNs[i] < 5'000'000'000LL) return;
    const uint32_t window = counts[i];
    counts[i] = 0;
    lastNs[i] = now;
    const char* what = state == rcvr::KeyedAcquire::TimedOut      ? "timed out"
                       : state == rcvr::KeyedAcquire::DeviceLost ? "hit a removed device"
                       : state == rcvr::KeyedAcquire::Abandoned  ? "was abandoned"
                                                                 : "failed";
    Log("Frame dropped: %s keyed mutex %s (hr 0x%08lX, %u times in this window)", who, what,
        static_cast<unsigned long>(hr), window);
}

class Hmd : public vr::ITrackedDeviceServerDriver, public vr::IVRDisplayComponent,
            public vr::IVRDriverDirectModeComponent {
   public:
    explicit Hmd(const rcvr::DisplayConfig& cfg) : m_cfg(cfg) {
        m_cfg.headsetModel[sizeof(m_cfg.headsetModel) - 1] = '\0';
        m_cfg.headsetSerial[sizeof(m_cfg.headsetSerial) - 1] = '\0';
        m_serial = m_cfg.headsetSerial[0] ? std::string("RINCAST-") + std::string(m_cfg.headsetSerial).substr(0, 12)
                                          : "RINCAST-HMD";
        m_cfg.refreshRate = rcvr::SanitizeRefreshRate(cfg.refreshRate, 72.f);
        m_vsyncPeriodNs = rcvr::VsyncPeriodNsFromHz(m_cfg.refreshRate, 72.f);  // ROUND18 L4 fallback
        m_vsyncEpochNs = rcvr::QpcNowNs();
        // Touch compatibility is fixed when the HMD is created: the controller model carries it.
        m_touchCompatibility = cfg.touchControllers != 0;
    }

    const std::string& Serial() const { return m_serial; }
    bool TouchCompatibility() const { return m_touchCompatibility; }
    uint32_t Id() const { return m_id.load(std::memory_order_acquire); }

    vr::EVRInitError Activate(uint32_t id) override {
        m_battery.Reset();
        auto* props = vr::VRProperties();
        const auto c = props->TrackedDeviceToPropertyContainer(id);
        props->SetStringProperty(c, vr::Prop_TrackingSystemName_String, "oculus");
        props->SetStringProperty(c, vr::Prop_ManufacturerName_String, "Oculus");
        props->SetStringProperty(c, vr::Prop_ModelNumber_String, NamesFor(m_cfg.headsetModel).hmd.c_str());
        props->SetStringProperty(c, vr::Prop_SerialNumber_String, m_serial.c_str());
        props->SetStringProperty(c, vr::Prop_RegisteredDeviceType_String, ("oculus/" + m_serial).c_str());
        props->SetStringProperty(c, vr::Prop_RenderModelName_String, "generic_hmd");
        props->SetStringProperty(c, vr::Prop_DriverVersion_String, "RinCast 1.0");
        props->SetFloatProperty(c, vr::Prop_DisplayFrequency_Float, m_cfg.refreshRate);
        props->SetFloatProperty(c, vr::Prop_UserIpdMeters_Float, m_cfg.ipd);
        props->SetFloatProperty(c, vr::Prop_UserHeadToEyeDepthMeters_Float, 0.f);
        props->SetFloatProperty(c, vr::Prop_SecondsFromVsyncToPhotons_Float, 0.f);
        props->SetFloatProperty(c, vr::Prop_SecondsFromPhotonsToVblank_Float, 0.f);
        props->SetUint64Property(c, vr::Prop_CurrentUniverseId_Uint64, kUniverseId);
        props->SetStringProperty(c, vr::Prop_DriverProvidedChaperoneJson_String, DefaultChaperoneJson().c_str());
        props->SetBoolProperty(c, vr::Prop_DriverProvidedChaperoneVisibility_Bool, false);
        props->SetBoolProperty(c, vr::Prop_IsOnDesktop_Bool, false);
        props->SetBoolProperty(c, vr::Prop_DisplayDebugMode_Bool, false);
        props->SetBoolProperty(c, vr::Prop_HasDisplayComponent_Bool, true);
        props->SetBoolProperty(c, vr::Prop_HasVirtualDisplayComponent_Bool, false);
        props->SetBoolProperty(c, vr::Prop_HasCameraComponent_Bool, false);
        props->SetBoolProperty(c, vr::Prop_HasDriverDirectModeComponent_Bool, true);
        props->SetBoolProperty(c, vr::Prop_DriverDirectModeSendsVsyncEvents_Bool, true);
        props->SetBoolProperty(c, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
        props->SetBoolProperty(c, vr::Prop_ContainsProximitySensor_Bool, false);
        props->SetInt32Property(c, vr::Prop_DeviceClass_Int32, vr::TrackedDeviceClass_HMD);
        props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceOff_String, "{oculus}/icons/quest_headset_off.png");
        props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceReady_String, "{oculus}/icons/quest_headset_ready.png");
        props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceSearching_String,
                                 "{oculus}/icons/quest_headset_searching.gif");
        props->SetStringProperty(c, vr::Prop_NamedIconPathDeviceStandby_String, "{oculus}/icons/quest_headset_standby.png");
        props->SetBoolProperty(c, vr::Prop_DoNotApplyPrediction_Bool, false);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = MakePose(rcvr::BridgePose{}, false, false, 0.0, false);
        }
        InitGraphics();
        const LUID activeLuid = (m_actualLuid.LowPart || m_actualLuid.HighPart) ? m_actualLuid : m_cfg.adapterLuid;
        const uint64_t luid = (uint64_t(uint32_t(activeLuid.HighPart)) << 32) | activeLuid.LowPart;
        if (luid) props->SetUint64Property(c, vr::Prop_GraphicsAdapterLuid_Uint64, luid);
        m_id.store(id, std::memory_order_release);
        return vr::VRInitError_None;
    }

    void Deactivate() override { m_id.store(vr::k_unTrackedDeviceIndexInvalid, std::memory_order_release); }
    void EnterStandby() override { Log("HMD entered SteamVR standby"); }
    void* GetComponent(const char* name) override {
        if (!strcmp(name, vr::IVRDisplayComponent_Version)) return static_cast<vr::IVRDisplayComponent*>(this);
        if (!strcmp(name, vr::IVRDriverDirectModeComponent_Version))
            return static_cast<vr::IVRDriverDirectModeComponent*>(this);
        return nullptr;
    }
    void DebugRequest(const char*, char* response, uint32_t size) override {
        if (size) response[0] = 0;
    }
    vr::DriverPose_t GetPose() override {
        std::lock_guard lock(m_poseMutex);
        return m_lastPose;
    }

    // ---- IVRDisplayComponent ----
    // What SteamVR renders an eye at before its own resolution setting. Usually the stream's
    // size; matching SteamVR's resolution, the headset's own and the stream follows SteamVR.
    uint32_t RenderWidth() const { return m_cfg.renderEyeWidth ? m_cfg.renderEyeWidth : m_cfg.eyeWidth; }
    uint32_t RenderHeight() const { return m_cfg.renderEyeHeight ? m_cfg.renderEyeHeight : m_cfg.eyeHeight; }
    void GetWindowBounds(int32_t* x, int32_t* y, uint32_t* w, uint32_t* h) override {
        *x = 0;
        *y = 0;
        *w = RenderWidth() * 2;
        *h = RenderHeight();
    }
    bool IsDisplayOnDesktop() override { return false; }
    bool IsDisplayRealDisplay() override { return false; }
    void GetRecommendedRenderTargetSize(uint32_t* w, uint32_t* h) override {
        *w = RenderWidth();
        *h = RenderHeight();
    }
    void GetEyeOutputViewport(vr::EVREye eye, uint32_t* x, uint32_t* y, uint32_t* w, uint32_t* h) override {
        *x = eye == vr::Eye_Left ? 0 : RenderWidth();
        *y = 0;
        *w = RenderWidth();
        *h = RenderHeight();
    }
    void GetProjectionRaw(vr::EVREye eye, float* left, float* right, float* top, float* bottom) override {
        // SteamVR's vertical convention is flipped: "top" takes the (negated) DOWN
        // tangent and "bottom" the UP tangent (same as ALVR / OpenComposite). Swapping
        // them renders with the vertical field of view upside down, which for the
        // Quest 3's asymmetric FOV (up 0.97, down 1.43) shifts the horizon ~25 degrees.
        std::lock_guard lock(m_cfgMutex);
        const vr::HmdRect2_t r = ProjectionRect(m_cfg.fovTan[eye == vr::Eye_Left ? 0 : 1]);
        *left = r.vTopLeft.v[0];
        *right = r.vBottomRight.v[0];
        *top = r.vTopLeft.v[1];
        *bottom = r.vBottomRight.v[1];
    }
    static vr::HmdRect2_t ProjectionRect(const float f[4]) {
        vr::HmdRect2_t r{};
        r.vTopLeft.v[0] = -f[0];
        r.vBottomRight.v[0] = f[1];
        r.vTopLeft.v[1] = -f[3];
        r.vBottomRight.v[1] = f[2];
        return r;
    }

    // The streamer reconfigured the bridge (new headset, refresh rate or FOV). SteamVR
    // keeps its render resolution until restarted, but refresh rate, field of view and
    // IPD can change live, so a different refresh rate never leaves SteamVR pacing at
    // the old rate and the frames are always rendered with the FOV they are tagged with.
    void ApplyLiveConfig(const rcvr::DisplayConfig& c) {
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        if (!rcvr::IsValidLiveDisplayConfig(c.eyeWidth, c.eyeHeight, c.refreshRate, c.ipd, &c.fovTan[0][0])) return;
        rcvr::DisplayConfig old;
        float safeRate = 72.f;
        {
            std::lock_guard lock(m_cfgMutex);
            old = m_cfg;
            safeRate = rcvr::SanitizeRefreshRate(c.refreshRate, old.refreshRate > 1 ? old.refreshRate : 72.f);
            std::memcpy(m_cfg.fovTan, c.fovTan, sizeof(m_cfg.fovTan));
            m_cfg.ipd = c.ipd;
            m_cfg.refreshRate = safeRate;
        }
        auto* props = vr::VRProperties();
        const auto container = props->TrackedDeviceToPropertyContainer(id);
        if (safeRate != old.refreshRate) {
            m_vsyncPeriodNs.store(rcvr::VsyncPeriodNsFromHz(safeRate), std::memory_order_release);
            props->SetFloatProperty(container, vr::Prop_DisplayFrequency_Float, safeRate);
        }
        if (std::memcmp(c.fovTan, old.fovTan, sizeof(c.fovTan)) != 0)
            vr::VRServerDriverHost()->SetDisplayProjectionRaw(id, ProjectionRect(c.fovTan[0]), ProjectionRect(c.fovTan[1]));
        if (c.ipd > 0.04f && c.ipd != old.ipd) {
            props->SetFloatProperty(container, vr::Prop_UserIpdMeters_Float, c.ipd);
            vr::HmdMatrix34_t l{}, r{};
            for (int i = 0; i < 3; i++) l.m[i][i] = r.m[i][i] = 1.f;
            l.m[0][3] = -c.ipd / 2;
            r.m[0][3] = c.ipd / 2;
            vr::VRServerDriverHost()->SetDisplayEyeToHead(id, l, r);
        }
        // TASK-A80 M3: H0 made this silent. A new headset (or a new resolution) arrives here
        // as a different eyeWidth/eyeHeight, and this function cannot act on it - SteamVR
        // takes its render resolution only when it starts, so the game keeps rendering at the
        // size the PREVIOUS headset was registered with. Saying so is the whole point of this
        // line: it turns "the picture is quietly the wrong shape" into a named fact in
        // vrserver.txt. Log only - no restart, no geometry change (the card forbids both, and
        // restarting the user's SteamVR is not ours to do).
        if (c.eyeWidth && (c.eyeWidth != old.eyeWidth || c.eyeHeight != old.eyeHeight)) {
            Log("WARN: SteamVR keeps its render resolution until it is restarted - the headset now asks "
                "for %ux%u per eye but this driver is still registered at %ux%u (streamer's renderEye %ux%u, "
                "model '%.*s' was '%.*s'). Restart SteamVR for the new size to take effect.",
                c.eyeWidth, c.eyeHeight, old.eyeWidth, old.eyeHeight, c.renderEyeWidth, c.renderEyeHeight,
                static_cast<int>(sizeof(c.headsetModel)), c.headsetModel,
                static_cast<int>(sizeof(old.headsetModel)), old.headsetModel);
        }
    }
    vr::DistortionCoordinates_t ComputeDistortion(vr::EVREye, float u, float v) override {
        // The headset's own compositor handles lens distortion.
        vr::DistortionCoordinates_t d{};
        d.rfRed[0] = d.rfGreen[0] = d.rfBlue[0] = u;
        d.rfRed[1] = d.rfGreen[1] = d.rfBlue[1] = v;
        return d;
    }
    bool ComputeInverseDistortion(vr::HmdVector2_t* result, vr::EVREye, uint32_t, float u, float v) override {
        result->v[0] = u;
        result->v[1] = v;
        return true;
    }

    // ---- IVRDriverDirectModeComponent ----
    // SteamVR renders every layer (the game's eyes, overlays such as the dashboard) into
    // textures handed out here and submits them together with the head pose each was
    // rendered with. That pose tags the frame for the headset, which reprojects it to
    // where the head is when it is shown; a frame tagged with any other pose (the
    // virtual display interface this replaces doesn't say which one was used, and was
    // one sample off on most frames) lands in the wrong place: jitter while turning.
    void CreateSwapTextureSet(uint32_t pid, const SwapTextureSetDesc_t* desc, SwapTextureSet_t* out) override {
        if (!out) return;
        std::memset(out, 0, sizeof(*out));
        ComPtr<ID3D11Device1> device;
        uint64_t deviceGen = 0;
        {
            std::lock_guard lock(m_layerMutex);
            device = m_device;
            deviceGen = m_deviceGen;
        }
        if (!desc || !device) {
            LogEvery5s("CreateSwapTextureSet rejected: missing desc or graphics device");
            return;
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = desc->nWidth;
        td.Height = desc->nHeight;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT(desc->nFormat);
        td.SampleDesc.Count = desc->nSampleCount ? desc->nSampleCount : 1;
        if (td.SampleDesc.Count > 1) {
            Log("CreateSwapTextureSet %ux%u format %u requested %u samples (MSAA incompatible with MISC_SHARED)",
                td.Width, td.Height, desc->nFormat, td.SampleDesc.Count);
            td.SampleDesc.Count = 1;
        }
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        // Plain D3D11_RESOURCE_MISC_SHARED only: D3D11 forbids combining SHARED with
        // SHARED_KEYEDMUTEX (E_INVALIDARG), and OpenVR Direct Mode synchronises layers via
        // vrcompositor's separate syncTexture passed to Present(), not per-layer keyed mutexes.
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        auto set = std::make_shared<SwapSet>();
        set->pid = pid;
        for (int i = 0; i < 3; i++) {
            ComPtr<IDXGIResource> res;
            HANDLE h = nullptr;
            const HRESULT hr = device->CreateTexture2D(&td, nullptr, &set->tex[i]);
            if (FAILED(hr)) {
                Log("CreateSwapTextureSet %ux%u format %u samples %u failed (0x%08lX)", td.Width, td.Height,
                    desc->nFormat, desc->nSampleCount ? desc->nSampleCount : 1, static_cast<unsigned long>(hr));
                std::memset(out, 0, sizeof(*out));
                return;
            }
            if (FAILED(set->tex[i].As(&res)) || FAILED(res->GetSharedHandle(&h))) {
                Log("CreateSwapTextureSet %ux%u format %u: shared handle failed", td.Width, td.Height,
                    desc->nFormat);
                std::memset(out, 0, sizeof(*out));
                return;
            }
            set->handles[i] = vr::SharedTextureHandle_t(h);
            out->rSharedTextureHandles[i] = set->handles[i];
        }
        {
            std::lock_guard lock(m_layerMutex);
            if (deviceGen != m_deviceGen || m_device.Get() != device.Get()) {
                std::memset(out, 0, sizeof(*out));
                return;
            }
            for (auto h : set->handles) m_swapSets[h] = set;
        }
        Log("SteamVR created frame textures %ux%u, format %u, %u samples, for process %u", td.Width, td.Height,
            desc->nFormat, td.SampleDesc.Count, pid);
    }
    void DestroySwapTextureSet(vr::SharedTextureHandle_t handle) override {
        std::lock_guard lock(m_layerMutex);
        auto it = m_swapSets.find(handle);
        if (it == m_swapSets.end()) return;
        const auto set = it->second;
        for (auto h : set->handles) m_swapSets.erase(h);
        m_srvCacheDirty.store(true, std::memory_order_release);
        m_backbufferCacheDirty.store(true, std::memory_order_release);
    }
    void DestroyAllSwapTextureSets(uint32_t pid) override {
        std::lock_guard lock(m_layerMutex);
        for (auto it = m_swapSets.begin(); it != m_swapSets.end();)
            it = it->second->pid == pid ? m_swapSets.erase(it) : std::next(it);
        m_srvCacheDirty.store(true, std::memory_order_release);
        m_backbufferCacheDirty.store(true, std::memory_order_release);
    }
    void GetNextSwapTextureSetIndex(vr::SharedTextureHandle_t handles[2], uint32_t (*indices)[2]) override {
        std::lock_guard lock(m_layerMutex);
        for (int e = 0; e < 2; e++) {
            auto it = m_swapSets.find(handles[e]);
            if (it == m_swapSets.end()) {
                (*indices)[e] = 0;
            } else if (e == 1 && handles[1] == handles[0]) {
                (*indices)[1] = (*indices)[0];  // both eyes in one set
            } else {
                it->second->next = (it->second->next + 1) % 3;
                (*indices)[e] = it->second->next;
            }
        }
    }
    void SubmitLayer(const SubmitLayerPerEye_t (&perEye)[2]) override {
        m_layersSubmitted++;
        std::lock_guard lock(m_layerMutex);
        if (m_layers.size() < 8) m_layers.push_back({perEye[0], perEye[1]});
    }

    void Present(vr::SharedTextureHandle_t syncTexture) override {
        m_presents++;
        // A removed or hung device makes every call below a silent no-op (Draw and Flush have no
        // return value), so the driver used to keep publishing black frames forever. Check the
        // device first, and drop the frame while it is being rebuilt (bounded, see below).
        // Present owns this frame's SubmitLayer list. Leaving it queued mixed those
        // layers into the next successful Present, and the 8-layer cap then dropped
        // the fresh ones while the rebuild was still retrying.
        if (!GraphicsHealthy()) {
            std::lock_guard lock(m_layerMutex);
            m_layers.clear();
            return;
        }
        std::vector<std::array<SubmitLayerPerEye_t, 2>> layers;
        std::vector<std::array<ComPtr<ID3D11Texture2D>, 2>> textures;
        size_t swapSetCount = 0;
        {
            std::lock_guard lock(m_layerMutex);
            swapSetCount = m_swapSets.size() / 3;
            layers.swap(m_layers);
            for (const auto& l : layers) {
                textures.push_back({FindSwapTexture(l[0].hTexture), FindSwapTexture(l[1].hTexture)});
            }
        }
        if (!m_device) return LogEvery5s("Frame dropped: no graphics device (see the error when the headset was added)");
        if (layers.empty()) {
            static int64_t lastNoLayerLogNs = 0;
            static uint32_t noLayerCount = 0;
            noLayerCount++;
            const int64_t nowNs = rcvr::QpcNowNs();
            if (!lastNoLayerLogNs || nowNs - lastNoLayerLogNs >= 5'000'000'000LL) {
                Log("Frame dropped: SteamVR presented a frame without layers (%u times; textureSets=%zu, sync=%d)",
                    noLayerCount, swapSetCount, syncTexture ? 1 : 0);
                lastNoLayerLogNs = nowNs;
                noLayerCount = 0;
            }
            return;
        }
        // Read the mapping once: the null check and the use must be the same pointer.
        rcvr::BridgeClient* bridge = &g_shared->bridge;
        rcvr::Shared* s = bridge->shared();
        if (!s) return LogEvery5s("Frame dropped: not connected to RinCast Streamer");
        for (const auto& t : textures)
            if (!t[0] || !t[1]) LogEvery5s("A layer's texture isn't one SteamVR created through this driver; that layer is left out");
        // Claim a frame slot and open RinCast Streamer's texture before taking SteamVR's
        // sync texture: slot/texture work and a streamer that is slow to release a slot
        // otherwise run while we hold the sync texture, adding to the time vrcompositor
        // waits for the driver to release it (AcquireSync WAIT_TIMEOUT / 0x887a0001).
        const LONG genBefore = ReadSharedLong(s->configGeneration);
        MemoryBarrier();
        const int slot = bridge->AcquireSlot();
        // From here to the end of the scope the slot is ours, and the guard hands it back on
        // every exit path - including a path taken by an exception out of the per-frame
        // containers. The branches used to abandon only while the config generation had not
        // moved, which assumed the streamer recreates its textures on every bump; it does not
        // (refresh rate, IPD and FOV only bump), so each such race leaked a kSlotWriting slot
        // and three of them starved the producer for the rest of the session.
        FrameLockGuard locks(bridge, slot);
        ID3D11Texture2D* dst = slot >= 0 ? SlotTexture(slot, genBefore) : nullptr;
        if (!dst) {
            LogEvery5s(slot < 0 ? "Frame dropped: no free frame slot, RinCast Streamer isn't taking frames"
                                : "Frame dropped: couldn't open RinCast Streamer's texture");
            return;
        }
        // SteamVR's rendering into the layers is done once we hold the sync texture. Take it
        // only after the slot is ours; it is held until the composite has been submitted for
        // the GPU (Flush), so SteamVR cannot reuse the layer textures mid-draw.
        ComPtr<ID3D11Texture2D> sync = OpenBackbuffer(syncTexture);
        ComPtr<IDXGIKeyedMutex> syncMutex;
        HRESULT syncAsMutexHr = E_FAIL;
        if (sync) syncAsMutexHr = sync.As(&syncMutex);
        if (sync && !syncMutex) {
            // The handle SteamVR presented has no keyed mutex: every sync branch below is then
            // skipped and the composite may read layers SteamVR is still writing. That is a
            // legitimate configuration for a handle that isn't a keyed-mutex D3D11 texture (an
            // older runtime, a non-D3D resource), so the frame is still sent - but never
            // silently, because otherwise "synchronized compositing" quietly becomes decoration.
            unsigned format = 0;
            D3D11_TEXTURE2D_DESC sd{};
            sync->GetDesc(&sd);  // GetDesc is void; it cannot fail
            format = static_cast<unsigned>(sd.Format);
            LogOnce(m_syncMutexMissingLogged,
                    "Present's sync texture has no keyed mutex (QueryInterface 0x%08lX, format %u): "
                    "compositing unsynchronized",
                    static_cast<unsigned long>(syncAsMutexHr), format);
        }
        if (syncMutex) {
            HRESULT hr = S_OK;
            const rcvr::KeyedAcquire got = rcvr::AcquireKeyedResult(syncMutex.Get(), 100, &hr);
            if (got != rcvr::KeyedAcquire::Acquired) {
                // Abandoned owns the mutex, but the sync surface is inconsistent.
                if (got == rcvr::KeyedAcquire::Abandoned) syncMutex->ReleaseSync(0);
                if (got == rcvr::KeyedAcquire::DeviceLost) NoteDeviceLost(hr);
                LogAcquireFailure("SteamVR's sync texture", got, hr);
                return;
            }
            locks.HoldSync(syncMutex.Get());
        }
        ComPtr<IDXGIKeyedMutex> dstMutex;
        ComPtr<ID3D11Texture2D>(dst).As(&dstMutex);
        if (dstMutex) {
            HRESULT hr = S_OK;
            const rcvr::KeyedAcquire got = rcvr::AcquireKeyedResult(dstMutex.Get(), 20, &hr);
            if (got != rcvr::KeyedAcquire::Acquired) {
                if (got == rcvr::KeyedAcquire::Abandoned) dstMutex->ReleaseSync(0);
                if (got == rcvr::KeyedAcquire::DeviceLost) NoteDeviceLost(hr);
                LogAcquireFailure("RinCast Streamer's frame texture", got, hr);
                return;  // the guard releases SteamVR's sync mutex; dst was never ours
            }
            locks.HoldDst(dstMutex.Get());
        }
        float fovTan[2][4];
        {
            std::lock_guard lock(m_cfgMutex);
            std::memcpy(fovTan, m_cfg.fovTan, sizeof(fovTan));
        }
        std::vector<rcvr::ValidLayerEntry> validLayers;
        for (size_t i = 0; i < layers.size(); i++) {
            if (textures[i][0] || textures[i][1]) {
                const vr::HmdMatrix34_t& pose = textures[i][0] ? layers[i][0].mHmdPose : layers[i][1].mHmdPose;
                validLayers.push_back({i, pose});
            }
        }
        if (validLayers.empty()) {
            LogEvery5s("Frame dropped: no submitted layer had a valid driver swap texture");
            return;  // the guard: dst -> sync -> slot
        }
        std::deque<rcvr::TrackingSnapshot> historyCopy;
        std::deque<PlayspaceHistoryEntry> playspaceHistoryCopy;
        rcvr::TrackingSnapshot fallbackTracking;
        rcvr::PlayspaceOffset fallbackPlayspace{};
        float fallbackPivot[3]{};
        {
            std::lock_guard lock(g_shared->mutex);
            historyCopy = g_shared->history;
            playspaceHistoryCopy = g_shared->playspaceHistory;
            fallbackTracking = g_shared->frameTracking;
            fallbackPlayspace = g_shared->latestPlayspace;
            std::memcpy(fallbackPivot, g_shared->latestPivot, sizeof(fallbackPivot));
        }
        const rcvr::LayerSelectionResult target =
            rcvr::SelectCompositeTargetLayer(validLayers, historyCopy, fallbackTracking);
        // Diagnostics for the honest pose scheme: an unexplained base pose now goes out with
        // sequence 0 (the streamer estimates the display time, the headset keeps ATW against the
        // real render matrix), which is correct but invisible without a line here. LogEvery5s
        // keys on the string pointer, so these have to stay literals.
        if (!target.trackingMatched) {
            // Read once: headsetConnected is a volatile LONG the streamer writes.
            const LONG headsetConnected = s->headsetConnected;
            static int64_t lastMismatchLogNs = 0;
            static uint32_t mismatchCount = 0;
            mismatchCount++;
            const int64_t nowNs = rcvr::QpcNowNs();
            // Never silent. Gating this whole block on headsetConnected != 0 hid exactly the window
            // it was written for: during a reconnect or a headset switch the streamer reports 0
            // while SteamVR keeps presenting frames, and those mismatches are the most interesting
            // ones. It also froze mismatchCount, so the "%u times" reported after reconnecting
            // spanned a gap nothing had counted. Throttle instead - 12x slower while disconnected,
            // so a headset left off for hours still cannot fill vrserver.txt.
            const int64_t intervalNs = headsetConnected != 0 ? 5'000'000'000LL : 60'000'000'000LL;
            if (!lastMismatchLogNs || nowNs - lastMismatchLogNs >= intervalNs) {
                const auto& latestHist = !historyCopy.empty() ? historyCopy.back() : fallbackTracking;
                Log("Frame sent without a tracking sequence: no sample explains the base layer pose "
                    "(%u times; headsetConnected=%ld, score=%.4f, rigid=%d, identity=%d, layer=%zu/%zu, history=%zu, "
                    "pos=%.2f,%.2f,%.2f, histSeq=%llu, histValid=%d, histPos=%.2f,%.2f,%.2f)",
                    mismatchCount, headsetConnected, target.matchScore, target.renderPoseValid ? 1 : 0,
                    rcvr::IsIdentityLayerPose(target.targetPose) ? 1 : 0, target.targetIdx, layers.size(),
                    historyCopy.size(), target.targetPose.m[0][3], target.targetPose.m[1][3],
                    target.targetPose.m[2][3], static_cast<unsigned long long>(latestHist.sequence),
                    (latestHist.flags & 1u) ? 1 : 0, latestHist.hmd.position[0], latestHist.hmd.position[1],
                    latestHist.hmd.position[2]);
                lastMismatchLogNs = nowNs;
                mismatchCount = 0;
            }
        }
        if (!target.renderPoseValid) {
            LogEvery5s("Base layer matrix is not a rigid transform: render pose taken from tracking");
        }

        D3D11_TEXTURE2D_DESC dd;
        dst->GetDesc(&dd);
        const bool dst10Bit = dd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                              dd.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
        ID3D11RenderTargetView* boundRtv = nullptr;
        int boundBlend = -1;
        bool drewAnyFrame = false;
        int reprojCount = 0;
        for (int eye = 0; eye < 2; eye++) {
            const D3D11_VIEWPORT vp{float(eye * dd.Width / 2), 0, float(dd.Width / 2), float(dd.Height), 0, 1};
            m_ctx->RSSetViewports(1, &vp);
            const vr::HmdMatrix34_t& targetPose =
                (textures[target.targetIdx][eye] != nullptr) ? layers[target.targetIdx][eye].mHmdPose : target.targetPose;
            bool drewAny = false;
            for (size_t i = 0; i < layers.size(); i++) {
                if (!textures[i][eye]) continue;
                float reproj[9];
                bool reprojEnabled = false;
                if (layers.size() > 1 && i != target.targetIdx) {
                    reprojEnabled = rcvr::ComputeLayerReproj(layers[i][eye].mHmdPose, targetPose, reproj);
                    if (reprojEnabled) reprojCount++;
                }
                if (DrawLayer(textures[i][eye].Get(), layers[i][eye].bounds, dst, dst10Bit, drewAny,
                              boundRtv, boundBlend, fovTan[eye], reproj, reprojEnabled)) {
                    drewAny = true;
                    drewAnyFrame = true;
                }
            }
        }
        if (drewAnyFrame) {
            ID3D11ShaderResourceView* nullSrv = nullptr;
            m_ctx->PSSetShaderResources(0, 1, &nullSrv);
            ID3D11RenderTargetView* nullRtv = nullptr;
            m_ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        }
        if (layers.size() > 1 && reprojCount > 0) {
            static int64_t lastReprojLogNs = 0;
            const int64_t nowNs = rcvr::QpcNowNs();
            if (nowNs - lastReprojLogNs > 5'000'000'000LL) {
                lastReprojLogNs = nowNs;
                Log("Multi-layer composite: %zu layers, target layer %zu (base layer pose), %d eyes reprojected",
                    layers.size(), target.targetIdx, reprojCount);
            }
        }
        m_ctx->Flush();
        // Give SteamVR and the streamer their textures back before touching the frame
        // metadata: the guard would also do this at scope end, but that would stretch the time
        // vrcompositor waits for the sync texture across the shared-memory writes and the
        // frame-ready event. Release order is the reverse of acquisition (dst, then sync).
        locks.ReleaseLocks();
        // Checked before the frame is handed over, not on the next Present: a device that died
        // during the composite must not publish the half-written result it produced.
        if (m_device) {
            const HRESULT hr = m_device->GetDeviceRemovedReason();
            if (FAILED(hr)) {
                // Stop here: the composite this frame just drew cannot be trusted, and handing it
                // to the streamer is what turned a TDR into a minute of black frames. NoteDeviceLost
                // arms the bounded rebuild; the guard returns the mutexes (already released above)
                // and the slot.
                NoteDeviceLost(hr);
                return;
            }
        }
        if (!drewAnyFrame) {
            LogEvery5s("Frame dropped: no submitted layer could be drawn");
            return;
        }

        MemoryBarrier();
        wchar_t currentSlotName[64]{};
        CopySharedTextureName(currentSlotName, s->textureNames[slot]);
        MemoryBarrier();
        const LONG genAfterRender = ReadSharedLong(s->configGeneration);
        if (genAfterRender != genBefore || wcscmp(currentSlotName, m_slotNames[slot]) != 0) {
            // The streamer changed the display config or the shared texture under this frame:
            // the composite is for a layout that no longer applies. The guard returns the slot
            // unconditionally now - the previous "only if the generation is unchanged" rule
            // leaked it whenever the bump came without new textures.
            LogEvery5s("Frame dropped: the streamer reconfigured the display mid-frame");
            return;
        }

        // The size the game's eye images come in, for streaming at SteamVR's resolution.
        // Layer 0 is the game; if its left-eye texture is missing, fall back to its right
        // eye and then to the base layer, so a partial layer still reports a size.
        const size_t sizeIdx = (textures[0][0] || textures[0][1]) ? 0 : target.targetIdx;
        const int sizeEye = (sizeIdx < textures.size() && textures[sizeIdx][0]) ? 0 : 1;
        if (sizeIdx < textures.size() && textures[sizeIdx][sizeEye]) {
            D3D11_TEXTURE2D_DESC sd;
            textures[sizeIdx][sizeEye]->GetDesc(&sd);
            const vr::VRTextureBounds_t& b = layers[sizeIdx][sizeEye].bounds;
            s->renderedEyeWidth = LONG(sd.Width * std::fabs(b.uMax - b.uMin) + 0.5f);
            s->renderedEyeHeight = LONG(sd.Height * std::fabs(b.vMax - b.vMin) + 0.5f);
        }
        rcvr::FrameSlot& fs = s->slots[slot];
        fs.frameIndex = ++m_frameIndex;
        // What the headset reprojects against has to be the pose the base layer was actually
        // drawn in, which is the submitted matrix, not the tracking sample that happened to be
        // nearest: see SelectCompositeTargetLayer. targetTracking then only carries the sample's
        // time, and its sequence is 0 unless the sample really explains the layer pose, so
        // LookupTracking falls back to the estimated display time instead of trusting a label
        // we cannot justify.
        fs.trackingSequence = target.targetTracking.sequence;
        fs.headsetTargetNs = target.targetTracking.headsetTargetNs;
        fs.submitPcNs = rcvr::QpcNowNs();
        // Convert the offset SteamVR render pose back into raw headset space so the
        // unmodified headset ATW reprojects against the true physical head pose.
        rcvr::PlayspaceOffset framePs = fallbackPlayspace;
        float framePivot[3] = {fallbackPivot[0], fallbackPivot[1], fallbackPivot[2]};
        if (target.trackingMatched && target.targetTracking.sequence != 0) {
            for (auto it = playspaceHistoryCopy.rbegin(); it != playspaceHistoryCopy.rend(); ++it) {
                if (it->sequence == target.targetTracking.sequence) {
                    framePs = it->playspace;
                    std::memcpy(framePivot, it->pivot, sizeof(framePivot));
                    break;
                }
            }
        }
        rcvr::BridgePose rawRenderPose = target.renderPose;
        rcvr::RemovePlayspaceOffset(rawRenderPose, framePivot, framePs);
        fs.renderPose = rawRenderPose;
        std::memcpy(fs.fovTan, fovTan, sizeof(fs.fovTan));
        s->producerKind = LONG(rcvr::ProducerKind::SteamVR);
        s->producerPid = LONG(GetCurrentProcessId());
        InterlockedExchange64(&s->producerHeartbeatNs, rcvr::QpcNowNs());
        MemoryBarrier();
        if (ReadSharedLong(s->configGeneration) != genBefore) return;  // guard returns the slot
        // Either outcome ends our ownership: on success the streamer owns the slot, on the CAS
        // failure the streamer already reset it (new textures) and this frame is void. Leaving
        // it Writing here was the third leak path - the frame was neither published nor given
        // back.
        locks.DisownSlot();
        if (!bridge->PublishSlot(slot)) {
            LogEvery5s("Frame dropped: the streamer took the frame slot back before we published");
            return;
        }
        m_heldSlot = slot;
        m_heldFrame = fs.frameIndex;
        if (!m_framesPublished++) Log("First frame handed to RinCast Streamer (%ux%u)", dd.Width, dd.Height);
        m_lastPublishNs = rcvr::QpcNowNs();
    }

    // For the tracking thread's report when no picture is getting through.
    struct FrameCounts {
        uint32_t presents, layers, published;
        size_t textureSets;
        int64_t lastPublishNs;
    };
    FrameCounts Counts() {
        std::lock_guard lock(m_layerMutex);
        return {m_presents, m_layersSubmitted, m_framesPublished, m_swapSets.size() / 3, m_lastPublishNs};
    }

    // Paces SteamVR to the headset's refresh rate: block until the next (virtual) vsync. And
    // when the encoder can't keep up with that rate, to the encoder: a frame the streamer
    // hasn't taken yet would only be replaced, and rendering it takes GPU time the encoding
    // needs. Held that way, a frame that is late already goes on without waiting for a vsync.
    void PostPresent(const Throttling_t*) override {
        const int64_t now = rcvr::QpcNowNs();
        const int64_t next = NextVsync(now, m_pacedVsync);
        m_pacedVsync = next;
        const bool waited = WaitForStreamer();
        const int64_t after = rcvr::QpcNowNs();
        if (waited && after >= next) return;
        SleepUntilNs(next, 1'500'000);
    }
    // Until the streamer has taken the frame just presented; false if it didn't need waiting
    // for. A streamer that doesn't take frames (stuck, or not streaming) stops the holding for
    // a few seconds, so SteamVR never stalls on it.
    bool WaitForStreamer() {
        const int slot = std::exchange(m_heldSlot, -1);
        auto& bridge = g_shared->bridge;
        if (slot < 0 || !bridge.Streaming() || rcvr::QpcNowNs() < m_holdOffUntilNs) return false;
        if (!bridge.Untaken(slot, m_heldFrame)) return false;
        if (!bridge.WaitTaken(slot, m_heldFrame, std::max<int64_t>(3 * m_vsyncPeriodNs.load(std::memory_order_acquire), 40'000'000))) {
            m_holdOffUntilNs = rcvr::QpcNowNs() + 3'000'000'000LL;
            LogEvery5s("RinCast Streamer didn't take a frame for several refreshes; not holding SteamVR for it for 3 s");
        }
        return true;
    }

    void GetFrameTiming(vr::DriverDirectMode_FrameTiming* timing) override {
        if (!timing) return;
        timing->m_nNumFramePresents = 1;
        timing->m_nNumMisPresented = 0;
        timing->m_nNumDroppedFrames = 0;
        timing->m_nReprojectionFlags = 0;
    }

    // The first vsync after now, and at least half a period after `last`, the one used before:
    // the streamer moves the epoch a little at a time, and moved later, the vsync just passed
    // comes up again (measured: 160-190 vsync events a second at 120 Hz).
    int64_t NextVsync(int64_t now, int64_t last = 0) const {
        return rcvr::NextVsyncNs(now, VsyncEpochNs(), m_vsyncPeriodNs.load(std::memory_order_acquire), last);
    }

    int64_t VsyncPeriodNs() const { return m_vsyncPeriodNs.load(std::memory_order_acquire); }
    // The streamer moves the vsync so frames reach the headset just before it shows them;
    // without a streamer, the driver keeps time on its own.
    int64_t VsyncEpochNs() const {
        const rcvr::Shared* s = g_shared->bridge.shared();
        const int64_t epoch = s ? ReadSharedInt64(s->vsyncEpochNs) : 0;
        if (epoch && g_shared->bridge.StreamerAlive()) return epoch;
        return m_vsyncEpochNs;
    }

    void Update(const rcvr::TrackingSnapshot& t, bool headsetConnected, double timeOffset,
                const float pivot[3], const rcvr::PlayspaceOffset& playspace) {
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        const bool valid = headsetConnected && (t.flags & 1);
        // The headset already predicted this pose for the moment the frame is shown, and
        // tags each frame with it. SteamVR must render exactly this pose: with velocities
        // it would extrapolate a second time, and the headset would place the image for
        // a different pose than it was rendered with (swimming / zooming while moving).
        (void)timeOffset;
        rcvr::BridgePose hmdPose = t.hmd;
        rcvr::ApplyPlayspaceOffset(hmdPose, pivot, playspace, true);
        const vr::DriverPose_t pose = MakePose(hmdPose, valid, true, 0.0, false);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = pose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(id, pose, sizeof(pose));
    }

    void UpdateBattery(const rcvr::TrackingSnapshot& t, bool connected) {
        m_battery.Update(m_id.load(std::memory_order_acquire), LiveBattery(t, 0, connected));
    }

   private:
    // ---- device-loss detection and bounded rebuild (Round 32) ----
    // Until this existed the driver had no notion of a device going away: InitGraphics() ran
    // once from Activate() and its failure path nulled the device with no retry, so after a TDR
    // every Draw/Flush kept "succeeding" (they have no return value) and the stream kept
    // publishing black frames at full rate for the rest of the session.
    static constexpr int kMaxGraphicsRebuilds = 3;
    static constexpr int64_t kGraphicsRebuildGapNs = 2'000'000'000LL;

    static bool IsDeviceLostHr(HRESULT hr) {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DEVICE_RESET ||
               hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    }

    // Idempotent: the detection logs once, the recovery attempts report their own outcome.
    void NoteDeviceLost(HRESULT hr) {
        if (m_deviceLost) return;
        m_deviceLost = true;
        m_deviceLostHr = hr;
        m_lastRebuildNs = 0;  // first rebuild on the next Present
        Log("Direct3D device was lost (0x%08lX): dropping frames and rebuilding the pipeline",
            static_cast<unsigned long>(hr));
    }

    // False = drop this frame. Runs at the top of Present, on SteamVR's submit thread, and
    // never blocks beyond the rebuild itself (see RecoverGraphics for why the rebuild happens
    // here and not on a worker thread).
    bool GraphicsHealthy() {
        if (m_deviceLost) return RecoverGraphics();
        if (!m_device) return true;  // Present reports that case with its own wording
        // A device that dies while nothing else can fail - views and textures are cached, so a
        // steady frame makes no call with a return value - is only visible through the device
        // itself. GetDeviceRemovedReason() does not wait for the GPU; sampling it once per
        // frame is cheaper than the missed detection it would buy back.
        const HRESULT hr = m_device->GetDeviceRemovedReason();
        if (FAILED(hr) || IsDeviceLostHr(m_lastGraphicsHr)) {
            NoteDeviceLost(FAILED(hr) ? hr : m_lastGraphicsHr);
            m_lastGraphicsHr = S_OK;
            return false;
        }
        // Whatever else failed (a format a view rejected, a handle that closed) was reported
        // where it happened; it is not a reason to rebuild.
        m_lastGraphicsHr = S_OK;
        return true;
    }

    // Releases everything that references the device. The textures SteamVR and the streamer
    // hold are theirs; ours are the swap sets, the opened backbuffers, every cached view, and
    // the slot textures re-opened by name. The cache-dirty flags are set too: a rebuild is the
    // invalidation event m_backbufferCacheDirty never had a producer for.
    void ResetGraphicsState() {
        m_vs.Reset();
        m_ps.Reset();
        m_sampler.Reset();
        m_rectBuffer.Reset();
        m_blend.Reset();
        m_backbuffers.clear();
        m_srcSrvs.clear();
        m_dstRtvs.clear();
        for (auto& t : m_slots) t.Reset();
        for (auto& n : m_slotNames) n[0] = L'\0';
        m_textureGeneration = -1;
        m_ctx.Reset();
        m_backbufferCacheDirty.store(true, std::memory_order_release);
        m_srvCacheDirty.store(true, std::memory_order_release);
        ComPtr<ID3D11Device1> oldDevice;
        std::map<vr::SharedTextureHandle_t, std::shared_ptr<SwapSet>> oldSwapSets;
        {
            // Swap sets are textures of the old device: they can neither be drawn from nor
            // shared any more. SteamVR hands out new ones when its applications create new
            // frame texture sets (see the residual risk in FIX_R32_D_DRIVER_20261222.md).
            std::lock_guard lock(m_layerMutex);
            m_layers.clear();
            oldSwapSets.swap(m_swapSets);
            oldDevice = std::move(m_device);
            m_deviceGen++;
        }
        oldSwapSets.clear();
        oldDevice.Reset();
    }

    // Bounded: one attempt per 2 s, three in total, then the driver stays degraded rather than
    // spending D3D11CreateDevice (tens of ms) on the compositor's submit thread forever. A
    // successful rebuild re-arms the budget. Rebuilding here instead of on a worker keeps every
    // use of the immediate context on the thread that created it, which is what the caches and
    // Present already assume; a worker would need the context fenced.
    bool RecoverGraphics() {
        if (m_rebuildAttempts >= kMaxGraphicsRebuilds) {
            LogEvery5s("Frame dropped: the graphics device is gone and the rebuild gave up "
                       "(restart SteamVR or re-add the headset)");
            return false;
        }
        const int64_t now = rcvr::QpcNowNs();
        if (now - m_lastRebuildNs < kGraphicsRebuildGapNs) return false;
        m_lastRebuildNs = now;
        m_rebuildAttempts++;
        ResetGraphicsState();
        if (!InitGraphics()) {
            Log("Graphics rebuild %d of %d failed (device lost 0x%08lX)", m_rebuildAttempts, kMaxGraphicsRebuilds,
                static_cast<unsigned long>(m_deviceLostHr));
            return false;
        }
        Log("Rebuilt the graphics pipeline after the device was lost (0x%08lX); frames resume, "
            "applications that keep their old frame textures need a new texture set",
            static_cast<unsigned long>(m_deviceLostHr));
        m_deviceLost = false;
        m_deviceLostHr = S_OK;
        m_lastGraphicsHr = S_OK;
        m_rebuildAttempts = 0;
        // SteamVR picked the compositor GPU from the LUID published in Activate(). A rebuild
        // that lands on a different adapter has to republish it, or the compositor keeps
        // submitting to a GPU that no longer owns these textures.
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id != vr::k_unTrackedDeviceIndexInvalid) {
            if (auto* props = vr::VRProperties()) {
                const LUID activeLuid = (m_actualLuid.LowPart || m_actualLuid.HighPart) ? m_actualLuid : m_cfg.adapterLuid;
                const uint64_t luid = (uint64_t(uint32_t(activeLuid.HighPart)) << 32) | activeLuid.LowPart;
                if (luid) {
                    props->SetUint64Property(props->TrackedDeviceToPropertyContainer(id),
                                             vr::Prop_GraphicsAdapterLuid_Uint64, luid);
                }
            }
        }
        return true;
    }

    bool InitGraphics() {
        auto fail = [&](const char* what, HRESULT hr = S_OK) {
            if (FAILED(hr))
                Log("%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
            else
                Log("%s failed", what);
            // One cleanup path for a half-built pipeline, shared with the device-lost rebuild:
            // a failure after some views were cached used to leave those references behind.
            ResetGraphicsState();
            if (IsDeviceLostHr(hr)) NoteDeviceLost(hr);
            return false;
        };
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            for (UINT i = 0;; i++) {
                ComPtr<IDXGIAdapter1> candidate;
                if (FAILED(factory->EnumAdapters1(i, &candidate)) || !candidate) break;
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(candidate->GetDesc1(&d)) && d.AdapterLuid.LowPart == m_cfg.adapterLuid.LowPart &&
                    d.AdapterLuid.HighPart == m_cfg.adapterLuid.HighPart) {
                    adapter = std::move(candidate);
                    break;
                }
            }
        }
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11Device1> device1;
        ComPtr<ID3D11DeviceContext> ctx;
        HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &device, nullptr,
                                       &ctx);
        if (FAILED(hr)) return fail("D3D11CreateDevice", hr);
        hr = device.As(&device1);
        if (FAILED(hr) || !device1) return fail("QueryInterface(ID3D11Device1)", hr);
        // The copy of each frame for RinCast Streamer queues behind the game's own GPU work
        // otherwise: with a busy GPU it waits most of a frame, and the stream loses frames.
        // A relative priority, within this process's class: no privilege needed.
        ComPtr<IDXGIDevice> dxgi;
        if (SUCCEEDED(device.As(&dxgi))) {
            ComPtr<IDXGIAdapter> actualAdapter;
            DXGI_ADAPTER_DESC actualDesc{};
            if (SUCCEEDED(dxgi->GetAdapter(&actualAdapter)) && SUCCEEDED(actualAdapter->GetDesc(&actualDesc))) {
                m_actualLuid = actualDesc.AdapterLuid;
                Log("InitGraphics adapter: actual LUID=%08lx:%08lx, requested LUID=%08lx:%08lx",
                    static_cast<unsigned long>(m_actualLuid.HighPart), static_cast<unsigned long>(m_actualLuid.LowPart),
                    static_cast<unsigned long>(m_cfg.adapterLuid.HighPart),
                    static_cast<unsigned long>(m_cfg.adapterLuid.LowPart));
            }
            const HRESULT prioHr = dxgi->SetGPUThreadPriority(7);
            Log("GPU priority for the frame copy: %s", SUCCEEDED(prioHr) ? "raised" : "unchanged (refused)");
        }
        ComPtr<ID3DBlob> vs, ps, err;
        D3DCompile(kBlitShader, strlen(kBlitShader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, &err);
        D3DCompile(kBlitShader, strlen(kBlitShader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, &err);
        if (!vs || !ps) return fail("Shader compile");
        ComPtr<ID3D11VertexShader> vShader;
        ComPtr<ID3D11PixelShader> pShader;
        ComPtr<ID3D11SamplerState> sampler;
        ComPtr<ID3D11Buffer> rectBuffer;
        ComPtr<ID3D11BlendState> blend;
        hr = device1->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vShader);
        if (FAILED(hr) || !vShader) return fail("CreateVertexShader", hr);
        hr = device1->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pShader);
        if (FAILED(hr) || !pShader) return fail("CreatePixelShader", hr);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        hr = device1->CreateSamplerState(&sd, &sampler);
        if (FAILED(hr) || !sampler) return fail("CreateSamplerState", hr);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(rcvr::LayerConstants);
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = device1->CreateBuffer(&bd, nullptr, &rectBuffer);
        if (FAILED(hr) || !rectBuffer) return fail("CreateBuffer", hr);
        D3D11_BLEND_DESC bl{};
        auto& rt = bl.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        hr = device1->CreateBlendState(&bl, &blend);
        if (FAILED(hr) || !blend) return fail("CreateBlendState", hr);

        // Bind pipeline state that never varies across layers on this dedicated context.
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vShader.Get(), nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, rectBuffer.GetAddressOf());
        ctx->PSSetShader(pShader.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, rectBuffer.GetAddressOf());
        ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
        ctx->RSSetState(nullptr);

        m_ctx = std::move(ctx);
        m_vs = std::move(vShader);
        m_ps = std::move(pShader);
        m_sampler = std::move(sampler);
        m_rectBuffer = std::move(rectBuffer);
        m_blend = std::move(blend);
        {
            std::lock_guard lock(m_layerMutex);
            m_device = std::move(device1);
            m_deviceGen++;
        }
        return true;
    }

    ComPtr<ID3D11Texture2D> OpenBackbuffer(vr::SharedTextureHandle_t handle) {
        if (m_backbufferCacheDirty.exchange(false, std::memory_order_acquire)) m_backbuffers.clear();
        if (auto it = m_backbuffers.find(handle); it != m_backbuffers.end()) return it->second;
        if (m_backbuffers.size() > 8) m_backbuffers.clear();
        ComPtr<ID3D11Texture2D> tex;
        const HRESULT hr = m_device->OpenSharedResource(reinterpret_cast<HANDLE>(handle), IID_PPV_ARGS(&tex));
        if (FAILED(hr)) {
            // Rate limited: this is on the per-frame path, and the old unconditional Log wrote
            // one line per presented frame.
            m_lastGraphicsHr = hr;  // a removed device fails here as well
            LogEvery5s("OpenSharedResource(backbuffer) failed");
            return nullptr;
        }
        m_backbuffers[handle] = tex;
        return tex;
    }

    ID3D11Texture2D* SlotTexture(int slot, LONG expectedGen) {
        rcvr::Shared* s = g_shared->bridge.shared();
        if (!s || slot < 0 || slot >= rcvr::kFrameSlots) return nullptr;
        const LONG gen = ReadSharedLong(s->configGeneration);
        MemoryBarrier();
        auto resetSlots = [&](LONG newGen) {
            for (auto& t : m_slots) t.Reset();
            for (auto& n : m_slotNames) n[0] = L'\0';
            m_dstRtvs.clear();
            m_textureGeneration = newGen;
        };
        if (gen != expectedGen) {
            resetSlots(gen);
            return nullptr;
        }
        wchar_t name[64]{};
        CopySharedTextureName(name, s->textureNames[slot]);
        MemoryBarrier();
        if (ReadSharedLong(s->configGeneration) != expectedGen) return nullptr;
        auto eraseSlotRtvs = [&](ID3D11Texture2D* tex) {
            if (!tex) return;
            for (auto it = m_dstRtvs.begin(); it != m_dstRtvs.end();) {
                if (it->first.first == tex)
                    it = m_dstRtvs.erase(it);
                else
                    ++it;
            }
        };
        if (name[0] == L'\0') {
            eraseSlotRtvs(m_slots[slot].Get());
            m_slots[slot].Reset();
            m_slotNames[slot][0] = L'\0';
            return nullptr;
        }
        if (m_textureGeneration != expectedGen || wcscmp(m_slotNames[slot], name) != 0 || !m_slots[slot]) {
            if (m_textureGeneration != expectedGen) resetSlots(expectedGen);
            eraseSlotRtvs(m_slots[slot].Get());
            m_slots[slot].Reset();
            m_slotNames[slot][0] = L'\0';
            ComPtr<ID3D11Texture2D> opened;
            const HRESULT openHr = m_device->OpenSharedResourceByName(
                name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&opened));
            if (FAILED(openHr)) {
                m_lastGraphicsHr = openHr;
                LogEvery5s("OpenSharedResourceByName failed");
                return nullptr;
            }
            MemoryBarrier();
            wchar_t verifyName[64]{};
            CopySharedTextureName(verifyName, s->textureNames[slot]);
            MemoryBarrier();
            if (ReadSharedLong(s->configGeneration) != expectedGen || wcscmp(verifyName, name) != 0) return nullptr;
            m_slots[slot] = std::move(opened);
            CopySharedTextureName(m_slotNames[slot], name);
        }
        return m_slots[slot].Get();
    }

    // Draws one eye of a layer into its half of the bridge slot. The first layer (the
    // game) covers the eye; later ones (overlays) are blended over it. Views are chosen so
    // the stored values pass through unchanged: an sRGB texture is decoded on sampling
    // and encoded again on writing, plain 8/10-bit ones are copied as they are, and float
    // (linear) ones are encoded to sRGB.
    bool DrawLayer(ID3D11Texture2D* src, const vr::VRTextureBounds_t& b, ID3D11Texture2D* dst, bool dst10Bit,
                   bool blend, ID3D11RenderTargetView*& boundRtv, int& boundBlend, const float fovTan[4] = nullptr,
                   const float reproj[9] = nullptr, bool reprojEnabled = false) {
        D3D11_TEXTURE2D_DESC sdesc;
        src->GetDesc(&sdesc);
        if (sdesc.SampleDesc.Count > 1) return false;  // SteamVR resolves before handing layers over
        DXGI_FORMAT srvFormat = sdesc.Format;
        bool srgbOut = false;
        switch (sdesc.Format) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: srvFormat = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS: srvFormat = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS: srvFormat = DXGI_FORMAT_R10G10B10A2_UNORM; break;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS: srvFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; srgbOut = true; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
            case DXGI_FORMAT_R11G11B10_FLOAT:
            case DXGI_FORMAT_R32G32B32A32_FLOAT: srgbOut = true; break;
            default: break;
        }
        if (m_srvCacheDirty.exchange(false, std::memory_order_acquire)) m_srcSrvs.clear();
        ComPtr<ID3D11ShaderResourceView> srv;
        if (auto it = m_srcSrvs.find(src); it != m_srcSrvs.end() && it->second.first == srvFormat) {
            srv = it->second.second;
        } else {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format = srvFormat;
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            if (const HRESULT hr = m_device->CreateShaderResourceView(src, &srvd, &srv); FAILED(hr)) {
                m_lastGraphicsHr = hr;  // a device that is gone fails every view creation
                return false;
            }
            if (m_srcSrvs.size() >= 64) m_srcSrvs.clear();
            m_srcSrvs[src] = {srvFormat, srv};
        }
        const DXGI_FORMAT rtvFormat = dst10Bit ? DXGI_FORMAT_R10G10B10A2_UNORM
                                               : (srgbOut ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
        ComPtr<ID3D11RenderTargetView> rtv;
        const std::pair<ID3D11Texture2D*, DXGI_FORMAT> rtvKey{dst, rtvFormat};
        if (auto it = m_dstRtvs.find(rtvKey); it != m_dstRtvs.end()) {
            rtv = it->second;
        } else {
            D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
            rtvd.Format = rtvFormat;
            rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (const HRESULT rtvHr = m_device->CreateRenderTargetView(dst, &rtvd, &rtv); FAILED(rtvHr)) {
                m_lastGraphicsHr = rtvHr;  // same reason as the SRV above
                return false;
            }
            if (m_dstRtvs.size() >= 16) m_dstRtvs.clear();
            m_dstRtvs[rtvKey] = rtv;
        }
        rcvr::LayerConstants lc{};
        lc.rect[0] = b.uMin;
        lc.rect[1] = b.vMin;
        lc.rect[2] = b.uMax;
        lc.rect[3] = b.vMax;
        if (fovTan) {
            std::memcpy(lc.fov, fovTan, sizeof(float) * 4);
        }
        if (reproj && reprojEnabled) {
            lc.reproj0[0] = reproj[0];
            lc.reproj0[1] = reproj[1];
            lc.reproj0[2] = reproj[2];
            lc.reproj0[3] = 1.0f;

            lc.reproj1[0] = reproj[3];
            lc.reproj1[1] = reproj[4];
            lc.reproj1[2] = reproj[5];
            lc.reproj1[3] = blend ? 1.0f : 0.0f;

            lc.reproj2[0] = reproj[6];
            lc.reproj2[1] = reproj[7];
            lc.reproj2[2] = reproj[8];
            lc.reproj2[3] = (dst10Bit && srgbOut) ? 1.0f : 0.0f;
        } else {
            lc.reproj0[0] = 1.0f;
            lc.reproj0[1] = 0.0f;
            lc.reproj0[2] = 0.0f;
            lc.reproj0[3] = 0.0f;

            lc.reproj1[0] = 0.0f;
            lc.reproj1[1] = 1.0f;
            lc.reproj1[2] = 0.0f;
            lc.reproj1[3] = blend ? 1.0f : 0.0f;

            lc.reproj2[0] = 0.0f;
            lc.reproj2[1] = 0.0f;
            lc.reproj2[2] = 1.0f;
            lc.reproj2[3] = (dst10Bit && srgbOut) ? 1.0f : 0.0f;
        }
        m_ctx->UpdateSubresource(m_rectBuffer.Get(), 0, nullptr, &lc, 0, 0);
        if (rtv.Get() != boundRtv) {
            m_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            boundRtv = rtv.Get();
        }
        const int wantBlend = blend ? 1 : 0;
        if (wantBlend != boundBlend) {
            m_ctx->OMSetBlendState(blend ? m_blend.Get() : nullptr, nullptr, 0xFFFFFFFF);
            boundBlend = wantBlend;
        }
        m_ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
        m_ctx->Draw(3, 0);
        return true;
    }

    // Caller holds m_layerMutex.
    ComPtr<ID3D11Texture2D> FindSwapTexture(vr::SharedTextureHandle_t handle) {
        auto it = m_swapSets.find(handle);
        if (it == m_swapSets.end()) return nullptr;
        for (int i = 0; i < 3; i++)
            if (it->second->handles[i] == handle) return it->second->tex[i];
        return nullptr;
    }

    rcvr::DisplayConfig m_cfg;
    std::mutex m_cfgMutex;  // fov / ipd / refresh can change live (ApplyLiveConfig)
    std::string m_serial;
    BatteryProperties m_battery;
    bool m_touchCompatibility = false;
    std::atomic<uint32_t> m_id{vr::k_unTrackedDeviceIndexInvalid};
    mutable std::mutex m_poseMutex;
    vr::DriverPose_t m_lastPose{};
    std::atomic<int64_t> m_vsyncPeriodNs;
    int64_t m_vsyncEpochNs;
    uint64_t m_frameIndex = 0;
    // The frame Present just handed over, for PostPresent to wait on (see WaitForStreamer).
    int m_heldSlot = -1;
    uint64_t m_heldFrame = 0;
    int64_t m_holdOffUntilNs = 0;
    int64_t m_pacedVsync = 0;  // the vsync PostPresent last held SteamVR to

    LUID m_actualLuid{};
    ComPtr<ID3D11Device1> m_device;
    uint64_t m_deviceGen = 0;
    ComPtr<ID3D11DeviceContext> m_ctx;
    // Device-loss state (all touched only from SteamVR's submit thread, like the caches below).
    bool m_deviceLost = false;
    HRESULT m_deviceLostHr = S_OK;
    HRESULT m_lastGraphicsHr = S_OK;  // last failed D3D11 call that had no other outlet
    int64_t m_lastRebuildNs = 0;
    int m_rebuildAttempts = 0;
    bool m_syncMutexMissingLogged = false;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps;
    ComPtr<ID3D11SamplerState> m_sampler;
    std::map<vr::SharedTextureHandle_t, ComPtr<ID3D11Texture2D>> m_backbuffers;
    std::atomic<bool> m_backbufferCacheDirty{false};
    std::map<ID3D11Texture2D*, std::pair<DXGI_FORMAT, ComPtr<ID3D11ShaderResourceView>>> m_srcSrvs;
    std::atomic<bool> m_srvCacheDirty{false};
    std::map<std::pair<ID3D11Texture2D*, DXGI_FORMAT>, ComPtr<ID3D11RenderTargetView>> m_dstRtvs;
    ComPtr<ID3D11Texture2D> m_slots[rcvr::kFrameSlots];
    wchar_t m_slotNames[rcvr::kFrameSlots][64]{};
    LONG m_textureGeneration = -1;

    struct SwapSet {
        uint32_t pid = 0;
        ComPtr<ID3D11Texture2D> tex[3];
        vr::SharedTextureHandle_t handles[3]{};
        uint32_t next = 0;
    };
    std::mutex m_layerMutex;  // swap sets and layers (SteamVR calls from its own threads)
    std::map<vr::SharedTextureHandle_t, std::shared_ptr<SwapSet>> m_swapSets;
    std::vector<std::array<SubmitLayerPerEye_t, 2>> m_layers;
    std::atomic<uint32_t> m_presents{0}, m_layersSubmitted{0}, m_framesPublished{0};
    std::atomic<int64_t> m_lastPublishNs{0};
    ComPtr<ID3D11Buffer> m_rectBuffer;
    ComPtr<ID3D11BlendState> m_blend;
    int m_poseMismatchLogs = 0;
};

// ---------------------------------------------------------------------------
// Body trackers: Vive trackers to SteamVR, so games that support full body tracking
// find them. Added the first time the headset sends that joint.
// ---------------------------------------------------------------------------
struct TrackerInfo {
    const char* name;
    const char* controllerType;
    const char* role;
};
// Same order as rc::BodyTracker.
const TrackerInfo kTrackers[rcvr::kBodyTrackers] = {
    {"Waist", "vive_tracker_waist", "TrackerRole_Waist"},
    {"Chest", "vive_tracker_chest", "TrackerRole_Chest"},
    {"LeftFoot", "vive_tracker_left_foot", "TrackerRole_LeftFoot"},
    {"RightFoot", "vive_tracker_right_foot", "TrackerRole_RightFoot"},
    {"LeftKnee", "vive_tracker_left_knee", "TrackerRole_LeftKnee"},
    {"RightKnee", "vive_tracker_right_knee", "TrackerRole_RightKnee"},
    {"LeftElbow", "vive_tracker_left_elbow", "TrackerRole_LeftElbow"},
    {"RightElbow", "vive_tracker_right_elbow", "TrackerRole_RightElbow"},
    {"LeftShoulder", "vive_tracker_left_shoulder", "TrackerRole_LeftShoulder"},
    {"RightShoulder", "vive_tracker_right_shoulder", "TrackerRole_RightShoulder"},
};

class BodyTrackerDevice : public vr::ITrackedDeviceServerDriver {
   public:
    BodyTrackerDevice(const std::string& hmdSerial, const TrackerInfo& info)
        : m_serial(hmdSerial + "_Tracker_" + info.name), m_info(info) {}

    const std::string& Serial() const { return m_serial; }

    vr::EVRInitError Activate(uint32_t id) override {
        auto* props = vr::VRProperties();
        const auto c = props->TrackedDeviceToPropertyContainer(id);
        const std::string registered = "htc/vive_tracker" + m_serial;
        props->SetStringProperty(c, vr::Prop_TrackingSystemName_String, "oculus");
        props->SetStringProperty(c, vr::Prop_ManufacturerName_String, "HTC");
        props->SetStringProperty(c, vr::Prop_ModelNumber_String, "Vive Tracker Pro MV");
        props->SetStringProperty(c, vr::Prop_SerialNumber_String, m_serial.c_str());
        props->SetStringProperty(c, vr::Prop_RegisteredDeviceType_String, registered.c_str());
        props->SetStringProperty(c, vr::Prop_ResourceRoot_String, "htc");
        props->SetStringProperty(c, vr::Prop_RenderModelName_String, "{htc}vr_tracker_vive_1_0");
        props->SetStringProperty(c, vr::Prop_ControllerType_String, m_info.controllerType);
        props->SetStringProperty(c, vr::Prop_InputProfilePath_String, "{htc}/input/vive_tracker_profile.json");
        props->SetInt32Property(c, vr::Prop_ControllerRoleHint_Int32, vr::TrackedControllerRole_OptOut);
        props->SetInt32Property(c, vr::Prop_DeviceClass_Int32, vr::TrackedDeviceClass_GenericTracker);
        props->SetUint64Property(c, vr::Prop_CurrentUniverseId_Uint64, kUniverseId);
        props->SetBoolProperty(c, vr::Prop_WillDriftInYaw_Bool, false);
        props->SetBoolProperty(c, vr::Prop_DeviceProvidesBatteryStatus_Bool, false);
        // SteamVR's "Manage Trackers" setting: what the tracker is worn on.
        vr::VRSettings()->SetString("trackers", ("/devices/" + registered).c_str(), m_info.role);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = MakePose(rcvr::BridgePose{}, false, false, 0.0, false);
        }
        m_id.store(id, std::memory_order_release);
        return vr::VRInitError_None;
    }

    void Deactivate() override { m_id.store(vr::k_unTrackedDeviceIndexInvalid, std::memory_order_release); }
    void EnterStandby() override {}
    void* GetComponent(const char*) override { return nullptr; }
    void DebugRequest(const char*, char* response, uint32_t size) override {
        if (size) response[0] = 0;
    }
    vr::DriverPose_t GetPose() override {
        std::lock_guard lock(m_poseMutex);
        return m_lastPose;
    }

    void Update(const rcvr::BridgePose& pose, bool valid, const float pivot[3],
                const rcvr::PlayspaceOffset& playspace) {
        const uint32_t id = m_id.load(std::memory_order_acquire);
        if (id == vr::k_unTrackedDeviceIndexInvalid) return;
        rcvr::BridgePose trackerPose = pose;
        rcvr::ApplyPlayspaceOffset(trackerPose, pivot, playspace, true);
        const vr::DriverPose_t nextPose = MakePose(trackerPose, valid, valid, 0.0, false);
        {
            std::lock_guard lock(m_poseMutex);
            m_lastPose = nextPose;
        }
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(id, nextPose, sizeof(nextPose));
    }

   private:
    std::string m_serial;
    TrackerInfo m_info;
    std::atomic<uint32_t> m_id{vr::k_unTrackedDeviceIndexInvalid};
    mutable std::mutex m_poseMutex;
    vr::DriverPose_t m_lastPose{};
};

// ---------------------------------------------------------------------------
// Provider
// ---------------------------------------------------------------------------
class Provider : public vr::IServerTrackedDeviceProvider {
   public:
    vr::EVRInitError Init(vr::IVRDriverContext* context) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(context);
        g_shared = new Shared();
        timeBeginPeriod(1);
        Log("RinCast driver loaded");
        TryAddDevices();
        m_running.store(true, std::memory_order_release);
        m_thread = std::thread([this] { TrackingLoop(); });
        return vr::VRInitError_None;
    }

    void Cleanup() override {
        m_devicesReady.store(false, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        if (m_thread.joinable()) m_thread.join();
        {
            std::lock_guard deviceLock(m_deviceMutex);
            m_hmd.reset();
            m_controllers[0].reset();
            m_controllers[1].reset();
            m_hands[0].reset();
            m_hands[1].reset();
            for (auto& t : m_trackers) t.reset();
        }
        for (int i = 0; i < rcvr::kBodyTrackers; i++) {
            m_trackerAdded[i].store(false, std::memory_order_release);
            m_trackerWasValid[i] = false;
        }
        for (int i = 0; i < 2; i++) {
            m_controllerEverConnected[i] = false;
            m_handModeActive[i] = false;
            m_handCandidateSinceNs[i] = 0;
        }
        m_lastAttemptNs = 0;
        delete g_shared;
        g_shared = nullptr;
        timeEndPeriod(1);
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char* const* GetInterfaceVersions() override { return vr::k_InterfaceVersions; }

    void RunFrame() override {
        TryAddDevices();
        AddBodyTrackers();
        // Haptics from games -> headset.
        vr::VREvent_t ev;
        while (vr::VRServerDriverHost()->PollNextEvent(&ev, sizeof(ev))) {
            if (ev.eventType == vr::VREvent_Input_HapticVibration) {
                const auto& h = ev.data.hapticVibration;
                std::lock_guard deviceLock(m_deviceMutex);
                for (int i = 0; i < 2; i++) {
                    if (m_controllers[i] && h.componentHandle == m_controllers[i]->HapticHandle())
                        g_shared->bridge.PushHaptic(uint32_t(i), h.fDurationSeconds, h.fFrequency, h.fAmplitude);
                    else if (m_hands[i] && h.componentHandle == m_hands[i]->HapticHandle())
                        g_shared->bridge.PushHaptic(uint32_t(i), h.fDurationSeconds, h.fFrequency, h.fAmplitude);
                }
            }
        }
    }

    bool ShouldBlockStandbyMode() override {
        const rcvr::Shared* s = g_shared ? g_shared->bridge.shared() : nullptr;
        return s && s->headsetConnected != 0 && g_shared->bridge.StreamerAlive();
    }
    void EnterStandby() override {
        const rcvr::Shared* s = g_shared ? g_shared->bridge.shared() : nullptr;
        Log("Provider entered SteamVR standby (headsetConnected=%d, streamerAlive=%d)",
            (s && s->headsetConnected != 0) ? 1 : 0, (g_shared && g_shared->bridge.StreamerAlive()) ? 1 : 0);
    }
    void LeaveStandby() override {
        const rcvr::Shared* s = g_shared ? g_shared->bridge.shared() : nullptr;
        Log("Provider left SteamVR standby (headsetConnected=%d, streamerAlive=%d)",
            (s && s->headsetConnected != 0) ? 1 : 0, (g_shared && g_shared->bridge.StreamerAlive()) ? 1 : 0);
    }

   private:
    // Adds the HMD once the streamer has a valid headset configuration, then each controller and
    // tracked hand as a live sample for it arrives (official main): which controller model and
    // input profile a controller gets is whatever profile the headset reports at that moment.
    void TryAddDevices() {
        std::lock_guard deviceLock(m_deviceMutex);
        // Retry opening the bridge at most twice a second.
        const int64_t now = rcvr::QpcNowNs();
        if (now - m_lastAttemptNs < 500'000'000LL) return;
        m_lastAttemptNs = now;
        if (!g_shared->bridge.Open()) return;
        rcvr::Shared* s = g_shared->bridge.shared();
        const LONG gen = ReadSharedLong(s->configGeneration);
        MemoryBarrier();
        rcvr::DisplayConfig config = s->config;
        MemoryBarrier();
        config.headsetModel[sizeof(config.headsetModel) - 1] = '\0';
        config.headsetSerial[sizeof(config.headsetSerial) - 1] = '\0';
        if (ReadSharedLong(s->configGeneration) != gen ||
            !rcvr::IsValidLiveDisplayConfig(config.eyeWidth, config.eyeHeight, config.refreshRate, config.ipd,
                                            &config.fovTan[0][0])) {
            return;  // never saw a valid headset configuration yet
        }
        if (!m_hmd) {
            m_hmd = std::make_unique<Hmd>(config);
            vr::VRServerDriverHost()->TrackedDeviceAdded(m_hmd->Serial().c_str(), vr::TrackedDeviceClass_HMD, m_hmd.get());
            m_devicesReady.store(true, std::memory_order_release);
            Log("Added HMD %s, rendering %ux%u per eye @ %.0f Hz", NamesFor(config.headsetModel).hmd.c_str(), m_hmd->RenderWidth(),
                m_hmd->RenderHeight(), config.refreshRate);
        }
        config.touchControllers = m_hmd->TouchCompatibility();
        rcvr::TrackingSnapshot tracking{};
        const bool live = s->headsetConnected != 0 && g_shared->bridge.StreamerAlive() && rcvr::ReadTracking(s, tracking);
        for (int i = 0; i < 2; i++) {
            if (!m_controllers[i] && live && HasLiveInputSample(tracking, i, false, now)) {
                const auto names = ControllerNamesFor(config.headsetModel, config.controllerProfiles[i], config.touchControllers != 0);
                if (names) {
                    const auto serial = m_hmd->Serial() + (i == 0 ? "_Controller_Left" : "_Controller_Right");
                    auto controller = std::make_unique<Controller>(i, serial, *names);
                    if (!controller->PrepareResources()) continue;
                    m_controllers[i] = std::move(controller);
                    if (!vr::VRServerDriverHost()->TrackedDeviceAdded(serial.c_str(), vr::TrackedDeviceClass_Controller,
                                                                      m_controllers[i].get())) {
                        m_controllers[i].reset();
                        continue;
                    }
                    Log("Added %s controller from headset profile %s%s", i == 0 ? "left" : "right", config.controllerProfiles[i],
                        config.touchControllers ? " (Touch compatibility)" : "");
                }
            }
            rcvr::HandSnapshot bones{};
            if (m_hands[i] || !live || !HasLiveInputSample(tracking, i, true, now) || !rcvr::ReadHand(s, i, bones) ||
                bones.receivedPcNs <= 0 || now < bones.receivedPcNs || now - bones.receivedPcNs >= 200'000'000LL)
                continue;
            const std::string hand = m_hmd->Serial() + (i == 0 ? "_Hand_Left" : "_Hand_Right");
            m_hands[i] = std::make_unique<HandDevice>(i, hand);
            vr::VRServerDriverHost()->TrackedDeviceAdded(hand.c_str(), vr::TrackedDeviceClass_Controller, m_hands[i].get());
            Log("Added tracked %s hand after receiving live tracking and skeleton", i == 0 ? "left" : "right");
        }
        strncpy_s(s->applicationName, "SteamVR", _TRUNCATE);
    }

    void AddBodyTrackers() {
        std::lock_guard deviceLock(m_deviceMutex);
        rcvr::Shared* s = g_shared->bridge.shared();
        rcvr::BodySnapshot b;
        if (!m_hmd || !s || !rcvr::ReadBody(s, b)) return;
        for (int i = 0; i < rcvr::kBodyTrackers; i++) {
            if (m_trackerAdded[i].load(std::memory_order_acquire) || !(b.validMask & (1u << i))) continue;
            m_trackers[i] = std::make_unique<BodyTrackerDevice>(m_hmd->Serial(), kTrackers[i]);
            vr::VRServerDriverHost()->TrackedDeviceAdded(m_trackers[i]->Serial().c_str(), vr::TrackedDeviceClass_GenericTracker,
                                                         m_trackers[i].get());
            m_trackerAdded[i].store(true, std::memory_order_release);  // the tracking thread may use it from here on
            Log("Added body tracker %s", kTrackers[i].name);
        }
    }

    void UpdateBodyTrackers(const rcvr::Shared* s, bool connected, const float pivot[3],
                            const rcvr::PlayspaceOffset& playspace) {
        std::lock_guard deviceLock(m_deviceMutex);
        rcvr::BodySnapshot b;
        if (!rcvr::ReadBody(s, b)) return;
        // Turned off on the headset, or the headset left VR: the trackers go offline.
        const bool fresh = connected && rcvr::QpcNowNs() - b.receivedPcNs < 500'000'000LL;
        for (int i = 0; i < rcvr::kBodyTrackers; i++) {
            if (!m_trackerAdded[i].load(std::memory_order_acquire)) continue;
            const bool valid = fresh && (b.validMask & (1u << i));
            if (valid || m_trackerWasValid[i]) m_trackers[i]->Update(b.poses[i], valid, pivot, playspace);
            m_trackerWasValid[i] = valid;
        }
    }

    // Pushes poses once per (virtual) vsync, right before SteamVR starts a frame,
    // and remembers which sample that frame will be rendered with.
    void TrackingLoop() {
        int64_t lastPushed = 0, lastVsync = 0;
        // When the newest sample arrived and whether the stall release has already run: the
        // streamer can stay alive while its tracking flow dries up, and then neither the
        // new-sample branch nor the disconnected branch below ever fires again.
        int64_t lastSampleNs = 0;
        bool stallReleased = false;
        LONG configGeneration = -1;
        rcvr::DisplayConfig config{};  // the streamer's display/controller config, as last read
        rcvr::TrackingSnapshot previous{};
        rcvr::PlayspaceLatch playspaceLatch{};
        rcvr::PlayspaceOffset prevPlayspace{};
        float lastRawHmdPos[3]{0.f, 0.f, 0.f};
        int jumpLogs = 0;
        int64_t lastFrameReportNs = rcvr::QpcNowNs();
        int64_t lastPoseReportNs = lastFrameReportNs;
        double poseWaitMs = 0, poseWaitMaxMs = 0;
        int poseWaits = 0, poseRepeats = 0;
        while (m_running.load(std::memory_order_acquire)) {
            // The HMD is created on SteamVR's own thread (TryAddDevices); it is never replaced
            // until Cleanup, which joins this thread first.
            Hmd* hmd = nullptr;
            {
                std::lock_guard deviceLock(m_deviceMutex);
                hmd = m_hmd.get();
            }
            if (!m_devicesReady.load(std::memory_order_acquire) || !hmd || !g_shared->bridge.shared()) {
                Sleep(50);
                continue;
            }
            rcvr::Shared* s = g_shared->bridge.shared();
            if (const LONG gen = ReadSharedLong(s->configGeneration); gen != configGeneration) {
                MemoryBarrier();
                rcvr::DisplayConfig fresh = s->config;
                MemoryBarrier();
                fresh.headsetModel[sizeof(fresh.headsetModel) - 1] = '\0';
                fresh.headsetSerial[sizeof(fresh.headsetSerial) - 1] = '\0';
                if (ReadSharedLong(s->configGeneration) == gen &&
                    rcvr::IsValidLiveDisplayConfig(fresh.eyeWidth, fresh.eyeHeight, fresh.refreshRate, fresh.ipd,
                                                   &fresh.fovTan[0][0])) {
                    fresh.touchControllers = hmd->TouchCompatibility();
                    if (configGeneration != -1) hmd->ApplyLiveConfig(fresh);
                    config = fresh;
                    configGeneration = gen;
                }
            }
            const int64_t period = hmd->VsyncPeriodNs();
            const int64_t now = rcvr::QpcNowNs();
            const int64_t nextVsync = hmd->NextVsync(now, lastVsync);
            lastVsync = nextVsync;
            // Wake ~1 ms before vsync so the pose is in place when the compositor samples it.
            const int64_t wake = nextVsync - 1'000'000;
            SleepUntilNs(wake, 2'000'000, &m_running);
            if (!m_running.load(std::memory_order_acquire)) break;

            rcvr::TrackingSnapshot t;
            const bool have = rcvr::ReadTracking(s, t);
            const bool streamerAlive = g_shared->bridge.StreamerAlive();
            const bool connected = s->headsetConnected != 0 && streamerAlive;
            rcvr::PlayspaceOffset sampledPlayspace{};
            const bool readPsOk = streamerAlive && rcvr::ReadPlayspace(s, sampledPlayspace);
            const rcvr::PlayspaceOffset playspace = playspaceLatch.Update(streamerAlive, readPsOk, sampledPlayspace);
            const bool playspaceMoving = !rcvr::PlayspaceOffsetNearEqual(playspace, prevPlayspace);
            prevPlayspace = playspace;
            if (have && (t.flags & 1u)) {
                lastRawHmdPos[0] = t.hmd.position[0];
                lastRawHmdPos[1] = t.hmd.position[1];
                lastRawHmdPos[2] = t.hmd.position[2];
            }
            if (connected && have && t.sequence == uint64_t(lastPushed)) poseRepeats++;
            if (have && t.sequence != uint64_t(lastPushed)) {
                lastPushed = int64_t(t.sequence);
                lastSampleNs = rcvr::QpcNowNs();
                stallReleased = false;
                // How long this sample waited here for the vsync: time the headset could have
                // sampled later by, had it known when SteamVR takes it.
                const double waitedMs = double(rcvr::QpcNowNs() - t.receivedPcNs) / 1e6;
                if (waitedMs >= 0 && waitedMs < 100) {
                    poseWaitMs += waitedMs;
                    poseWaitMaxMs = std::max(poseWaitMaxMs, waitedMs);
                    poseWaits++;
                }
                // Headset positions that jump: no head moves 10 cm between two samples a few ms
                // apart, so the headset's space moved (a recenter, or its tracking catching up).
                // Lighthouse trackers calibrated against the headset slide out of place then.
                if ((t.flags & 1) && (previous.flags & 1) && t.receivedPcNs - previous.receivedPcNs < 100'000'000) {
                    const double dx = t.hmd.position[0] - previous.hmd.position[0], dy = t.hmd.position[1] - previous.hmd.position[1],
                                 dz = t.hmd.position[2] - previous.hmd.position[2];
                    const double moved = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (moved > 0.10 && jumpLogs < 50) {
                        jumpLogs++;
                        Log("Headset position jumped %.0f cm between two samples %.0f ms apart", moved * 100,
                            double(t.receivedPcNs - previous.receivedPcNs) / 1e6);
                    }
                }
                previous = t;
                // Controllers carry velocities (games need them, e.g. for throwing), so SteamVR
                // extrapolates them from the time poseTimeOffset says they are for to the
                // time it predicts for when a game asks. The headset already predicted them
                // for when it shows the frame. Labelled with that time, SteamVR rewound them
                // to the render moment: games drew the hands 25-40 ms behind. Label them with
                // the time SteamVR predicts for instead, so games get exactly the headset's
                // prediction. Measured with tools/pose-probe + headset-sim --move (direct mode):
                // games using this pose ask for about 2 vsyncs after the one following the push,
                // plus 2 ms (90 Hz: 26 ms, 72 Hz: 28 ms).
                const int64_t steamVrPredicts = nextVsync + 2 * period + 2'000'000;
                const double clamped = std::clamp(double(steamVrPredicts - rcvr::QpcNowNs()) / 1e9, 0.0, 0.1);
                rcvr::TrackingSnapshot tOffset = t;
                rcvr::ApplyPlayspaceOffset(tOffset.hmd, lastRawHmdPos, playspace, true);
                {
                    std::lock_guard lock(g_shared->mutex);
                    g_shared->frameTracking = tOffset;
                    g_shared->history.push_back(tOffset);
                    while (g_shared->history.size() > 32) g_shared->history.pop_front();
                    g_shared->playspaceHistory.push_back(
                        {tOffset.sequence, {lastRawHmdPos[0], lastRawHmdPos[1], lastRawHmdPos[2]}, playspace});
                    while (g_shared->playspaceHistory.size() > 32) g_shared->playspaceHistory.pop_front();
                    g_shared->latestPlayspace = playspace;
                    std::memcpy(g_shared->latestPivot, lastRawHmdPos, sizeof(g_shared->latestPivot));
                }
                hmd->Update(t, connected, clamped, lastRawHmdPos, playspace);
                static constexpr int64_t kHandModeEnterNs = 350'000'000LL;
                // The headset keeps a hand the input for 0.6 s after its tracking blinks out
                // (kCtrlHandTracked stays set, no bones come). Outlast that here, or the hand
                // device drops for those few frames and SteamVR rebinds every app, both ways.
                static constexpr int64_t kHandBoneHoldNs = 1'000'000'000LL;
                const int64_t sampleNowNs = rcvr::QpcNowNs();
                {
                    // Devices are created on SteamVR's thread (TryAddDevices); this thread only
                    // reads the pointers, under the same mutex.
                    std::lock_guard deviceLock(m_deviceMutex);
                    for (int i = 0; i < 2; i++) {
                        // Bones from a hand the headset still sees; otherwise the controller's own.
                        rcvr::HandSnapshot hand;
                        const bool handRead = rcvr::ReadHand(s, i, hand);
                        const int64_t handAgeNs =
                            handRead ? sampleNowNs - hand.receivedPcNs : (int64_t(1) << 62);
                        const bool tracked = handRead && handAgeNs < 200'000'000LL;
                        const uint32_t flags = t.controllers[i].flags;
                        const bool rawConnected = connected && (flags & 1u) != 0;
                        const bool rawHandFlag = rawConnected && (flags & 4u) != 0;
                        if (rawConnected && !rawHandFlag) {
                            m_controllerEverConnected[i] = true;
                            m_handModeActive[i] = false;
                            m_handCandidateSinceNs[i] = 0;
                        } else if (rawHandFlag && tracked) {
                            if (!m_controllerEverConnected[i]) {
                                m_handModeActive[i] = true;
                            } else if (!m_handModeActive[i]) {
                                if (m_handCandidateSinceNs[i] == 0) m_handCandidateSinceNs[i] = sampleNowNs;
                                if (sampleNowNs - m_handCandidateSinceNs[i] >= kHandModeEnterNs) {
                                    m_handModeActive[i] = true;
                                }
                            }
                        } else if (rawHandFlag && m_handModeActive[i] && handAgeNs < kHandBoneHoldNs) {
                            // Hand mode, and still the hand, but its bones stopped a moment ago: ride
                            // it out. HandDevice::Update takes the boneless path (open hand, nothing
                            // pressed) and the hand stays up in place of the controller.
                        } else {
                            m_handModeActive[i] = false;
                            m_handCandidateSinceNs[i] = 0;
                        }
                        // Hold the controller only while the hand's bones are actually flowing (the
                        // candidate window before the hand takes over). Holding on a lingering flag
                        // with dead bones freezes this device's skeleton and inputs indefinitely -
                        // the stuck "chicken claw" with dead buttons.
                        const bool holdController = rawHandFlag && tracked && !m_handModeActive[i];
                        if (m_controllers[i]) {
                            // The controller model and input profile follow what the headset reports.
                            m_controllers[i]->SelectReportedProfile(config);
                            m_controllers[i]->Update(t, tracked ? &hand : nullptr, connected, clamped, lastRawHmdPos, playspace,
                                                     playspaceMoving, holdController);
                        }
                        if (m_hands[i])
                            m_hands[i]->Update(t, tracked ? &hand : nullptr, connected, clamped, lastRawHmdPos, playspace,
                                               m_handModeActive[i]);
                    }
                }
            } else if (!connected && have) {
                // Nothing is tracking while the headset is offline: push neutral poses in raw
                // space (no playspace offset), matching ReleaseStalled's release paths.
                const rcvr::PlayspaceOffset noPs{};
                static const float kNoPivot[3] = {0.f, 0.f, 0.f};
                hmd->Update(t, false, 0, kNoPivot, noPs);
                {
                    std::lock_guard deviceLock(m_deviceMutex);
                    for (int i = 0; i < 2; i++) {
                        m_controllerEverConnected[i] = false;
                        m_handModeActive[i] = false;
                        m_handCandidateSinceNs[i] = 0;
                        if (m_controllers[i])
                            m_controllers[i]->Update(t, nullptr, false, 0, kNoPivot, noPs, false);
                        if (m_hands[i]) m_hands[i]->Update(t, nullptr, false, 0, kNoPivot, noPs, false);
                    }
                }
            } else if (connected && lastSampleNs != 0 && !stallReleased &&
                       rcvr::QpcNowNs() - lastSampleNs > 200'000'000LL) {
                // The stream stalled but the streamer is still alive: neither branch above runs,
                // so SteamVR keeps extrapolating the last pose (controllers fly off, dashboard
                // rays vanish) and every input stays at its last value - the frozen "chicken
                // claw" with dead buttons. Release everything once; the next good sample
                // resumes normal updates.
                stallReleased = true;
                {
                    std::lock_guard deviceLock(m_deviceMutex);
                    for (int i = 0; i < 2; i++) {
                        if (m_controllers[i]) m_controllers[i]->ReleaseStalled();
                        if (m_hands[i]) m_hands[i]->ReleaseStalled();
                    }
                }
                Log("Tracking stalled for %.1f s: released frozen controller inputs",
                    double(rcvr::QpcNowNs() - lastSampleNs) / 1e9);
            }
            // Battery levels from the headset's last report, shown on the devices in SteamVR.
            hmd->UpdateBattery(t, have && connected);
            {
                std::lock_guard deviceLock(m_deviceMutex);
                for (int hand = 0; hand < 2; ++hand)
                    if (m_controllers[hand]) m_controllers[hand]->UpdateBattery(t, have && connected);
            }
            UpdateBodyTrackers(s, connected, lastRawHmdPos, playspace);
            // While a headset is connected but no picture reaches the streamer, say every 10 s how
            // far SteamVR got: no textures, no layers, no presents, or frames dropped on the way.
            if (connected && rcvr::QpcNowNs() - lastFrameReportNs > 10'000'000'000LL) {
                lastFrameReportNs = rcvr::QpcNowNs();
                const auto c = hmd->Counts();
                if (lastFrameReportNs - c.lastPublishNs > 10'000'000'000LL)
                    Log("No frame for RinCast Streamer in 10 s. Since SteamVR started: %zu texture sets, %u layers, "
                        "%u presents, %u frames handed over",
                        c.textureSets, c.layers, c.presents, c.published);
            }
            // Every 30 s: how old the headset's poses were when they went to SteamVR. Close to a
            // whole vsync means the headset samples just after SteamVR took one; a vsync without
            // a new one renders with the pose of the vsync before.
            if (rcvr::QpcNowNs() - lastPoseReportNs > 30'000'000'000LL) {
                lastPoseReportNs = rcvr::QpcNowNs();
                if (poseWaits > 100)
                    Log("Headset poses waited %.1f ms for their vsync on average (longest %.1f ms, one vsync is %.1f ms); "
                        "%d of %d vsyncs had no new pose",
                        poseWaitMs / poseWaits, poseWaitMaxMs, double(period) / 1e6, poseRepeats, poseWaits + poseRepeats);
                poseWaitMs = poseWaitMaxMs = 0;
                poseWaits = poseRepeats = 0;
            }
            // Direct mode: SteamVR paces its frames by these.
            SleepUntilNs(nextVsync, 300'000, &m_running);
            if (!m_running.load(std::memory_order_acquire)) break;
            vr::VRServerDriverHost()->VsyncEvent(0.0);
            InterlockedExchange64(&s->producerHeartbeatNs, rcvr::QpcNowNs());
        }
    }

    // Guards the device pointers: SteamVR's thread creates them (TryAddDevices), the tracking
    // thread only uses them under this mutex. Never held across a sleep, so RunFrame never waits.
    std::mutex m_deviceMutex;
    std::unique_ptr<Hmd> m_hmd;
    std::unique_ptr<Controller> m_controllers[2];
    std::unique_ptr<HandDevice> m_hands[2];
    std::unique_ptr<BodyTrackerDevice> m_trackers[rcvr::kBodyTrackers];
    std::atomic<bool> m_trackerAdded[rcvr::kBodyTrackers]{};
    bool m_trackerWasValid[rcvr::kBodyTrackers]{};
    bool m_controllerEverConnected[2]{};
    bool m_handModeActive[2]{};
    int64_t m_handCandidateSinceNs[2]{};
    std::thread m_thread;
    std::atomic<bool> m_devicesReady{false};
    std::atomic<bool> m_running{false};
    int64_t m_lastAttemptNs = 0;
};

Provider g_provider;

}  // namespace

extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* interfaceName, int* returnCode) {
    if (strcmp(interfaceName, vr::IServerTrackedDeviceProvider_Version) == 0) return &g_provider;
    if (returnCode) *returnCode = vr::VRInitError_Init_InterfaceNotFound;
    return nullptr;
}

