// PICO Neo 2 legacy backend implementation. Compiled ONLY in the neo2 flavor
// (RINCAST_PICO_LEGACY). See pico_legacy_backend.h for the status contract:
// everything tagged TODO(DEVICE) needs a real headset to implement and verify.
#include "pico_legacy_backend.h"

#ifdef RINCAST_PICO_LEGACY

#include "rc/platform.h"
#include "rc/protocol.h"

namespace rv {
namespace {

// SDK function pointer typedefs — signatures transcribed from the RE'd
// pico_sdk.h in alvr-pico-legacy, verified against the .so exports with llvm-nm.
using PvrInitFn = int (*)(int);
using PvrStartSensorFn = int (*)(int);
using PvrEnable6DofFn = int (*)(bool);
using InitSensorFn = int (*)();
using PvrSetTrackingModeFn = bool (*)(int);
using PvrGetTrackingModeFn = int (*)();
using PvrSetTrackingOriginFn = bool (*)(int);
using PvrGetMainSensorFn = int (*)(float*, float*, float*, float*, float*, float*, float*, float*, float*, int*);
using PvrGetFovFn = void (*)(float*, float*);
using PvrSetProjectionFovFn = void (*)(float, float);
using PvrGetIpdFn = float (*)();
using PvrCameraEndFrameFn = void (*)(unsigned int, unsigned int);
using PvrChangeRenderPoseFn = void (*)(unsigned int, unsigned int, void*);  // PvrPoseBlk by value
using PvrTimeWarpFn = void (*)(unsigned int);
using PvrSetAsyncTimeWarpFn = void (*)(unsigned char);
using PvrGetEyeDataFn = bool (*)(int*, int*, int*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, int*);
using PvrGetEyeIpdFn = bool (*)(float*);

constexpr int kTrackingPosition = 0x2;
constexpr int kTrackingEye = 0x4;
constexpr int kOriginFloor = 1;  // SteamVR standing universe expects a floor origin

}  // namespace

PicoLegacyBackend::PicoLegacyBackend() { m_epochNs = rc::NowNs(); }

PicoLegacyBackend::~PicoLegacyBackend() { Shutdown(); }

bool PicoLegacyBackend::Init(android_app* app, const std::vector<const char*>& extensions) {
    (void)app;
    (void)extensions;
    // TODO(DEVICE): resolve the PVR library by the exact name PICO ships. On the
    // reference device the JNI_OnLoad path already loads it, so RTLD_DEFAULT
    // lookups work; loading by soname is the fallback once the real name is known.
    m_sdk = dlopen("libPvr_UnitySDK.so", RTLD_NOW | RTLD_GLOBAL);
    if (!m_sdk) {
        RC_LOGW("Neo 2: libPvr_UnitySDK.so not loadable: %s", dlerror() ? dlerror() : "?");
        return false;
    }

    auto pvrInit = Resolve<PvrInitFn>("Pvr_Init");
    auto startSensor = Resolve<PvrStartSensorFn>("Pvr_StartSensor");
    auto enable6dof = Resolve<PvrEnable6DofFn>("Pvr_Enable6DofModule");
    auto initSensor = Resolve<InitSensorFn>("InitSensor");
    if (!pvrInit || !startSensor || !enable6dof || !initSensor) {
        RC_LOGW("Neo 2: missing core PVR sensor symbols; backend cannot start");
        dlclose(m_sdk);
        m_sdk = nullptr;
        return false;
    }
    pvrInit(0);
    initSensor();
    startSensor(0);
    enable6dof(true);

    if (auto setOrigin = Resolve<PvrSetTrackingOriginFn>("Pvr_SetTrackingOriginType")) {
        setOrigin(kOriginFloor);
    }
    // Enable POSITION for 6DoF; add EYE only on a Neo 2 Eye (the mode query
    // reports the EYE bit on Eye units, mirroring the reference's check).
    int modes = kTrackingPosition;
    if (auto getMode = Resolve<PvrGetTrackingModeFn>("Pvr_GetTrackingMode")) {
        if (getMode() & kTrackingEye) {
            modes |= kTrackingEye;
            m_eyeSupported = true;
        }
    }
    if (auto setMode = Resolve<PvrSetTrackingModeFn>("Pvr_SetTrackingMode")) setMode(modes);

    // TODO(DEVICE): build the ATW distortion mesh and bind the render Surface.
    // In the reference this happens in EV_InitRenderThread via GetRenderEventFunc.
    // Requires the real warp thread + lens calibration; cannot be faked offline.
    if (auto asyncWarp = Resolve<PvrSetAsyncTimeWarpFn>("Pvr_SetAsyncTimeWarp")) asyncWarp(1);

    RC_LOGI("Neo 2: legacy PVR backend initialized (eye tracking: %s)", m_eyeSupported ? "yes" : "no");
    return true;
}

bool PicoLegacyBackend::StartSession(bool preferStage, bool velocitiesFromPoses) {
    (void)velocitiesFromPoses;
    m_preferStage = preferStage;
    m_running = true;
    m_epochNs = rc::NowNs();
    return true;
}

void PicoLegacyBackend::Shutdown() {
    if (!m_sdk) return;
    // TODO(DEVICE): unbind the CV controller service (Java onPause) and stop the
    // warp thread before dlclose, or the SDK keeps callbacks into unmapped code.
    m_running = false;
    dlclose(m_sdk);
    m_sdk = nullptr;
}

bool PicoLegacyBackend::PollEvents() {
    // TODO(DEVICE): observe headset mount / HMD disconnect from the sensor state.
    return m_running;
}

bool PicoLegacyBackend::BeginFrame(FrameState& frame) {
    frame = FrameState{};
    if (!m_running) return false;

    auto getSensor = Resolve<PvrGetMainSensorFn>("Pvr_GetMainSensorState");
    if (!getSensor) return false;
    float x = 0, y = 0, z = 0, w = 1, px = 0, py = 0, pz = 0, vfov = 0, hfov = 0;
    int views = 0;
    if (getSensor(&x, &y, &z, &w, &px, &py, &pz, &vfov, &hfov, &views) == 0 && views <= 0) {
        // No fresh sensor sample this frame; still hand back a valid (zero) frame.
        return false;
    }
    frame.head = {{x, y, z, w}, {px, py, pz}};
    frame.headValid = true;
    frame.shouldRender = true;
    frame.predictedDisplayTime = static_cast<XrTime>(rc::NowNs() - m_epochNs);

    // FOV from the SDK (degrees) → radians → projection, using the verified
    // offline conversion. Neutral 90° per eye until the real mesh FOV is read.
    const float halfFovX = (hfov > 0.f ? hfov : 90.f) * 0.5f * pico_legacy::kDeg2Rad;
    const float halfFovY = (vfov > 0.f ? vfov : 90.f) * 0.5f * pico_legacy::kDeg2Rad;
    for (int eye = 0; eye < 2; ++eye) {
        frame.eyes[eye].pose = frame.head;
        pico_legacy::EyeFov fov{-halfFovX, halfFovX, halfFovY, -halfFovY};
        frame.eyes[eye].projection = pico_legacy::FovToProjection(fov);
    }
    frame.viewsValid = true;
    return true;
}

bool PicoLegacyBackend::BindEye(int eye) {
    m_boundEye = eye;
    return eye >= 0 && eye < 2 && m_eyes[eye].fbos.size() > 0;
}

void PicoLegacyBackend::EndFrame(const FrameState& frame,
                                 const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                                 bool projectionHasAlpha,
                                 const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                                 bool eyeLayer, int displayDeltaFrames) {
    (void)frame;
    (void)underlays;
    (void)projectionHasAlpha;
    (void)overlays;
    (void)eyeLayer;
    (void)displayDeltaFrames;
    // TODO(DEVICE): the single-layer composite fallback. Legacy PVR has no
    // Quad/Cylinder compositor layers, so Sky, the desktop screen and the UI
    // panels must be rendered into the eye FBO before the ATW submit. Only then:
    //   PVR_CameraEndFrame(eye, m_eyes[eye].images[0]);
    //   PVR_ChangeRenderPose(eye, 0, blk);   // unit quaternion required
    //   PVR_TimeWarpEvent(0);
    auto cameraEnd = Resolve<PvrCameraEndFrameFn>("PVR_CameraEndFrame");
    auto timeWarp = Resolve<PvrTimeWarpFn>("PVR_TimeWarpEvent");
    if (!cameraEnd || !timeWarp) return;
    for (int eye = 0; eye < 2; ++eye) {
        if (m_eyes[eye].images.empty()) continue;
        cameraEnd(eye, m_eyes[eye].images[0]);
    }
    timeWarp(0);
}

bool PicoLegacyBackend::CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth,
                                        XrSwapchainGl& out, int mipCount, const char* role) {
    (void)format;
    (void)withDepth;
    // TODO(DEVICE): allocate the GL textures + FBOs that back the eye buffers.
    // The GL allocation itself is platform-independent, but wiring them to the
    // PVR warp textures (Pvr_SetCurrentRenderTexture) needs the device's warp
    // thread. Returning false here means "not ready" until that land is done.
    RC_LOGW("Neo 2: CreateSwapchain(%dx%d, '%s') deferred to device phase", width, height, role);
    (void)arraySize;
    (void)mipCount;
    out = XrSwapchainGl{};
    out.width = width;
    out.height = height;
    out.role = role ? role : "swapchain";
    return false;
}

