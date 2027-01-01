// PICO Neo 2 legacy backend implementation. Compiled ONLY in the neo2 flavor
// (RINCAST_PICO_LEGACY). See pico_legacy_backend.h for the status contract:
// everything tagged TODO(DEVICE) needs a real headset to implement and verify.
#include "pico_legacy_backend.h"

#ifdef RINCAST_PICO_LEGACY

#include <jni.h>
#include <android_native_app_glue.h>
#include <sys/system_properties.h>

#include <array>
#include <chrono>
#include <mutex>
#include <thread>

#include "rc/platform.h"
#include "rc/protocol.h"

namespace rv {
namespace {

struct ControllerSnapshot {
    bool connected = false;
    Pose pose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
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

struct HeadSnapshot {
    bool valid = false;
    Pose pose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    Vec3 linVel{};
    Vec3 angVel{};
    int64_t timestampNs = 0;
};

std::mutex g_ctrlMutex;
std::array<ControllerSnapshot, 2> g_controllers{};
HeadSnapshot g_headSnap{};
std::array<float, 7> g_latestHeadRaw{0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};

class ScopedJniEnv {
public:
    explicit ScopedJniEnv(JavaVM* vm) : m_vm(vm) {
        if (!m_vm) return;
        const jint res = m_vm->GetEnv(reinterpret_cast<void**>(&m_env), JNI_VERSION_1_6);
        if (res == JNI_EDETACHED) {
            if (m_vm->AttachCurrentThread(&m_env, nullptr) == JNI_OK) {
                m_attached = true;
            } else {
                m_env = nullptr;
            }
        } else if (res != JNI_OK) {
            m_env = nullptr;
        }
    }

    ~ScopedJniEnv() {
        if (m_attached && m_vm) {
            m_vm->DetachCurrentThread();
        }
    }

    ScopedJniEnv(const ScopedJniEnv&) = delete;
    ScopedJniEnv& operator=(const ScopedJniEnv&) = delete;

    JNIEnv* Get() const { return m_env; }

private:
    JavaVM* m_vm = nullptr;
    JNIEnv* m_env = nullptr;
    bool m_attached = false;
};

// SDK function pointer typedefs  signatures transcribed from the RE'd
// pico_sdk.h in alvr-pico-legacy, verified against the .so exports with llvm-nm.
using PvrInitFn = int (*)(int);
using PvrStartSensorFn = int (*)(int);
using PvrEnable6DofFn = int (*)(bool);
using InitSensorFn = int (*)();
using PvrSetInitActivityFn = void (*)(void*, void*);
using PvrSetTrackingModeFn = bool (*)(int);
using PvrGetTrackingModeFn = int (*)();
using PvrSetTrackingOriginFn = bool (*)(int);
using PvrBoundaryGetConfiguredFn = bool (*)();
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

// Cached per-dlopen SDK symbols and JNI method IDs to avoid per-frame dlsym()
// and per-haptic GetStaticMethodID() reflection overhead.
struct PvrSymCache {
    void* sdk = nullptr;
    PvrGetMainSensorFn getMainSensor = nullptr;
    PvrGetFractionalVsyncFn getFractionalVsync = nullptr;
    PvrGetIpdFn getIpd = nullptr;
    const float* fov0 = nullptr;
    const float* fov1 = nullptr;
    PvrGetPsensorStateFn getPsensor = nullptr;
    PvrGetHmdTempFn getHmdTemp = nullptr;
    PvrCameraEndFrameFn cameraEnd = nullptr;
    PvrChangeRenderPoseFn changePose = nullptr;
    PvrTimeWarpFn timeWarp = nullptr;
    PvrGetEyeDataFn getEyeData = nullptr;
    GetRenderEventFuncFn getRenderEvent = nullptr;
};

std::mutex g_symMutex;
PvrSymCache g_pvrSyms{};

PvrSymCache BuildPvrSymCache(void* sdk) {
    PvrSymCache cache{};
    if (!sdk) return cache;
    cache.sdk = sdk;
    auto sym = [&](const char* name) { return dlsym(sdk, name); };
    cache.getMainSensor = reinterpret_cast<PvrGetMainSensorFn>(sym("Pvr_GetMainSensorState"));
    cache.getFractionalVsync = reinterpret_cast<PvrGetFractionalVsyncFn>(sym(kSymFractionalVsync));
    cache.getIpd = reinterpret_cast<PvrGetIpdFn>(sym("Pvr_GetIPD"));
    cache.fov0 = reinterpret_cast<const float*>(sym("fEyeTextureFov0"));
    cache.fov1 = reinterpret_cast<const float*>(sym("fEyeTextureFov1"));
    cache.getPsensor = reinterpret_cast<PvrGetPsensorStateFn>(sym("Pvr_GetPsensorState"));
    cache.getHmdTemp = reinterpret_cast<PvrGetHmdTempFn>(sym("PVR_GetHmdBatteryTemperature"));
    cache.cameraEnd = reinterpret_cast<PvrCameraEndFrameFn>(sym("PVR_CameraEndFrame"));
    cache.changePose = reinterpret_cast<PvrChangeRenderPoseFn>(sym("PVR_ChangeRenderPose"));
    cache.timeWarp = reinterpret_cast<PvrTimeWarpFn>(sym("PVR_TimeWarpEvent"));
    cache.getEyeData = reinterpret_cast<PvrGetEyeDataFn>(sym("Pvr_GetEyeTrackingData"));
    cache.getRenderEvent = reinterpret_cast<GetRenderEventFuncFn>(sym("GetRenderEventFunc"));
    return cache;
}

void PopulatePvrSymCache(void* sdk) {
    const PvrSymCache cache = BuildPvrSymCache(sdk);
    std::lock_guard lock(g_symMutex);
    g_pvrSyms = cache;
}

PvrSymCache GetPvrSyms(void* sdk) {
    if (!sdk) return PvrSymCache{};
    std::lock_guard lock(g_symMutex);
    if (g_pvrSyms.sdk != sdk) {
        g_pvrSyms = BuildPvrSymCache(sdk);
    }
    return g_pvrSyms;
}

std::mutex g_bridgeMutex;
jclass g_cachedBridgeCls = nullptr;
jmethodID g_bridgeSetForegroundId = nullptr;
jmethodID g_bridgeVibrateId = nullptr;

void ClearBridgeMethodCacheLocked() {
    g_cachedBridgeCls = nullptr;
    g_bridgeSetForegroundId = nullptr;
    g_bridgeVibrateId = nullptr;
}

jclass LoadAppClass(JNIEnv* env, jobject activity, const char* className) {
    if (!env || !activity || !className) return nullptr;
    jclass actClass = env->GetObjectClass(activity);
    if (env->ExceptionCheck() || !actClass) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (actClass) env->DeleteLocalRef(actClass);
        RC_LOGW("Neo 2: failed to get Activity class while loading %s", className);
        return nullptr;
    }
    jmethodID getClassLoader = env->GetMethodID(actClass, "getClassLoader", "()Ljava/lang/ClassLoader;");
    env->DeleteLocalRef(actClass);
    if (env->ExceptionCheck() || !getClassLoader) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        RC_LOGW("Neo 2: getClassLoader lookup failed while loading %s", className);
        return nullptr;
    }
    jobject classLoader = env->CallObjectMethod(activity, getClassLoader);
    if (env->ExceptionCheck() || !classLoader) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (classLoader) env->DeleteLocalRef(classLoader);
        RC_LOGW("Neo 2: getClassLoader() failed while loading %s", className);
        return nullptr;
    }
    jclass clClass = env->GetObjectClass(classLoader);
    jmethodID loadClass = clClass ? env->GetMethodID(clClass, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : nullptr;
    if (clClass) env->DeleteLocalRef(clClass);
    if (env->ExceptionCheck() || !loadClass) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(classLoader);
        RC_LOGW("Neo 2: ClassLoader.loadClass lookup failed while loading %s", className);
        return nullptr;
    }
    jstring jname = env->NewStringUTF(className);
    if (env->ExceptionCheck() || !jname) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (jname) env->DeleteLocalRef(jname);
        env->DeleteLocalRef(classLoader);
        RC_LOGW("Neo 2: NewStringUTF failed while loading %s", className);
        return nullptr;
    }
    jobject loaded = env->CallObjectMethod(classLoader, loadClass, jname);
    env->DeleteLocalRef(jname);
    env->DeleteLocalRef(classLoader);
    if (env->ExceptionCheck() || !loaded) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (loaded) env->DeleteLocalRef(loaded);
        RC_LOGW("Neo 2: ClassLoader.loadClass(\"%s\") failed", className);
        return nullptr;
    }
    jclass globalCls = static_cast<jclass>(env->NewGlobalRef(loaded));
    env->DeleteLocalRef(loaded);
    if (env->ExceptionCheck() || !globalCls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        RC_LOGW("Neo 2: NewGlobalRef failed for \"%s\"", className);
        return nullptr;
    }
    return globalCls;
}

}  // namespace

