// PICO Neo 2 / Neo 2 Eye backend — pre-OpenXR legacy PVR SDK.
//
// STATUS (no Neo 2 device available): this is a COMPILE-READY SKELETON, not a
// field-ready runtime. The session/frame/timing contract is implemented and the
// verified pose conversions (pico_legacy_pose.h) are wired in, but the paths
// that can only be validated on hardware are explicit no-ops with TODO(DEVICE):
//   * creating the GL swapchains / eye FBOs that feed PVR_CameraEndFrame,
//   * the single-layer composite fallback (Sky + desktop + UI into the eye FBO),
//   * ATW mesh setup / distortion (built at init, needs the real warp thread),
//   * CV controller service binding (Java side, onResume/onPause).
//
// App still holds XrContext by value on every flavor. Switching App::Frame to
// dispatch through IXrBackend is the final device-phase step: it cannot be
// verified offline (129 call sites, no runtime to run them against).
#pragma once

#ifdef RINCAST_PICO_LEGACY

#include "ixr_backend.h"
#include "xr_context.h"       // complete FrameState / XrSwapchainGl (used by value)
#include "pico_legacy_pose.h"

#include <EGL/egl.h>
#include <dlfcn.h>
#include <jni.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct ANativeWindow;

namespace rv {

class PicoLegacyBackend : public IXrBackend {
   public:
    PicoLegacyBackend();
    ~PicoLegacyBackend() override;

    // ---- session lifecycle -------------------------------------------------
    bool Init(android_app* app, const std::vector<const char*>& extensions) override;
    bool StartSession(bool preferStage, bool velocitiesFromPoses) override;
    void Shutdown() override;
    bool PollEvents() override;
    bool Running() const override { return m_running && m_foreground && m_windowSurface != EGL_NO_SURFACE; }
    bool Visible() const override { return Running(); }
    bool Focused() const override { return Running(); }
    const std::string& RuntimeName() const override { return m_runtimeName; }

    // ---- frame loop --------------------------------------------------------
    bool BeginFrame(FrameState& frame) override;
    bool BindEye(int eye) override;
    void EndFrame(const FrameState& frame,
                  const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                  bool projectionHasAlpha,
                  const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                  bool eyeLayer = true, int displayDeltaFrames = 0) override;

    // ---- swapchains --------------------------------------------------------
    bool CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth,
                         XrSwapchainGl& out, int mipCount = 1, const char* role = "swapchain") override;
    bool DestroySwapchain(XrSwapchainGl& sc) override;
    GLuint AcquireImage(XrSwapchainGl& sc) override;
    bool ReleaseImage(XrSwapchainGl& sc) override;
    bool IsSrgbSwapchain() const override { return true; }
    int64_t ColorSwapchainFormat() const override;
    uint32_t SwapchainImages() const override { return 2; }

    // ---- timing ------------------------------------------------------------
    int64_t ToMonotonicNs(XrTime t) const override;
    XrTime FromMonotonicNs(int64_t ns) const override;

    // ---- display / capabilities -------------------------------------------
    float RefreshRate() const override { return pico_legacy::kNeo2RefreshHz; }
    std::vector<float> RefreshRates() const override { return {pico_legacy::kNeo2RefreshHz}; }
    void SetRefreshRate(float hz) override;
    void KeepRefreshRate() override {}
    uint32_t RecommendedWidth() const override { return pico_legacy::kNeo2RecommendedEyeSize; }
    uint32_t RecommendedHeight() const override { return pico_legacy::kNeo2RecommendedEyeSize; }
    bool CylinderLayers() const override { return false; }  // no compositor layers on legacy PVR
    bool LayerSettings() const override { return false; }
    bool PassthroughActive() const override { return false; }  // Neo 2 has no colour passthrough
    void SetPassthrough(bool enable) override {}
    bool HeadsetMounted() const override { return m_mounted; }
    int SpaceGeneration() const override { return m_spaceGeneration; }

    // ---- spaces ------------------------------------------------------------
    // Opaque space tokens; only PicoLegacyBackend::LocateSpace interprets them.
    // Hand tokens live in a separate range (100+) so they never collide with AppSpace/ViewSpace.
    static constexpr XrSpace kAppSpaceToken = static_cast<XrSpace>(1);
    static constexpr XrSpace kViewSpaceToken = static_cast<XrSpace>(2);
    static constexpr XrSpace HandSpaceToken(int hand) { return static_cast<XrSpace>(100 + hand); }

