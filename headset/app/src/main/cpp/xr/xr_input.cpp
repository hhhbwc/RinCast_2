#include "xr_input.h"
#include "../input/desktop_mouse_logic.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "rc/platform.h"
#include "rc/battery.h"

namespace rv {

namespace {

XrAction CreateAction(XrActionSet set, XrActionType type, const char* name, const char* localized, XrPath* subPaths,
                      uint32_t subCount) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    ci.actionType = type;
    strcpy(ci.actionName, name);
    strcpy(ci.localizedActionName, localized);
    ci.countSubactionPaths = subCount;
    ci.subactionPaths = subPaths;
    XrAction action = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateAction(set, &ci, &action))) RC_LOGE("xrCreateAction %s failed", name);
    return action;
}

XrPath Path(XrInstance instance, const char* s) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(instance, s, &p);
    return p;
}

struct HandDiagState {
    bool initialized = false;
    bool active = false;
    bool isHand = false;
    bool aimValid = false;
    bool gripValid = false;
    bool ctrlProfile = false;
    bool handProfile = false;
    XrPath profile = XR_NULL_PATH;

    bool operator==(const HandDiagState& o) const {
        return initialized == o.initialized && active == o.active && isHand == o.isHand &&
               aimValid == o.aimValid && gripValid == o.gripValid && ctrlProfile == o.ctrlProfile &&
               handProfile == o.handProfile && profile == o.profile;
    }
    bool operator!=(const HandDiagState& o) const { return !(*this == o); }
};

struct InteractionProfileLogState {
    XrInstance instance = XR_NULL_HANDLE;
    XrSession session = XR_NULL_HANDLE;
    PFN_xrPathToString pathToString = nullptr;
    std::map<XrPath, std::string> names;
    XrPath lastProfile[2] = {XR_NULL_PATH, XR_NULL_PATH};
    bool initialized[2] = {false, false};
    XrResult lastSyncResult = XR_SUCCESS;
    bool syncInitialized = false;
    HandDiagState handDiag[2] = {};

    void ResetForSession(XrInstance inst, XrSession sess) {
        if (inst != instance) {
            instance = inst;
            names.clear();
            pathToString = nullptr;
            if (inst != XR_NULL_HANDLE) {
                PFN_xrVoidFunction fn = nullptr;
                if (XR_SUCCEEDED(xrGetInstanceProcAddr(inst, "xrPathToString", &fn)) && fn)
                    pathToString = reinterpret_cast<PFN_xrPathToString>(fn);
            }
        }
        if (sess != session) {
            session = sess;
            lastProfile[0] = lastProfile[1] = XR_NULL_PATH;
            initialized[0] = initialized[1] = false;
            lastSyncResult = XR_SUCCESS;
            syncInitialized = false;
            handDiag[0] = {};
            handDiag[1] = {};
        }
    }

    std::string Describe(XrPath p) {
        if (p == XR_NULL_PATH) return "none";
        if (auto it = names.find(p); it != names.end()) return it->second;
        if (instance != XR_NULL_HANDLE && pathToString) {
            uint32_t len = 0;
            if (XR_SUCCEEDED(pathToString(instance, p, 0, &len, nullptr)) && len > 0) {
                std::string buf(len, '\0');
                if (XR_SUCCEEDED(pathToString(instance, p, len, &len, buf.data()))) {
                    while (!buf.empty() && buf.back() == '\0') buf.pop_back();
                    if (!buf.empty()) {
                        names[p] = buf;
                        return buf;
                    }
                }
            }
        }
        return rc::StrFormat("XrPath(%llu)", static_cast<unsigned long long>(p));
    }
};

InteractionProfileLogState g_profileLog;

struct FrameProfileCache {
    XrSession session = XR_NULL_HANDLE;
    bool have[2] = {false, false};
    XrPath profile[2] = {XR_NULL_PATH, XR_NULL_PATH};
};

struct CachedHandJoints {
    XrSession session = XR_NULL_HANDLE;
    XrTime time = 0;
    bool active = false;
    float scale = 1.f;
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
};

struct FallbackPinchFilter {
    XrSession session = XR_NULL_HANDLE;
    float smoothed[2][3] = {};
    bool engaged[2][3] = {};
};

FrameProfileCache g_frameProfileCache;
std::mutex g_jointCacheMutex;
CachedHandJoints g_jointCache[2];
FallbackPinchFilter g_pinchFilter;

bool IsFiniteValidPose(const XrPosef& p) {
    const float qNormSq = p.orientation.x * p.orientation.x + p.orientation.y * p.orientation.y +
                          p.orientation.z * p.orientation.z + p.orientation.w * p.orientation.w;
    return std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z) &&
           std::isfinite(p.orientation.x) && std::isfinite(p.orientation.y) && std::isfinite(p.orientation.z) &&
           std::isfinite(p.orientation.w) && qNormSq > 1e-6f;
}

float FilterFallbackPinch(int hand, int finger, float raw) {
    constexpr float kAlpha = 0.5f;
    constexpr float kEngage = 0.65f;
    constexpr float kRelease = 0.30f;
    float& s = g_pinchFilter.smoothed[hand][finger];
    bool& on = g_pinchFilter.engaged[hand][finger];
    s = s + (raw - s) * kAlpha;
    if (!on && s >= kEngage) on = true;
    else if (on && s <= kRelease) on = false;
    // Stay strictly past App::UpdateInput's 0.65 engage / 0.35 release thresholds to avoid stuck pinch.
    if (on) return std::max(s, 0.66f);
    return std::min(s, kRelease);
}

}  // namespace

void XrInput::Shutdown() {
    if (m_instance != XR_NULL_HANDLE) {
        PFN_xrVoidFunction fn = nullptr;
        for (int i = 0; i < 2; i++) {
            if (m_trackers[i] != XR_NULL_HANDLE) {
                fn = nullptr;
                if (XR_SUCCEEDED(xrGetInstanceProcAddr(m_instance, "xrDestroyHandTrackerEXT", &fn)) && fn) {
                    reinterpret_cast<PFN_xrDestroyHandTrackerEXT>(fn)(m_trackers[i]);
                }
                m_trackers[i] = XR_NULL_HANDLE;
            }
            if (m_gripSpace[i] != XR_NULL_HANDLE) {
                xrDestroySpace(m_gripSpace[i]);
                m_gripSpace[i] = XR_NULL_HANDLE;
            }
            if (m_aimSpace[i] != XR_NULL_HANDLE) {
                xrDestroySpace(m_aimSpace[i]);
                m_aimSpace[i] = XR_NULL_HANDLE;
            }
        }
        if (m_gazeSpace != XR_NULL_HANDLE) {
            xrDestroySpace(m_gazeSpace);
            m_gazeSpace = XR_NULL_HANDLE;
        }
        if (m_set != XR_NULL_HANDLE) {
            fn = nullptr;
            if (XR_SUCCEEDED(xrGetInstanceProcAddr(m_instance, "xrDestroyActionSet", &fn)) && fn) {
                reinterpret_cast<PFN_xrDestroyActionSet>(fn)(m_set);
            }
            m_set = XR_NULL_HANDLE;
        }
    }
    m_instance = XR_NULL_HANDLE;
    m_xr = nullptr;
    m_session = XR_NULL_HANDLE;
    m_createTracker = nullptr;
    m_locateJoints = nullptr;
    m_resumeSimultaneous = nullptr;
    m_pauseSimultaneous = nullptr;
}