PicoLegacyBackend::PicoLegacyBackend() { m_epochNs = rc::NowNs(); }

PicoLegacyBackend::~PicoLegacyBackend() { Shutdown(); }

bool PicoLegacyBackend::InitEgl() {
    if (m_eglDisplay != EGL_NO_DISPLAY && m_eglContext != EGL_NO_CONTEXT &&
        m_warpContext != EGL_NO_CONTEXT && m_pbuffer != EGL_NO_SURFACE) {
        return true;
    }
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
    // Request HIGH GPU context priority (IMG_context_priority) so DIATW can preempt our
    // decode/composite work on Adreno 630 and avoid "frame from past" stutter.
#ifndef EGL_CONTEXT_PRIORITY_LEVEL_IMG
#define EGL_CONTEXT_PRIORITY_LEVEL_IMG 0x3100
#define EGL_CONTEXT_PRIORITY_HIGH_IMG 0x3101
#endif
    const EGLint warpAttribsHigh[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_PRIORITY_LEVEL_IMG,
                                      EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL_NONE};
    m_warpContext = eglCreateContext(m_eglDisplay, m_eglConfig, m_eglContext, warpAttribsHigh);
    if (m_warpContext == EGL_NO_CONTEXT) {
        m_warpContext = eglCreateContext(m_eglDisplay, m_eglConfig, m_eglContext, ctxAttribs);
    } else {
        EGLint prio = -1;
        eglQueryContext(m_eglDisplay, m_warpContext, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &prio);
        RC_LOGI("Neo 2: warp EGL context priority=0x%x (HIGH=0x%x)", prio, EGL_CONTEXT_PRIORITY_HIGH_IMG);
    }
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
    const PvrSymCache syms = GetPvrSyms(m_sdk);
    RenderEventFn re = syms.getRenderEvent ? syms.getRenderEvent() : nullptr;
    bool attached = false;
    if (re) {
        if (eglMakeCurrent(m_eglDisplay, m_windowSurface, m_windowSurface, m_warpContext)) {
            // Always re-issue EV_InitRenderThread so TimeWarpLocal::ReadSurface captures the
            // new EGLSurface on resume; without it the warp thread stays bound to the dead
            // surface and presents black after sleep/resume.
            const bool resuming = m_warpInited;
            re(kEvInitRenderThread);
            if (resuming) re(kEvResume);
            m_warpInited = true;
            attached = true;
            RC_LOGI("Neo 2: DIATW warp surface %s (EV_InitRenderThread%s)",
                    resuming ? "re-attached" : "attached", resuming ? " + EV_Resume" : "");
            if (resuming) {
                if (m_pbuffer != EGL_NO_SURFACE && m_eglContext != EGL_NO_CONTEXT) {
                    eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext);
                }
                ReclaimControllerLink();
            }
        } else {
            RC_LOGW("Neo 2: eglMakeCurrent(warp) failed (0x%x)", eglGetError());
        }
    } else {
        RC_LOGW("Neo 2: GetRenderEventFunc unavailable; cannot attach DIATW warp surface");
    }
    if (m_pbuffer != EGL_NO_SURFACE && m_eglContext != EGL_NO_CONTEXT) {
        eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext);
    } else {
        eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (!attached) {
        eglDestroySurface(m_eglDisplay, m_windowSurface);
        m_windowSurface = EGL_NO_SURFACE;
        return false;
    }
    if (auto asyncWarp = Resolve<PvrSetAsyncTimeWarpFn>("Pvr_SetAsyncTimeWarp")) asyncWarp(1);
    return true;
}

