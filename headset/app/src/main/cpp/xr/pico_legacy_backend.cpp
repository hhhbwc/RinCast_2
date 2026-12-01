// PICO Neo 2 legacy backend implementation. Compiled ONLY in the neo2 flavor
// (RINCAST_PICO_LEGACY). See pico_legacy_backend.h for the status contract:
// everything tagged TODO(DEVICE) needs a real headset to implement and verify.
#include "pico_legacy_backend.h"

#ifdef RINCAST_PICO_LEGACY

#include <jni.h>
#include <android_native_app_glue.h>
#include <sys/system_properties.h>

#include <array>
#include <mutex>

#include "rc/platform.h"
#include "rc/protocol.h"

namespace rv {
namespace {

struct ControllerSnapshot {
    bool connected = false;
    Pose pose{};
    Vec3 linVel{};
    Vec3 angVel{};
    int64_t timestampNs = 0;
    std::array<int, 11> keys{};
};

std::string ReadSysProp(const char* name) {
    char buf[PROP_VALUE_MAX] = {};
    __system_property_get(name, buf);
    return buf;
}

std::mutex g_ctrlMutex;
std::array<ControllerSnapshot, 2> g_controllers{};
std::array<float, 7> g_latestHeadRaw{0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};

// SDK function pointer typedefs — signatures transcribed from the RE'd
// pico_sdk.h in alvr-pico-legacy, verified against the .so exports with llvm-nm.
using PvrInitFn = int (*)(int);
using PvrStartSensorFn = int (*)(int);
using PvrEnable6DofFn = int (*)(bool);
using InitSensorFn = int (*)();
using PvrSetInitActivityFn = void (*)(void*, void*);
using PvrSetTrackingModeFn = bool (*)(int);
using PvrGetTrackingModeFn = int (*)();
using PvrSetTrackingOriginFn = bool (*)(int);
using PvrDisableBoundaryFn = void (*)();
using PvrShutdownBoundaryFn = void (*)();
using PvrSetDepthSizeFn = bool (*)(int, int);
using PvrGetMainSensorFn = int (*)(float*, float*, float*, float*, float*, float*, float*, float*, float*, int*);
using PvrGetFovFn = void (*)(float*, float*);
using PvrSetProjectionFovFn = void (*)(float, float);
using PvrGetIpdFn = float (*)();
struct PvrPoseBlk {
    float v[22];
};

using PvrCameraEndFrameFn = void (*)(unsigned int, unsigned int);
using PvrChangeRenderPoseFn = void (*)(unsigned int, unsigned int, PvrPoseBlk);
using PvrTimeWarpFn = void (*)(unsigned int);
using PvrSetAsyncTimeWarpFn = void (*)(unsigned char);
using RenderEventFn = void (*)(int);
using GetRenderEventFuncFn = RenderEventFn (*)();
using PvrGetEyeDataFn = bool (*)(int*, int*, int*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, float*, float*,
                                 float*, float*, float*, float*, float*, float*, float*, int*);
using PvrGetEyeIpdFn = bool (*)(float*);
using PvrGetPsensorStateFn = int (*)();
using PvrGetFloorHeightFn = float (*)();
using PvrSetPerfLevelFn = int (*)(int);
using PvrGetHmdTempFn = float (*)();
using PvrGetFractionalVsyncFn = double (*)();

constexpr int kTrackingPosition = 0x2;
constexpr int kTrackingEye = 0x4;
constexpr int kOriginFloor = 1;  // SteamVR standing universe expects a floor origin
constexpr int kOriginStage = 2;
constexpr int kEvInitRenderThread = 1024;
constexpr int kEvPause = 1025;
constexpr int kEvResume = 1026;
constexpr const char* kSymFractionalVsync = "_ZN3PVR18GetFractionalVsyncEv";

}  // namespace

PicoLegacyBackend::PicoLegacyBackend() { m_epochNs = rc::NowNs(); }

PicoLegacyBackend::~PicoLegacyBackend() { Shutdown(); }

bool PicoLegacyBackend::InitEgl() {
    if (m_eglDisplay != EGL_NO_DISPLAY && m_eglContext != EGL_NO_CONTEXT) return true;
    m_eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_eglDisplay == EGL_NO_DISPLAY || !eglInitialize(m_eglDisplay, nullptr, nullptr)) {
        RC_LOGE("Neo 2: eglInitialize failed (0x%x)", eglGetError());
        m_eglDisplay = EGL_NO_DISPLAY;
        return false;
    }
    const EGLint cfgAttribs[] = {EGL_RED_SIZE,        8,
                                 EGL_GREEN_SIZE,      8,
                                 EGL_BLUE_SIZE,       8,
                                 EGL_ALPHA_SIZE,      8,
                                 EGL_DEPTH_SIZE,      0,
                                 EGL_STENCIL_SIZE,    0,
                                 EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                 EGL_SURFACE_TYPE,    EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                                 EGL_NONE};
    EGLint count = 0;
    if (!eglChooseConfig(m_eglDisplay, cfgAttribs, &m_eglConfig, 1, &count) || count == 0) {
        RC_LOGE("Neo 2: eglChooseConfig failed (0x%x)", eglGetError());
        ShutdownEgl();
        return false;
    }
    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    m_eglContext = eglCreateContext(m_eglDisplay, m_eglConfig, EGL_NO_CONTEXT, ctxAttribs);
    if (m_eglContext == EGL_NO_CONTEXT) {
        RC_LOGE("Neo 2: eglCreateContext (render) failed (0x%x)", eglGetError());
        ShutdownEgl();
        return false;
    }
    // Shared context dedicated to the SDK warp thread (EV_InitRenderThread) so it owns
    // the window surface while we render eye textures offscreen on m_eglContext.
    m_warpContext = eglCreateContext(m_eglDisplay, m_eglConfig, m_eglContext, ctxAttribs);
    if (m_warpContext == EGL_NO_CONTEXT) {
        RC_LOGE("Neo 2: eglCreateContext (warp shared) failed (0x%x)", eglGetError());
        ShutdownEgl();
        return false;
    }
    const EGLint pbAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    m_pbuffer = eglCreatePbufferSurface(m_eglDisplay, m_eglConfig, pbAttribs);
    if (m_pbuffer == EGL_NO_SURFACE || !eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext)) {
        RC_LOGE("Neo 2: pbuffer/eglMakeCurrent failed (0x%x)", eglGetError());
        ShutdownEgl();
        return false;
    }
    return true;
}

