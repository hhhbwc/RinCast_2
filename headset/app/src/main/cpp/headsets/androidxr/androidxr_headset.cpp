// Android XR (Samsung Galaxy XR): its controllers answer to the Touch profile, and hand tracking,
// most people's main input there, is a permission the user grants at run time.
#include "../headset.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

#include "rc/platform.h"

namespace rv {

namespace {

class AndroidXrHeadset : public Headset {
   public:
    const char* Family() const override { return "Android XR"; }
    const char* SettingsName() const override {
        static constexpr const char* kKey = "device.androidxr.settings";
        const char* localized = Tr(kKey);
        return (localized && std::strcmp(localized, kKey) != 0) ? localized : "Android XR settings";
    }

    // The Galaxy XR, the one Android XR headset so far.
    // ROUND32 H6 (review C-14): case-folded substring match. The properties are build-dependent
    // ("Galaxy XR", "SM-I130B", and PICO-style lowercase codenames in enterprise images), and the old
    // exact-case probes silently missed them and fell back to the runtime's recommended size.
    bool PanelSize(uint32_t& width, uint32_t& height) const override {
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        };
        const std::string model = lower(SystemProperty("ro.product.model"));
        const std::string device = lower(SystemProperty("ro.product.device"));
        auto has = [](const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; };
        if (has(model, "galaxy xr") || has(model, "galaxyxr") || has(device, "galaxyxr") ||
            has(device, "galaxy xr") || has(model, "sm-i130") || has(device, "sm-i130")) {
            width = 3552, height = 3840;
            return true;
        }
        return false;
    }

    // Hands are how most people use the Galaxy XR, so this is asked for right away rather than
    // when a feature is turned on. The hand trackers start once it's granted (XrInput retries).
    std::vector<std::string> StartupPermissions() const override { return {"android.permission.HAND_TRACKING"}; }
    // Its eye tracking is XR_EXT_eye_gaze_interaction's.
    std::vector<std::string> GazePermissions() const override { return {"android.permission.EYE_TRACKING_FINE"}; }
};

}  // namespace

std::unique_ptr<Headset> CreateAndroidXrHeadset() { return std::make_unique<AndroidXrHeadset>(); }

}  // namespace rv