void PicoLegacyBackend::ReclaimControllerLink() {
    JavaVM* vm = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass || !m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) return;
        vm = m_androidApp->activity->vm;
    }
    ScopedJniEnv jni(vm);
    JNIEnv* env = jni.Get();
    if (!env) return;
    jclass localCls = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass) return;
        localCls = static_cast<jclass>(env->NewLocalRef(m_bridgeClass));
    }
    if (!localCls) return;
    jmethodID id = env->GetStaticMethodID(localCls, "reclaim", "()V");
    if (env->ExceptionCheck() || !id) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        RC_LOGW("Neo 2: PicoControllerBridge.reclaim lookup failed");
    } else {
        env->CallStaticVoidMethod(localCls, id);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            RC_LOGW("Neo 2: PicoControllerBridge.reclaim threw exception");
        }
    }
    env->DeleteLocalRef(localCls);
}

void PicoLegacyBackend::RemovePlatformLogo() {
    if (m_logoRemoved || m_logoGiveUp) return;
    const int64_t nowNs = rc::NowNs();
    if (m_logoRetryAfterNs > 0 && nowNs < m_logoRetryAfterNs) return;  // transient backoff, not a 75 Hz storm
    JavaVM* vm = nullptr;
    jclass vrActCls = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_vrActivityClass) {
            // Unrecoverable: the activity class never bound. Retrying every frame only floods the
            // JNI reflection and the log, so warn once and give up permanently.
            m_logoGiveUp = true;
            RC_LOGW("Neo 2: VrActivity class unavailable; giving up on platform logo");
            return;
        }
        if (!m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) {
            // prerequisites not up yet: retry on a later frame
            m_logoRetryAfterNs = nowNs + kLogoRetryBackoffNs;
            if (++m_logoRetries >= kLogoMaxTransientRetries) m_logoGiveUp = true;
            return;  // prerequisites not up yet: retry on a later frame
        }
        vm = m_androidApp->activity->vm;
        vrActCls = m_vrActivityClass;
    }
    ScopedJniEnv jni(vm);
    JNIEnv* env = jni.Get();
    if (!env) {
        m_logoRetryAfterNs = nowNs + kLogoRetryBackoffNs;
        if (++m_logoRetries >= kLogoMaxTransientRetries) m_logoGiveUp = true;
        return;
    }
    jclass localCls = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_vrActivityClass || m_vrActivityClass != vrActCls) {
            m_logoGiveUp = true;
            RC_LOGW("Neo 2: VrActivity class unavailable; giving up on platform logo");
            return;
        }
        localCls = static_cast<jclass>(env->NewLocalRef(m_vrActivityClass));
    }
    if (!localCls) {
        m_logoRetryAfterNs = nowNs + kLogoRetryBackoffNs;
        if (++m_logoRetries >= kLogoMaxTransientRetries) m_logoGiveUp = true;
        return;
    }
    jmethodID id = env->GetStaticMethodID(localCls, "removePlatformLogo", "()V");
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!id) {
        // Unrecoverable: the method is not present on the class; warn once and stop retrying.
        m_logoGiveUp = true;
        RC_LOGW("Neo 2: VrActivity.removePlatformLogo not found; giving up on platform logo");
        env->DeleteLocalRef(localCls);
        return;
    }
    env->CallStaticVoidMethod(localCls, id);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        // Transient: the JVM threw. Back off 1 s and retry until the cap, then give up.
        m_logoRetryAfterNs = nowNs + kLogoRetryBackoffNs;
        if (++m_logoRetries >= kLogoMaxTransientRetries) m_logoGiveUp = true;
        RC_LOGW("Neo 2: VrActivity.removePlatformLogo threw exception");
    } else {
        m_logoRemoved = true;
        RC_LOGI("Neo 2: VrActivity.removePlatformLogo called");
    }
    env->DeleteLocalRef(localCls);
}

void PicoLegacyBackend::DetachWindowSurface() {
    m_useVrRenderPoses = false;
    if (m_windowSurface == EGL_NO_SURFACE || m_eglDisplay == EGL_NO_DISPLAY) return;
    if (m_warpInited) {
        const PvrSymCache syms = GetPvrSyms(m_sdk);
        if (RenderEventFn re = syms.getRenderEvent ? syms.getRenderEvent() : nullptr) {
            EGLBoolean madeCurrent = EGL_TRUE;
            if (m_warpContext != EGL_NO_CONTEXT) {
                madeCurrent = eglMakeCurrent(m_eglDisplay, m_windowSurface, m_windowSurface, m_warpContext);
            }
            if (madeCurrent == EGL_TRUE) re(kEvPause);
        }
    }
    if (m_pbuffer != EGL_NO_SURFACE && m_eglContext != EGL_NO_CONTEXT) {
        eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext);
    } else {
        eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    eglDestroySurface(m_eglDisplay, m_windowSurface);
    m_windowSurface = EGL_NO_SURFACE;
}

