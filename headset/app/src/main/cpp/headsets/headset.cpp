#include "headset.h"

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>

#include "pico/pico_extensions.h"
#include "rc/platform.h"
#ifdef RINCAST_PICO_LEGACY
#include "../xr/pico_legacy_backend.h"
#endif

namespace rv {

std::string SystemProperty(const char* name) {
#ifdef __ANDROID__
    if (!name || name[0] == '\0') return {};
    char value[PROP_VALUE_MAX] = {};
    const int len = __system_property_get(name, value);
    if (len <= 0) return {};
    const size_t safeLen = std::min(static_cast<size_t>(len), sizeof(value) - 1);
    return std::string(value, safeLen);
#else
    (void)name;
    return {};
#endif
}

std::vector<const char*> Headset::Extensions() {
    return {
        // Quest
        XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME,
        XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME,
        XR_FB_BODY_TRACKING_EXTENSION_NAME,
        XR_META_BODY_TRACKING_FULL_BODY_EXTENSION_NAME,
        XR_META_BODY_TRACKING_FIDELITY_EXTENSION_NAME,
        XR_FB_FACE_TRACKING2_EXTENSION_NAME,
        XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME,
        // PICO
        XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME,
        XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME,
        XR_BD_BODY_TRACKING_EXTENSION_NAME,
        XR_BD_BODY_TRACKING_AUXILIARY_METRICS_EXTENSION_NAME,
        XR_BD_FACIAL_SIMULATION_EXTENSION_NAME,
        kBdMotionTrackingExtension,
        kPicoConfigurationExtension,
        // HTC Vive
        XR_HTC_VIVE_FOCUS3_CONTROLLER_INTERACTION_EXTENSION_NAME,
        XR_HTC_HAND_INTERACTION_EXTENSION_NAME,
        // Play For Dream / YVR
        "XR_YVR_controller_interaction",
        // Android XR
        kAndroidXrMarkerExtension,
        // Standard cross-runtime controller & hand interaction profiles
        "XR_KHR_generic_controller",
        "XR_EXT_hand_interaction",
        // Any: where the eyes look, for foveated encoding
        XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME,
    };
}

std::vector<ControllerProfile> Headset::Controllers() const {
    // Return standard Touch-compatible layouts in order of preference.
    // XrInput gracefully binds whichever profile the runtime supports: every entry is suggested and
    // the ones the runtime refuses are logged and skipped (xr_input.cpp), so a candidate that does
    // not exist costs a log line and nothing else. That is why the PICO 4 Ultra is listed twice
    // below rather than guessed at once - see the comment there.
    return {
        {"/interaction_profiles/oculus/touch_controller", nullptr, true, true},
        // ROUND32 H4 (review C-4): the Ultra's interaction path, newest spelling first.
        // XR_BD_ultra_controller_interaction is Bytedance's own extension, but in the vendored header
        // (third_party/openxr/openxr/openxr.h:9838-9841) it is a preprocessor-guard-only extension:
        // no struct, no function, and therefore no published profile path to copy. Evidence for the
        // spelling, weakest last:
        //  - the "_bd" suffix is the only such suffix in this tree's 17 profile strings and appears in
        //    no reachable registry/doc => suspect a typo, but it may be a private-loader variant, so it
        //    stays as the second candidate ("H��", as the review asks);
        //  - NVIDIA CloudXR (docs.nvidia.com/cloudxr-sdk/latest/usr_guide/cloudxr_runtime/
        //    controller_hand_tracking.html, fetched 2026-12-22) maps a PICO 4 Ultra client to
        //    "/interaction_profiles/bytedance/pico4_controller" - no Ultra-only path at all;
        //  - PICO's own reply on the Epic OpenXR PR thread (forums.unrealengine.com topic 2704893,
        //    2026-01-27) keeps "2 Interaction profiles, pico4 and ultra" and says the runtime
        //    auto-maps pico4 bindings onto Ultra/PICO 5, so the next entry is the fallback that must
        //    work even if both Ultra strings are rejected.
        // Every entry is suggested and rejected ones only cost a WARN (xr_input.cpp:281-299), so the
        // order cannot break a working device; which Ultra path a real 4U accepts is a device check.
        {"/interaction_profiles/bytedance/pico_ultra_controller", XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/bytedance/pico_ultra_controller_bd", XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/bytedance/pico4s_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/bytedance/pico4_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/bytedance/pico_neo3_controller", XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/htc/vive_focus3_controller", XR_HTC_VIVE_FOCUS3_CONTROLLER_INTERACTION_EXTENSION_NAME, false, true},
        {"/interaction_profiles/yvr/touch_controller_yvr", "XR_YVR_controller_interaction", false, true},
        {"/interaction_profiles/htc/vive_controller", nullptr, false, true},
        {"/interaction_profiles/valve/index_controller", nullptr, false, true},
        {"/interaction_profiles/microsoft/motion_controller", nullptr, false, false},
        {"/interaction_profiles/khr/generic_controller", "XR_KHR_generic_controller", false, false},
    };
}

std::unique_ptr<Headset> Headset::Create(XrContext& xr) {
    if (xr.IsCompatPlainOpenXr()) {
        RC_LOGI("compatPlainOpenXr active: forcing generic standard OpenXR headset");
        return std::make_unique<Headset>();
    }
    std::string runtime = xr.RuntimeName();
    std::transform(runtime.begin(), runtime.end(), runtime.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const auto has = [&](const char* s) { return runtime.find(s) != std::string::npos; };
    if (has("oculus") || has("meta")) return CreateQuestHeadset();
    if (has("pico") || has("bytedance") || xr.HasExtension(XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME) ||
        xr.HasExtension(XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME))
        return CreatePicoHeadset(xr);
    if (has("htc") || has("vive") || xr.HasExtension(XR_HTC_VIVE_FOCUS3_CONTROLLER_INTERACTION_EXTENSION_NAME)) return CreateHtcHeadset();
    if (has("android xr") || has("androidxr") || xr.HasExtension(kAndroidXrMarkerExtension)) return CreateAndroidXrHeadset();
    RC_LOGI("Unknown OpenXR runtime \"%s\": plain OpenXR only", xr.RuntimeName().c_str());
    return std::make_unique<Headset>();
}

#ifdef RINCAST_PICO_LEGACY
namespace {
class PicoNeo2Headset final : public Headset {
   public:
    explicit PicoNeo2Headset(PicoLegacyBackend& xr) : m_xr(xr) {}
    ~PicoNeo2Headset() override { StopGaze(); }
    const char* Family() const override { return "PICO"; }
    const char* SettingsName() const override {
        static constexpr const char* kKey = "device.pico.settings";
        const char* localized = Tr(kKey);
        return (localized && std::strcmp(localized, kKey) != 0) ? localized : "PICO settings";
    }
    bool PanelSize(uint32_t& width, uint32_t& height) const override {
        width = pico_legacy::kNeo2EyeWidth;
        height = pico_legacy::kNeo2EyeHeight;
        return true;
    }
    std::vector<std::string> StartupPermissions() const override { return {}; }
    bool GazeSupported(const PicoLegacyBackend& xr) const override { return xr.GazeSupported(); }
    bool ReadGaze(PicoLegacyBackend& xr, XrTime, rc::GazePayload& out) override {
        out = {};
        if (!xr.GazeSupported()) return false;
        if (!xr.SetEyeTrackingEnabled(true)) return false;
        float dir[3]{};
        if (!xr.LocateGaze(dir)) return false;
        if (!std::isfinite(dir[0]) || !std::isfinite(dir[1]) || !std::isfinite(dir[2])) return false;
        const float len2 = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
        if (!std::isfinite(len2) || len2 <= 1e-6f) return false;
        const float invLen = 1.0f / std::sqrt(len2);
        const float nx = dir[0] * invLen;
        const float ny = dir[1] * invLen;
        const float nz = dir[2] * invLen;
        out.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        for (int e = 0; e < 2; ++e) {
            out.gaze[e][0] = nx;
            out.gaze[e][1] = ny;
            out.gaze[e][2] = nz;
        }
        return true;
    }
    void StopGaze() override { m_xr.SetEyeTrackingEnabled(false); }
    std::vector<std::string> GazePermissions() const override {
        return {"com.picovr.permission.EYE_TRACKING"};
    }

   private:
    PicoLegacyBackend& m_xr;
};
}  // namespace

void Headset::FullResolution(const PicoLegacyBackend& xr, uint32_t& width, uint32_t& height) const {
    if (PanelSize(width, height)) return;
    width = xr.RecommendedWidth();
    height = xr.RecommendedHeight();
}

std::unique_ptr<Headset> Headset::Create(PicoLegacyBackend& xr) {
    RC_LOGI("Neo 2: using PicoNeo2Headset (legacy PVR backend)");
    return std::make_unique<PicoNeo2Headset>(xr);
}
#endif

}  // namespace rv