void PicoLegacyBackend::ShutdownEgl() {
    DetachWindowSurface();
    if (m_eglDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_pbuffer != EGL_NO_SURFACE) eglDestroySurface(m_eglDisplay, m_pbuffer);
        if (m_warpContext != EGL_NO_CONTEXT) eglDestroyContext(m_eglDisplay, m_warpContext);
        if (m_eglContext != EGL_NO_CONTEXT) eglDestroyContext(m_eglDisplay, m_eglContext);
        eglTerminate(m_eglDisplay);
    }
    m_pbuffer = EGL_NO_SURFACE;
    m_warpContext = EGL_NO_CONTEXT;
    m_eglContext = EGL_NO_CONTEXT;
    m_eglConfig = nullptr;
    m_eglDisplay = EGL_NO_DISPLAY;
    m_warpInited = false;
}

bool PicoLegacyBackend::AttachWindowSurface(ANativeWindow* window) {
    if (!window || m_eglDisplay == EGL_NO_DISPLAY || m_warpContext == EGL_NO_CONTEXT) return false;
    DetachWindowSurface();
    m_windowSurface = eglCreateWindowSurface(m_eglDisplay, m_eglConfig, window, nullptr);
    if (m_windowSurface == EGL_NO_SURFACE) {
        RC_LOGE("Neo 2: eglCreateWindowSurface failed (0x%x)", eglGetError());
        return false;
    }
    auto getRe = Resolve<GetRenderEventFuncFn>("GetRenderEventFunc");
    RenderEventFn re = getRe ? getRe() : nullptr;
    if (re && eglMakeCurrent(m_eglDisplay, m_windowSurface, m_windowSurface, m_warpContext)) {
        re(kEvInitRenderThread);
        if (m_warpInited) re(kEvResume);
        m_warpInited = true;
        RC_LOGI("Neo 2: DIATW warp surface attached (EV_InitRenderThread)");
    }
    eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext);
    return true;
}

void PicoLegacyBackend::DetachWindowSurface() {
    if (m_windowSurface == EGL_NO_SURFACE || m_eglDisplay == EGL_NO_DISPLAY) return;
    if (m_warpInited) {
        auto getRe = Resolve<GetRenderEventFuncFn>("GetRenderEventFunc");
        if (RenderEventFn re = getRe ? getRe() : nullptr) re(kEvPause);
    }
    eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext);
    eglDestroySurface(m_eglDisplay, m_windowSurface);
    m_windowSurface = EGL_NO_SURFACE;
}

