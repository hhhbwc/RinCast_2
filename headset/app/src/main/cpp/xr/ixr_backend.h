// Minimal XR session/frame contract shared by every headset backend.
//
// WHY THIS EXISTS
// --------------
// The stock path uses OpenXR (XrContext). The PICO Neo 2 has no OpenXR runtime and
// uses the legacy PVR SDK instead. App::Frame and friends used to call XrContext
// directly (~129 call sites, plus Headset/XrInput/face/body all take XrContext&).
// Rewriting all of that blind, with no Neo 2 to run it on, cannot be verified —
// so the switch-over is deliberately left until a device is available.
//
// This interface is the seam prepared for that switch. FrameState/XrSwapchainGl
// are only used by reference here, so they are forward-declared: xr_context.h
// keeps its POD definitions verbatim (the offline gate asserts on them), adds
// the base class + `override`, and changes NO call site or behaviour.
//
// Nothing is switched over yet: on standard/quest1 App still holds XrContext by
// value and these virtuals are never dispatched. Compile-time scaffolding only.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "xr_loader.h"     // XrSpace/XrTime/XrCompositionLayerBaseHeader (PODs)
#include "../gfx/gl.h"     // GLuint
#include "../gfx/math.h"   // Pose, Vec3

struct android_app;

namespace rv {

struct FrameState;     // defined in xr_context.h (kept there for the gate anchors)
struct XrSwapchainGl;  // defined in xr_context.h

// The capabilities App::Frame / RenderEyes / BuildLayers actually need from a
// runtime. Deliberately limited to the session + frame + swapchain + timing calls
// on `m_xr`; input and headset-family features stay on their existing objects.
class IXrBackend {
   public:
    virtual ~IXrBackend() = default;

    // ---- session lifecycle -------------------------------------------------
    virtual bool Init(android_app* app, const std::vector<const char*>& extensions) = 0;
    virtual bool StartSession(bool preferStage, bool velocitiesFromPoses) = 0;
    virtual void Shutdown() = 0;
    virtual bool PollEvents() = 0;
    virtual bool Running() const = 0;
    virtual bool Visible() const = 0;
    virtual bool Focused() const = 0;
    virtual const std::string& RuntimeName() const = 0;

    // ---- frame loop --------------------------------------------------------
    virtual bool BeginFrame(FrameState& frame) = 0;
    virtual bool BindEye(int eye) = 0;
    virtual void EndFrame(const FrameState& frame,
                          const std::vector<const XrCompositionLayerBaseHeader*>& underlays,
                          bool projectionHasAlpha,
                          const std::vector<const XrCompositionLayerBaseHeader*>& overlays,
                          bool eyeLayer = true, int displayDeltaFrames = 0) = 0;

    // ---- swapchains --------------------------------------------------------
    virtual bool CreateSwapchain(int width, int height, int64_t format, int arraySize, bool withDepth,
                                 XrSwapchainGl& out, int mipCount = 1, const char* role = "swapchain") = 0;
    virtual bool DestroySwapchain(XrSwapchainGl& sc) = 0;
    virtual GLuint AcquireImage(XrSwapchainGl& sc) = 0;
    virtual bool ReleaseImage(XrSwapchainGl& sc) = 0;
    virtual bool IsSrgbSwapchain() const = 0;
    virtual int64_t ColorSwapchainFormat() const = 0;
    virtual uint32_t SwapchainImages() const = 0;

    // ---- timing ------------------------------------------------------------
    virtual int64_t ToMonotonicNs(XrTime t) const = 0;
    virtual XrTime FromMonotonicNs(int64_t ns) const = 0;

    // ---- display / capabilities -------------------------------------------
    virtual float RefreshRate() const = 0;
    virtual std::vector<float> RefreshRates() const = 0;
    virtual void SetRefreshRate(float hz) = 0;
    virtual void KeepRefreshRate() = 0;
    virtual uint32_t RecommendedWidth() const = 0;
    virtual uint32_t RecommendedHeight() const = 0;
    virtual uint32_t MaxSwapchainWidth() const { return 0; }
    virtual uint32_t MaxSwapchainHeight() const { return 0; }
    virtual bool CylinderLayers() const = 0;
    virtual bool LayerSettings() const = 0;
    virtual bool PassthroughActive() const = 0;
    virtual void SetPassthrough(bool enable) = 0;
    virtual bool HeadsetMounted() const = 0;
    virtual int SpaceGeneration() const = 0;

    // ---- spaces ------------------------------------------------------------
    virtual XrSpace AppSpace() const = 0;
    virtual XrSpace ViewSpace() const = 0;
    virtual void SetPreferStage(bool stage) = 0;
    virtual bool LocateSpace(XrSpace space, XrTime time, Pose& pose, Vec3* linVel = nullptr,
                             Vec3* angVel = nullptr) = 0;
};

}  // namespace rv