void PicoLegacyBackend::SetForeground(bool foreground) {
    m_foreground = foreground;
    JavaVM* vm = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass || !m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) return;
        vm = m_androidApp->activity->vm;
    }
    ScopedJniEnv jni(vm);
    JNIEnv* env = jni.Get();
    if (!env) return;

    jclass localCls = nullptr;
    jmethodID id = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass) return;
        localCls = static_cast<jclass>(env->NewLocalRef(m_bridgeClass));
        if (!localCls) return;
        if (g_cachedBridgeCls != m_bridgeClass) {
            g_cachedBridgeCls = m_bridgeClass;
            g_bridgeSetForegroundId = nullptr;
            g_bridgeVibrateId = nullptr;
        }
        id = g_bridgeSetForegroundId;
        if (!id) {
            id = env->GetStaticMethodID(localCls, "setForeground", "(Z)V");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                id = nullptr;
                RC_LOGW("Neo 2: PicoControllerBridge.setForeground lookup failed");
            } else {
                g_bridgeSetForegroundId = id;
            }
        }
    }
    if (id) {
        env->CallStaticVoidMethod(localCls, id, foreground ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            RC_LOGW("Neo 2: PicoControllerBridge.setForeground threw exception");
        }
    }
    env->DeleteLocalRef(localCls);
}

void PicoLegacyBackend::SetVrRenderEyePoses(bool active, const Pose eyePoses[2]) {
    m_useVrRenderPoses = active && eyePoses != nullptr;
    if (m_useVrRenderPoses) {
        m_vrRenderEyePoses[0] = eyePoses[0];
        m_vrRenderEyePoses[1] = eyePoses[1];
    }
}

void PicoLegacyBackend::SetPerformanceLevels(bool high) {
    if (!m_sdk || !m_running) return;
    if (m_perfSet && m_perfHigh == high) return;
    const int lvl = high ? 3 : 2;
    if (auto setCpu = Resolve<PvrSetPerfLevelFn>("PVR_SetCpuLevel")) setCpu(lvl);
    if (auto setGpu = Resolve<PvrSetPerfLevelFn>("PVR_SetGpuLevel")) setGpu(lvl);
    m_perfSet = true;
    m_perfHigh = high;
    RC_LOGI("Neo 2 performance level: CPU=%d GPU=%d (%s)", lvl, lvl, high ? "VR active" : "idle");
}

bool PicoLegacyBackend::Init(android_app* app, const std::vector<const char*>& extensions) {
    (void)extensions;
    Shutdown();
    {
        std::lock_guard lock(g_bridgeMutex);
        m_androidApp = app;
    }
    if (!InitEgl()) return false;
    // libPvr_UnitySDK.so does not list libtracking_module.so in DT_NEEDED; preload it into
    // global scope first so the PVR 6DoF tracking bridge symbols resolve cleanly.
    m_trackingLib = dlopen("libtracking_module.so", RTLD_NOW | RTLD_GLOBAL);
    if (!m_trackingLib) {
        const char* err = dlerror();
        RC_LOGW("Neo 2: libtracking_module.so preload warning: %s", err ? err : "?");
    }
    m_sdk = dlopen("libPvr_UnitySDK.so", RTLD_NOW | RTLD_GLOBAL);
    if (!m_sdk) {
        const char* err = dlerror();
        RC_LOGW("Neo 2: libPvr_UnitySDK.so not loadable: %s", err ? err : "?");
        if (m_trackingLib) {
            dlclose(m_trackingLib);
            m_trackingLib = nullptr;
        }
        ShutdownEgl();
        return false;
    }

    auto pvrInit = Resolve<PvrInitFn>("Pvr_Init");
    auto startSensor = Resolve<PvrStartSensorFn>("Pvr_StartSensor");
    auto enable6dof = Resolve<PvrEnable6DofFn>("Pvr_Enable6DofModule");
    auto initSensor = Resolve<InitSensorFn>("InitSensor");
    if (!pvrInit || !startSensor || !enable6dof || !initSensor) {
        RC_LOGW("Neo 2: missing core PVR sensor symbols; backend cannot start");
        PopulatePvrSymCache(nullptr);
        dlclose(m_sdk);
        m_sdk = nullptr;
        if (m_trackingLib) {
            dlclose(m_trackingLib);
            m_trackingLib = nullptr;
        }
        ShutdownEgl();
        return false;
    }

    if (m_androidApp && m_androidApp->activity && m_androidApp->activity->vm && m_androidApp->activity->clazz) {
        ScopedJniEnv jni(m_androidApp->activity->vm);
        JNIEnv* env = jni.Get();
        if (env) {
            jclass oldVrAct = nullptr;
            jclass oldBridge = nullptr;
            {
                std::lock_guard lock(g_bridgeMutex);
                oldVrAct = m_vrActivityClass;
                m_vrActivityClass = nullptr;
                oldBridge = m_bridgeClass;
                m_bridgeClass = nullptr;
                ClearBridgeMethodCacheLocked();
            }
            if (oldVrAct) env->DeleteGlobalRef(oldVrAct);
            if (oldBridge) env->DeleteGlobalRef(oldBridge);

            jclass loadedVrAct = LoadAppClass(env, m_androidApp->activity->clazz, "com.psmart.vrlib.VrActivity");
            {
                std::lock_guard lock(g_bridgeMutex);
                m_vrActivityClass = loadedVrAct;
            }
            if (loadedVrAct) {
                if (auto setInitAct = Resolve<PvrSetInitActivityFn>("Pvr_SetInitActivity")) {
                    setInitAct(m_androidApp->activity->clazz, loadedVrAct);
                }
            }

            jclass loadedBridge = LoadAppClass(env, m_androidApp->activity->clazz, "app.rincast.vr.PicoControllerBridge");
            {
                std::lock_guard lock(g_bridgeMutex);
                m_bridgeClass = loadedBridge;
            }
            if (loadedBridge) {
                jmethodID startId = env->GetStaticMethodID(loadedBridge, "start", "(Landroid/content/Context;)V");
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    startId = nullptr;
                    RC_LOGW("Neo 2: PicoControllerBridge.start lookup failed");
                }
                if (startId) {
                    env->CallStaticVoidMethod(loadedBridge, startId, m_androidApp->activity->clazz);
                    if (env->ExceptionCheck()) {
                        env->ExceptionClear();
                        RC_LOGW("Neo 2: PicoControllerBridge.start threw exception");
                    }
                }
            }
        }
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

    PopulatePvrSymCache(m_sdk);
    if (m_androidApp && m_androidApp->window) AttachWindowSurface(m_androidApp->window);

    const PvrSymCache syms = GetPvrSyms(m_sdk);
    float initIpd = 0.f;
    if (syms.getIpd) initIpd = syms.getIpd();
    auto getFloorH = Resolve<PvrGetFloorHeightFn>("Pvr_GetFloorHeight");
    const float floorH = getFloorH ? getFloorH() : -1.f;
    const int psensor = syms.getPsensor ? syms.getPsensor() : -1;
    const auto* f0 = syms.fov0;
    const auto* f1 = syms.fov1;
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    RC_LOGI("Neo 2 probe: model=\"%s\" dev=\"%s\" build=\"%s\" android=%s(sdk=%s) gl=\"%s\" (%s) "
            "trackMode=0x%x eye=%s ipd=%.4f floorH=%.3f psensor=%d sdkFov=(%.1f,%.1f) "
            "syms[camEnd=%d pose=%d warp=%d re=%d eyeFn=%d vsync=%d]",
            ReadSysProp("ro.product.model").c_str(), ReadSysProp("ro.product.device").c_str(),
            ReadSysProp("ro.build.display.id").c_str(), ReadSysProp("ro.build.version.release").c_str(),
            ReadSysProp("ro.build.version.sdk").c_str(), glRenderer ? glRenderer : "?",
            glVersion ? glVersion : "?", trackingMode, m_eyeSupported ? "yes" : "no", initIpd, floorH, psensor,
            f0 ? *f0 : -1.f, f1 ? *f1 : -1.f, syms.cameraEnd != nullptr,
            syms.changePose != nullptr,
            syms.timeWarp != nullptr,
            syms.getRenderEvent != nullptr,
            syms.getEyeData != nullptr,
            syms.getFractionalVsync != nullptr);
    return true;
}