void PicoLegacyBackend::SetForeground(bool foreground) {
    if (!m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) return;
    JNIEnv* env = nullptr;
    const bool attached = (m_androidApp->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) &&
                          (m_androidApp->activity->vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
    if (env) {
        jclass bridge = env->FindClass("app/rincast/vr/PicoControllerBridge");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            bridge = nullptr;
        }
        if (bridge) {
            if (jmethodID id = env->GetStaticMethodID(bridge, "setForeground", "(Z)V")) {
                env->CallStaticVoidMethod(bridge, id, foreground ? JNI_TRUE : JNI_FALSE);
                if (env->ExceptionCheck()) env->ExceptionClear();
            }
            env->DeleteLocalRef(bridge);
        }
    }
    if (attached) m_androidApp->activity->vm->DetachCurrentThread();
}

bool PicoLegacyBackend::Init(android_app* app, const std::vector<const char*>& extensions) {
    (void)extensions;
    m_androidApp = app;
    if (!InitEgl()) return false;
    m_sdk = dlopen("libPvr_UnitySDK.so", RTLD_NOW | RTLD_GLOBAL);
    if (!m_sdk) {
        RC_LOGW("Neo 2: libPvr_UnitySDK.so not loadable: %s", dlerror() ? dlerror() : "?");
        ShutdownEgl();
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
        ShutdownEgl();
        return false;
    }

    if (m_androidApp && m_androidApp->activity && m_androidApp->activity->vm) {
        JNIEnv* env = nullptr;
        const bool attached = (m_androidApp->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) &&
                              (m_androidApp->activity->vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
        if (env) {
            jclass vrClass = env->FindClass("com/psmart/vrlib/VrActivity");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                vrClass = nullptr;
            }
            if (auto setInitAct = Resolve<PvrSetInitActivityFn>("Pvr_SetInitActivity")) {
                setInitAct(m_androidApp->activity->clazz, vrClass);
            }
            if (vrClass) env->DeleteLocalRef(vrClass);

            jclass bridge = env->FindClass("app/rincast/vr/PicoControllerBridge");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                bridge = nullptr;
            }
            if (bridge) {
                if (jmethodID startId = env->GetStaticMethodID(bridge, "start", "(Landroid/content/Context;)V")) {
                    env->CallStaticVoidMethod(bridge, startId, m_androidApp->activity->clazz);
                    if (env->ExceptionCheck()) env->ExceptionClear();
                }
                env->DeleteLocalRef(bridge);
            }
        }
        if (attached) m_androidApp->activity->vm->DetachCurrentThread();
    }

    // Must enable 6DoF BEFORE Pvr_Init(0), then InitSensor() before Pvr_StartSensor(0).
    enable6dof(true);
    pvrInit(0);
    initSensor();
    startSensor(0);

    if (auto setOrigin = Resolve<PvrSetTrackingOriginFn>("Pvr_SetTrackingOriginType")) {
        setOrigin(kOriginFloor);
    }
    if (auto disableBound = Resolve<PvrDisableBoundaryFn>("Pvr_DisableBoundary")) disableBound();
    if (auto shutdownBound = Resolve<PvrShutdownBoundaryFn>("Pvr_ShutdownSDKBoundary")) shutdownBound();
    if (auto setDepth = Resolve<PvrSetDepthSizeFn>("Pvr_SetSinglePassDepthBufferWidthHeight")) {
        setDepth(int(pico_legacy::kNeo2EyeWidth), int(pico_legacy::kNeo2EyeHeight));
    }

    // Boot with POSITION only (keep Neo 2 Eye IR illuminators off until enabled).
    int trackingMode = 0;
    if (auto getMode = Resolve<PvrGetTrackingModeFn>("Pvr_GetTrackingMode")) {
        trackingMode = getMode();
        m_eyeSupported = (trackingMode & kTrackingEye) != 0;
    }
    if (auto setMode = Resolve<PvrSetTrackingModeFn>("Pvr_SetTrackingMode")) setMode(kTrackingPosition);
    m_eyeEnabled = false;

    if (auto asyncWarp = Resolve<PvrSetAsyncTimeWarpFn>("Pvr_SetAsyncTimeWarp")) asyncWarp(1);

    if (m_androidApp && m_androidApp->window) AttachWindowSurface(m_androidApp->window);

    float initIpd = 0.f;
    if (auto getIpd = Resolve<PvrGetIpdFn>("Pvr_GetIPD")) initIpd = getIpd();
    const float floorH = Resolve<PvrGetFloorHeightFn>("Pvr_GetFloorHeight")
                             ? Resolve<PvrGetFloorHeightFn>("Pvr_GetFloorHeight")()
                             : -1.f;
    const int psensor = Resolve<PvrGetPsensorStateFn>("Pvr_GetPsensorState")
                            ? Resolve<PvrGetPsensorStateFn>("Pvr_GetPsensorState")()
                            : -1;
    const auto* f0 = Resolve<const float*>("fEyeTextureFov0");
    const auto* f1 = Resolve<const float*>("fEyeTextureFov1");
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    RC_LOGI("Neo 2 probe: model=\"%s\" dev=\"%s\" build=\"%s\" android=%s(sdk=%s) gl=\"%s\" (%s) "
            "trackMode=0x%x eye=%s ipd=%.4f floorH=%.3f psensor=%d sdkFov=(%.1f,%.1f) "
            "syms[camEnd=%d pose=%d warp=%d re=%d eyeFn=%d vsync=%d]",
            ReadSysProp("ro.product.model").c_str(), ReadSysProp("ro.product.device").c_str(),
            ReadSysProp("ro.build.display.id").c_str(), ReadSysProp("ro.build.version.release").c_str(),
            ReadSysProp("ro.build.version.sdk").c_str(), glRenderer ? glRenderer : "?",
            glVersion ? glVersion : "?", trackingMode, m_eyeSupported ? "yes" : "no", initIpd, floorH, psensor,
            f0 ? *f0 : -1.f, f1 ? *f1 : -1.f, Resolve<PvrCameraEndFrameFn>("PVR_CameraEndFrame") != nullptr,
            Resolve<PvrChangeRenderPoseFn>("PVR_ChangeRenderPose") != nullptr,
            Resolve<PvrTimeWarpFn>("PVR_TimeWarpEvent") != nullptr,
            Resolve<GetRenderEventFuncFn>("GetRenderEventFunc") != nullptr,
            Resolve<PvrGetEyeDataFn>("Pvr_GetEyeTrackingData") != nullptr,
            Resolve<PvrGetFractionalVsyncFn>(kSymFractionalVsync) != nullptr);
    return true;
}