bool XrInput::Init(XrContext& xr, const std::vector<ControllerProfile>& profiles) {
    Shutdown();
#ifdef RINCAST_PICO_LEGACY
    m_legacy = nullptr;
#endif
    m_xr = &xr;
    m_set = XR_NULL_HANDLE;
    m_session = XR_NULL_HANDLE;
    m_gazePose = XR_NULL_HANDLE;
    m_gazeSpace = XR_NULL_HANDLE;
    m_aimSpace[0] = m_aimSpace[1] = XR_NULL_HANDLE;
    m_gripSpace[0] = m_gripSpace[1] = XR_NULL_HANDLE;
    m_aimPoseActive[0] = m_aimPoseActive[1] = false;
    m_trackers[0] = m_trackers[1] = XR_NULL_HANDLE;
    m_createTracker = nullptr;
    m_locateJoints = nullptr;
    m_resumeSimultaneous = nullptr;
    m_pauseSimultaneous = nullptr;
    m_simultaneous = false;
    m_simultaneousRetry = 0;
    m_legacyPicoSkippedExtHand = false;
    m_handRetryNs = 0;
    m_handSwitchSession = XR_NULL_HANDLE;
    m_controllerProfiles.clear();
    m_handProfiles.clear();
    m_hands[0] = {};
    m_hands[1] = {};
    m_lastGoodController[0] = {};
    m_lastGoodController[1] = {};
    m_haveLastGoodController[0] = false;
    m_haveLastGoodController[1] = false;
    g_profileLog = {};
    g_frameProfileCache = {};
    g_pinchFilter = {};
    {
        std::lock_guard lock(g_jointCacheMutex);
        g_jointCache[0] = {};
        g_jointCache[1] = {};
    }
    XrInstance inst = xr.Instance();
    if (inst == XR_NULL_HANDLE || xr.Session() == XR_NULL_HANDLE) {
        m_xr = nullptr;
        return false;
    }
    m_instance = inst;
    XrInstanceProperties runtime{XR_TYPE_INSTANCE_PROPERTIES};
    const bool legacyQuest1 = xrloader::IsQuest1() &&
        XR_SUCCEEDED(xrGetInstanceProperties(inst, &runtime)) && runtime.runtimeVersion != 0 &&
        XR_VERSION_MAJOR(runtime.runtimeVersion) <= 28;
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(si.actionSetName, "rincast");
    strcpy(si.localizedActionSetName, "RinCast");
    if (XR_FAILED(xrCreateActionSet(inst, &si, &m_set))) {
        m_xr = nullptr;
        return false;
    }
    g_profileLog.ResetForSession(inst, xr.Session());
    m_handPath[0] = Path(inst, "/user/hand/left");
    m_handPath[1] = Path(inst, "/user/hand/right");

    m_aimPose = CreateAction(m_set, XR_ACTION_TYPE_POSE_INPUT, "aim", "Aim", m_handPath, 2);
    m_gripPose = CreateAction(m_set, XR_ACTION_TYPE_POSE_INPUT, "grip", "Grip", m_handPath, 2);
    m_trigger = CreateAction(m_set, XR_ACTION_TYPE_FLOAT_INPUT, "trigger", "Trigger", m_handPath, 2);
    m_squeeze = CreateAction(m_set, XR_ACTION_TYPE_FLOAT_INPUT, "squeeze", "Squeeze", m_handPath, 2);
    m_stick = CreateAction(m_set, XR_ACTION_TYPE_VECTOR2F_INPUT, "thumbstick", "Thumbstick", m_handPath, 2);
    m_stickClick = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "thumbstick_click", "Thumbstick click", m_handPath, 2);
    m_primary = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "primary", "A / X", m_handPath, 2);
    m_secondary = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "secondary", "B / Y", m_handPath, 2);
    m_menu = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "menu", "Menu", m_handPath, 2);
    m_touchPrimary = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "touch_primary", "Touch A / X", m_handPath, 2);
    m_touchSecondary = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "touch_secondary", "Touch B / Y", m_handPath, 2);
    m_touchStick = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "touch_thumbstick", "Touch thumbstick", m_handPath, 2);
    m_touchTrigger = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "touch_trigger", "Touch trigger", m_handPath, 2);
    m_touchThumbrest = CreateAction(m_set, XR_ACTION_TYPE_BOOLEAN_INPUT, "touch_thumbrest", "Touch thumbrest", m_handPath, 2);
    m_haptic = CreateAction(m_set, XR_ACTION_TYPE_VIBRATION_OUTPUT, "haptic", "Haptic", m_handPath, 2);
    if (xr.HasExtension(XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME) ||
        xr.HasExtension(XR_BD_ULTRA_CONTROLLER_INTERACTION_EXTENSION_NAME)) {
        m_battery[0] = CreateAction(m_set, XR_ACTION_TYPE_FLOAT_INPUT, "battery_left", "Left controller battery", nullptr, 0);
        m_battery[1] = CreateAction(m_set, XR_ACTION_TYPE_FLOAT_INPUT, "battery_right", "Right controller battery", nullptr, 0);
    }

    // Eye gaze, where the runtime has it and the headset can track the eyes.
    if (xr.HasExtension(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
        XrSystemEyeGazeInteractionPropertiesEXT gaze{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
        props.next = &gaze;
        if (XR_SUCCEEDED(xrGetSystemProperties(inst, xr.System(), &props)) && gaze.supportsEyeGazeInteraction) {
            m_gazePose = CreateAction(m_set, XR_ACTION_TYPE_POSE_INPUT, "eye_gaze", "Eye gaze", nullptr, 0);
            if (m_gazePose != XR_NULL_HANDLE) {
                const XrActionSuggestedBinding b{m_gazePose, Path(inst, "/user/eyes_ext/input/gaze_ext/pose")};
                XrInteractionProfileSuggestedBinding eb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                eb.interactionProfile = Path(inst, "/interaction_profiles/ext/eye_gaze_interaction");
                eb.suggestedBindings = &b;
                eb.countSuggestedBindings = 1;
                if (XR_FAILED(xrSuggestInteractionProfileBindings(inst, &eb))) {
                    RC_LOGW("Eye gaze bindings rejected");
                    m_gazePose = XR_NULL_HANDLE;
                }
            }
        }
    }

    const auto suggestSimpleController = [&] {
        // Hand tracking via the Khronos simple profile (aim pose + select = pinch).
        std::vector<XrActionSuggestedBinding> hb;
        for (const char* side : {"left", "right"}) {
            const std::string h = std::string("/user/hand/") + side;
            hb.push_back({m_aimPose, Path(inst, (h + "/input/aim/pose").c_str())});
            hb.push_back({m_gripPose, Path(inst, (h + "/input/grip/pose").c_str())});
            hb.push_back({m_trigger, Path(inst, (h + "/input/select/click").c_str())});
        }
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = Path(inst, "/interaction_profiles/khr/simple_controller");
        sb.suggestedBindings = hb.data();
        sb.countSuggestedBindings = uint32_t(hb.size());
        xrSuggestInteractionProfileBindings(inst, &sb);
    };

    // On older Quest firmware (v28 in my case), suggesting simple_controller last
    // silently replaces all Touch bindings (including actions absent from the
    // simple profile). Suggest the fallback first on this legacy runtime, leaving
    // the full Touch mapping last. Preserve the existing suggestion order on newer
    // firmware and other headsets.
    if (legacyQuest1) {
        RC_LOGI("Quest 1 legacy input");
        suggestSimpleController();
    }

    // Every family's controllers have the Touch layout: A/B and X/Y, a trigger, a grip and a stick.
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    for (const ControllerProfile& profile : profiles) {
        if (profile.extension && !xr.HasExtension(profile.extension)) continue;
        const bool isWmr = strstr(profile.path, "motion_controller") != nullptr;
        const bool isIndex = strstr(profile.path, "index_controller") != nullptr;
        const bool isViveWand = strcmp(profile.path, "/interaction_profiles/htc/vive_controller") == 0;
        const bool isGeneric = strcmp(profile.path, "/interaction_profiles/khr/generic_controller") == 0;
        auto buildBindings = [&](bool withTouch, bool withThumbrest) {
            std::vector<XrActionSuggestedBinding> b;
            auto bind = [&](XrAction a, const char* path) { b.push_back({a, Path(inst, path)}); };
            for (const char* side : {"left", "right"}) {
                const std::string h = std::string("/user/hand/") + side;
                bind(m_aimPose, (h + "/input/aim/pose").c_str());
                bind(m_gripPose, (h + "/input/grip/pose").c_str());
                bind(m_trigger, (h + "/input/trigger/value").c_str());
                if (isWmr || isViveWand) bind(m_squeeze, (h + "/input/squeeze/click").c_str());
                else bind(m_squeeze, (h + "/input/squeeze/value").c_str());
                if (isViveWand) {
                    bind(m_stick, (h + "/input/trackpad").c_str());
                    bind(m_stickClick, (h + "/input/trackpad/click").c_str());
                    if (withTouch) bind(m_touchStick, (h + "/input/trackpad/touch").c_str());
                } else {
                    bind(m_stick, (h + "/input/thumbstick").c_str());
                    bind(m_stickClick, (h + "/input/thumbstick/click").c_str());
                    if (withTouch) {
                        bind(m_touchStick, (h + "/input/thumbstick/touch").c_str());
                        bind(m_touchTrigger, (h + "/input/trigger/touch").c_str());
                    }
                }
                if (withThumbrest) bind(m_touchThumbrest, (h + "/input/thumbrest/touch").c_str());
                bind(m_haptic, (h + "/output/haptic").c_str());
            }
            if (isGeneric) {
                bind(m_primary, "/user/hand/left/input/primary/click");
                bind(m_secondary, "/user/hand/left/input/secondary/click");
                bind(m_primary, "/user/hand/right/input/primary/click");
                bind(m_secondary, "/user/hand/right/input/secondary/click");
            } else if (isWmr || isViveWand) {
                bind(m_menu, "/user/hand/left/input/menu/click");
                bind(m_menu, "/user/hand/right/input/menu/click");
            } else if (isIndex) {
                bind(m_primary, "/user/hand/left/input/a/click");
                bind(m_secondary, "/user/hand/left/input/b/click");
                bind(m_primary, "/user/hand/right/input/a/click");
                bind(m_secondary, "/user/hand/right/input/b/click");
                if (withTouch) {
                    bind(m_touchPrimary, "/user/hand/left/input/a/touch");
                    bind(m_touchSecondary, "/user/hand/left/input/b/touch");
                    bind(m_touchPrimary, "/user/hand/right/input/a/touch");
                    bind(m_touchSecondary, "/user/hand/right/input/b/touch");
                }
            } else {
                bind(m_primary, "/user/hand/left/input/x/click");
                bind(m_secondary, "/user/hand/left/input/y/click");
                bind(m_menu, "/user/hand/left/input/menu/click");
                bind(m_primary, "/user/hand/right/input/a/click");
                bind(m_secondary, "/user/hand/right/input/b/click");
                if (withTouch) {
                    bind(m_touchPrimary, "/user/hand/left/input/x/touch");
                    bind(m_touchSecondary, "/user/hand/left/input/y/touch");
                    bind(m_touchPrimary, "/user/hand/right/input/a/touch");
                    bind(m_touchSecondary, "/user/hand/right/input/b/touch");
                }
            }
            return b;
        };

        const XrPath path = Path(inst, profile.path);
        sb.interactionProfile = path;
        auto b = buildBindings(profile.touchSensors, profile.thumbrest);
        const size_t normalBindings = b.size();
        if (m_battery[0] && m_battery[1] && std::string(profile.path).find("/interaction_profiles/bytedance/") == 0) {
            b.push_back({m_battery[0], Path(inst, "/user/hand/left/input/battery/value")});
            b.push_back({m_battery[1], Path(inst, "/user/hand/right/input/battery/value")});
        }
        sb.suggestedBindings = b.data();
        sb.countSuggestedBindings = uint32_t(b.size());
        XrResult res = xrSuggestInteractionProfileBindings(inst, &sb);
        if (XR_FAILED(res) && b.size() != normalBindings) {
            // Older PICO runtimes may not expose battery input. Preserve all normal controls.
            RC_LOGI("Battery binding unavailable for %s (%d)", profile.path, int(res));
            sb.countSuggestedBindings = uint32_t(normalBindings);
            res = xrSuggestInteractionProfileBindings(inst, &sb);
        }
        if (XR_FAILED(res) && profile.thumbrest) {
            b = buildBindings(profile.touchSensors, false);
            sb.suggestedBindings = b.data();
            sb.countSuggestedBindings = uint32_t(b.size());
            res = xrSuggestInteractionProfileBindings(inst, &sb);
        }
        if (XR_FAILED(res) && profile.touchSensors) {
            b = buildBindings(false, false);
            sb.suggestedBindings = b.data();
            sb.countSuggestedBindings = uint32_t(b.size());
            res = xrSuggestInteractionProfileBindings(inst, &sb);
        }
        if (XR_SUCCEEDED(res)) {
            m_controllerProfiles.push_back(path);
            g_profileLog.names[path] = profile.path;
        } else {
            RC_LOGW("Bindings for %s rejected (%s)", profile.path, XrResultString(res));
        }
    }

    // Hand tracking and universal fallback for minimal/niche OpenXR runtimes via khr/simple_controller.
    // Legacy Quest 1 firmware replaces Touch bindings if simple_controller is suggested last.
    const XrPath simplePath = Path(inst, "/interaction_profiles/khr/simple_controller");
    XrResult simpleRes = XR_ERROR_RUNTIME_FAILURE;
    if (!legacyQuest1) {
        auto buildSimpleBindings = [&](bool withMenuAndHaptic) {
            std::vector<XrActionSuggestedBinding> hb;
            for (const char* side : {"left", "right"}) {
                const std::string h = std::string("/user/hand/") + side;
                hb.push_back({m_aimPose, Path(inst, (h + "/input/aim/pose").c_str())});
                hb.push_back({m_gripPose, Path(inst, (h + "/input/grip/pose").c_str())});
                hb.push_back({m_trigger, Path(inst, (h + "/input/select/click").c_str())});
                if (withMenuAndHaptic) {
                    hb.push_back({m_menu, Path(inst, (h + "/input/menu/click").c_str())});
                    hb.push_back({m_haptic, Path(inst, (h + "/output/haptic").c_str())});
                }
            }
            return hb;
        };
        g_profileLog.names[simplePath] = "/interaction_profiles/khr/simple_controller";
        sb.interactionProfile = simplePath;
        auto hb = buildSimpleBindings(true);
        sb.suggestedBindings = hb.data();
        sb.countSuggestedBindings = uint32_t(hb.size());
        simpleRes = xrSuggestInteractionProfileBindings(inst, &sb);
        if (XR_FAILED(simpleRes)) {
            hb = buildSimpleBindings(false);
            sb.suggestedBindings = hb.data();
            sb.countSuggestedBindings = uint32_t(hb.size());
            simpleRes = xrSuggestInteractionProfileBindings(inst, &sb);
        }
    }
    if (XR_SUCCEEDED(simpleRes)) {
        m_controllerProfiles.push_back(simplePath);
    }

    // Standard hand-interaction profiles (Android XR, PICO OS 5.9+, Vive, Monado).
    // Legacy PICO loader (libopenxr_loader_pico.so) without XR_FB_hand_tracking_aim can misroute
    // controller bindings when ext/hand_interaction_ext is bound on the same action set.
    const bool legacyPicoLoader =
        xrloader::Name() && strstr(xrloader::Name(), "pico") != nullptr &&
        !xr.HasExtension(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
    if (xr.HasExtension("XR_EXT_hand_interaction")) {
        const XrPath extHandPath = Path(inst, "/interaction_profiles/ext/hand_interaction_ext");
        if (legacyPicoLoader) {
            m_legacyPicoSkippedExtHand = true;
            RC_LOGI("Skipping ext/hand_interaction_ext on legacy PICO loader (HandAim=0)");
            if (extHandPath != XR_NULL_PATH) {
                m_handProfiles.push_back(extHandPath);
                g_profileLog.names[extHandPath] = "/interaction_profiles/ext/hand_interaction_ext";
            }
        } else {
            std::vector<XrActionSuggestedBinding> eb;
            for (const char* side : {"left", "right"}) {
                const std::string h = std::string("/user/hand/") + side;
                eb.push_back({m_aimPose, Path(inst, (h + "/input/aim/pose").c_str())});
                eb.push_back({m_gripPose, Path(inst, (h + "/input/grip/pose").c_str())});
                eb.push_back({m_trigger, Path(inst, (h + "/input/pinch_ext/value").c_str())});
                eb.push_back({m_squeeze, Path(inst, (h + "/input/grasp_ext/value").c_str())});
            }
            sb.interactionProfile = extHandPath;
            sb.suggestedBindings = eb.data();
            sb.countSuggestedBindings = uint32_t(eb.size());
            if (XR_SUCCEEDED(xrSuggestInteractionProfileBindings(inst, &sb))) {
                m_handProfiles.push_back(extHandPath);
                g_profileLog.names[extHandPath] = "/interaction_profiles/ext/hand_interaction_ext";
            }
        }
    }
    if (xr.HasExtension(XR_HTC_HAND_INTERACTION_EXTENSION_NAME)) {
        std::vector<XrActionSuggestedBinding> htcHand;
        for (const char* side : {"left", "right"}) {
            const std::string h = std::string("/user/hand/") + side;
            htcHand.push_back({m_aimPose, Path(inst, (h + "/input/aim/pose").c_str())});
            htcHand.push_back({m_gripPose, Path(inst, (h + "/input/grip/pose").c_str())});
            htcHand.push_back({m_trigger, Path(inst, (h + "/input/select/value").c_str())});
            htcHand.push_back({m_squeeze, Path(inst, (h + "/input/squeeze/value").c_str())});
            htcHand.push_back({m_menu, Path(inst, (h + "/input/menu/click").c_str())});
        }
        const XrPath htcHandPath = Path(inst, "/interaction_profiles/htc/hand_interaction");
        sb.interactionProfile = htcHandPath;
        sb.suggestedBindings = htcHand.data();
        sb.countSuggestedBindings = uint32_t(htcHand.size());
        if (XR_SUCCEEDED(xrSuggestInteractionProfileBindings(inst, &sb))) {
            m_handProfiles.push_back(htcHandPath);
            g_profileLog.names[htcHandPath] = "/interaction_profiles/htc/hand_interaction";
        }
    }

    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &m_set;
    if (XR_FAILED(xrAttachSessionActionSets(xr.Session(), &ai))) {
        PFN_xrVoidFunction destroyFn = nullptr;
        if (XR_SUCCEEDED(xrGetInstanceProcAddr(inst, "xrDestroyActionSet", &destroyFn)) && destroyFn) {
            reinterpret_cast<PFN_xrDestroyActionSet>(destroyFn)(m_set);
        }
        m_set = XR_NULL_HANDLE;
        m_xr = nullptr;
        return false;
    }

    for (int i = 0; i < 2; i++) {
        XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sci.poseInActionSpace.orientation.w = 1;
        sci.subactionPath = m_handPath[i];
        sci.action = m_aimPose;
        const XrResult aimSpaceRes = xrCreateActionSpace(xr.Session(), &sci, &m_aimSpace[i]);
        if (XR_FAILED(aimSpaceRes)) {
            RC_LOGE("xrCreateActionSpace(aim, %s) failed: %s", i == 0 ? "left" : "right", XrResultString(aimSpaceRes));
            m_aimSpace[i] = XR_NULL_HANDLE;
        }
        sci.action = m_gripPose;
        const XrResult gripSpaceRes = xrCreateActionSpace(xr.Session(), &sci, &m_gripSpace[i]);
        if (XR_FAILED(gripSpaceRes)) {
            RC_LOGE("xrCreateActionSpace(grip, %s) failed: %s", i == 0 ? "left" : "right", XrResultString(gripSpaceRes));
            m_gripSpace[i] = XR_NULL_HANDLE;
        }
    }
    if (m_gazePose) {
        XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sci.poseInActionSpace.orientation.w = 1;
        sci.action = m_gazePose;
        if (XR_SUCCEEDED(xrCreateActionSpace(xr.Session(), &sci, &m_gazeSpace))) RC_LOGI("Eye gaze available");
        else m_gazeSpace = XR_NULL_HANDLE;
    }

    if (xr.HandTracking() && xr.HasExtension(XR_META_SIMULTANEOUS_HANDS_AND_CONTROLLERS_EXTENSION_NAME) &&
        xr.HasExtension(XR_META_DETACHED_CONTROLLERS_EXTENSION_NAME)) {
        XrSystemSimultaneousHandsAndControllersPropertiesMETA simultaneous{XR_TYPE_SYSTEM_SIMULTANEOUS_HANDS_AND_CONTROLLERS_PROPERTIES_META};
        XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
        props.next = &simultaneous;
        if (XR_SUCCEEDED(xrGetSystemProperties(inst, xr.System(), &props)) && simultaneous.supportsSimultaneousHandsAndControllers) {
            PFN_xrVoidFunction resumeFn = nullptr;
            if (XR_SUCCEEDED(xrGetInstanceProcAddr(inst, "xrResumeSimultaneousHandsAndControllersTrackingMETA", &resumeFn)))
                m_resumeSimultaneous = reinterpret_cast<PFN_xrResumeSimultaneousHandsAndControllersTrackingMETA>(resumeFn);
            PFN_xrVoidFunction pauseFn = nullptr;
            if (XR_SUCCEEDED(xrGetInstanceProcAddr(inst, "xrPauseSimultaneousHandsAndControllersTrackingMETA", &pauseFn)))
                m_pauseSimultaneous = reinterpret_cast<PFN_xrPauseSimultaneousHandsAndControllersTrackingMETA>(pauseFn);
        }
    }

    if (xr.HandTracking()) {
        auto create = reinterpret_cast<PFN_xrCreateHandTrackerEXT>([&] {
            PFN_xrVoidFunction f = nullptr;
            xrGetInstanceProcAddr(inst, "xrCreateHandTrackerEXT", &f);
            return f;
        }());
        PFN_xrVoidFunction f = nullptr;
        xrGetInstanceProcAddr(inst, "xrLocateHandJointsEXT", &f);
        m_locateJoints = reinterpret_cast<PFN_xrLocateHandJointsEXT>(f);
        if (xr.HasExtension(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME)) {
            f = nullptr;
            xrGetInstanceProcAddr(inst, "xrGetHandMeshFB", &f);
            m_getHandMesh = reinterpret_cast<PFN_xrGetHandMeshFB>(f);
        }
        m_createTracker = create;
        m_session = xr.Session();
        if (!CreateHandTrackers()) RC_LOGI("Hand tracking isn't available yet (permission?); trying again");
    }
    RC_LOGI("OpenXR input initialized: controllerProfiles=%zu handProfiles=%zu eyeGaze=%d simultaneous=%d",
            m_controllerProfiles.size(), m_handProfiles.size(), int(m_gazeSpace != XR_NULL_HANDLE),
            int(m_resumeSimultaneous != nullptr));
    return true;
}

#ifdef RINCAST_PICO_LEGACY
bool XrInput::Init(PicoLegacyBackend& xr, const std::vector<ControllerProfile>& profiles) {
    (void)profiles;
    // Detach any OpenXR session/handles left over from a previous (re)initialization before rebinding.
    Shutdown();
    m_xr = nullptr;
    m_session = XR_NULL_HANDLE;
    m_set = XR_NULL_HANDLE;
    m_gazePose = XR_NULL_HANDLE;
    m_gazeSpace = XR_NULL_HANDLE;
    m_aimSpace[0] = m_aimSpace[1] = XR_NULL_HANDLE;
    m_gripSpace[0] = m_gripSpace[1] = XR_NULL_HANDLE;
    m_aimPoseActive[0] = m_aimPoseActive[1] = false;
    m_trackers[0] = m_trackers[1] = XR_NULL_HANDLE;
    m_createTracker = nullptr;
    m_locateJoints = nullptr;
    m_resumeSimultaneous = nullptr;
    m_pauseSimultaneous = nullptr;
    m_simultaneous = false;
    m_simultaneousRetry = 0;
    m_legacyPicoSkippedExtHand = false;
    m_handRetryNs = 0;
    m_handSwitchSession = XR_NULL_HANDLE;
    m_controllerProfiles.clear();
    m_handProfiles.clear();
    m_hands[0] = {};
    m_hands[1] = {};
    m_lastGoodController[0] = {};
    m_lastGoodController[1] = {};
    m_haveLastGoodController[0] = false;
    m_haveLastGoodController[1] = false;
    g_profileLog = {};
    g_frameProfileCache = {};
    g_pinchFilter = {};
    {
        std::lock_guard lock(g_jointCacheMutex);
        g_jointCache[0] = {};
        g_jointCache[1] = {};
    }
    m_legacy = &xr;
    RC_LOGI("Neo 2: XrInput bound to PicoLegacyBackend (CV controller bridge)");
    return true;
}
#endif

bool XrInput::CreateHandTrackers() {
    for (int i = 0; i < 2 && m_createTracker; i++) {
        if (m_trackers[i]) continue;
        XrHandTrackerCreateInfoEXT ci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
        ci.hand = i == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
        ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
        if (XR_FAILED(m_createTracker(m_session, &ci, &m_trackers[i]))) m_trackers[i] = XR_NULL_HANDLE;
    }
    return m_trackers[0] && m_trackers[1];
}

static bool GetBool(XrSession s, XrAction a, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = sub;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(s, &gi, &st)) && st.isActive && st.currentState;
}

static float GetFloat(XrSession s, XrAction a, XrPath sub) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = sub;
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(s, &gi, &st)) && st.isActive ? st.currentState : 0.f;
}

