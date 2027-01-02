// What differs between headsets. The app itself is the same on every headset; each family adds
// what only it has here, in headsets/<family>: its controllers, body trackers, face tracking and
// the permissions they need. A runtime that isn't a known family gets the plain OpenXR parts.
#pragma once

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../xr/xr_context.h"
#include "app/strings.h"
#include "rc/protocol.h"

namespace rv {

#ifdef RINCAST_PICO_LEGACY
class PicoLegacyBackend;
#endif

// An interaction profile the app suggests bindings for.
struct ControllerProfile {
    const char* path;
    const char* extension = nullptr;  // that the runtime must have, or nullptr for a core profile
    bool thumbrest = false;           // /input/thumbrest/touch
    bool touchSensors = true;         // a, b, x, y, trigger and thumbstick touch
};

struct TrackedArm {
    bool valid = false;
    Vec3 shoulder, elbow, wrist;  // app space, meters
};

class Headset {
   public:
    virtual ~Headset() = default;

    // Every extension of every family; the context turns on those the runtime has.
    static std::vector<const char*> Extensions();
    // The family of the runtime the instance was created with.
    static std::unique_ptr<Headset> Create(XrContext& xr);

    virtual const char* Family() const { return "OpenXR"; }
    // Where the user allows permissions, for hints: "Quest settings".
    virtual const char* SettingsName() const {
        static constexpr const char* kKey = "device.headset.settings";
        const char* localized = Tr(kKey);
        return (localized && std::strcmp(localized, kKey) != 0) ? localized : "the headset's settings";
    }

    // The panel's pixels per eye: what 100% of the VR resolution means. False where the
    // headset isn't known; then it's the runtime's recommended size, which is well below the
    // panel on a Quest (1440x1584 against 1832x1920 on a Quest 2).
    virtual bool PanelSize(uint32_t& width, uint32_t& height) const { return false; }
    // 100% of the VR resolution: the panel, or the recommended size where that isn't known.
    void FullResolution(const XrContext& xr, uint32_t& width, uint32_t& height) const {
        if (PanelSize(width, height)) return;
        width = xr.RecommendedWidth();
        height = xr.RecommendedHeight();
    }

    // Controllers, in order of preference. Every family has the Khronos simple profile too.
    virtual std::vector<ControllerProfile> Controllers() const;

    // The stage rather than the local floor as the app's space, where the family's trackers
    // are placed in the stage.
    virtual bool PreferStageSpace() const { return false; }
    // Some runtimes report velocities in the wrong space; then they're worked out from poses.
    virtual bool VelocitiesFromPoses() const { return false; }

    // Body trackers for SteamVR, in rc::BodyTracker order.
    virtual bool BodySupported(const XrContext&) const { return false; }
    virtual const char* BodyHint() const { return nullptr; }
    // A short status line for the settings, e.g. how many trackers are connected; empty for none.
    virtual std::string BodyStatus() const { return {}; }
    // Starts tracking when needed. False while the body isn't tracked.
    virtual bool LocateBody(XrContext&, XrTime, rc::BodyTrackingPayload&) { return false; }
    virtual void StopBody() {}
    virtual bool ArmsSupported(const XrContext&) const { return false; }
    virtual bool LocateArms(XrContext&, XrTime, TrackedArm (&)[2]) { return false; }
    // The Quest can't track the body and fingers on controllers at the same time.
    virtual bool BodyExcludesFingers() const { return false; }
    // A button beside the setting, such as "Calibrate": its label, or nullptr for none.
    virtual const char* BodyAction() const { return nullptr; }
    virtual void RunBodyAction(XrContext&) {}

    // Face and eyes, for avatars (VRCFaceTracking on the PC).
    virtual bool FaceSupported(const XrContext&) const { return false; }
    virtual const char* FaceHint() const { return Tr("device.faceHint"); }
    virtual bool ReadFace(XrContext&, XrTime, rc::FaceTrackingPayload&) { return false; }
    virtual void StopFace() {}

    // Where the eyes look, for foveated encoding: the family's own eye tracking. Elsewhere the
    // app asks XR_EXT_eye_gaze_interaction (XrInput), with GazePermissions() all the same.
    virtual bool GazeSupported(const XrContext&) const { return false; }
    virtual bool ReadGaze(XrContext&, XrTime, rc::GazePayload&) { return false; }
    virtual void StopGaze() {}
    virtual std::vector<std::string> GazePermissions() const {
#ifdef __ANDROID__
        return {"android.permission.EYE_TRACKING_FINE"};
#else
        return {};
#endif
    }

    // Asked for when the app starts: what basic input needs (standard Android OpenXR hand tracking).
    virtual std::vector<std::string> StartupPermissions() const {
#ifdef __ANDROID__
        return {"android.permission.HAND_TRACKING"};
#else
        return {};
#endif
    }
    // Asked for the first time the feature is turned on.
    virtual std::vector<std::string> BodyPermissions() const { return {}; }
    virtual std::vector<std::string> FacePermissions() const { return {}; }

#ifdef RINCAST_PICO_LEGACY
    static std::unique_ptr<Headset> Create(PicoLegacyBackend& xr);
    void FullResolution(const PicoLegacyBackend& xr, uint32_t& width, uint32_t& height) const;
    virtual bool BodySupported(const PicoLegacyBackend&) const { return false; }
    virtual bool LocateBody(PicoLegacyBackend&, XrTime, rc::BodyTrackingPayload&) { return false; }
    virtual bool ArmsSupported(const PicoLegacyBackend&) const { return false; }
    virtual bool LocateArms(PicoLegacyBackend&, XrTime, TrackedArm (&)[2]) { return false; }
    virtual void RunBodyAction(PicoLegacyBackend&) {}
    virtual bool FaceSupported(const PicoLegacyBackend&) const { return false; }
    virtual bool ReadFace(PicoLegacyBackend&, XrTime, rc::FaceTrackingPayload&) { return false; }
    virtual bool GazeSupported(const PicoLegacyBackend&) const { return false; }
    virtual bool ReadGaze(PicoLegacyBackend&, XrTime, rc::GazePayload&) { return false; }
#endif
};

// An Android system property ("ro.product.device"); empty elsewhere.
std::string SystemProperty(const char* name);

std::unique_ptr<Headset> CreateQuestHeadset();
std::unique_ptr<Headset> CreatePicoHeadset(XrContext& xr);
std::unique_ptr<Headset> CreateAndroidXrHeadset();
std::unique_ptr<Headset> CreateHtcHeadset();
// Enabled where the runtime has it, to recognize Android XR (Samsung Galaxy XR).
inline constexpr const char* kAndroidXrMarkerExtension = "XR_ANDROID_unbounded_reference_space";

}  // namespace rv