bool PicoLegacyBackend::StartSession(bool preferStage, bool velocitiesFromPoses) {
    (void)velocitiesFromPoses;
    SetPreferStage(preferStage);
    const int eyeDim = int(pico_legacy::kNeo2RecommendedEyeSize);
    for (int eye = 0; eye < 2; ++eye) {
        if (m_eyes[eye].fbos.empty() &&
            !CreateSwapchain(eyeDim, eyeDim, ColorSwapchainFormat(), 1, true, m_eyes[eye], 1,
                             eye == 0 ? "neo2-eye-left" : "neo2-eye-right")) {
            for (int prev = 0; prev < eye; ++prev) DestroySwapchain(m_eyes[prev]);
            return false;
        }
    }
    if (auto setCpu = Resolve<PvrSetPerfLevelFn>("PVR_SetCpuLevel")) setCpu(2);
    if (auto setGpu = Resolve<PvrSetPerfLevelFn>("PVR_SetGpuLevel")) setGpu(2);
    m_running = true;
    m_epochNs = rc::NowNs();
    return true;
}

void PicoLegacyBackend::Shutdown() {
    if (!m_sdk && m_eglDisplay == EGL_NO_DISPLAY) return;
    if (m_frameFence) {
        glDeleteSync(m_frameFence);
        m_frameFence = nullptr;
    }
    for (auto& eye : m_eyes) DestroySwapchain(eye);
    if (m_androidApp && m_androidApp->activity && m_androidApp->activity->vm) {
        JNIEnv* env = nullptr;
        const bool attached = (m_androidApp->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) &&
                              (m_androidApp->activity->vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
        if (env) {
            jclass bridge = env->FindClass("app/rincast/vr/PicoControllerBridge");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                bridge = nullptr;
            }
            if (bridge) {
                if (jmethodID stopId = env->GetStaticMethodID(bridge, "stop", "()V")) {
                    env->CallStaticVoidMethod(bridge, stopId);
                    if (env->ExceptionCheck()) env->ExceptionClear();
                }
                env->DeleteLocalRef(bridge);
            }
        }
        if (attached) m_androidApp->activity->vm->DetachCurrentThread();
    }
    ShutdownEgl();
    m_running = false;
    if (m_sdk) {
        dlclose(m_sdk);
        m_sdk = nullptr;
    }
    m_androidApp = nullptr;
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
    const Quat headQ = pico_legacy::SanitizeUnitQuat({x, y, z, w}, m_lastGoodQuats[0]);
    const Vec3 headP = (std::isfinite(px) && std::isfinite(py) && std::isfinite(pz)) ? Vec3{px, py, pz} : Vec3{};
    {
        std::lock_guard lock(g_ctrlMutex);
        g_latestHeadRaw = {headQ.x, headQ.y, headQ.z, headQ.w, headP.x, headP.y, headP.z};
    }
    frame.head = {headQ, headP};
    frame.headValid = true;
    frame.shouldRender = true;
    frame.period = int64_t(1'000'000'000.0 / double(pico_legacy::kNeo2RefreshHz));
    const double fv = Resolve<PvrGetFractionalVsyncFn>(kSymFractionalVsync)
                          ? Resolve<PvrGetFractionalVsyncFn>(kSymFractionalVsync)()
                          : -1.0;
    const int64_t vsyncOffsetNs = pico_legacy::PredictDisplayOffsetNs(fv, frame.period);
    frame.predictedDisplayTime = static_cast<XrTime>((rc::NowNs() - m_epochNs) + vsyncOffsetNs);

    float ipd = pico_legacy::kNeo2DefaultIpdM;
    if (auto getIpd = Resolve<PvrGetIpdFn>("Pvr_GetIPD")) {
        const float devIpd = getIpd();
        if (std::isfinite(devIpd) && devIpd >= 0.045f && devIpd <= 0.080f) ipd = devIpd;
    }

    // FOV from the SDK (degrees) -> radians -> projection. Fall back to fEyeTextureFov0/1
    // (101 deg Neo 2 nominal) when the sensor query leaves FOV zeroed.
    float sdkFovX = hfov;
    float sdkFovY = vfov;
    if (!(sdkFovX > 1.f)) {
        if (const auto* f0 = Resolve<const float*>("fEyeTextureFov0"); f0 && std::isfinite(*f0) && *f0 > 1.f)
            sdkFovX = *f0;
        else
            sdkFovX = 101.f;
    }
    if (!(sdkFovY > 1.f)) {
        if (const auto* f1 = Resolve<const float*>("fEyeTextureFov1"); f1 && std::isfinite(*f1) && *f1 > 1.f)
            sdkFovY = *f1;
        else
            sdkFovY = sdkFovX;
    }
    const float halfFovX = std::clamp(sdkFovX, 30.f, 160.f) * 0.5f * pico_legacy::kDeg2Rad;
    const float halfFovY = std::clamp(sdkFovY, 30.f, 160.f) * 0.5f * pico_legacy::kDeg2Rad;
    const pico_legacy::EyeFov fov{-halfFovX, halfFovX, halfFovY, -halfFovY};
    const Mat4 proj = pico_legacy::FovToProjection(fov);
    for (int eye = 0; eye < 2; ++eye) {
        frame.eyes[eye].pose = pico_legacy::ComputeEyePose(frame.head, eye, ipd);
        frame.eyes[eye].view = Mat4::FromPose(frame.eyes[eye].pose.Inverse());
        frame.eyes[eye].projection = proj;
        frame.eyes[eye].fov = {-halfFovX, halfFovX, halfFovY, -halfFovY};
        m_lastEyePoses[eye] = frame.eyes[eye].pose;
        m_lastGoodQuats[eye] = frame.eyes[eye].pose.orientation;
    }
    frame.viewsValid = true;
    const int64_t nowNs = rc::NowNs();
    if (!m_loggedFirstFrame) {
        m_loggedFirstFrame = true;
        m_lastDiagNs = nowNs;
        RC_LOGI("Neo 2 first frame: views=%d hfov=%.2f vfov=%.2f ipd=%.4f eyeDim=%dx%d "
                "headPos=(%.3f,%.3f,%.3f) headQ=(%.3f,%.3f,%.3f,%.3f) warpInited=%d",
                views, sdkFovX, sdkFovY, ipd, EyeWidth(), EyeHeight(), headP.x, headP.y, headP.z,
                headQ.x, headQ.y, headQ.z, headQ.w, m_warpInited ? 1 : 0);
    } else if (nowNs - m_lastDiagNs >= 5'000'000'000LL) {
        m_lastDiagNs = nowNs;
        bool c0 = false, c1 = false;
        int b0 = 0, b1 = 0;
        {
            std::lock_guard lock(g_ctrlMutex);
            c0 = g_controllers[0].connected;
            b0 = g_controllers[0].keys[10];
            c1 = g_controllers[1].connected;
            b1 = g_controllers[1].keys[10];
        }
        const int psensor = Resolve<PvrGetPsensorStateFn>("Pvr_GetPsensorState")
                                ? Resolve<PvrGetPsensorStateFn>("Pvr_GetPsensorState")()
                                : -1;
        const float hmdTemp = Resolve<PvrGetHmdTempFn>("PVR_GetHmdBatteryTemperature")
                                  ? Resolve<PvrGetHmdTempFn>("PVR_GetHmdBatteryTemperature")()
                                  : -1.f;
        RC_LOGI("Neo 2 5s: views=%d ipd=%.4f fov=%.1fx%.1f eye=%d/%d ctrl0=%d(%d%%) ctrl1=%d(%d%%) "
                "psensor=%d temp=%.1f vsync=%.2f warp=%d",
                views, ipd, sdkFovX, sdkFovY, m_eyeSupported ? 1 : 0, m_eyeEnabled ? 1 : 0,
                c0 ? 1 : 0, b0, c1 ? 1 : 0, b1, psensor, hmdTemp, fv, m_warpInited ? 1 : 0);
    }
    return true;
}

bool PicoLegacyBackend::BindEye(int eye) {
    m_boundEye = eye;
    if (eye < 0 || eye >= 2 || m_eyes[eye].fbos.empty() || !m_eyes[eye].fbos[0]) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, m_eyes[eye].fbos[0]);
    glViewport(0, 0, m_eyes[eye].width, m_eyes[eye].height);
    return true;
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
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (m_frameFence) {
        glClientWaitSync(m_frameFence, GL_SYNC_FLUSH_COMMANDS_BIT, 5'000'000ULL);
        glDeleteSync(m_frameFence);
        m_frameFence = nullptr;
    }
    m_frameFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    auto cameraEnd = Resolve<PvrCameraEndFrameFn>("PVR_CameraEndFrame");
    auto changePose = Resolve<PvrChangeRenderPoseFn>("PVR_ChangeRenderPose");
    auto timeWarp = Resolve<PvrTimeWarpFn>("PVR_TimeWarpEvent");
    if (!cameraEnd || !timeWarp) return;
    for (int eye = 0; eye < 2; ++eye) {
        if (m_eyes[eye].images.empty() || !m_eyes[eye].images[0]) continue;
        cameraEnd(static_cast<unsigned int>(eye), m_eyes[eye].images[0]);
        if (changePose) {
            PvrPoseBlk blk{};
            pico_legacy::BuildPvrPoseBlock(m_lastEyePoses[eye], blk.v);
            changePose(static_cast<unsigned int>(eye), 0, blk);
        }
    }
    timeWarp(0);
}