std::string XrInput::ControllerProfilePath(int hand) const {
    if (!m_xr || hand < 0 || hand > 1) return {};
    XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
    if (XR_FAILED(xrGetCurrentInteractionProfile(m_xr->Session(), m_handPath[hand], &state)) || !state.interactionProfile) return {};
    char path[XR_MAX_PATH_LENGTH]{};
    uint32_t length = 0;
    if (XR_FAILED(xrPathToString(m_xr->Instance(), state.interactionProfile, sizeof(path), &length, path))) return {};
    return path;
}

rc::BatteryState XrInput::ControllerBattery(int hand) const {
    if (hand < 0 || hand > 1 || !m_battery[hand] || m_hands[hand].isHand) return {};
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = m_battery[hand];
    XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
    const auto result = xrGetActionStateFloat(m_xr->Session(), &info, &state);
#ifndef NDEBUG
    static float previous[2] = {-1, -1};
    static int previousActive[2] = {-1, -1};
    if (previous[hand] != state.currentState || previousActive[hand] != int(state.isActive)) {
        previous[hand] = state.currentState;
        previousActive[hand] = int(state.isActive);
        RC_LOGI("OpenXR battery[%d] result=%d active=%d raw=%.3f", hand, int(result), int(state.isActive), state.currentState);
    }
#endif
    if (XR_FAILED(result) || !state.isActive) return {};
    return rc::PicoBatteryLevel(state.currentState);
}

