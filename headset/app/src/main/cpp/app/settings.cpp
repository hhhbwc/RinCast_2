#include "settings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>
#include <type_traits>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "rc/platform.h"
#include "rc/settings_bounds.h"

namespace rv {

using json = nlohmann::json;

json HeadsetSettings::ToJson() const {
    return {{"environment", environment},
            {"skyBrightness", skyBrightness},
            {"passthroughHands", passthroughHands},
            {"passthroughArms", passthroughArms},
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
            {"autoSendScreenshots", autoSendScreenshots},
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
            {"pinWindowsByDefault", pinWindowsByDefault},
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
            {"screenWidthM", screenWidthM},
            {"screenHeightM", screenHeightM},
            {"screenDistanceVdMigrated", screenDistanceVdMigrated},
            {"desktopLayouts", DesktopLayoutsToJson(desktopLayouts)},
            {"keyboardPoseSaved", keyboardPoseSaved},
            {"keyboardPoseMonitorAnchored", keyboardPoseMonitorAnchored},
            {"keyboardLocalX", keyboardLocalX},
            {"keyboardLocalY", keyboardLocalY},
            {"keyboardLocalZ", keyboardLocalZ},
            {"keyboardLocalQx", keyboardLocalQx},
            {"keyboardLocalQy", keyboardLocalQy},
            {"keyboardLocalQz", keyboardLocalQz},
            {"keyboardLocalQw", keyboardLocalQw},
            {"keyboardRoll", keyboardRoll},
            {"keyboardScaleTightened", keyboardScaleTightened},
            {"streamAudio", streamAudio},
            {"micPassthrough", micPassthrough},
            {"micNoiseSuppression", micNoiseSuppression},
            {"micNoiseStrength", micNoiseStrength},
            {"volume", volume},
            {"micVolume", micVolume},
            {"micAutoGain", micAutoGain},
            {"micMonitor", micMonitor},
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
            {"desktopHints", desktopHints},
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
                using T = std::decay_t<decltype(field)>;
                T value = j[k].get<T>();
                if constexpr (std::is_floating_point_v<T>) {
                    if (!std::isfinite(value)) return;
                }
                field = std::move(value);
            } catch (...) {
            }
        }
    };
    get("environment", environment);
    get("skyBrightness", skyBrightness);
    skyBrightness = std::clamp(skyBrightness, 0.3f, 1.6f);
    get("passthroughHands", passthroughHands);
    get("passthroughArms", passthroughArms);
    get("language", language);
    get("vrQuality", vrQuality);
    // Settings from before the resolution slider: the preset's scale.
    if (j.contains("vrQuality") && !j.contains("vrScale")) {
        static const char* presets[] = {"low", "medium", "high", "ultra", "godlike"};
        static const float scales[] = {0.6f, 0.75f, 0.9f, 1.f, 1.2f};
        for (int i = 0; i < 5; i++)
            if (vrQuality == presets[i]) vrScale = scales[i];
    }
    get("vrScale", vrScale);
    get("vrScaleOfPanel", vrScaleOfPanel);
    // Saved before 1.2.0: of the runtime's recommended size; App::Init converts it.
    if (!j.contains("vrScaleOfPanel")) vrScaleOfPanel = false;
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
    get("autoSendScreenshots", autoSendScreenshots);
    get("autoLaunchSteamVr", autoLaunchSteamVr);
    get("usbCable", usbCable);
    get("compatPlainOpenXr", compatPlainOpenXr);
    get("refreshRate", refreshRate);
    if (refreshRate < 0.f) refreshRate = 0.f;
    get("codec", codec);
    get("tenBit", tenBit);
    get("vrBitrateMbps", vrBitrateMbps);
    if (vrBitrateMbps != 0)
        vrBitrateMbps = std::clamp(vrBitrateMbps, rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
    get("adaptiveBitrate", adaptiveBitrate);
    get("desktopFps", desktopFps);
    if (desktopFps < 0) desktopFps = 0;
    get("curvature", curvature);
    curvature = std::clamp(curvature, 0.f, 1.f);
    get("sharpLayers", sharpLayers);
    get("desktopInput", desktopInput);
    get("usePcKeyboard", usePcKeyboard);
    get("usePcKeyboardV22Migrated", usePcKeyboardV22Migrated);
    get("pinWindowsByDefault", pinWindowsByDefault);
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
    get("screenWidthM", screenWidthM);
    get("screenHeightM", screenHeightM);
    get("screenDistanceVdMigrated", screenDistanceVdMigrated);
    screenDistance = std::clamp(screenDistance, 0.5f, 15.f);
    if (!(screenWidthM > 0.05f) || !std::isfinite(screenWidthM)) screenWidthM = 0.f;
    else screenWidthM = std::clamp(screenWidthM, 0.4f, 6.f);
    // UX P2-1: the upper bound is 1.5 m, not 0.8 m. app.cpp saves this through
    // std::clamp(delta.y, kDesktopHeightSaveMinM, kDesktopHeightSaveMaxM) = [-0.8, 1.5], because a
    // reclined user's screen really is that far above their eyes - so the tighter load bound was
    // silently discarding every legitimately saved high placement and replacing it with the -1.0
    // sentinel (which LayoutMonitors then reads as "no saved height, derive one"). Load and save
    // now span the same interval. The lower bound is untouched, and it is what still identifies
    // the sentinel: -1.0 < -0.8, so a file holding it keeps coming back as -1.0.
    if (!std::isfinite(screenHeightM) || screenHeightM < -0.8f || screenHeightM > 1.5f) screenHeightM = -1.f;
    // Read through the layout logic's own parser, which sanitizes each entry and drops the ones
    // that cannot be used, so a hand-edited or half-written file cannot put a window somewhere the
    // drag itself could never have. No key at all leaves the vector empty, and the three global
    // values above are then the whole arrangement - exactly as before this key existed.
    desktopLayouts = DesktopLayoutsFromJson(j.contains("desktopLayouts") ? j["desktopLayouts"] : json());
    get("keyboardPoseSaved", keyboardPoseSaved);
    get("keyboardScaleTightened", keyboardScaleTightened);
    get("keyboardPoseMonitorAnchored", keyboardPoseMonitorAnchored);
    get("keyboardLocalX", keyboardLocalX);
    get("keyboardLocalY", keyboardLocalY);
    get("keyboardLocalZ", keyboardLocalZ);
    get("keyboardLocalQx", keyboardLocalQx);
    get("keyboardLocalQy", keyboardLocalQy);
    get("keyboardLocalQz", keyboardLocalQz);
    get("keyboardLocalQw", keyboardLocalQw);
    get("keyboardRoll", keyboardRoll);
    const float keyboardLocalLen = std::sqrt(keyboardLocalX * keyboardLocalX + keyboardLocalY * keyboardLocalY +
                                             keyboardLocalZ * keyboardLocalZ);
    const float keyboardQuatLen = std::sqrt(keyboardLocalQx * keyboardLocalQx + keyboardLocalQy * keyboardLocalQy +
                                            keyboardLocalQz * keyboardLocalQz + keyboardLocalQw * keyboardLocalQw);
    if (!keyboardPoseSaved || !std::isfinite(keyboardLocalLen) || keyboardLocalLen > 8.f ||
        !std::isfinite(keyboardQuatLen) || keyboardQuatLen < 0.5f) {
        keyboardPoseSaved = false;
    } else {
        keyboardLocalQx /= keyboardQuatLen;
        keyboardLocalQy /= keyboardQuatLen;
        keyboardLocalQz /= keyboardQuatLen;
        keyboardLocalQw /= keyboardQuatLen;
        if (!std::isfinite(keyboardRoll)) keyboardRoll = 0.f;
        keyboardRoll = std::clamp(keyboardRoll, -3.14159265f, 3.14159265f);
    }
    get("streamAudio", streamAudio);
    get("micPassthrough", micPassthrough);
    const bool hasStrength = j.contains("micNoiseStrength") && j["micNoiseStrength"].is_number();
    const bool hasLegacyNs = j.contains("micNoiseSuppression") && j["micNoiseSuppression"].is_number_integer();
    get("micNoiseSuppression", micNoiseSuppression);
    micNoiseSuppression = std::clamp(micNoiseSuppression, 0, 2);
    get("micNoiseStrength", micNoiseStrength);
    if (!std::isfinite(micNoiseStrength)) micNoiseStrength = rc::bounds::kMicNoiseStrengthDefault;
    if (hasStrength) {
        micNoiseStrength = std::clamp(micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
        if (!hasLegacyNs) micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(micNoiseStrength);
    } else if (hasLegacyNs) {
        micNoiseStrength = rc::bounds::LegacyNoiseLevelToStrength(micNoiseSuppression);
    } else {
        micNoiseStrength = std::clamp(micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
    }
    get("volume", volume);
    if (!std::isfinite(volume)) volume = 1.0f;
    volume = std::clamp(volume, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax);
    get("micVolume", micVolume);
    if (!std::isfinite(micVolume)) micVolume = 1.0f;
    micVolume = std::clamp(micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
    get("micAutoGain", micAutoGain);
    get("micMonitor", micMonitor);
    get("haptics", haptics);
    get("scrollSpeed", scrollSpeed);
    scrollSpeed = std::clamp(scrollSpeed, 0.3f, 3.f);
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
    uiScale = std::clamp(uiScale, 0.75f, 1.3f);
    get("highContrast", highContrast);
    get("uiSounds", uiSounds);
    get("music", music);
    get("readAloud", readAloud);
    get("vrMenuHints", vrMenuHints);
    get("desktopHints", desktopHints);
    if (desktopHints < 0) desktopHints = 0;
    get("manualPc", manualPc);
    get("deviceSecret", deviceSecret);
    get("settingsSyncPcId", settingsSyncPcId);
    const auto readRevisions = [&](const char* key, std::map<std::string, uint64_t>& out) {
        const auto field = j.find(key);
        if (field == j.end() || !field->is_object()) return;
        out.clear();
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
            {"micPassthrough", micPassthrough},
            {"micNoiseSuppression", micNoiseSuppression},
            {"micNoiseStrength", micNoiseStrength},
            {"micVolume", micVolume},
            {"micAutoGain", micAutoGain},
            {"micMonitor", micMonitor}};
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
        const bool distanceMigrated = raw.is_object() && raw.contains("screenDistanceVdMigrated") &&
                                      raw["screenDistanceVdMigrated"].is_boolean() &&
                                      raw["screenDistanceVdMigrated"].get<bool>();
        const bool keyboardScaleMigrated = raw.is_object() && raw.contains("keyboardScaleTightened") &&
                                           raw["keyboardScaleTightened"].is_boolean() &&
                                           raw["keyboardScaleTightened"].get<bool>();
        HeadsetSettings parsed;
        // Saved before 1.2.0: of the runtime's recommended size; App::Init converts it.
        if (raw.is_object() && !raw.contains("vrScaleOfPanel")) parsed.vrScaleOfPanel = false;
        parsed.FromJson(raw);
        if (needsMigrate) {
            // V2.2: BetterFrame 3D keyboard is the new default. Migrate legacy settings.json
            // once in Load() (not FromJson) so upgraded headsets switch off the old default
            // while future partial FromJson calls never reset explicit user choices.
            parsed.usePcKeyboard = false;
            parsed.usePcKeyboardV22Migrated = true;
        }
        if (!distanceMigrated) {
            // The previous default was 2.4 m. A saved 2.4 m from before this headset layout is that
            // old default, so it moves to the 1.51 m layout chosen on 2026-12-24. Keep this in Load()
            // so a later partial FromJson cannot rewrite a user-chosen 2.4 m.
            if (std::fabs(parsed.screenDistance - 2.4f) < 0.001f) {
                parsed.screenDistance = 1.51f;
                parsed.screenWidthM = 1.53f;
                parsed.screenHeightM = 0.15f;
            }
            parsed.screenDistanceVdMigrated = true;
        }
        if (!keyboardScaleMigrated) {
            // V2.3: the 0.6 / 0.78 default made the full keyboard nearly a metre wide in the
            // headset. Shrink an oversized saved scale once, while leaving a deliberately smaller
            // one alone. Kept in Load() like the migrations above so partial FromJson calls cannot
            // undo a later hand resize.
            if (parsed.keyboard.scale > 0.5f) parsed.keyboard.scale = 0.5f;
            parsed.keyboardScaleTightened = true;
        }
        s = std::move(parsed);
        if (needsMigrate || !distanceMigrated || !keyboardScaleMigrated) s.Save(path);
    } catch (...) {
        RC_LOGW("settings.json unreadable, using defaults");
    }
    return s;
}

bool HeadsetSettings::Save(const std::string& path) const {
    if (path.empty()) return false;
    const auto toPath = [](const std::string& p) {
        const auto* u8 = reinterpret_cast<const char8_t*>(p.data());
        return std::filesystem::path(u8, u8 + p.size());
    };
    std::string payload;
    try {
        payload = ToJson().dump(2, ' ', false, json::error_handler_t::replace);
    } catch (...) {
        RC_LOGW("settings.json serialize failed, keeping existing");
        return false;
    }
    const std::filesystem::path tmpPath = toPath(path + ".tmp");
    const std::filesystem::path dstPath = toPath(path);
    std::FILE* fp =
#ifdef _WIN32
        _wfopen(tmpPath.c_str(), L"wb");
#else
        std::fopen(tmpPath.c_str(), "wb");
#endif
    if (!fp) {
        RC_LOGW("settings.json write failed, keeping existing");
        return false;
    }
    const bool wrote = payload.empty() || std::fwrite(payload.data(), 1, payload.size(), fp) == payload.size();
    const bool flushed = wrote && std::fflush(fp) == 0;
    const bool synced = flushed &&
#ifdef _WIN32
        _commit(_fileno(fp)) == 0;
#else
        ::fsync(fileno(fp)) == 0;
#endif
    const bool closed = std::fclose(fp) == 0;
    if (!synced || !closed) {
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        RC_LOGW("settings.json write failed, keeping existing");
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, dstPath, ec);
    if (ec) {
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        RC_LOGW("settings.json rename failed: %s", ec.message().c_str());
        return false;
    }
    return true;
}

}  // namespace rv