bool PicoLegacyBackend::CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth,
                                        XrSwapchainGl& out, int mipCount, const char* role) {
    (void)arraySize;
    (void)mipCount;
    out = XrSwapchainGl{};
    out.role = role ? role : "swapchain";
    if (width <= 0 || height <= 0) {
        RC_LOGE("Neo 2: invalid swapchain dimensions %dx%d role=%s", width, height, out.role.c_str());
        return false;
    }
    const GLenum internalFormat = format ? static_cast<GLenum>(format) : GL_SRGB8_ALPHA8;
    GLuint tex = 0;
    GLuint fbo = 0;
    GLuint depth = 0;
    const auto fail = [&](const char* reason) {
        RC_LOGE("Neo 2: CreateSwapchain(%dx%d, '%s') failed: %s", width, height, out.role.c_str(), reason);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (fbo) glDeleteFramebuffers(1, &fbo);
        if (depth) glDeleteRenderbuffers(1, &depth);
        if (tex) glDeleteTextures(1, &tex);
        out = XrSwapchainGl{};
        return false;
    };

    glGenTextures(1, &tex);
    if (!tex) return fail("glGenTextures failed");
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexStorage2D(GL_TEXTURE_2D, 1, internalFormat, width, height);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenFramebuffers(1, &fbo);
    if (!fbo) return fail("glGenFramebuffers failed");
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    if (withDepth) {
        glGenRenderbuffers(1, &depth);
        if (!depth) return fail("glGenRenderbuffers failed");
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
    }

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return fail("incomplete FBO");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    out.handle = static_cast<XrSwapchain>(tex);
    out.width = width;
    out.height = height;
    out.images.push_back(tex);
    out.fbos.push_back(fbo);
    out.depth = depth;
    return true;
}