void XrInput::Update(XrTime time) {
#ifdef RINCAST_PICO_LEGACY
    if (m_legacy) {
        for (int i = 0; i < 2; i++) {
            HandInput& h = m_hands[i];
            h = HandInput{};
            pico_legacy::ControllerInput cin{};
            if (!m_legacy->GetControllerInput(i, cin)) continue;
            h.active = true;
            h.trigger = cin.trigger;
            h.squeeze = cin.grip;
            h.thumbstickActive = true;
            h.thumbstick = {cin.joyX, cin.joyY};
            h.thumbstickClick = cin.joyClick;
            h.primary = cin.primary;
            h.secondary = cin.secondary;
            h.menu = cin.menu;
            // Neo 2 CV2 wands lack capacitive touch sensors; synthesize touch from press/deflection
            // so SteamVR / VRChat Touch hand gestures respond naturally.
            h.touchPrimary = cin.primary;
            h.touchSecondary = cin.secondary;
            h.touchTrigger = cin.trigger > 0.05f;
            h.touchThumbstick = cin.joyClick || std::fabs(cin.joyX) > 0.15f || std::fabs(cin.joyY) > 0.15f;
        }
        Locate(time, m_hands);
        return;
    }
#endif
    if (!m_xr || !m_xr->Session() || m_set == XR_NULL_HANDLE) return;
    const XrSession s = m_xr->Session();
    g_profileLog.ResetForSession(m_xr->Instance(), s);
    XrActiveActionSet active{m_set, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &active;
    const XrResult syncRes = xrSyncActions(s, &si);
    if (!g_profileLog.syncInitialized || g_profileLog.lastSyncResult != syncRes) {
        const char* prevSync = g_profileLog.syncInitialized ? XrResultString(g_profileLog.lastSyncResult) : "unset";
        RC_LOGI("OpenXR xrSyncActions: %s -> %s (focused=%d running=%d)", prevSync, XrResultString(syncRes),
                int(m_xr->Focused()), int(m_xr->Running()));
        g_profileLog.lastSyncResult = syncRes;
        g_profileLog.syncInitialized = true;
    }
    if (syncRes != XR_SUCCESS) {
        for (int i = 0; i < 2; i++) {
            m_hands[i] = HandInput{};
            m_aimPoseActive[i] = false;
            for (int f = 0; f < 3; f++) {
                g_pinchFilter.smoothed[i][f] = 0.f;
                g_pinchFilter.engaged[i][f] = false;
            }
        }
        return;
    }

    if (g_pinchFilter.session != s) {
        g_pinchFilter = {};
        g_pinchFilter.session = s;
    }
    XrPath currentProfiles[2] = {XR_NULL_PATH, XR_NULL_PATH};
    bool haveProfiles[2] = {false, false};
    for (int i = 0; i < 2; i++) {
        HandInput& h = m_hands[i];
        const auto profileName = ControllerProfilePath(i);
        if (profileName != m_reportedProfiles[i]) {
            m_reportedProfiles[i] = profileName;
            RC_LOGI("Runtime controller profile (%s): %s", i == 0 ? "left" : "right", profileName.c_str());
        }
        const XrPath sub = m_handPath[i];
        h.isHand = false;
        h.pinch = 0.f;
        h.pinchMiddle = 0.f;
        h.pinchRing = 0.f;
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = m_aimPose;
        gi.subactionPath = sub;
        XrActionStatePose aimPs{XR_TYPE_ACTION_STATE_POSE};
        const bool aimPoseActive = XR_SUCCEEDED(xrGetActionStatePose(s, &gi, &aimPs)) && aimPs.isActive;
        m_aimPoseActive[i] = aimPoseActive;
        gi.action = m_gripPose;
        XrActionStatePose gripPs{XR_TYPE_ACTION_STATE_POSE};
        const bool gripPoseActive = XR_SUCCEEDED(xrGetActionStatePose(s, &gi, &gripPs)) && gripPs.isActive;
        h.active = aimPoseActive || gripPoseActive;
        h.trigger = GetFloat(s, m_trigger, sub);
        h.squeeze = GetFloat(s, m_squeeze, sub);
        XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
        gi.action = m_stick;
        const XrResult stickResult = xrGetActionStateVector2f(s, &gi, &v);
        h.thumbstickActive = XR_SUCCEEDED(stickResult) && v.isActive;
        h.thumbstick = h.thumbstickActive ? Vec2{v.currentState.x, v.currentState.y} : Vec2{};
        h.thumbstickClick = GetBool(s, m_stickClick, sub);
        h.primary = GetBool(s, m_primary, sub);
        h.secondary = GetBool(s, m_secondary, sub);
        h.menu = GetBool(s, m_menu, sub);
        h.touchPrimary = GetBool(s, m_touchPrimary, sub);
        h.touchSecondary = GetBool(s, m_touchSecondary, sub);
        h.touchThumbstick = GetBool(s, m_touchStick, sub);
        h.touchTrigger = GetBool(s, m_touchTrigger, sub);
        h.touchThumbrest = GetBool(s, m_touchThumbrest, sub);
        h.held = false;
        h.handLost = false;
        h.releaseController = false;
        XrInteractionProfileState profile{XR_TYPE_INTERACTION_PROFILE_STATE};
        const bool haveProfile = XR_SUCCEEDED(xrGetCurrentInteractionProfile(s, sub, &profile));
        const XrPath currentProfile = haveProfile ? profile.interactionProfile : XR_NULL_PATH;
        haveProfiles[i] = haveProfile;
        currentProfiles[i] = currentProfile;
        if (!g_profileLog.initialized[i] || g_profileLog.lastProfile[i] != currentProfile) {
            const std::string prevName = g_profileLog.initialized[i] ? g_profileLog.Describe(g_profileLog.lastProfile[i]) : "unset";
            const std::string nextName = g_profileLog.Describe(currentProfile);
            RC_LOGI("OpenXR interaction profile (%s): %s -> %s", i == 0 ? "left" : "right", prevName.c_str(),
                    nextName.c_str());
            g_profileLog.lastProfile[i] = currentProfile;
            g_profileLog.initialized[i] = true;
        }
        if (m_simultaneous) {
            // A free hand gets another profile, even with a controller lying on the desk.
            h.held = haveProfile && currentProfile != XR_NULL_PATH &&
                     std::find(m_handProfiles.begin(), m_handProfiles.end(), currentProfile) ==
                         m_handProfiles.end();
        }
    }
    Locate(time, m_hands);
    if (syncRes == XR_SUCCESS) {
        for (int i = 0; i < 2; i++) {
            HandInput& h = m_hands[i];
            if (!h.active && (h.aimValid || h.gripValid)) {
                const bool anyControl =
                    std::abs(h.trigger) > 0.05f || std::abs(h.squeeze) > 0.05f || h.primary || h.secondary ||
                    h.menu || h.thumbstickClick ||
                    (h.thumbstickActive && (std::abs(h.thumbstick.x) > 0.1f || std::abs(h.thumbstick.y) > 0.1f));
                if (anyControl) h.active = true;
            }
        }
    }
    g_frameProfileCache.session = s;
    for (int i = 0; i < 2; i++) {
        g_frameProfileCache.have[i] = haveProfiles[i];
        g_frameProfileCache.profile[i] = currentProfiles[i];
    }
    UpdateHandTracking(time);
    for (int i = 0; i < 2; i++) {
        const HandInput& h = m_hands[i];
        const bool isHandProf =
            haveProfiles[i] &&
            std::find(m_handProfiles.begin(), m_handProfiles.end(), currentProfiles[i]) != m_handProfiles.end();
        const bool isCtrlProf = !isHandProf && (!haveProfiles[i] || currentProfiles[i] != XR_NULL_PATH);
        HandDiagState next{};
        next.initialized = true;
        next.active = h.active;
        next.isHand = h.isHand;
        next.aimValid = h.aimValid;
        next.gripValid = h.gripValid;
        next.ctrlProfile = isCtrlProf;
        next.handProfile = isHandProf;
        next.profile = currentProfiles[i];
        if (g_profileLog.handDiag[i] != next) {
            const std::string profName = g_profileLog.Describe(currentProfiles[i]);
            RC_LOGI("OpenXR hand[%s] state: active=%d isHand=%d aimValid=%d gripValid=%d ctrlProfile=%d handProfile=%d profile=%s",
                    i == 0 ? "left" : "right", int(h.active), int(h.isHand), int(h.aimValid), int(h.gripValid),
                    int(isCtrlProf), int(isHandProf), profName.c_str());
            g_profileLog.handDiag[i] = next;
        }
    }
}

bool XrInput::LocateGaze(XrTime time, float direction[3]) const {
#ifdef RINCAST_PICO_LEGACY
    if (m_legacy) {
        (void)time;
        return m_legacy->LocateGaze(direction);
    }
#endif
    if (!m_xr || !m_gazeSpace) return false;
    XrSpaceLocation l{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    if (XR_FAILED(xrLocateSpace(m_gazeSpace, m_xr->ViewSpace(), time, &l)) || (l.locationFlags & need) != need) return false;
    const XrQuaternionf& q = l.pose.orientation;  // -z rotated by it
    direction[0] = -2.f * (q.w * q.y + q.x * q.z);
    direction[1] = 2.f * (q.w * q.x - q.y * q.z);
    direction[2] = -1.f + 2.f * (q.x * q.x + q.y * q.y);
    return true;
}

void XrInput::Locate(XrTime time, HandInput hands[2]) {
#ifdef RINCAST_PICO_LEGACY
    if (m_legacy) {
        for (int i = 0; i < 2; i++) {
            HandInput& h = hands[i];
            const XrSpace token = PicoLegacyBackend::HandSpaceToken(i);
            h.gripValid = m_legacy->LocateSpace(token, time, h.grip, &h.gripLinearVelocity, &h.gripAngularVelocity);
            h.aim = h.grip;
            h.aimValid = h.gripValid;
        }
        return;
    }
#endif
    // A failed session rebuild can leave stale spaces with no live XrContext; never dereference it.
    if (!m_xr) return;
    for (int i = 0; i < 2; i++) {
        HandInput& h = hands[i];
        h.aimValid = m_aimSpace[i] && m_xr->LocateSpace(m_aimSpace[i], time, h.aim);
        h.gripValid = m_gripSpace[i] && m_xr->LocateSpace(m_gripSpace[i], time, h.grip, &h.gripLinearVelocity, &h.gripAngularVelocity);
        if (!h.aimValid && h.gripValid) {
            h.aim = h.grip;
            h.aimValid = true;
        }
    }
}

// Writes a hand's change between the controller and the bare hand to the log, once per change
// and with its reason. The switching exists because some runtimes flap between the two profiles
// many times a second, which is exactly what a log without reasons cannot show.
void XrInput::NoteHandSwitch(int hand, const HandSwitchSample& sample) {
    const HandSwitchState& state = m_handSwitch[hand];
    const char* const name = hand == 0 ? "left" : "right";
    // The first frame of a dropout the hand rides out: said once (the hand coming back says
    // nothing, the hold running out is "back on the controller" below).
    if (state.inHandMode && !sample.handJointsActive && state.handLostSinceNs == sample.nowNs) {
        constexpr HandSwitchConfig cfg{};
        RC_LOGD("OpenXR %s hand: tracking lost, the hand stays for up to %.2f s", name,
                double(cfg.handLostHoldNs) / 1e9);
    }
    const HandSwitchNote note =
        DescribeHandSwitchChange(state, m_handModeLogged[hand], m_handFlapLogged[hand], sample);
    if (note.enteredHand) {
        m_handModeLogged[hand] = true;
        RC_LOGI("OpenXR %s hand: the bare hand takes over, after %.2f s of tracked hand%s", name, note.dwellSec,
                state.flapDetected ? " (the longer wait after an earlier flap)" : "");
    } else if (note.leftHand) {
        m_handModeLogged[hand] = false;
        RC_LOGI("OpenXR %s hand: back on the controller (%s)", name, note.leftBecause);
    }
    if (note.flapped) {
        m_handFlapLogged[hand] = true;
        constexpr HandSwitchConfig cfg{};
        RC_LOGW("OpenXR %s hand: its controller came back within %.1f s of the hand taking over (a flap); from now "
                "on the hand must stay tracked %.1f s before it takes over",
                name, double(cfg.flapDetectWindowNs) / 1e9, double(cfg.flapCooldownDebounceNs) / 1e9);
    }
}

void XrInput::UpdateHandTracking(XrTime time) {
    if (!m_xr || (!m_locateJoints && m_handProfiles.empty())) return;
    if ((!m_trackers[0] || !m_trackers[1]) && m_createTracker) {
        const int64_t now = rc::NowNs();
        if (now - m_handRetryNs > 1'000'000'000LL) {
            m_handRetryNs = now;
            if (CreateHandTrackers()) RC_LOGI("Hand tracking started");
        }
    }
    if (m_handSwitchSession != m_xr->Session()) {
        m_handSwitchSession = m_xr->Session();
        for (int i = 0; i < 2; i++) {
            m_handSwitch[i].Reset();
            m_handModeLogged[i] = false;
            m_handFlapLogged[i] = false;
            m_haveLastControllerPose[i] = false;
            m_lastControllerPose[i] = {};
            m_haveLastGoodController[i] = false;
            m_lastGoodController[i] = {};
        }
    }
    const int64_t now = rc::NowNs();
    auto resetPinch = [&](int i) {
        m_hands[i].isHand = false;
        m_hands[i].pinch = 0.f;
        m_hands[i].pinchMiddle = 0.f;
        m_hands[i].pinchRing = 0.f;
        for (int f = 0; f < 3; f++) {
            g_pinchFilter.smoothed[i][f] = 0.f;
            g_pinchFilter.engaged[i][f] = false;
        }
    };
    auto clearSuppressedHandInput = [&](int i) {
        HandInput& h = m_hands[i];
        resetPinch(i);
        h.active = false;
        h.aimValid = false;
        h.gripValid = false;
        h.trigger = 0.f;
        h.squeeze = 0.f;
        h.thumbstick = {};
        h.thumbstickActive = false;
        h.thumbstickClick = false;
        h.primary = h.secondary = h.menu = false;
        h.touchPrimary = h.touchSecondary = h.touchThumbstick = h.touchTrigger = h.touchThumbrest = false;
    };
    for (int i = 0; i < 2; i++) {
        XrInteractionProfileState activeProfile{XR_TYPE_INTERACTION_PROFILE_STATE};
        bool haveProfile = false;
        if (g_frameProfileCache.session == m_xr->Session()) {
            haveProfile = g_frameProfileCache.have[i];
            activeProfile.interactionProfile = g_frameProfileCache.profile[i];
        } else {
            haveProfile = XR_SUCCEEDED(xrGetCurrentInteractionProfile(m_xr->Session(), m_handPath[i], &activeProfile));
        }
        const bool isHandProfile =
            haveProfile &&
            std::find(m_handProfiles.begin(), m_handProfiles.end(), activeProfile.interactionProfile) != m_handProfiles.end();
        const bool isControllerProfile =
            !isHandProfile && (!haveProfile || activeProfile.interactionProfile != XR_NULL_PATH);
        const bool explicitControllerProfile =
            haveProfile && activeProfile.interactionProfile != XR_NULL_PATH && isControllerProfile;

        // Only measure controller input/motion on a controller profile so hand-interaction
        // pinches/poses cannot pollute controller activity timestamps.
        bool controllerInput = false;
        bool controllerMoved = false;
        if (isControllerProfile) {
            controllerInput =
                std::abs(m_hands[i].trigger) > 0.05f || std::abs(m_hands[i].squeeze) > 0.05f ||
                m_hands[i].primary || m_hands[i].secondary || m_hands[i].menu || m_hands[i].thumbstickClick ||
                m_hands[i].touchPrimary || m_hands[i].touchSecondary || m_hands[i].touchThumbstick ||
                m_hands[i].touchTrigger || m_hands[i].touchThumbrest ||
                std::abs(m_hands[i].thumbstick.x) > 0.1f || std::abs(m_hands[i].thumbstick.y) > 0.1f;
            if (m_hands[i].aimValid || m_hands[i].gripValid) {
                const Pose& motionPose = m_hands[i].gripValid ? m_hands[i].grip : m_hands[i].aim;
                if (!m_haveLastControllerPose[i]) {
                    m_lastControllerPose[i] = motionPose;
                    m_haveLastControllerPose[i] = true;
                    controllerMoved = true;
                } else {
                    const Vec3 dp = motionPose.position - m_lastControllerPose[i].position;
                    const Quat& q0 = m_lastControllerPose[i].orientation;
                    const Quat& q1 = motionPose.orientation;
                    const float orientDot = std::fabs(q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w);
                    controllerMoved =
                        (dp.x * dp.x + dp.y * dp.y + dp.z * dp.z) > (0.0015f * 0.0015f) || orientDot < 0.9999f;
                    if (controllerMoved || controllerInput) {
                        m_lastControllerPose[i] = motionPose;
                    }
                }
            }
        }

        HandSwitchSample sample{};
        sample.nowNs = now;
        sample.explicitControllerProfile = explicitControllerProfile;
        sample.isControllerProfile = isControllerProfile;
        sample.isHandProfile = isHandProfile;
        sample.poseActiveOrValid = m_hands[i].active || m_hands[i].aimValid || m_hands[i].gripValid;
        sample.controllerInput = controllerInput;
        sample.controllerMoved = controllerMoved;
        sample.held = m_hands[i].held;
        sample.simultaneous = m_simultaneous;

        // Keep the last clean controller frame (the action reads above are raw; nothing here
        // has been suppressed yet). The policy replays it while a hand profile has no hand
        // joints (PICO keeping hand_interaction_ext on a held controller): without this the
        // controller would be cleared to inactive and both controllers would vanish.
        if (!isHandProfile && (m_hands[i].active || m_hands[i].aimValid || m_hands[i].gripValid)) {
            m_lastGoodController[i] = m_hands[i];
            m_lastGoodController[i].isHand = false;
            m_lastGoodController[i].handLost = false;
            m_haveLastGoodController[i] = true;
        }

        if (m_handSwitch[i].IsControllerBusy(sample)) {
            m_handSwitch[i].Evaluate(sample);  // the controller is what plays; only its fingers are wanted
            NoteHandSwitch(i, sample);
            resetPinch(i);
            continue;
        }
        XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
        XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locs.jointLocations = joints;
        XrHandTrackingAimStateFB aim{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
        XrHandTrackingScaleFB handScale{XR_TYPE_HAND_TRACKING_SCALE_FB};
        if (m_xr->HasExtension(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME)) {
            locs.next = &aim;
            if (m_getHandMesh) aim.next = &handScale;
        } else if (m_getHandMesh) {
            locs.next = &handScale;
        }
        bool jointsActive = false;
        if (m_locateJoints && m_trackers[i]) {
            const XrSpace baseSpace = m_xr->AppSpace();
            if (baseSpace != XR_NULL_HANDLE) {
                XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
                li.baseSpace = baseSpace;
                li.time = time;
                jointsActive = XR_SUCCEEDED(m_locateJoints(m_trackers[i], &li, &locs)) && locs.isActive;
            }
        }
        {
            std::lock_guard lock(g_jointCacheMutex);
            g_jointCache[i].session = m_xr->Session();
            g_jointCache[i].time = time;
            g_jointCache[i].active = jointsActive;
            g_jointCache[i].scale = jointsActive && m_getHandMesh ? handScale.currentOutput : 1.f;
            if (jointsActive) std::memcpy(g_jointCache[i].joints, joints, sizeof(joints));
        }

        sample.handJointsActive = jointsActive;
        const HandSwitchDecision decision = m_handSwitch[i].Evaluate(sample);
        NoteHandSwitch(i, sample);
        if (!decision.useHand) {
            m_hands[i].releaseController = decision.releaseController;
            if (decision.releaseController) {
                // Do not leave the headset's own menu ray on a stale controller pose either.
                clearSuppressedHandInput(i);
            } else if (decision.holdController && m_haveLastGoodController[i]) {
                // Keep the controller alive from its last clean frame (device online, model and
                // ray visible) and clear every action: the live actions are unreadable on this
                // profile, and a replayed pressed trigger would stick in the game.
                m_hands[i] = m_lastGoodController[i];
                m_hands[i].isHand = false;
                m_hands[i].handLost = false;
                m_hands[i].active = true;
                m_hands[i].trigger = 0.f;
                m_hands[i].squeeze = 0.f;
                m_hands[i].thumbstick = {};
                m_hands[i].thumbstickActive = false;
                m_hands[i].thumbstickClick = false;
                m_hands[i].primary = m_hands[i].secondary = m_hands[i].menu = false;
                m_hands[i].touchPrimary = m_hands[i].touchSecondary = m_hands[i].touchThumbstick = false;
                m_hands[i].touchTrigger = m_hands[i].touchThumbrest = false;
                resetPinch(i);
            } else if (decision.suppressHandProfile) {
                clearSuppressedHandInput(i);
            } else {
                resetPinch(i);
            }
            continue;
        }
        HandInput& h = m_hands[i];
        // Riding out a dropout: still the hand, but nothing is known of it this frame - every
        // pose and input below stays cleared, and the packet keeps the hand where it was last seen.
        h.handLost = decision.handLost;
        if (!isHandProfile || m_legacyPicoSkippedExtHand || decision.handLost) {
            h.aimValid = false;
            h.gripValid = false;
            h.gripLinearVelocity = {};
            h.gripAngularVelocity = {};
            h.trigger = 0.f;
            h.squeeze = 0.f;
            h.thumbstick = {};
            h.thumbstickActive = false;
            h.thumbstickClick = false;
            h.primary = h.secondary = h.menu = false;
            h.touchPrimary = h.touchSecondary = h.touchThumbstick = h.touchTrigger = h.touchThumbrest = false;
        }
        h.isHand = true;
        h.active = true;
        if (jointsActive && (aim.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB) && IsFiniteValidPose(aim.aimPose)) {
            h.aim = SanitizePose(ToPose(aim.aimPose));
            h.aimValid = true;
            h.pinch = aim.pinchStrengthIndex;
            h.pinchMiddle = aim.pinchStrengthMiddle;
            h.pinchRing = aim.pinchStrengthRing;
            h.trigger = aim.pinchStrengthIndex;
            h.menu = (aim.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) != 0;
        } else if (!m_xr->HasExtension(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME)) {
            if (jointsActive) {
                // Without the runtime's pinch (PICO): from how close each fingertip is to the thumb's.
                constexpr XrSpaceLocationFlags kPos = XR_SPACE_LOCATION_POSITION_VALID_BIT;
                const auto pinch = [&](int tip) {
                    const auto& a = joints[XR_HAND_JOINT_THUMB_TIP_EXT];
                    const auto& b = joints[tip];
                    if (!(a.locationFlags & kPos) || !(b.locationFlags & kPos)) return 0.f;
                    const Vec3 d{a.pose.position.x - b.pose.position.x, a.pose.position.y - b.pose.position.y,
                                 a.pose.position.z - b.pose.position.z};
                    return Clamp01(1.f - (Length(d) - 0.015f) / 0.03f);  // touching at 1.5 cm, open from 4.5 cm
                };
                h.pinch = FilterFallbackPinch(i, 0, pinch(XR_HAND_JOINT_INDEX_TIP_EXT));
                h.pinchMiddle = FilterFallbackPinch(i, 1, pinch(XR_HAND_JOINT_MIDDLE_TIP_EXT));
                h.pinchRing = FilterFallbackPinch(i, 2, pinch(XR_HAND_JOINT_RING_TIP_EXT));
                if (!isHandProfile || m_legacyPicoSkippedExtHand) h.trigger = h.pinch;
                else h.trigger = std::max(h.trigger, h.pinch);
            }
            if (isHandProfile && (m_legacyPicoSkippedExtHand || !m_aimPoseActive[i])) h.aimValid = false;
            if (!h.aimValid && jointsActive) {
                // Without XR_FB_hand_tracking_aim or an active hand-interaction aim pose,
                // derive a pointing ray from the palm (-Z points distally along the fingers).
                constexpr XrSpaceLocationFlags kPoseValid =
                    XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                const auto& palmJoint = joints[XR_HAND_JOINT_PALM_EXT];
                const auto& indexProx = joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT];
                if ((palmJoint.locationFlags & kPoseValid) == kPoseValid) {
                    Pose aimPose = SanitizePose(ToPose(palmJoint.pose));
                    if (indexProx.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) {
                        aimPose.position = {indexProx.pose.position.x, indexProx.pose.position.y,
                                            indexProx.pose.position.z};
                    }
                    h.aim = aimPose;
                    h.aimValid = true;
                }
            }
        } else {
            ClearStaleHandPinch(h);
        }
        constexpr XrSpaceLocationFlags kGripValid =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        const auto& palm = joints[XR_HAND_JOINT_PALM_EXT];
        if (jointsActive && (palm.locationFlags & kGripValid) == kGripValid) {
            h.grip = SanitizePose(ToPose(palm.pose));
            h.gripValid = true;
        }
    }
}

bool XrInput::GetHandMesh(int hand, XrHandTrackingMeshFB& mesh) const {
    return m_getHandMesh && m_trackers[hand] && XR_SUCCEEDED(m_getHandMesh(m_trackers[hand], &mesh));
}

bool XrInput::LocateHandJoints(int hand, XrTime time, rc::Pose out[rc::kHandJointCount], float* scale) const {
    static_assert(rc::kHandJointCount == XR_HAND_JOINT_COUNT_EXT);
    if (hand < 0 || hand >= 2 || !m_xr || !m_locateJoints || !m_trackers[hand]) return false;
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
    bool cacheHit = false;
    bool cacheActive = false;
    float handScaleValue = 1.f;
    {
        std::lock_guard lock(g_jointCacheMutex);
        const CachedHandJoints& cached = g_jointCache[hand];
        if (cached.session == m_xr->Session() && cached.time == time) {
            cacheHit = true;
            cacheActive = cached.active;
            handScaleValue = cached.scale;
            if (cacheActive) std::memcpy(joints, cached.joints, sizeof(joints));
        }
    }
    if (cacheHit) {
        if (!cacheActive) return false;
    } else {
        XrHandJointLocationsEXT locs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locs.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locs.jointLocations = joints;
        XrHandTrackingScaleFB handScale{XR_TYPE_HAND_TRACKING_SCALE_FB};
        if (m_getHandMesh) locs.next = &handScale;
        XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        li.baseSpace = m_xr->AppSpace();
        if (li.baseSpace == XR_NULL_HANDLE) return false;
        li.time = time;
        if (XR_FAILED(m_locateJoints(m_trackers[hand], &li, &locs)) || !locs.isActive) return false;
        if (m_getHandMesh) handScaleValue = handScale.currentOutput;
    }
    if (scale) *scale = m_getHandMesh ? handScaleValue : 1.f;
    constexpr XrSpaceLocationFlags kValid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if ((joints[XR_HAND_JOINT_PALM_EXT].locationFlags & kValid) != kValid) return false;
    auto toRcPose = [](const XrPosef& raw) -> rc::Pose {
        const Pose s = SanitizePose(ToPose(raw));
        return {{s.orientation.x, s.orientation.y, s.orientation.z, s.orientation.w},
                {s.position.x, s.position.y, s.position.z}};
    };
    const rc::Pose fallbackPalm = toRcPose(joints[XR_HAND_JOINT_PALM_EXT].pose);
    for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; i++) {
        if ((joints[i].locationFlags & kValid) != kValid) {
            out[i] = fallbackPalm;
            continue;
        }
        out[i] = toRcPose(joints[i].pose);
    }
    return true;
}

void XrInput::SetSimultaneous(bool on) {
    if (on == m_simultaneous) {
        m_simultaneousRetry = 0;
        return;
    }
    if (!m_xr || !m_xr->Session() || !m_resumeSimultaneous || !m_pauseSimultaneous) return;
    if (!on) {
        XrSimultaneousHandsAndControllersTrackingPauseInfoMETA info{XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_PAUSE_INFO_META};
        m_pauseSimultaneous(m_xr->Session(), &info);
        m_simultaneous = false;
        RC_LOGI("Simultaneous hands and controllers off");
        return;
    }
    if (m_simultaneousRetry > 0) {
        m_simultaneousRetry--;
        return;
    }
    XrSimultaneousHandsAndControllersTrackingResumeInfoMETA info{XR_TYPE_SIMULTANEOUS_HANDS_AND_CONTROLLERS_TRACKING_RESUME_INFO_META};
    const XrResult r = m_resumeSimultaneous(m_xr->Session(), &info);
    m_simultaneous = XR_SUCCEEDED(r);
    if (m_simultaneous) RC_LOGI("Simultaneous hands and controllers on");
    else {
        RC_LOGW("Simultaneous hands and controllers failed: %d", int(r));
        m_simultaneousRetry = 120;
    }
}

void XrInput::Vibrate(int hand, float amplitude, float durationS, float frequency) {
    if (hand < 0 || hand >= 2) return;
    const float amp = std::isfinite(amplitude) ? std::clamp(amplitude, 0.f, 1.f) : 0.f;
    const float dur = std::isfinite(durationS) ? std::clamp(durationS, 0.f, 10.f) : 0.f;
    const float freq = (std::isfinite(frequency) && frequency > 0.f) ? frequency : XR_FREQUENCY_UNSPECIFIED;
    if (amp <= 0.f || dur <= 0.f) return;
#ifdef RINCAST_PICO_LEGACY
    if (m_legacy) {
        (void)freq;
        m_legacy->TriggerHaptic(hand, amp, dur);
        return;
    }
#endif
    if (!m_xr || !m_xr->Session() || m_haptic == XR_NULL_HANDLE) return;
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = amp;
    v.duration = std::max<XrDuration>(1, XrDuration(double(dur) * 1e9));
    v.frequency = freq;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = m_haptic;
    hi.subactionPath = m_handPath[hand];
    xrApplyHapticFeedback(m_xr->Session(), &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
}

}  // namespace rv
