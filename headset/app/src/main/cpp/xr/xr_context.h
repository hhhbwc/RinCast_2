// OpenXR session management for the RinCast headset app (OpenGL ES).
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <time.h>
#ifdef __ANDROID__
#include <jni.h>
#endif

#include "xr_loader.h"  // OpenXR itself, from the loader picked at run time

#include <mutex>
#include <string>
#include <vector>

#include "../gfx/gl.h"
#include "../gfx/math.h"

#include "ixr_backend.h"  // IXrBackend: the runtime seam (see the header for why it's inert)
#include "xr_session_logic.h"

struct android_app;

namespace rv {

inline Pose ToPose(const XrPosef& p) {
    return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
            {p.position.x, p.position.y, p.position.z}};
}
inline XrPosef ToXr(const Pose& p) {
    XrPosef x;
    x.orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    x.position = {p.position.x, p.position.y, p.position.z};
    return x;
}

// A swapchain with one FBO (+ shared depth) per image.
// NOTE: the offline gate (test-generation-contracts.py) asserts on this struct's
// `role` field living here — keep the definition in this header.
struct XrSwapchainGl {
    XrSwapchain handle = XR_NULL_HANDLE;
    int width = 0, height = 0;
    std::vector<GLuint> images;
    std::vector<GLuint> fbos;
    GLuint depth = 0;
    uint32_t acquired = 0;
    bool imageAcquired = false;
    bool imageWaited = false;  // true only after xrWaitSwapchainImage == XR_SUCCESS
    // ROUND32 H2: the bounded-wait state (xr_session_logic.h decides, this stores). `waitFailed`
    // counts consecutive waits that did not return XR_SUCCESS for the image held right now; when it
    // reaches the limit `needsRecreate` goes up, which is how the app is told to destroy and build a
    // new swapchain instead of parking on a fence that will never be satisfied.
    int waitFailed = 0;
    bool needsRecreate = false;
    int64_t gaveUpNs = 0;  // when needsRecreate went up; expires (SwapchainGiveUpExpired) so a
                           // swapchain nobody rebuilds gets its wait retried
    std::string role = "swapchain";
};

struct EyeView {
    Pose pose;
    XrFovf fov;
    Mat4 projection;
    Mat4 view;
};

struct FrameState {
    XrTime predictedDisplayTime = 0;
    XrDuration period = 0;
    bool shouldRender = false;
    bool viewsValid = false;
    EyeView eyes[2];
    Pose head;
    bool headValid = false;
};

class XrContext : public IXrBackend {
   public:
    // In two steps, so the headset's family is known before the session starts: `extensions`
    // are turned on where the runtime has them.
    bool Init(android_app* app, const std::vector<const char*>& extensions) override;
    // The stage first instead of the local floor; velocities from poses rather than the runtime's.
    bool StartSession(bool preferStage, bool velocitiesFromPoses) override;
    void Shutdown() override;
    const std::string& RuntimeName() const override { return m_runtimeName; }
    void SetCompatPlainOpenXr(bool v) { m_compatPlainOpenXr = v; }
    bool IsCompatPlainOpenXr() const { return m_compatPlainOpenXr; }

    // Returns false if the app should exit.
    bool PollEvents() override;
    bool Running() const override { return m_running; }
    bool Focused() const override { return m_state == XR_SESSION_STATE_FOCUSED; }
    bool Visible() const override { return m_state == XR_SESSION_STATE_VISIBLE || m_state == XR_SESSION_STATE_FOCUSED; }

    bool BeginFrame(FrameState& frame) override;
    // Renders into the eye swapchain image; returns its FBO bound.
    bool BindEye(int eye) override;
    void EndFrame(const FrameState& frame, const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                  bool projectionHasAlpha, const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                  bool eyeLayer = true, int displayDeltaFrames = 0) override;