bool PicoLegacyBackend::DestroySwapchain(XrSwapchainGl& sc) {
    if (!sc.fbos.empty()) glDeleteFramebuffers(GLsizei(sc.fbos.size()), sc.fbos.data());
    if (!sc.images.empty()) glDeleteTextures(GLsizei(sc.images.size()), sc.images.data());
    if (sc.depth) glDeleteRenderbuffers(1, &sc.depth);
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

void PicoLegacyBackend::SetPreferStage(bool stage) {
    if (m_preferStage == stage) return;
    m_preferStage = stage;
    if (auto setOrigin = Resolve<PvrSetTrackingOriginFn>("Pvr_SetTrackingOriginType")) {
        setOrigin(stage ? kOriginStage : kOriginFloor);
    }
}

bool PicoLegacyBackend::LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel, Vec3* angVel) {
    (void)time;
    const uint64_t token = static_cast<uint64_t>(space);
    if (token != 1 && token != 2) return false;
    const int hand = int(token - 1);
    std::lock_guard lock(g_ctrlMutex);
    const ControllerSnapshot& snap = g_controllers[hand];
    if (!snap.connected) return false;
    pose = snap.pose;
    if (linVel) *linVel = snap.linVel;
    if (angVel) *angVel = snap.angVel;
    return true;
}