bool PicoLegacyBackend::StartSession(bool preferStage, bool velocitiesFromPoses) {
    (void)velocitiesFromPoses;
    if (!m_sdk) return false;
    SetPreferStage(preferStage);
    const int eyeDim = int(pico_legacy::kNeo2RecommendedEyeSize);
    for (int slot = 0; slot < 2; ++slot) {
        for (int eye = 0; eye < 2; ++eye) {
            if (m_eyeSlots[slot][eye].fbos.empty() &&
                !CreateSwapchain(eyeDim, eyeDim, ColorSwapchainFormat(), 1, true, m_eyeSlots[slot][eye], 1,
                                 eye == 0 ? "neo2-eye-left" : "neo2-eye-right")) {
                for (auto& s : m_eyeSlots)
                    for (auto& e : s) DestroySwapchain(e);
                return false;
            }
        }
    }
    if (auto setCpu = Resolve<PvrSetPerfLevelFn>("PVR_SetCpuLevel")) setCpu(2);
    if (auto setGpu = Resolve<PvrSetPerfLevelFn>("PVR_SetGpuLevel")) setGpu(2);
    m_perfSet = true;
    m_perfHigh = false;
    m_useVrRenderPoses = false;
    m_logoRemoved = false;
    m_submittedFrames = 0;
    m_logoGiveUp = false;
    m_logoRetries = 0;
    m_logoRetryAfterNs = 0;
    m_eyeSlot = 0;
    m_running = true;
    m_epochNs = rc::NowNs();
    return true;
}

void PicoLegacyBackend::Shutdown() {
    m_running = false;
    jclass bridgeToStop = nullptr;
    jclass vrActToDelete = nullptr;
    JavaVM* vm = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_sdk && m_eglDisplay == EGL_NO_DISPLAY && !m_bridgeClass && !m_vrActivityClass) return;
        bridgeToStop = m_bridgeClass;
        m_bridgeClass = nullptr;
        vrActToDelete = m_vrActivityClass;
        m_vrActivityClass = nullptr;
        if (m_androidApp && m_androidApp->activity) vm = m_androidApp->activity->vm;
        ClearBridgeMethodCacheLocked();
    }
    DetachWindowSurface();
    const bool hasGl = (m_eglDisplay != EGL_NO_DISPLAY && m_eglContext != EGL_NO_CONTEXT &&
                        m_pbuffer != EGL_NO_SURFACE &&
                        (eglGetCurrentContext() == m_eglContext ||
                         eglMakeCurrent(m_eglDisplay, m_pbuffer, m_pbuffer, m_eglContext)));
    if (m_frameFence) {
        if (hasGl) glDeleteSync(m_frameFence);
        m_frameFence = nullptr;
    }
    for (auto& slot : m_eyeSlots) {
        for (auto& eye : slot) {
            if (hasGl) DestroySwapchain(eye);
            else eye = XrSwapchainGl{};
        }
    }
    {
        std::lock_guard lock(g_ctrlMutex);
        g_controllers = {};
        g_headSnap = {};
        g_latestHeadRaw = {0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};
    }
    if (vm && (bridgeToStop || vrActToDelete)) {
        ScopedJniEnv jni(vm);
        JNIEnv* env = jni.Get();
        if (env) {
            if (bridgeToStop) {
                jmethodID stopId = env->GetStaticMethodID(bridgeToStop, "stop", "()V");
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    stopId = nullptr;
                    RC_LOGW("Neo 2: PicoControllerBridge.stop lookup failed");
                }
                if (stopId) {
                    env->CallStaticVoidMethod(bridgeToStop, stopId);
                    if (env->ExceptionCheck()) {
                        env->ExceptionClear();
                        RC_LOGW("Neo 2: PicoControllerBridge.stop threw exception");
                    }
                }
                env->DeleteGlobalRef(bridgeToStop);
            }
            if (vrActToDelete) {
                env->DeleteGlobalRef(vrActToDelete);
            }
        }
    }
    if (m_eyeEnabled) SetEyeTrackingEnabled(false);
    ShutdownEgl();
    m_foreground = true;
    m_eyeSupported = false;
    m_eyeEnabled = false;
    m_preferStage = false;
    m_lastEyePoses = {};
    m_lastGoodQuats = {{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f, 1.f}}};
    m_loggedFirstFrame = false;
    m_perfSet = false;
    m_perfHigh = false;
    m_useVrRenderPoses = false;
    m_logoRemoved = false;
    m_submittedFrames = 0;
    m_logoGiveUp = false;
    m_logoRetries = 0;
    m_logoRetryAfterNs = 0;
    m_eyeSlot = 0;
    m_lastDiagNs = 0;
    m_frameStartNs = 0;
    m_eyeRetryAfterNs = 0;
    m_boundEye = -1;
    PopulatePvrSymCache(nullptr);
    if (m_sdk) {
        dlclose(m_sdk);
        m_sdk = nullptr;
    }
    if (m_trackingLib) {
        dlclose(m_trackingLib);
        m_trackingLib = nullptr;
    }
    {
        std::lock_guard lock(g_bridgeMutex);
        m_androidApp = nullptr;
    }
}