    bool CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth, XrSwapchainGl& out,
                         int mipCount = 1, const char* role = "swapchain") override;
    bool DestroySwapchain(XrSwapchainGl& sc) override;
    GLuint AcquireImage(XrSwapchainGl& sc) override;  // returns FBO
    bool ReleaseImage(XrSwapchainGl& sc) override;
    bool IsSrgbSwapchain() const override { return m_srgbSwapchain; }
    int64_t ColorSwapchainFormat() const override { return m_colorSwapchainFormat; }
    // ROUND18 L8-TELEM: image count of the swapchain CreateSwapchain made last (the VR stream's
    // queue depth, when read right after its swapchain is built).
    uint32_t SwapchainImages() const override { return m_swapchainImages; }

    bool LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel = nullptr,
                     Vec3* angVel = nullptr) override;

    // Display refresh rate (XR_FB_display_refresh_rate)
    std::vector<float> RefreshRates() const override { return m_refreshRates; }
    float RefreshRate() const override;
    void SetRefreshRate(float hz) override;
    void KeepRefreshRate() override;  // once a frame: asks again while the display isn't at the rate asked for

    // Passthrough (XR_FB_passthrough)
    bool PassthroughSupported() const { return m_passthrough != XR_NULL_HANDLE || m_alphaBlend; }
    void SetPassthrough(bool enable) override;
    bool PassthroughMaskSupported() const {
        return m_passthrough && HasExtension(XR_FB_TRIANGLE_MESH_EXTENSION_NAME) &&
               HasExtension(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME);
    }
    // App-space projected camera geometry, composited above the game and all UI layers.
    bool UpdatePassthroughMask(const std::vector<XrVector3f>& vertices, const std::vector<uint32_t>& indices, XrTime time);
    bool PassthroughMaskActive() const { return m_maskActive; }
    const std::string& PassthroughMaskError() const { return m_maskError; }
    // Dynamic CPU/GPU performance level (sustained low in Home/desktop, sustained high in VR load).
    void SetPerformanceLevels(bool high = false);
    bool PassthroughActive() const override { return m_passthroughActive; }
    bool HasPassthroughLayer() const {
        return m_passthroughActive && m_passthroughLayer != XR_NULL_HANDLE && !m_passthroughFallbackAlpha;
    }

    XrInstance Instance() const { return m_instance; }
    XrSession Session() const { return m_session; }
    XrSpace AppSpace() const override {
        std::lock_guard<std::mutex> lock(m_spaceMutex);
        return m_appSpace;
    }
    // The stage rather than the local floor, when the runtime has one. Between frames only.
    void SetPreferStage(bool stage) override;
    XrSpace ViewSpace() const override { return m_viewSpace; }
    XrSystemId System() const { return m_system; }
    int EyeWidth() const { return m_eyes[0].width; }
    int EyeHeight() const { return m_eyes[0].height; }
    uint32_t RecommendedWidth() const override { return m_recommendedWidth; }
    uint32_t RecommendedHeight() const override { return m_recommendedHeight; }
    uint32_t MaxSwapchainWidth() const override { return m_maxSwapchainWidth; }
    uint32_t MaxSwapchainHeight() const override { return m_maxSwapchainHeight; }
    uint32_t MaxLayerCount() const { return m_maxLayerCount; }
    bool HasExtension(const char* name) const;
    bool CylinderLayers() const override { return m_cylinder; }
    bool LayerSettings() const override { return m_layerSettings; }
    bool HandTracking() const { return m_handTracking; }
    // Recentering / boundary changes: incremented whenever the app space moves.
    int SpaceGeneration() const override { return m_spaceGeneration; }
    int64_t ToMonotonicNs(XrTime t) const override;
    XrTime FromMonotonicNs(int64_t ns) const override;
    bool HeadsetMounted() const override { return m_mounted; }

   private:
    bool InitEgl();
    bool CreateInstance(android_app* app, const std::vector<const char*>& extra);
    bool CreateSession(bool preferStage);
    bool CreateAppSpace();
    void HandleStateChange(XrSessionState state);
    void RetryRetiredSwapchains();

    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    EGLSurface m_surface = EGL_NO_SURFACE;
    EGLConfig m_config = nullptr;

    XrInstance m_instance = XR_NULL_HANDLE;
    XrSystemId m_system = XR_NULL_SYSTEM_ID;
    XrSession m_session = XR_NULL_HANDLE;
    XrSpace m_appSpace = XR_NULL_HANDLE;
    // LocateSpace runs on the app's pose thread as well: the app space isn't replaced under it.
    mutable std::mutex m_spaceMutex;
    XrReferenceSpaceType m_appSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    bool m_preferStage = false;
    XrSpace m_viewSpace = XR_NULL_HANDLE;
    XrSessionState m_state = XR_SESSION_STATE_UNKNOWN;
    bool m_running = false;
    // ROUND32 H1 (review C-6): whether xrEndSession still has to run for this session. Begins with
    // xrBeginSession (READY) and is closed again on STOPPING / LOSS_PENDING / EXITING and in
    // Shutdown(); xrDestroySession is only legal once it is, so this cannot simply be m_running.
    bool m_sessionEnded = true;
    bool m_mounted = true;
    int m_spaceGeneration = 0;
    std::vector<std::string> m_extensions;
    std::string m_runtimeName;
    bool m_srgbSwapchain = true;
    int64_t m_colorSwapchainFormat = GL_SRGB8_ALPHA8;
    uint32_t m_recommendedWidth = 0, m_recommendedHeight = 0;
    uint32_t m_maxSwapchainWidth = 0, m_maxSwapchainHeight = 0;
    uint32_t m_maxLayerCount = 0;
    XrSwapchainGl m_eyes[2];
    std::vector<XrSwapchainGl> m_retiredSwapchains;
    uint32_t m_swapchainImages = 0;  // ROUND18 L8-TELEM: image count of the swapchain created last
    std::vector<float> m_refreshRates;
    void EnumerateRefreshRates();  // R2: swapchain-time ask, repeated at READY when it came back empty
    float m_requestedHz = 0;
    float m_targetHz = 0;  // the supported rate nearest m_requestedHz
    int64_t m_refreshCheckNs = 0;
    bool m_rateLoweredBySystem = false;  // the headset moved the display off the rate asked for (heat)
    bool m_cylinder = false;
    // Linux: the runtime takes the GL ES context under XR_KHR_opengl_enable (no ES extension).
    [[maybe_unused]] bool m_glNotEs = false;
    bool m_layerSettings = false;
    bool m_handTracking = false;
    bool m_velocitiesFromPoses = false;

    XrPassthroughFB m_passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB m_passthroughLayer = XR_NULL_HANDLE;
    bool m_passthroughActive = false;
    void DestroyPassthroughMask();
    friend struct PassthroughMaskTest;
    XrPassthroughLayerFB m_maskLayer = XR_NULL_HANDLE;
    XrTriangleMeshFB m_maskMesh = XR_NULL_HANDLE;
    XrGeometryInstanceFB m_maskGeometry = XR_NULL_HANDLE;
    bool m_maskActive = false;
    int64_t m_maskRetryNs = 0;
    std::string m_maskError;
    uint32_t m_maskVertexCapacity = 0, m_maskTriangleCapacity = 0, m_maskVertexCount = 0;
    std::vector<uint32_t> m_maskIndices;
    PFN_xrTriangleMeshBeginUpdateFB m_maskBegin = nullptr;
    PFN_xrTriangleMeshGetVertexBufferFB m_maskGetVertices = nullptr;
    PFN_xrTriangleMeshGetIndexBufferFB m_maskGetIndices = nullptr;
    PFN_xrTriangleMeshEndUpdateFB m_maskEnd = nullptr;
    PFN_xrTriangleMeshBeginVertexBufferUpdateFB m_maskBeginVertices = nullptr;
    PFN_xrTriangleMeshEndVertexBufferUpdateFB m_maskEndVertices = nullptr;
    PFN_xrGeometryInstanceSetTransformFB m_maskTransform = nullptr;
    // Runtimes without XR_FB_passthrough (Android XR) show the cameras behind a frame submitted
    // with the alpha-blend environment mode instead.
    bool m_alphaBlend = false;
    bool m_alphaBlendSupported = false;
    bool m_passthroughFallbackAlpha = false;
    XrEnvironmentBlendMode m_defaultBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;

    PFN_xrConvertTimespecTimeToTimeKHR m_fromTimespec = nullptr;
    PFN_xrConvertTimeToTimespecTimeKHR m_toTimespec = nullptr;
    bool m_compatPlainOpenXr = false;
    bool m_perfSet = false;
    bool m_perfHigh = false;
    int64_t m_measuredPeriodNs = 0;
};

const char* XrResultString(XrResult r);

}  // namespace rv