bool PicoLegacyBackend::GetControllerInput(int hand, pico_legacy::ControllerInput& out) const {
    if (hand < 0 || hand > 1) return false;
    std::array<int, 11> keys{};
    {
        std::lock_guard lock(g_ctrlMutex);
        const ControllerSnapshot& snap = g_controllers[hand];
        if (!snap.connected) return false;
        keys = snap.keys;
    }
    pico_legacy::NormalizeControllerInput(keys.data(), out);
    return true;
}

void PicoLegacyBackend::TriggerHaptic(int hand, float amplitude, float durationSec) {
    if (hand < 0 || hand > 1) return;
    float clampedAmp = 0.f;
    int durationMs = 0;
    if (!pico_legacy::ClampHapticPulse(amplitude, durationSec, clampedAmp, durationMs)) return;
    if (!m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) return;
    JNIEnv* env = nullptr;
    const bool attached = (m_androidApp->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) &&
                          (m_androidApp->activity->vm->AttachCurrentThread(&env, nullptr) == JNI_OK);
    if (env) {
        jclass bridge = env->FindClass("app/rincast/vr/PicoControllerBridge");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            bridge = nullptr;
        }
        if (bridge) {
            if (jmethodID id = env->GetStaticMethodID(bridge, "vibrate", "(IFI)V")) {
                env->CallStaticVoidMethod(bridge, id, jint(hand), jfloat(clampedAmp), jint(durationMs));
                if (env->ExceptionCheck()) env->ExceptionClear();
            }
            env->DeleteLocalRef(bridge);
        }
    }
    if (attached) m_androidApp->activity->vm->DetachCurrentThread();
}

bool PicoLegacyBackend::SetEyeTrackingEnabled(bool enable) {
    if (!m_eyeSupported) return false;
    if (enable == m_eyeEnabled) return true;
    auto setMode = Resolve<PvrSetTrackingModeFn>("Pvr_SetTrackingMode");
    if (!setMode) return false;
    const int modes = kTrackingPosition | (enable ? kTrackingEye : 0);
    if (!setMode(modes)) return false;
    m_eyeEnabled = enable;
    return true;
}