bool PicoLegacyBackend::PollEvents() {
    // TODO(DEVICE): observe headset mount / HMD disconnect from the sensor state.
    return m_running;
}

bool PicoLegacyBackend::BeginFrame(FrameState& frame) {
    frame = FrameState{};
    if (!Running()) return false;
    m_frameStartNs = rc::NowNs();

    const PvrSymCache syms = GetPvrSyms(m_sdk);
    if (!syms.getMainSensor) return false;
    float x = 0, y = 0, z = 0, w = 1, px = 0, py = 0, pz = 0, vfov = 0, hfov = 0;
    int views = 0;
    if (syms.getMainSensor(&x, &y, &z, &w, &px, &py, &pz, &vfov, &hfov, &views) == 0 && views <= 0) {
        // No fresh sensor sample this frame; back off briefly to avoid hot-spinning the CPU.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return false;
    }
    const Quat headQ = pico_legacy::SanitizeUnitQuat({x, y, z, w}, m_lastGoodQuats[0]);
    const Vec3 headP = (std::isfinite(px) && std::isfinite(py) && std::isfinite(pz)) ? Vec3{px, py, pz} : Vec3{};
    const int64_t nowNs = rc::NowNs();
    {
        std::lock_guard lock(g_ctrlMutex);
        g_latestHeadRaw = {headQ.x, headQ.y, headQ.z, headQ.w, headP.x, headP.y, headP.z};
        Vec3 headLv{};
        Vec3 headAv{};
        if (g_headSnap.valid && g_headSnap.timestampNs > 0 && nowNs > g_headSnap.timestampNs) {
            const int64_t dtNs = nowNs - g_headSnap.timestampNs;
            headLv = pico_legacy::ComputeLinearVelocity(g_headSnap.pose.position, headP, dtNs);
            headAv = pico_legacy::ComputeAngularVelocity(g_headSnap.pose.orientation, headQ, dtNs);
        }
        g_headSnap.valid = true;
        g_headSnap.pose = {headQ, headP};
        g_headSnap.linVel = headLv;
        g_headSnap.angVel = headAv;
        g_headSnap.timestampNs = nowNs;
    }
    frame.head = {headQ, headP};
    frame.headValid = true;
    frame.shouldRender = true;
    frame.period = int64_t(1'000'000'000.0 / double(pico_legacy::kNeo2RefreshHz));
    const double fv = syms.getFractionalVsync ? syms.getFractionalVsync() : -1.0;
    const int64_t vsyncOffsetNs = pico_legacy::PredictDisplayOffsetNs(fv, frame.period);
    frame.predictedDisplayTime = static_cast<XrTime>((nowNs - m_epochNs) + vsyncOffsetNs);

    float ipd = pico_legacy::kNeo2DefaultIpdM;
    if (syms.getIpd) {
        const float devIpd = syms.getIpd();
        if (std::isfinite(devIpd) && devIpd >= 0.045f && devIpd <= 0.080f) ipd = devIpd;
    }

    // FOV from the SDK (degrees) -> radians -> projection. Fall back to fEyeTextureFov0/1
    // (101 deg Neo 2 nominal) when the sensor query leaves FOV zeroed.
    float sdkFovX = hfov;
    float sdkFovY = vfov;
    if (!(sdkFovX > 1.f)) {
        if (syms.fov0 && std::isfinite(*syms.fov0) && *syms.fov0 > 1.f)
            sdkFovX = *syms.fov0;
        else
            sdkFovX = 101.f;
    }
    if (!(sdkFovY > 1.f)) {
        if (syms.fov1 && std::isfinite(*syms.fov1) && *syms.fov1 > 1.f)
            sdkFovY = *syms.fov1;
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
        const int psensor = syms.getPsensor ? syms.getPsensor() : -1;
        const float hmdTemp = syms.getHmdTemp ? syms.getHmdTemp() : -1.f;
        RC_LOGD("Neo 2 5s: views=%d ipd=%.4f fov=%.1fx%.1f eye=%d/%d ctrl0=%d(%d%%) ctrl1=%d(%d%%) "
                "psensor=%d temp=%.1f vsync=%.2f warp=%d",
                views, ipd, sdkFovX, sdkFovY, m_eyeSupported ? 1 : 0, m_eyeEnabled ? 1 : 0,
                c0 ? 1 : 0, b0, c1 ? 1 : 0, b1, psensor, hmdTemp, fv, m_warpInited ? 1 : 0);
    }
    return true;
}

bool PicoLegacyBackend::BindEye(int eye) {
    const int slot = m_eyeSlot & 1;
    if (eye < 0 || eye >= 2 || m_eyeSlots[slot][eye].fbos.empty() || !m_eyeSlots[slot][eye].fbos[0] ||
        eglGetCurrentContext() == EGL_NO_CONTEXT) {
        m_boundEye = -1;
        return false;
    }
    m_boundEye = eye;
    glBindFramebuffer(GL_FRAMEBUFFER, m_eyeSlots[slot][eye].fbos[0]);
    glViewport(0, 0, m_eyeSlots[slot][eye].width, m_eyeSlots[slot][eye].height);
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
    struct ResetVrRenderPosesGuard {
        bool& flag;
        ~ResetVrRenderPosesGuard() { flag = false; }
    } resetVrRenderPoses{m_useVrRenderPoses};
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (m_frameFence) {
            glDeleteSync(m_frameFence);
            m_frameFence = nullptr;
        }
        m_frameFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (m_frameFence) {
            const GLenum waitRes = glClientWaitSync(m_frameFence, GL_SYNC_FLUSH_COMMANDS_BIT, 50'000'000ULL);
            glDeleteSync(m_frameFence);
            m_frameFence = nullptr;
            if (waitRes != GL_ALREADY_SIGNALED && waitRes != GL_CONDITION_SATISFIED) {
                glFinish();
            }
        } else {
            glFinish();
        }
    }
    m_boundEye = -1;
    if (!m_running || m_windowSurface == EGL_NO_SURFACE || !m_warpInited) return;
    const PvrSymCache syms = GetPvrSyms(m_sdk);
    if (!syms.cameraEnd || !syms.timeWarp) return;
    const int slot = m_eyeSlot & 1;
    for (int eye = 0; eye < 2; ++eye) {
        if (m_eyeSlots[slot][eye].images.empty() || !m_eyeSlots[slot][eye].images[0]) continue;
        syms.cameraEnd(static_cast<unsigned int>(eye), m_eyeSlots[slot][eye].images[0]);
        if (syms.changePose) {
            PvrPoseBlk blk{};
            const Pose& warpPose = m_useVrRenderPoses ? m_vrRenderEyePoses[eye] : m_lastEyePoses[eye];
            pico_legacy::BuildPvrPoseBlock(warpPose, blk.v);
            syms.changePose(static_cast<unsigned int>(eye), 0, blk);
        }
    }
    m_useVrRenderPoses = false;
    syms.timeWarp(0);
    m_eyeSlot ^= 1;
    if (!m_logoRemoved) {
        if (m_submittedFrames < kLogoSubmittedFrameCap) ++m_submittedFrames;
        if (m_submittedFrames >= 3) RemovePlatformLogo();
    }

    // One-vsync trailing pacing (alvr-pico-legacy render_thread.cpp:3616): PVR_TimeWarpEvent is
    // non-blocking, so pace each frame to >= 1 panel period and always yield >= 2 ms so two
    // submits never land in the same refresh and desync the DIATW per-eye latch.
    const int64_t periodNs =
        frame.period > 0 ? frame.period : int64_t(1'000'000'000.0 / double(pico_legacy::kNeo2RefreshHz));
    constexpr int64_t kMinYieldNs = 2'000'000LL;
    const int64_t workNs = m_frameStartNs > 0 ? std::max<int64_t>(0, rc::NowNs() - m_frameStartNs) : 0;
    const int64_t sleepNs = std::max<int64_t>(periodNs - workNs, kMinYieldNs);
    std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<int64_t>(sleepNs, periodNs)));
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
    if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
        RC_LOGE("Neo 2: CreateSwapchain(%dx%d, '%s') failed: no current EGL context", width, height, out.role.c_str());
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
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        if (!sc.fbos.empty()) glDeleteFramebuffers(GLsizei(sc.fbos.size()), sc.fbos.data());
        if (!sc.images.empty()) glDeleteTextures(GLsizei(sc.images.size()), sc.images.data());
        if (sc.depth) glDeleteRenderbuffers(1, &sc.depth);
    }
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
    // GL_SRGB8_ALPHA8  matches XrContext's default colour format.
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
        bool useStage = stage;
        if (useStage) {
            if (auto boundaryConfigured = Resolve<PvrBoundaryGetConfiguredFn>("Pvr_BoundaryGetConfigured")) {
                if (!boundaryConfigured()) {
                    useStage = false;
                    RC_LOGI("Neo 2: guardian boundary not configured; using FloorLevel origin instead of StageLevel");
                }
            }
        }
        setOrigin(useStage ? kOriginStage : kOriginFloor);
    }
}

