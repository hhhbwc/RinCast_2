#include "settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>

#include "rc/platform.h"
#include "rc/settings_bounds.h"

namespace rv {

using json = nlohmann::json;

json HeadsetSettings::ToJson() const {
    return {{"environment", environment},
            {"skyBrightness", skyBrightness},
            {"language", language},
            {"vrQuality", vrQuality},
            {"vrScale", vrScale},
            {"vrScaleOfPanel", vrScaleOfPanel},
            {"matchSteamVr", matchSteamVr},
            {"gazeFoveation", gazeFoveation},
            {"foveaDebug", foveaDebug},
            {"foveaSize", foveaSize},
            {"foveaPeriphery", foveaPeriphery},
            {"autoConnect", autoConnect},
            {"autoLaunchSteamVr", autoLaunchSteamVr},
            {"usbCable", usbCable},
            {"compatPlainOpenXr", compatPlainOpenXr},
            {"refreshRate", refreshRate},
            {"codec", codec},
            {"tenBit", tenBit},
            {"vrBitrateMbps", vrBitrateMbps},
            {"adaptiveBitrate", adaptiveBitrate},
            {"desktopFps", desktopFps},
            {"curvature", curvature},
            {"sharpLayers", sharpLayers},
            {"desktopInput", desktopInput},
            {"usePcKeyboard", usePcKeyboard},
            {"usePcKeyboardV22Migrated", usePcKeyboardV22Migrated},
            {"upscaling", upscaling},
            {"vrSharpen", vrSharpen},
            {"vrVibrance", vrVibrance},
            {"vrDarkGamma", vrDarkGamma},
            {"frameGeneration", frameGeneration},
            {"bodyTracking", bodyTracking},
            {"faceTracking", faceTracking},
            {"fixedPlaySpace", fixedPlaySpace},
            {"handsInGames", handsInGames},
            {"fingersWithControllers", fingersWithControllers},
            {"screenDistance", screenDistance},
            {"streamAudio", streamAudio},
            {"micPassthrough", micPassthrough},
            {"micNoiseSuppression", micNoiseSuppression},
            {"volume", volume},
            {"micVolume", micVolume},
            {"haptics", haptics},
            {"scrollSpeed", scrollSpeed},
            {"leftStickDeadzone", leftStickDeadzone},
            {"rightStickDeadzone", rightStickDeadzone},
            {"linkStickDeadzone", linkStickDeadzone},
            {"showStats", showStats},
            {"uiScale", uiScale},
            {"highContrast", highContrast},
            {"uiSounds", uiSounds},
            {"music", music},
            {"readAloud", readAloud},
            {"vrMenuHints", vrMenuHints},
            {"manualPc", manualPc},
            {"deviceSecret", deviceSecret},
            {"settingsSyncPcId", settingsSyncPcId},
            {"appliedPcRevisions", appliedPcRevisions},
            {"localEditPcRevisions", localEditPcRevisions},
            {"cloudServer", cloudServer},
            {"cloudRefreshToken", cloudRefreshToken},
            {"cloudUserName", cloudUserName},
            {"lastPc", lastPc},
            {"lastPcAddress", lastPcAddress},
            {"keyboard", keyboard.ToJson()}};
}

void HeadsetSettings::FromJson(const json& j) {
    if (!j.is_object()) return;
    auto get = [&](const char* k, auto& field) {
        if (j.contains(k)) {
            try {
                field = j[k].get<std::decay_t<decltype(field)>>();
            } catch (...) {
            }
        }
    };
    get("environment", environment);
    get("skyBrightness", skyBrightness);
    get("language", language);
    get("vrQuality", vrQuality);
    // Settings from before the resolution slider: the preset's scale.
    if (!j.contains("vrScale")) {
        static const char* presets[] = {"low", "medium", "high", "ultra", "godlike"};
        static const float scales[] = {0.6f, 0.75f, 0.9f, 1.f, 1.2f};
        for (int i = 0; i < 5; i++)
            if (vrQuality == presets[i]) vrScale = scales[i];
    }
    get("vrScale", vrScale);
    // Saved before 1.2.0: of the runtime's recommended size; App::Init converts it.
    vrScaleOfPanel = false;
    get("vrScaleOfPanel", vrScaleOfPanel);
    SetVrScale(vrScale);
    get("matchSteamVr", matchSteamVr);
    get("gazeFoveation", gazeFoveation);
    get("foveaDebug", foveaDebug);
    get("foveaSize", foveaSize);
    foveaSize = foveaSize > 0.01f
                    ? std::clamp(foveaSize, rc::bounds::kFoveaSizeMin, rc::bounds::kFoveaSizeMax)
                    : 0.0f;
    get("foveaPeriphery", foveaPeriphery);
    foveaPeriphery = foveaPeriphery > 0.01f
                         ? std::clamp(foveaPeriphery, rc::bounds::kFoveaPeripheryMin, rc::bounds::kFoveaPeripheryMax)
                         : 0.0f;
    get("autoConnect", autoConnect);
    get("autoLaunchSteamVr", autoLaunchSteamVr);
    get("usbCable", usbCable);
    get("compatPlainOpenXr", compatPlainOpenXr);
    get("refreshRate", refreshRate);
    get("codec", codec);
    get("tenBit", tenBit);
    get("vrBitrateMbps", vrBitrateMbps);
    get("adaptiveBitrate", adaptiveBitrate);
    get("desktopFps", desktopFps);
    get("curvature", curvature);
    get("sharpLayers", sharpLayers);
    get("desktopInput", desktopInput);
    get("usePcKeyboard", usePcKeyboard);
    get("usePcKeyboardV22Migrated", usePcKeyboardV22Migrated);
    get("upscaling", upscaling);
    get("vrSharpen", vrSharpen);
    vrSharpen = std::clamp(vrSharpen, 0.f, 1.f);
    get("vrVibrance", vrVibrance);
    vrVibrance = std::clamp(vrVibrance, 0.f, rc::bounds::kVibranceMax);
    get("vrDarkGamma", vrDarkGamma);
    vrDarkGamma = std::clamp(vrDarkGamma, 0.f, rc::bounds::kDarkGammaMax);
    get("frameGeneration", frameGeneration);
    get("bodyTracking", bodyTracking);
    get("faceTracking", faceTracking);
    get("fixedPlaySpace", fixedPlaySpace);
    get("handsInGames", handsInGames);
    get("fingersWithControllers", fingersWithControllers);
    get("screenDistance", screenDistance);
    get("streamAudio", streamAudio);
    get("micPassthrough", micPassthrough);
    get("micNoiseSuppression", micNoiseSuppression);
    micNoiseSuppression = std::clamp(micNoiseSuppression, 0, 2);
    get("volume", volume);
    get("micVolume", micVolume);
    micVolume = std::clamp(micVolume, 0.f, 2.f);
    get("haptics", haptics);
    get("scrollSpeed", scrollSpeed);
    get("leftStickDeadzone", leftStickDeadzone);
    get("rightStickDeadzone", rightStickDeadzone);
    get("linkStickDeadzone", linkStickDeadzone);
    leftStickDeadzone = ClampStickDeadzone(leftStickDeadzone);
    rightStickDeadzone = ClampStickDeadzone(rightStickDeadzone);
    if (linkStickDeadzone) {
        const float linked = std::max(leftStickDeadzone, rightStickDeadzone);
        leftStickDeadzone = rightStickDeadzone = linked;
    }
    get("showStats", showStats);
    get("uiScale", uiScale);
    get("highContrast", highContrast);
    get("uiSounds", uiSounds);
    get("music", music);
    get("readAloud", readAloud);
    get("vrMenuHints", vrMenuHints);
    get("manualPc", manualPc);
    get("deviceSecret", deviceSecret);
    get("settingsSyncPcId", settingsSyncPcId);
    const auto readRevisions = [&](const char* key, std::map<std::string, uint64_t>& out) {
        out.clear();
        const auto field = j.find(key);
        if (field == j.end() || !field->is_object()) return;
        for (auto it = field->begin(); it != field->end(); ++it) {
            if (!it.value().is_number_unsigned()) continue;
            const uint64_t revision = it.value().get<uint64_t>();
            if (revision < std::numeric_limits<uint64_t>::max()) out[it.key()] = revision;
        }
    };
    readRevisions("appliedPcRevisions", appliedPcRevisions);
    readRevisions("localEditPcRevisions", localEditPcRevisions);
    get("cloudServer", cloudServer);
    get("cloudRefreshToken", cloudRefreshToken);
    get("cloudUserName", cloudUserName);
    get("lastPc", lastPc);
    get("lastPcAddress", lastPcAddress);
    if (j.contains("keyboard")) keyboard.FromJson(j["keyboard"]);
}

json HeadsetSettings::StreamSettingsJson() const {
    return {{"codec", codec},
            {"tenBit", tenBit},
            {"vrQuality", vrQuality},
            {"vrScale", vrScale},
            {"matchSteamVr", matchSteamVr},
            {"gazeFoveation", gazeFoveation},
            {"foveaSize", foveaSize},
            {"foveaPeriphery", foveaPeriphery},
            {"autoConnect", autoConnect},
            {"frameGeneration", frameGeneration},
            {"refreshRate", refreshRate},
            {"vrBitrateMbps", vrBitrateMbps},
            {"adaptiveBitrate", adaptiveBitrate},
            {"desktopFps", desktopFps},
            {"streamAudio", streamAudio},
            {"micPassthrough", micPassthrough}};
}

HeadsetSettings HeadsetSettings::Load(const std::string& path) {
    const auto toPath = [](const std::string& p) {
        const auto* u8 = reinterpret_cast<const char8_t*>(p.data());
        return std::filesystem::path(u8, u8 + p.size());
    };
    HeadsetSettings s;
    std::ifstream f(toPath(path));
    if (!f) return s;
    std::stringstream ss;
    ss << f.rdbuf();
    f.close();
    try {
        const json raw = json::parse(ss.str());
        const bool migrated = raw.is_object() && raw.contains("usePcKeyboardV22Migrated") &&
                              raw["usePcKeyboardV22Migrated"].is_boolean() &&
                              raw["usePcKeyboardV22Migrated"].get<bool>();
        const bool needsMigrate = raw.is_object() && !migrated;
        HeadsetSettings parsed;
        parsed.FromJson(raw);
        if (needsMigrate) {
            // V2.2: BetterFrame 3D keyboard is the new default. Migrate legacy settings.json
            // once in Load() (not FromJson) so upgraded headsets switch off the old default
            // while future partial FromJson calls never reset explicit user choices.
            parsed.usePcKeyboard = false;
            parsed.usePcKeyboardV22Migrated = true;
        }
        s = std::move(parsed);
        if (needsMigrate) s.Save(path);
    } catch (...) {
        RC_LOGW("settings.json unreadable, using defaults");
    }
    return s;
}

bool HeadsetSettings::Save(const std::string& path) const {
    const auto toPath = [](const std::string& p) {
        const auto* u8 = reinterpret_cast<const char8_t*>(p.data());
        return std::filesystem::path(u8, u8 + p.size());
    };
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(toPath(tmp), std::ios::trunc);
        f << ToJson().dump(2);
        f.flush();
        if (!f) {
            RC_LOGW("settings.json write failed, keeping existing");
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(toPath(tmp), toPath(path), ec);
    if (ec) {
        RC_LOGW("settings.json rename failed: %s", ec.message().c_str());
        return false;
    }
    return true;
}

}  // namespace rv