    XrSpace AppSpace() const override { return kAppSpaceToken; }
    XrSpace ViewSpace() const override { return kViewSpaceToken; }
    void SetPreferStage(bool stage) override;
    bool LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel = nullptr,
                     Vec3* angVel = nullptr) override;

    // ---- Neo 2 Eye gaze & CV controller extras (additive) -----------------
    bool GazeSupported() const { return m_eyeSupported; }
    bool SetEyeTrackingEnabled(bool enable);
    // Returns the combined gaze direction in head space (-z ahead), or false.
    bool LocateGaze(float direction[3]) const;
    bool GetControllerInput(int hand, pico_legacy::ControllerInput& out) const;
    void TriggerHaptic(int hand, float amplitude, float durationSec);
    // Window surface & foreground lifecycle for the SDK's DIATW warp thread and CV controller bridge.
    bool AttachWindowSurface(ANativeWindow* window);
    void DetachWindowSurface();
    void SetForeground(bool foreground);
    // Supplies the PC's VR render eye poses so DIATW reprojects the VR stream from its true
    // render orientation when no headset UI is composited on top.
    void SetVrRenderEyePoses(bool active, const Pose eyePoses[2]);

    // ---- XrContext API compatibility shims for App / screens.cpp -----------
    void SetCompatPlainOpenXr(bool) {}
    bool IsCompatPlainOpenXr() const { return false; }
    void SetPerformanceLevels(bool high = false);
    bool HasExtension(const char*) const { return false; }
    bool PassthroughSupported() const { return false; }
    bool PassthroughMaskSupported() const { return false; }  // Neo 2 has no colour passthrough
    bool UpdatePassthroughMask(const std::vector<XrVector3f>&, const std::vector<uint32_t>&, XrTime) { return false; }
    bool PassthroughMaskActive() const { return false; }
    bool HandTracking() const { return false; }
    int EyeWidth() const { return m_eyeSlots[0][0].width > 0 ? m_eyeSlots[0][0].width : int(pico_legacy::kNeo2RecommendedEyeSize); }
    int EyeHeight() const { return m_eyeSlots[0][0].height > 0 ? m_eyeSlots[0][0].height : int(pico_legacy::kNeo2RecommendedEyeSize); }

   private:
    bool InitEgl();
    void ShutdownEgl();
    void RemovePlatformLogo();
    void ReclaimControllerLink();

    // dlsym-resolved SDK entry points; all verified present in libPvr_UnitySDK.so
    // (see PICO_NEO2_PHASE1_RESEARCH_20261201.md §1). Never guessed.
    void* m_trackingLib = nullptr;
    void* m_sdk = nullptr;
    android_app* m_androidApp = nullptr;
    jclass m_vrActivityClass = nullptr;
    jclass m_bridgeClass = nullptr;
    EGLDisplay m_eglDisplay = EGL_NO_DISPLAY;
    EGLConfig m_eglConfig = nullptr;
    EGLContext m_eglContext = EGL_NO_CONTEXT;
    EGLContext m_warpContext = EGL_NO_CONTEXT;
    EGLSurface m_pbuffer = EGL_NO_SURFACE;
    EGLSurface m_windowSurface = EGL_NO_SURFACE;
    bool m_warpInited = false;
    bool m_running = false;
    bool m_foreground = true;
    bool m_mounted = true;
    bool m_preferStage = false;
    bool m_eyeSupported = false;
    bool m_eyeEnabled = false;
    bool m_loggedFirstFrame = false;
    bool m_perfSet = false;
    bool m_perfHigh = false;
    bool m_useVrRenderPoses = false;
    bool m_logoRemoved = false;
    // Saturate the submitted-frame counter well below INT_MAX so the 75 Hz increment can
    // never wrap (signed overflow is UB) while the platform-logo call is still pending.
    static constexpr int kLogoSubmittedFrameCap = 1'000'000;
    int m_submittedFrames = 0;
    // Logo removal retries: unrecoverable (class/method absent) latches m_logoGiveUp and stops
    // retrying entirely; transient failures back off 1 s and are given up after this many tries.
    static constexpr int kLogoMaxTransientRetries = 5;
    static constexpr int64_t kLogoRetryBackoffNs = 1'000'000'000LL;
    bool m_logoGiveUp = false;
    int m_logoRetries = 0;
    int64_t m_logoRetryAfterNs = 0;
    int m_eyeSlot = 0;
    int m_spaceGeneration = 0;
    std::string m_runtimeName = "PICO Neo 2 (legacy PVR)";
    int64_t m_epochNs = 0;          // monotonic anchor for ToMonotonicNs
    int64_t m_lastDiagNs = 0;       // 5s periodic health log anchor
    int64_t m_frameStartNs = 0;     // BeginFrame start for one-vsync trailing pacing
    int64_t m_eyeRetryAfterNs = 0;  // backoff after failed blocking Pvr_SetTrackingMode
    int m_boundEye = -1;
    std::array<std::array<XrSwapchainGl, 2>, 2> m_eyeSlots{};
    std::array<Pose, 2> m_lastEyePoses{};
    std::array<Pose, 2> m_vrRenderEyePoses{};
    std::array<Quat, 2> m_lastGoodQuats{{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f, 1.f}}};
    GLsync m_frameFence = nullptr;

    template <typename Fn>
    Fn Resolve(const char* name) const {
        return m_sdk ? reinterpret_cast<Fn>(dlsym(m_sdk, name)) : nullptr;
    }
};

}  // namespace rv

#endif  // RINCAST_PICO_LEGACY