bool PicoLegacyBackend::LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel, Vec3* angVel) {
    (void)time;
    if (space == kViewSpaceToken) {
        std::lock_guard lock(g_ctrlMutex);
        if (!g_headSnap.valid) return false;
        pose = g_headSnap.pose;
        if (linVel) *linVel = g_headSnap.linVel;
        if (angVel) *angVel = g_headSnap.angVel;
        return true;
    }
    int hand = -1;
    if (space == HandSpaceToken(0)) hand = 0;
    else if (space == HandSpaceToken(1)) hand = 1;
    else return false;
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
    JavaVM* vm = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass || !m_androidApp || !m_androidApp->activity || !m_androidApp->activity->vm) return;
        vm = m_androidApp->activity->vm;
    }
    ScopedJniEnv jni(vm);
    JNIEnv* env = jni.Get();
    if (!env) return;

    jclass localCls = nullptr;
    jmethodID id = nullptr;
    {
        std::lock_guard lock(g_bridgeMutex);
        if (!m_bridgeClass) return;
        localCls = static_cast<jclass>(env->NewLocalRef(m_bridgeClass));
        if (!localCls) return;
        if (g_cachedBridgeCls != m_bridgeClass) {
            g_cachedBridgeCls = m_bridgeClass;
            g_bridgeSetForegroundId = nullptr;
            g_bridgeVibrateId = nullptr;
        }
        id = g_bridgeVibrateId;
        if (!id) {
            id = env->GetStaticMethodID(localCls, "vibrate", "(IFI)V");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                id = nullptr;
                RC_LOGW("Neo 2: PicoControllerBridge.vibrate lookup failed");
            } else {
                g_bridgeVibrateId = id;
            }
        }
    }
    if (id) {
        env->CallStaticVoidMethod(localCls, id, jint(hand), jfloat(clampedAmp), jint(durationMs));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            RC_LOGW("Neo 2: PicoControllerBridge.vibrate threw exception");
        }
    }
    env->DeleteLocalRef(localCls);
}