bool PicoLegacyBackend::DestroySwapchain(XrSwapchainGl& sc) {
    // TODO(DEVICE): delete the GL textures/FBOs once CreateSwapchain allocates them.
    sc = XrSwapchainGl{};
    return true;
}

GLuint PicoLegacyBackend::AcquireImage(XrSwapchainGl& sc) {
    return sc.fbos.empty() ? 0 : sc.fbos[0];
}

bool PicoLegacyBackend::ReleaseImage(XrSwapchainGl& sc) {
    (void)sc;
    return true;  // single-buffered: nothing to release
}

int64_t PicoLegacyBackend::ColorSwapchainFormat() const {
    // GL_SRGB8_ALPHA8 — matches XrContext's default colour format.
    return 0x8C43;
}

int64_t PicoLegacyBackend::ToMonotonicNs(XrTime t) const {
    return m_epochNs + static_cast<int64_t>(t);
}

XrTime PicoLegacyBackend::FromMonotonicNs(int64_t ns) const {
    return static_cast<XrTime>(ns - m_epochNs);
}

void PicoLegacyBackend::SetRefreshRate(float hz) {
    // Neo 2 is fixed 75 Hz (72 on early firmware); the runtime cannot change it.
    (void)hz;
    RC_LOGI("Neo 2: refresh rate is fixed at %.0f Hz", pico_legacy::kNeo2RefreshHz);
}

bool PicoLegacyBackend::LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel, Vec3* angVel) {
    (void)time;
    // TODO(DEVICE): route controller spaces (opaque tokens 1/2) to the CV
    // controller service's getControllerSensorState + the verified conversions
    // in pico_legacy_pose.h (ConvertControllerOrientation/Position/Velocity).
    // Until then report the space as untracked.
    (void)space;
    (void)pose;
    (void)linVel;
    (void)angVel;
    return false;
}

bool PicoLegacyBackend::LocateGaze(float direction[3]) const {
    if (!m_eyeSupported) return false;
    auto getMode = Resolve<PvrGetTrackingModeFn>("Pvr_GetTrackingMode");
    (void)getMode;
    // TODO(DEVICE): call Pvr_GetEyeTrackingData with the 35 verified out pointers
    // and return the combined gaze vector (cVx,cVy,cVz) in head space (-z ahead).
    (void)direction;
    return false;
}

}  // namespace rv

#endif  // RINCAST_PICO_LEGACY
