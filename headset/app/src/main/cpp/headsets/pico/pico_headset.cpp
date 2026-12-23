// PICO 4, PICO 4 Ultra and Neo3: their controllers, the Motion Trackers and face tracking.
#include "../headset.h"

#include <mutex>

#include "app/strings.h"
#include "pico_body.h"
#include "pico_face.h"
#include "rc/platform.h"

namespace rv {

namespace {

class PicoHeadset : public Headset {
   public:
    explicit PicoHeadset(XrContext& xr) : m_xr(xr) {
        m_body.Init(xr);
        m_face.Init(xr);
    }

    ~PicoHeadset() override {
        std::lock_guard<std::mutex> lock(m_bodyMutex);
        m_body.Stop();
        m_face.Stop();
    }

    const char* Family() const override { return "PICO"; }
    const char* SettingsName() const override { return Tr("device.pico.settings"); }

    bool PanelSize(uint32_t& width, uint32_t& height) const override {
        // Neo 2 / Neo 2 Eye (3840x2160 total, 1920x2160 per eye), Neo3, and PICO 4 / 4 Ultra.
        struct CachedPanel {
            bool valid = false;
            uint32_t width = 0;
            uint32_t height = 0;
        };
        static const CachedPanel kPanel = []() {
            CachedPanel res;
            const std::string model = SystemProperty("ro.product.model");
            const std::string device = SystemProperty("ro.product.device");
            if (model.find("Neo 2") != std::string::npos || model.find("Neo2") != std::string::npos ||
                device == "PICOA7B10" || model.find("A7B10") != std::string::npos) {
                res.width = 1920;
                res.height = 2160;
                res.valid = true;
            } else if (model.find("Neo3") != std::string::npos || model.find("Neo 3") != std::string::npos) {
                res.width = 1832;
                res.height = 1920;
                res.valid = true;
            } else if (model.find("Phoenix") != std::string::npos || model.find("A8110") != std::string::npos ||
                       model.find("PICO 4") != std::string::npos || model.find("Pico 4") != std::string::npos ||
                       model.find("A9210") != std::string::npos) {
                res.width = 2160;
                res.height = 2160;
                res.valid = true;
            }
            return res;
        }();
        if (!kPanel.valid) return false;
        width = kPanel.width;
        height = kPanel.height;
        return true;
    }

    std::vector<ControllerProfile> Controllers() const override {
        // No thumbrest on any of them. The PICO 4 Ultra's controllers have two profiles: PICO's
        // own and the registered one.
        // ROUND32 H4 (review C-4): both Ultra paths are suggested, newest spelling first, and the
        // runtime picks the one that matches the connected controller - xr_input.cpp validates every
        // profile and only logs (and skips) the ones it rejects, so a wrong candidate costs a log line.
        // Order basis: the vendored header defines XR_BD_ultra_controller_interaction as a
        // guard-only extension (openxr.h:9838-9841), so it publishes no profile path; the "_bd"
        // suffix exists nowhere else in the tree nor in a reachable registry, while NVIDIA CloudXR
        // (controller_hand_tracking.html, fetched 2026-12-22) serves a PICO 4 Ultra through
        // ".../pico4_controller" and PICO's own Epic-forum answer (topic 2704893, 2026-01-27) says a
        // pico4 binding auto-maps to Ultra and later. So: un-suffixed Ultra path first, the old
        // "_bd" string as the private-loader fallback, then the PICO 4 paths that must work anyway.
        // Which one a real 4U accepts is a device check (report).
        return {
            {"/interaction_profiles/bytedance/pico_ultra_controller", XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
            {"/interaction_profiles/bytedance/pico_ultra_controller_bd", XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
            {"/interaction_profiles/bytedance/pico4s_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
            {"/interaction_profiles/bytedance/pico4_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
            {"/interaction_profiles/bytedance/pico_neo3_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
            {"/interaction_profiles/oculus/touch_controller", nullptr, false, true},
            {"/interaction_profiles/khr/generic_controller", "XR_KHR_generic_controller", false, false},
        };
    }

    // The Motion Trackers are placed on the stage. PICO's velocities are in another space than
    // its poses (ALVR works them out from poses too).
    bool PreferStageSpace() const override { return true; }
    bool VelocitiesFromPoses() const override { return true; }

    bool BodySupported(const XrContext&) const override { return m_body.Supported(); }
    const char* BodyHint() const override { return Tr("device.pico.bodyHint"); }
    std::string BodyStatus() const override {
        // Asked every frame while the settings show; the trackers don't change that fast.
        std::lock_guard<std::mutex> lock(m_bodyMutex);
        const int64_t now = rc::NowNs();
        if (!m_statusValid || now < m_statusAt || now - m_statusAt > 500'000'000) {
            m_status = m_body.Status(m_xr);
            m_statusAt = now;
            m_statusValid = true;
        }
        return m_status;
    }
    bool LocateBody(XrContext& xr, XrTime time, rc::BodyTrackingPayload& out) override {
        std::lock_guard<std::mutex> lock(m_bodyMutex);
        return m_body.Locate(xr, time, out);
    }
    void StopBody() override {
        std::lock_guard<std::mutex> lock(m_bodyMutex);
        m_body.Stop();
        m_statusValid = false;
    }
    const char* BodyAction() const override { return m_body.CanCalibrate() ? "Calibrate" : nullptr; }
    void RunBodyAction(XrContext& xr) override {
        m_body.Calibrate(xr);
        std::lock_guard<std::mutex> lock(m_bodyMutex);
        m_statusValid = false;
    }

    bool FaceSupported(const XrContext&) const override { return m_face.Supported(); }
    bool ReadFace(XrContext& xr, XrTime time, rc::FaceTrackingPayload& out) override { return m_face.Read(xr, time, out); }
    void StopFace() override { m_face.Stop(); }
    // Hand tracking was never asked for here: the override returned nothing, so XR_EXT_hand_tracking
    // came up with the permission ungranted and the hands stayed invisible. PICO's hand tracking is
    // its own (PICO OS >= 5.13, Neo3 / 4 / 4 Ultra: https://developer-cn.picoxr.com/document/unity-openxr/hand-tracking/,
    // which says the user gets a permission prompt when such an app starts) and carries PICO's
    // vendor permission name, already declared in the manifest; the Android XR name is kept as the
    // second entry for the PICO OS 6 / Android XR based runtime, where it is Google's dangerous
    // permission (https://developer.android.com/develop/xr/openxr/get-started). An ungrantable name
    // is reported denied without a dialog, so asking for both costs nothing.
    std::vector<std::string> StartupPermissions() const override {
        return {"com.picovr.permission.HAND_TRACKING", "android.permission.HAND_TRACKING"};
    }
    // Eye tracking (PICO 4 Pro and Enterprise) through XR_EXT_eye_gaze_interaction.
    std::vector<std::string> GazePermissions() const override { return {"com.picovr.permission.EYE_TRACKING"}; }
    std::vector<std::string> FacePermissions() const override {
        // The microphone too: PICO's face tracking listens to it.
        return {"com.picovr.permission.FACE_TRACKING", "com.picovr.permission.EYE_TRACKING", "android.permission.RECORD_AUDIO"};
    }

   private:
    XrContext& m_xr;
    mutable std::mutex m_bodyMutex;
    mutable PicoBody m_body;
    PicoFace m_face;
    mutable std::string m_status;
    mutable int64_t m_statusAt = 0;
    mutable bool m_statusValid = false;
};

}  // namespace

std::unique_ptr<Headset> CreatePicoHeadset(XrContext& xr) { return std::make_unique<PicoHeadset>(xr); }

}  // namespace rv