bool PicoLegacyBackend::SetEyeTrackingEnabled(bool enable) {
    if (!m_eyeSupported) return false;
    if (enable == m_eyeEnabled) return true;
    const int64_t nowNs = rc::NowNs();
    if (enable && m_eyeRetryAfterNs > 0 && nowNs < m_eyeRetryAfterNs) return false;
    auto setMode = Resolve<PvrSetTrackingModeFn>("Pvr_SetTrackingMode");
    if (!setMode) return false;
    const int modes = kTrackingPosition | (enable ? kTrackingEye : 0);
    if (!setMode(modes)) {
        if (enable) m_eyeRetryAfterNs = nowNs + 2'000'000'000LL;
        return false;
    }
    m_eyeEnabled = enable;
    m_eyeRetryAfterNs = 0;
    return true;
}

bool PicoLegacyBackend::LocateGaze(float direction[3]) const {
    if (!m_eyeSupported || !m_eyeEnabled || !direction) return false;
    auto getEye = GetPvrSyms(m_sdk).getEyeData;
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
    Vec3 norm = raw * (1.0f / mag);
    // Pvr_GetEyeTrackingData raw combined vector is natively -Z forward (OpenXR convention);
    // only flip if a firmware variant reports +Z forward, then reject degenerate/rear vectors.
    if (norm.z > 0.2f) norm.z = -norm.z;
    if (norm.z >= -0.2f) return false;
    direction[0] = norm.x;
    direction[1] = norm.y;
    direction[2] = norm.z;
    return true;
}

}  // namespace rv

extern "C" {

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeLog(JNIEnv* env, jclass, jint level, jstring msg) {
    if (!env || !msg) return;
    const char* utf = env->GetStringUTFChars(msg, nullptr);
    if (!utf) return;
    if (level >= 6) RC_LOGE("PicoControllerBridge: %s", utf);
    else if (level == 5) RC_LOGW("PicoControllerBridge: %s", utf);
    else RC_LOGI("PicoControllerBridge: %s", utf);
    env->ReleaseStringUTFChars(msg, utf);
}

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeOnControllerState(
    JNIEnv* env, jclass, jint hand, jint connected, jfloatArray sensorArr, jfloatArray angVelArr, jintArray keysArr) {
    if (!env || hand < 0 || hand > 1) return;
    rv::ControllerSnapshot snap;
    snap.connected = (connected == 1);
    bool hasPose = false;
    if (snap.connected && sensorArr && env->GetArrayLength(sensorArr) >= 7) {
        jfloat s[7]{};
        env->GetFloatArrayRegion(sensorArr, 0, 7, s);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (std::isfinite(s[0]) && std::isfinite(s[1]) && std::isfinite(s[2]) && std::isfinite(s[3]) &&
                   std::isfinite(s[4]) && std::isfinite(s[5]) && std::isfinite(s[6])) {
            const rv::Quat rawQ = rv::pico_legacy::ConvertControllerOrientation({s[0], s[1], s[2], s[3]}, hand);
            const rv::Quat q = rv::pico_legacy::SanitizeUnitQuat(rawQ, rv::Quat{0.f, 0.f, 0.f, 1.f});
            const rv::Vec3 p = rv::pico_legacy::ConvertControllerPosition({s[4], s[5], s[6]}, q, hand);
            if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
                snap.pose = {q, p};
                snap.timestampNs = rc::NowNs();
                hasPose = true;
            }
        }
    }
    if (snap.connected && angVelArr && env->GetArrayLength(angVelArr) >= 3) {
        jfloat av[3]{};
        env->GetFloatArrayRegion(angVelArr, 0, 3, av);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (std::isfinite(av[0]) && std::isfinite(av[1]) && std::isfinite(av[2])) {
            const rv::Vec3 v = rv::pico_legacy::ConvertAngularVelocity({av[0], av[1], av[2]});
            if (std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)) snap.angVel = v;
        }
    }
    if (keysArr) {
        const jsize n = std::min<jsize>(env->GetArrayLength(keysArr), jsize(snap.keys.size()));
        if (n > 0) {
            env->GetIntArrayRegion(keysArr, 0, n, snap.keys.data());
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }
    std::lock_guard lock(rv::g_ctrlMutex);
    const rv::ControllerSnapshot& prev = rv::g_controllers[hand];
    if (snap.connected && !hasPose && prev.connected) {
        snap.pose = prev.pose;
        snap.timestampNs = prev.timestampNs;
    } else if (snap.connected && hasPose && prev.connected && prev.timestampNs > 0 &&
               snap.timestampNs > prev.timestampNs) {
        const rv::Vec3 lv = rv::pico_legacy::ComputeLinearVelocity(prev.pose.position, snap.pose.position,
                                                                   snap.timestampNs - prev.timestampNs);
        if (std::isfinite(lv.x) && std::isfinite(lv.y) && std::isfinite(lv.z)) snap.linVel = lv;
    }
    rv::g_controllers[hand] = snap;
}

JNIEXPORT void JNICALL Java_app_rincast_vr_PicoControllerBridge_nativeGetHeadData(JNIEnv* env, jclass,
                                                                                 jfloatArray outArr) {
    if (!env || !outArr || env->GetArrayLength(outArr) < 7) return;
    std::array<float, 7> copy{};
    {
        std::lock_guard lock(rv::g_ctrlMutex);
        copy = rv::g_latestHeadRaw;
    }
    env->SetFloatArrayRegion(outArr, 0, 7, copy.data());
    if (env->ExceptionCheck()) env->ExceptionClear();
}

}  // extern "C"

#endif  // RINCAST_PICO_LEGACY