bool PicoLegacyBackend::LocateGaze(float direction[3]) const {
    if (!m_eyeSupported || !m_eyeEnabled || !direction) return false;
    auto getEye = Resolve<PvrGetEyeDataFn>("Pvr_GetEyeTrackingData");
    if (!getEye) return false;
    int ls = 0, rs = 0, cs = 0, fgs = 0;
    float lp[3]{}, rp[3]{}, cp[3]{};
    float lv[3]{}, rv[3]{}, cv[3]{};
    float lo = 0, ro = 0, lpd = 0, rpd = 0;
    float lg[3]{}, rg[3]{}, fg[3]{};
    if (!getEye(&ls, &rs, &cs, &lp[0], &lp[1], &lp[2], &rp[0], &rp[1], &rp[2], &cp[0], &cp[1], &cp[2],
                &lv[0], &lv[1], &lv[2], &rv[0], &rv[1], &rv[2], &cv[0], &cv[1], &cv[2], &lo, &ro, &lpd, &rpd,
                &lg[0], &lg[1], &lg[2], &rg[0], &rg[1], &rg[2], &fg[0], &fg[1], &fg[2], &fgs)) {
        return false;
    }
    if (cs <= 0) return false;
    const Vec3 raw{cv[0], cv[1], cv[2]};
    if (!IsFinite(raw)) return false;
    const float mag = Length(raw);
    if (!(mag > 0.5f && mag < 2.0f)) return false;
    const Vec3 norm = raw * (1.0f / mag);
    direction[0] = norm.x;
    direction[1] = norm.y;
    direction[2] = norm.z;
    return true;
}

}  // namespace rv

extern "C" {

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeLog(JNIEnv* env, jclass, jint level, jstring msg) {
    if (!msg) return;
    const char* utf = env->GetStringUTFChars(msg, nullptr);
    if (!utf) return;
    if (level >= 6) RC_LOGE("PicoControllerBridge: %s", utf);
    else if (level == 5) RC_LOGW("PicoControllerBridge: %s", utf);
    else RC_LOGI("PicoControllerBridge: %s", utf);
    env->ReleaseStringUTFChars(msg, utf);
}

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeOnControllerState(
    JNIEnv* env, jclass, jint hand, jint connected, jfloatArray sensorArr, jfloatArray angVelArr, jintArray keysArr) {
    if (hand < 0 || hand > 1) return;
    rv::ControllerSnapshot snap;
    snap.connected = (connected == 1);
    snap.timestampNs = rc::NowNs();
    if (snap.connected && sensorArr && env->GetArrayLength(sensorArr) >= 7) {
        jfloat s[7]{};
        env->GetFloatArrayRegion(sensorArr, 0, 7, s);
        const rv::Quat q = rv::pico_legacy::ConvertControllerOrientation({s[0], s[1], s[2], s[3]}, hand);
        const rv::Vec3 p = rv::pico_legacy::ConvertControllerPosition({s[4], s[5], s[6]}, q, hand);
        snap.pose = {q, p};
    }
    if (snap.connected && angVelArr && env->GetArrayLength(angVelArr) >= 3) {
        jfloat av[3]{};
        env->GetFloatArrayRegion(angVelArr, 0, 3, av);
        snap.angVel = rv::pico_legacy::ConvertAngularVelocity({av[0], av[1], av[2]});
    }
    if (keysArr) {
        const jsize n = std::min<jsize>(env->GetArrayLength(keysArr), jsize(snap.keys.size()));
        if (n > 0) env->GetIntArrayRegion(keysArr, 0, n, snap.keys.data());
    }
    std::lock_guard lock(rv::g_ctrlMutex);
    const rv::ControllerSnapshot& prev = rv::g_controllers[hand];
    if (snap.connected && prev.connected && prev.timestampNs > 0) {
        snap.linVel = rv::pico_legacy::ComputeLinearVelocity(prev.pose.position, snap.pose.position,
                                                             snap.timestampNs - prev.timestampNs);
    }
    rv::g_controllers[hand] = snap;
}

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeGetHeadData(JNIEnv* env, jclass,
                                                                                 jfloatArray outArr) {
    if (!outArr || env->GetArrayLength(outArr) < 7) return;
    std::array<float, 7> copy{};
    {
        std::lock_guard lock(rv::g_ctrlMutex);
        copy = rv::g_latestHeadRaw;
    }
    env->SetFloatArrayRegion(outArr, 0, 7, copy.data());
}

}  // extern "C"

#endif  // RINCAST_PICO_LEGACY
