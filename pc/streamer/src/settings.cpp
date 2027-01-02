#include "settings.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <stdexcept>

#include "rc/platform.h"
#include "rc/settings_bounds.h"

namespace rcs {

std::string HeadsetName(const std::string& model) {
    if (model.empty()) return {};
    // PICO sells under model codes; these are the ones their own manuals and certificates use.
    static const struct {
        const char* code;
        const char* name;
    } kModels[] = {
        {"A8110", "PICO 4"},        // PICO 4, 4 Pro and 4 Enterprise
        {"A9210", "PICO 4 Ultra"},  // also sold as PICO 4S in some markets
        {"A7H10", "PICO Neo 3"},
        {"A7Q10", "PICO G3"},
    };
    for (const auto& m : kModels)
        if (model == m.code) return m.name;
    if (model.rfind("A8", 0) == 0 || model.rfind("A9", 0) == 0 || model.rfind("A7", 0) == 0) return "PICO " + model;
    return model;
}

std::string DefaultScreenshotDir() { return (PicturesDir() / "RinCast").string(); }

json Settings::ToJson(bool forUi) const {
    json devices = json::array();
    for (const auto& d : trustedDevices) {
        const std::string shown = HeadsetName(d.model).empty() ? d.name : HeadsetName(d.model);
        devices.push_back({{"id", d.id}, {"name", shown}, {"model", d.model}, {"firstSeen", d.firstSeen},
                           {"lastSeen", d.lastSeen}, {"publicKey", d.publicKey}});
    }
    json sources = json::array();
    for (const auto& s : oscEyeSources)
        sources.push_back({{"kind", s.kind}, {"address", s.address}, {"port", s.port},
                           {"priority", s.priority}, {"enabled", s.enabled}});
    json j{
        {"serverId", serverId},
        {"pcName", pcName},
        {"startWithWindows", startWithWindows},
        {"startMinimized", startMinimized},
        {"preventSleep", preventSleep},
        {"requireApproval", requireApproval},
        {"desktopInput", desktopInput},
        {"recordLogs", recordLogs},
        {"logLevel", logLevel},
        {"trustedDevices", devices},
        {"codec", codec},
        {"tenBit", tenBit},
        {"vrBitrateMbps", vrBitrateMbps},
        {"desktopBitrateMbps", desktopBitrateMbps},
        {"adaptiveBitrate", adaptiveBitrate},
        // A86 (user, 2026-11-23): the picture tier is no longer a user choice - the
        // automatic tuner owns it end to end. StreamProfile is not persisted at all
        // now: FromJson ignores the key, so a file written by an older build is read
        // with the fixed start rung and the stale value is simply dropped on the next
        // save. The field itself stays (Settings::streamProfile) because EffectiveSettings
        // overwrites it with the live rung for the stream builders; see client_session.cpp.
        // A86b: profileControlsVideo was removed with the tier slider - CBR is
        // now a plain independent switch (qualityProfileCbr).
        {"videoPacingMode", videoPacingMode},
        {"qualityProfileCbr", qualityProfileCbr},
        {"encodeScalePct", encodeScalePct},
        {"l7Autoscale", l7Autoscale},
        // A86b: autoTune is deliberately NOT serialized. With no tier slider left,
        // an old file that still says "autoTune": false would silently pin the
        // machine to one rung with no UI anywhere to turn it back on.
        {"fillMode", fillMode},
        {"pcBitrateWins", pcBitrateWins},
        {"fecPercent", fecPercent},
        {"foveatedEncoding", foveatedEncoding},
        {"externalEyeTracking", externalEyeTracking},
        {"adaptiveQuantization", adaptiveQuantization},
        {"twoPassEncoding", twoPassEncoding},
        {"vrSlicedEncoding", vrSlicedEncoding},
        {"desktopMaxHeight", desktopMaxHeight},
        {"desktopFps", desktopFps},
        {"streamAudio", streamAudio},
        {"micPassthrough", micPassthrough},
        {"micNoiseSuppression", micNoiseSuppression},
        {"micNoiseStrength", micNoiseStrength},
        {"micVolume", micVolume},
        {"micMonitor", micMonitor},
        {"switchDefaultAudio", switchDefaultAudio},
        {"playOnPcToo", playOnPcToo},
        {"audioDevices", audioDevices},
        {"openxrRuntime", openxrRuntime},
        {"autoRegisterSteamVrDriver", autoRegisterSteamVrDriver},
        {"externalEyeOscPort", externalEyeOscPort},
        {"externalEyeInvertX", externalEyeInvertX},
        {"externalEyeInvertY", externalEyeInvertY},
        {"externalEyeOffsetX", externalEyeOffsetX},
        {"externalEyeOffsetY", externalEyeOffsetY},
        {"externalEyeGainX", externalEyeGainX},
        {"externalEyeGainY", externalEyeGainY},
        {"oscEyeSources", sources},
        {"foveaSize", foveaSize},
        {"foveaPeriphery", foveaPeriphery},
        {"playspaceEnabled", playspaceEnabled},
        {"playspaceModifier", playspaceModifier},
        {"playspaceMoveSpeed", playspaceMoveSpeed},
        {"playspaceTurnSpeed", playspaceTurnSpeed},
        {"controllerMode", controllerMode},
        {"cloudUrl", cloudUrl},
        {"screenshotDir", screenshotDir},
        {"allowRemote", allowRemote},
        {"cloudUserName", cloudUserName},
        {"cloudEmail", cloudEmail},
        // A84: the stamp every save carries, so FromJson can tell "this file was
        // written when autoTune still defaulted to off" from "the user chose it".
        // Written as the constant (not a field) so the UI's read-modify-write round
        // trip in app.cpp (merged = ToJson, patch, FromJson) always re-stamps.
        {"settingsSchema", kSettingsSchema},
        {"syncedSettingOwners", syncedSettingOwners},
        {"syncedSettingsRevision", syncedSettingsRevision},
    };
    if (!forUi) {
        j["cloudRefreshTokenProtected"] = cloudRefreshTokenProtected;
        j["syncedSettingRevisions"] = syncedSettingRevisions;
    }
    return j;
}

uint64_t SyncedSettingsRevisionEpoch() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
}

uint64_t SyncedSettingsRevisionFromJson(const json& j) {
    if (const auto it = j.find("syncedSettingsRevision"); it != j.end()) {
        if (it->is_number_unsigned()) {
            const auto value = it->get<uint64_t>();
            if (value > 0 && value < UINT64_MAX) return value;
        } else if (it->is_number_integer()) {
            const auto value = it->get<int64_t>();
            if (value > 0 && uint64_t(value) < UINT64_MAX) return uint64_t(value);
        }
    }
    return SyncedSettingsRevisionEpoch();
}

uint64_t NextSyncedSettingsRevision(Settings& settings) {
    if (settings.syncedSettingsRevision >= UINT64_MAX - 1)
        throw std::overflow_error("settings synchronization revision space exhausted");
    return ++settings.syncedSettingsRevision;
}

bool ValidSyncedSettingValue(const char* key, const json& value) {
    const std::string name(key);
    if (name == rc::synced::kCodec) {
        if (!value.is_string()) return false;
        const std::string codec = value.get<std::string>();
        return codec == "auto" || codec == "h264" || codec == "hevc" || codec == "av1";
    }
    if (name == rc::synced::kTenBit || name == rc::synced::kAdaptiveBitrate || name == "gazeFoveation" ||
        name == "streamAudio" || name == "micPassthrough" || name == "micMonitor")
        return value.is_boolean();
    if (name == "micNoiseSuppression") {
        if (!value.is_number_integer()) return false;
        const int64_t v = value.get<int64_t>();
        return v >= 0 && v <= 2;
    }
    if (name == "micNoiseStrength") {
        if (!value.is_number()) return false;
        const double v = value.get<double>();
        return std::isfinite(v) && v >= rc::bounds::kMicNoiseStrengthMin && v <= rc::bounds::kMicNoiseStrengthMax;
    }
    if (name == "micVolume") {
        if (!value.is_number()) return false;
        const double v = value.get<double>();
        return std::isfinite(v) && v >= rc::bounds::kMicVolumeMin && v <= rc::bounds::kMicVolumeMax;
    }
    if (name == rc::synced::kDesktopFps) {
        if (!value.is_number_integer()) return false;
        const int64_t v = value.get<int64_t>();
        // Same window FromJson/encoder use: 0 = follow the display, otherwise 15..240.
        return v == 0 || (v >= 15 && v <= 240);
    }
    if (name == "foveaSize" || name == "foveaPeriphery") {
        if (!value.is_number()) return false;
        const double v = value.get<double>();
        return std::isfinite(v) && v >= 0.0 && v <= 1.0;
    }
    return false;
}

json NormalizePcSettingsChanges(const json& changes) {
    if (!changes.is_object()) return json::object();
    json normalized = changes;
    if (const auto alias = normalized.find("gazeFoveation"); alias != normalized.end()) {
        if (!normalized.contains("foveatedEncoding")) normalized["foveatedEncoding"] = alias.value();
        normalized.erase(alias);
    }
    const auto strIt = normalized.find("micNoiseStrength");
    const auto lvlIt = normalized.find("micNoiseSuppression");
    if (strIt != normalized.end() && strIt->is_number() && lvlIt == normalized.end()) {
        const float raw = strIt->get<float>();
        const float s = std::isfinite(raw)
                            ? std::clamp(raw, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax)
                            : rc::bounds::kMicNoiseStrengthDefault;
        normalized["micNoiseSuppression"] = rc::bounds::NoiseStrengthToLegacyLevel(s);
    } else if (lvlIt != normalized.end() && lvlIt->is_number_integer() && strIt == normalized.end()) {
        const int lvl = int(std::clamp<int64_t>(lvlIt->get<int64_t>(), 0, 2));
        normalized["micNoiseStrength"] = rc::bounds::LegacyNoiseLevelToStrength(lvl);
    }
    return normalized;
}

uint64_t ApplyPcSettingsEdit(Settings& settings, const json& changes) {
    if (!changes.is_object()) throw std::invalid_argument("settings changes must be an object");
    for (const char* key : kSessionSyncedKeys) {
        const std::string uiKey = std::string(key) == "gazeFoveation" ? "foveatedEncoding" : key;
        const auto uiValue = changes.find(uiKey);
        if (uiValue != changes.end() && !ValidSyncedSettingValue(key, *uiValue))
            throw std::invalid_argument("invalid synchronized setting: " + uiKey);
        const auto wireValue = changes.find(key);
        if (wireValue != changes.end() && !ValidSyncedSettingValue(key, *wireValue))
            throw std::invalid_argument("invalid synchronized setting: " + std::string(key));
    }
    if (const auto lv = changes.find("logLevel"); lv != changes.end()) {
        const bool validInt =
            lv->is_number_integer() &&
            (lv->is_number_unsigned()
                 ? lv->get<uint64_t>() <= uint64_t(std::numeric_limits<int>::max())
                 : (lv->get<int64_t>() >= std::numeric_limits<int>::min() &&
                    lv->get<int64_t>() <= std::numeric_limits<int>::max()));
        if (!validInt) throw std::invalid_argument("invalid setting: logLevel");
    }
    // oscEyeSources must be an array of objects; garbage is refused visibly rather than
    // quietly dropped in FromJson (r33 P1-3).
    if (const auto srcs = changes.find("oscEyeSources"); srcs != changes.end()) {
        if (!srcs->is_array()) throw std::invalid_argument("invalid setting: oscEyeSources");
        for (const auto& entry : *srcs)
            if (!entry.is_object()) throw std::invalid_argument("invalid setting: oscEyeSources entry");
    }
    const json normalized = NormalizePcSettingsChanges(changes);
    bool touchesSynced = false;
    for (const char* key : kSessionSyncedKeys) {
        const std::string uiKey = std::string(key) == "gazeFoveation" ? "foveatedEncoding" : key;
        if (normalized.contains(uiKey) || normalized.contains(key)) {
            touchesSynced = true;
            break;
        }
    }
    // A plain local edit (bitrate, pcName, ...) is saved like any other field but must not consume
    // a synced-settings revision: the revision numbers what the headset may adopt.
    if (touchesSynced && settings.syncedSettingsRevision >= UINT64_MAX - 1)
        throw std::overflow_error("settings synchronization revision space exhausted");
    json merged = settings.ToJson(false);
    for (auto it = normalized.begin(); it != normalized.end(); ++it) {
        if (it.key() == "serverId" || it.key() == "cloudRefreshTokenProtected" || it.key() == "trustedDevices" ||
            it.key() == "syncedSettingOwners" || it.key() == "syncedSettingRevisions" ||
            it.key() == "syncedSettingsRevision")
            continue;
        merged[it.key()] = it.value();
    }
    settings.FromJson(merged);
    const uint64_t revision = touchesSynced ? NextSyncedSettingsRevision(settings) : settings.syncedSettingsRevision;
    MarkPcOwnedSyncedSettings(settings, normalized);
    return revision;
}

void MigrateSyncedSettingOwners(Settings& settings) {
    // Legacy files have no ownership evidence. Preserve their first-connect behavior:
    // the headset may take over until the PC explicitly edits a key.
    for (const char* key : kSessionSyncedKeys) settings.syncedSettingOwners.try_emplace(key, "headset");
}

bool MigrateSyncedSettingRevisions(Settings& settings) {
    bool dirty = false;
    const uint64_t baseline = settings.syncedSettingsRevision ? settings.syncedSettingsRevision
                                                              : SyncedSettingsRevisionEpoch();
    for (const char* key : kSessionSyncedKeys) {
        const auto owner = settings.syncedSettingOwners.find(key);
        if (owner == settings.syncedSettingOwners.end() || owner->second != "pc") continue;
        dirty = dirty || !settings.syncedSettingRevisions.contains(key);
        settings.syncedSettingRevisions.try_emplace(key, baseline);
    }
    return dirty;
}

void Settings::FromJson(const json& j) {
    if (!j.is_object()) return;
    syncedSettingOwners.clear();
    syncedSettingRevisions.clear();
    syncedSettingsRevision = SyncedSettingsRevisionFromJson(j);
    auto get = [&](const char* key, auto& field) {
        if (j.contains(key) && !j[key].is_null()) {
            try {
                field = j[key].get<std::decay_t<decltype(field)>>();
            } catch (...) {
            }
        }
    };
    get("serverId", serverId);
    get("pcName", pcName);
    get("startWithWindows", startWithWindows);
    get("startMinimized", startMinimized);
    get("preventSleep", preventSleep);
    get("requireApproval", requireApproval);
    get("desktopInput", desktopInput);
    get("recordLogs", recordLogs);
    get("logLevel", logLevel);
    get("codec", codec);
    get("tenBit", tenBit);
    get("vrSlicedEncoding", vrSlicedEncoding);
    get("vrBitrateMbps", vrBitrateMbps);
    get("desktopBitrateMbps", desktopBitrateMbps);
    get("adaptiveBitrate", adaptiveBitrate);
    // A86: "streamProfile" is deliberately NOT read - see the note in ToJson. An old
    // settings file keeps its key, but it can no longer pin the tuner's start rung.
    // A86b: "profileControlsVideo" is not read; use qualityProfileCbr directly.
    get("videoPacingMode", videoPacingMode);
    get("qualityProfileCbr", qualityProfileCbr);
    get("encodeScalePct", encodeScalePct);
    get("l7Autoscale", l7Autoscale);
    // A86b: "autoTune" is not read - see ToJson. The field keeps its true default.
    get("fillMode", fillMode);
    get("pcBitrateWins", pcBitrateWins);
    get("fecPercent", fecPercent);
    get("foveatedEncoding", foveatedEncoding);
    get("externalEyeTracking", externalEyeTracking);
    get("adaptiveQuantization", adaptiveQuantization);
    get("twoPassEncoding", twoPassEncoding);
    get("desktopMaxHeight", desktopMaxHeight);
    get("desktopFps", desktopFps);
    get("streamAudio", streamAudio);
    get("micPassthrough", micPassthrough);
    const bool hasStrength = j.contains("micNoiseStrength") && j["micNoiseStrength"].is_number();
    const bool hasLegacyNs = j.contains("micNoiseSuppression") && j["micNoiseSuppression"].is_number_integer();
    get("micNoiseSuppression", micNoiseSuppression);
    get("micNoiseStrength", micNoiseStrength);
    if (hasStrength && std::isfinite(micNoiseStrength)) {
        // micNoiseStrength is the canonical value. Derive the legacy level whenever the strength
        // is present, including a file that carries both, so the two can never stay contradictory.
        micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(
            std::clamp(micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax));
    } else if (hasLegacyNs) {
        micNoiseStrength = rc::bounds::LegacyNoiseLevelToStrength(std::clamp(micNoiseSuppression, 0, 2));
    }
    get("micVolume", micVolume);
    get("micMonitor", micMonitor);
    get("switchDefaultAudio", switchDefaultAudio);
    get("playOnPcToo", playOnPcToo);
    get("audioDevices", audioDevices);
    get("openxrRuntime", openxrRuntime);
    get("autoRegisterSteamVrDriver", autoRegisterSteamVrDriver);
    get("playspaceEnabled", playspaceEnabled);
    get("playspaceModifier", playspaceModifier);
    get("playspaceMoveSpeed", playspaceMoveSpeed);
    get("playspaceTurnSpeed", playspaceTurnSpeed);
    get("externalEyeOscPort", externalEyeOscPort);
    get("externalEyeInvertX", externalEyeInvertX);
    get("externalEyeInvertY", externalEyeInvertY);
    get("externalEyeOffsetX", externalEyeOffsetX);
    get("externalEyeOffsetY", externalEyeOffsetY);
    get("externalEyeGainX", externalEyeGainX);
    get("externalEyeGainY", externalEyeGainY);
    if (const auto arr = j.find("oscEyeSources"); arr != j.end() && arr->is_array()) {
        oscEyeSources.clear();
        // Read integers via int64/uint64: get<int>() on a > INT_MAX number wraps silently.
        const auto asI64 = [](const json& v) {
            if (v.is_number_unsigned()) {
                const uint64_t u = v.get<uint64_t>();
                return u > uint64_t(std::numeric_limits<int64_t>::max()) ? std::numeric_limits<int64_t>::max()
                                                                         : static_cast<int64_t>(u);
            }
            return v.get<int64_t>();
        };
        for (const auto& d : *arr) {
            if (!d.is_object()) continue;
            OscEyeSource src;
            std::string kind;
            if (const auto f = d.find("kind"); f != d.end() && f->is_string()) kind = f->get<std::string>();
            if (kind != "subscribe" && kind != "listen") kind = "subscribe";
            src.kind = kind;
            std::string address;
            if (const auto f = d.find("address"); f != d.end() && f->is_string()) address = f->get<std::string>();
            // Trim outer whitespace and cap the length. A garbled or IPv6 address is refused
            // (entry dropped + logged), never silently rewritten to 127.0.0.1: a persisted
            // file must visibly disagree with a hand edit instead of lying about the bind.
            if (const auto b = address.find_first_not_of(" \t\r\n\v\f"); b != std::string::npos)
                address.erase(0, b);
            if (const auto e = address.find_last_not_of(" \t\r\n\v\f"); e != std::string::npos)
                address.erase(e + 1);
            const bool shapeOk = !address.empty() && address.size() <= 64 &&
                                 std::none_of(address.begin(), address.end(),
                                              [](unsigned char c) { return c < 0x21 || c > 0x7E; });
            if (!shapeOk) {
                RC_LOGW("settings: dropped oscEyeSources entry with an invalid address (empty, >64 chars, or control/non-ASCII)");
                continue;
            }
            if (src.kind == "subscribe") {
                // Subscribe is loopback-only by design; a remote peer host is refused, not rewritten.
                if (address != "127.0.0.1") {
                    RC_LOGW("settings: dropped Subscribe oscEyeSources entry for non-loopback address %s", address.c_str());
                    continue;
                }
            } else if (address.find(':') != std::string::npos) {
                RC_LOGW("settings: dropped Listen oscEyeSources entry for IPv6 address %s (IPv4 literal only)", address.c_str());
                continue;
            }
            src.address = address;
            int port = 9945;
            if (const auto f = d.find("port"); f != d.end() && f->is_number_integer())
                port = static_cast<int>(std::clamp<int64_t>(asI64(*f), 1, 65535));
            src.port = static_cast<uint16_t>(std::clamp(port, 1, 65535));
            if (const auto f = d.find("priority"); f != d.end() && f->is_number_integer())
                src.priority = static_cast<int>(std::clamp<int64_t>(asI64(*f), -1000, 1000));
            if (const auto f = d.find("enabled"); f != d.end() && f->is_boolean())
                src.enabled = f->get<bool>();
            oscEyeSources.push_back(std::move(src));
            if (oscEyeSources.size() >= 8) break;  // sane cap: a hand-edited file can't blow up the worker
        }
    }
    get("foveaSize", foveaSize);
    get("foveaPeriphery", foveaPeriphery);
    get("controllerMode", controllerMode);
    if (controllerMode != "native" && controllerMode != "touch") controllerMode = "native";
    get("cloudUrl", cloudUrl);
    get("screenshotDir", screenshotDir);
    get("allowRemote", allowRemote);
    get("cloudRefreshTokenProtected", cloudRefreshTokenProtected);
    get("cloudUserName", cloudUserName);
    get("cloudEmail", cloudEmail);
    if (const auto owners = j.find("syncedSettingOwners"); owners != j.end() && owners->is_object()) {
        for (auto it = owners->begin(); it != owners->end(); ++it) {
            if (!it.value().is_string()) continue;
            const std::string owner = it.value().get<std::string>();
            if (owner != "pc" && owner != "headset") continue;
            if (std::find(std::begin(kSessionSyncedKeys), std::end(kSessionSyncedKeys), it.key()) ==
                std::end(kSessionSyncedKeys))
                continue;
            syncedSettingOwners[it.key()] = owner;
        }
    }
    if (const auto revisions = j.find("syncedSettingRevisions"); revisions != j.end() && revisions->is_object()) {
        for (auto it = revisions->begin(); it != revisions->end(); ++it) {
            if (std::find(std::begin(kSessionSyncedKeys), std::end(kSessionSyncedKeys), it.key()) ==
                std::end(kSessionSyncedKeys))
                continue;
            uint64_t value = 0;
            if (it->is_number_unsigned()) value = it->get<uint64_t>();
            else if (it->is_number_integer()) {
                const auto signedValue = it->get<int64_t>();
                if (signedValue < 0) continue;
                value = uint64_t(signedValue);
            } else {
                continue;
            }
            if (value > 0 && value < UINT64_MAX) syncedSettingRevisions[it.key()] = value;
        }
    }
    MigrateSyncedSettingOwners(*this);
    MigrateSyncedSettingRevisions(*this);
    // A86b: the autoTune schema migration is gone with the persisted key. There is
    // no file state to migrate any more - the tuner is always on, and the only way
    // to force a rung is a process-lifetime environment variable (see app.cpp).
    if (const auto it = j.find("trustedDevices"); it != j.end() && it->is_array()) {
        trustedDevices.clear();
        for (const auto& d : *it) {
            if (!d.is_object()) continue;
            TrustedDevice td{};
            td.firstSeen = 0;
            td.lastSeen = 0;
            auto getStr = [&](const char* key, std::string& out) {
                if (const auto f = d.find(key); f != d.end() && f->is_string()) {
                    try {
                        out = f->get<std::string>();
                    } catch (...) {
                    }
                }
            };
            auto getI64 = [&](const char* key, int64_t& out) {
                if (const auto f = d.find(key); f != d.end() && f->is_number_integer()) {
                    try {
                        out = f->get<int64_t>();
                    } catch (...) {
                    }
                }
            };
            getStr("id", td.id);
            getStr("name", td.name);
            getStr("model", td.model);
            getI64("firstSeen", td.firstSeen);
            getI64("lastSeen", td.lastSeen);
            getStr("publicKey", td.publicKey);
            if (!td.id.empty()) trustedDevices.push_back(std::move(td));
        }
    }
    // Clamp to sane ranges (rc::bounds; the headset enforces the same window).
    auto finiteFloat = [](float& v, float lo, float hi, float defVal) {
        if (!std::isfinite(v)) v = defVal;
        v = std::clamp(v, lo, hi);
    };
    // The one General key with a window. util_log_filter.h clamps again on the way into
    // the sink, so a hand-edited settings.json cannot select a threshold nobody defined.
    logLevel = std::clamp(logLevel, 0, 2);
    vrBitrateMbps = std::clamp(vrBitrateMbps, rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
    desktopBitrateMbps = std::clamp(desktopBitrateMbps, rc::bounds::kDesktopBitrateMin, rc::bounds::kDesktopBitrateMax);
    desktopMaxHeight = desktopMaxHeight > 0 ? std::clamp(desktopMaxHeight, 480, 4320) : 0;
    desktopFps = desktopFps > 0 ? std::clamp(desktopFps, 15, 240) : 0;
    fecPercent = std::clamp(fecPercent, 0, 25);
    externalEyeOscPort = std::clamp(externalEyeOscPort, 1024, 65535);
    finiteFloat(externalEyeOffsetX, -20.0f, 20.0f, 0.0f);
    finiteFloat(externalEyeOffsetY, -20.0f, 20.0f, 0.0f);
    finiteFloat(externalEyeGainX, 0.2f, 3.0f, 1.0f);
    finiteFloat(externalEyeGainY, 0.2f, 3.0f, 1.0f);
    if (!std::isfinite(foveaSize)) foveaSize = 0.0f;
    if (!std::isfinite(foveaPeriphery)) foveaPeriphery = 0.0f;
    if (foveaSize > 1.0f) foveaSize /= 100.0f;
    if (foveaPeriphery > 1.0f) foveaPeriphery /= 100.0f;
    if (foveaSize > 0.01f)
        foveaSize = std::clamp(foveaSize, rc::bounds::kFoveaSizeMin, rc::bounds::kFoveaSizeMax);
    else
        foveaSize = 0.0f;
    if (foveaPeriphery > 0.01f)
        foveaPeriphery = std::clamp(foveaPeriphery, rc::bounds::kFoveaPeripheryMin, rc::bounds::kFoveaPeripheryMax);
    else
        foveaPeriphery = 0.0f;
    micNoiseSuppression = std::clamp(micNoiseSuppression, 0, 2);
    finiteFloat(micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax,
                rc::bounds::kMicNoiseStrengthDefault);
    finiteFloat(micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax, 1.0f);
    streamProfile = std::clamp(streamProfile, 0, 2);
    // 0 = follow the profile; otherwise clamp to the supported range.
    encodeScalePct = encodeScalePct > 0 ? std::clamp(encodeScalePct, 50, 100) : 0;
    if (codec != "auto" && codec != "h264" && codec != "hevc" && codec != "av1") codec = "auto";
    if (openxrRuntime != "rincast" && openxrRuntime != "steamvr") openxrRuntime = "steamvr";
    if (audioDevices != "auto" && audioDevices != "rincast" && audioDevices != "steam" && audioDevices != "system")
        audioDevices = "auto";
    if (playspaceModifier != "ctrl+alt" && playspaceModifier != "ctrl+shift" && playspaceModifier != "alt+shift")
        playspaceModifier = "ctrl+alt";
    finiteFloat(playspaceMoveSpeed, 0.1f, 10.0f, 1.5f);
    finiteFloat(playspaceTurnSpeed, 15.0f, 360.0f, 90.0f);
    // Self-contained inside FromJson so the standalone test-setting-sync harness compiles it cleanly:
    // enforce https:// on non-local cloud URLs while allowing loopback / RFC1918 LAN dev servers.
    auto isLocalCloudUrl = [](const std::string& url) {
        const size_t scheme = url.find("://");
        if (scheme == std::string::npos) return false;
        const size_t hostStart = scheme + 3;
        const size_t delim = url.find_first_of("/?#\\", hostStart);
        std::string host = delim == std::string::npos ? url.substr(hostStart) : url.substr(hostStart, delim - hostStart);
        if (host.empty() || host.find('@') != std::string::npos) return false;
        if (host.front() == '[') {
            const size_t rb = host.find(']');
            if (rb == std::string::npos) return false;
            if (rb + 1 < host.size()) {
                if (host[rb + 1] != ':' || rb + 2 == host.size()) return false;
                for (size_t i = rb + 2; i < host.size(); ++i) {
                    if (host[i] < '0' || host[i] > '9') return false;
                }
            }
            host = host.substr(1, rb - 1);
        } else if (const size_t colon = host.rfind(':'); colon != std::string::npos) {
            if (colon + 1 == host.size()) return false;
            for (size_t i = colon + 1; i < host.size(); ++i) {
                if (host[i] < '0' || host[i] > '9') return false;
            }
            host = host.substr(0, colon);
        }
        for (char& c : host) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        if (host == "localhost" || host == "127.0.0.1" || host == "::1" ||
            (host.size() > 6 && host.rfind(".local") == host.size() - 6)) {
            return true;
        }
        int octets[4]{};
        int parts = 0;
        size_t pos = 0;
        while (parts < 4 && pos < host.size()) {
            const size_t octetStart = pos;
            int val = 0;
            size_t digits = 0;
            while (pos < host.size() && host[pos] >= '0' && host[pos] <= '9') {
                val = val * 10 + (host[pos] - '0');
                if (val > 255) return false;
                ++pos;
                ++digits;
            }
            if (digits == 0) break;
            if (digits > 1 && host[octetStart] == '0') return false;
            octets[parts++] = val;
            if (pos < host.size()) {
                if (host[pos] != '.' || parts == 4) {
                    parts = -1;
                    break;
                }
                ++pos;
            }
        }
        if (parts == 4 && pos == host.size()) {
            if (octets[0] == 10 || octets[0] == 127) return true;
            if (octets[0] == 192 && octets[1] == 168) return true;
            if (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) return true;
        }
        return false;
    };
    while (!cloudUrl.empty() && (cloudUrl.back() == '/' || cloudUrl.back() == ' ' || cloudUrl.back() == '\t'))
        cloudUrl.pop_back();
    while (!cloudUrl.empty() && (cloudUrl.front() == ' ' || cloudUrl.front() == '\t')) cloudUrl.erase(cloudUrl.begin());
    bool badChars = cloudUrl.empty();
    for (unsigned char c : cloudUrl) {
        if (c < 0x20 || c == 0x7F) badChars = true;
    }
    if (badChars) {
        cloudUrl = "https://rincast.com";
    } else {
        std::string lowUrl = cloudUrl;
        for (char& c : lowUrl) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        if (lowUrl.rfind("https" "://", 0) == 0) {
            // already https
        } else if (lowUrl.rfind("http" "://", 0) == 0) {
            if (!isLocalCloudUrl(cloudUrl)) cloudUrl = "https" "://" + cloudUrl.substr(7);
        } else {
            cloudUrl = "https://rincast.com";
        }
    }
    // An empty folder used to mean "the default" quietly. Say the default instead, so
    // what the UI shows and where screenshots land can never disagree.
    if (screenshotDir.empty()) screenshotDir = DefaultScreenshotDir();
}

void MarkPcOwnedSyncedSettings(Settings& settings, const json& changed) {
    for (const char* key : kSessionSyncedKeys) {
        const std::string uiKey = std::string(key) == "gazeFoveation" ? "foveatedEncoding" : key;
        if (changed.contains(uiKey) || changed.contains(key)) {
            settings.syncedSettingOwners[key] = "pc";
            settings.syncedSettingRevisions[key] = settings.syncedSettingsRevision;
        }
    }
}

SettingsStore& SettingsStore::Get() {
    static SettingsStore store;
    return store;
}

// Feature switches & streaming parameters safe to log (no tokens, emails, or device
// lists). Note: audioDevices is the audio *routing* switch (auto|rincast|steam|system),
// not a device list - it stays in the log on purpose, it is the key hint when audio
// routing misbehaves.
json PcSettingsForLog(const Settings& s) {
    json j = s.ToJson(true);
    for (const char* omit :
         {"trustedDevices", "serverId", "pcName", "cloudUserName", "cloudEmail", "cloudUrl", "settingsSchema"})
        j.erase(omit);
    return j;
}

json SettingChanges(const json& before, const json& after) {
    json changes = json::array();
    for (auto it = after.begin(); it != after.end(); ++it) {
        const auto prev = before.find(it.key());
        if (prev == before.end() || *prev != it.value())
            changes.push_back({{"key", it.key()},
                               {"old", prev == before.end() ? json("<unset>") : *prev},
                               {"new", it.value()}});
    }
    return changes;
}

namespace {

void LogPcSettingsDiff(const json& before, const json& after) {
    for (const auto& change : SettingChanges(before, after))
        RC_LOGI("PC setting changed: %s = %s -> %s", change["key"].get<std::string>().c_str(),
                change["old"].dump(-1, ' ', false, json::error_handler_t::replace).c_str(),
                change["new"].dump(-1, ' ', false, json::error_handler_t::replace).c_str());
}

}  // namespace

void SettingsStore::Load(bool emitLog) {
    std::lock_guard lock(m_mutex);
    std::vector<uint8_t> bytes;
    json persisted = json::object();
    const auto settingsPath = DataDir() / L"settings.json";
    bool readFailedExisting = false;
    if (ReadFileBytes(settingsPath, bytes)) {
        try {
            persisted = json::parse(bytes.begin(), bytes.end());
        } catch (const std::exception& e) {
            RC_LOGW("settings.json is corrupt (%s), using defaults", e.what());
            readFailedExisting = true;
        }
    } else {
        std::error_code ec;
        readFailedExisting = std::filesystem::exists(settingsPath, ec) || bool(ec);
        if (readFailedExisting) RC_LOGW("settings.json could not be read; using defaults without overwriting");
    }
    bool ownersIncomplete = false;
    bool revisionsIncomplete = false;
    bool globalRevisionIncomplete = false;
    if (!persisted.is_object()) {
        persisted = json::object();
        globalRevisionIncomplete = true;
        readFailedExisting = true;
    }
    const json owners = persisted.value("syncedSettingOwners", json::object());
    const json revisions = persisted.value("syncedSettingRevisions", json::object());
    auto readRevision = [](const json& value, uint64_t& revision) {
        if (value.is_number_unsigned()) {
            revision = value.get<uint64_t>();
        } else if (value.is_number_integer()) {
            const auto parsed = value.get<int64_t>();
            if (parsed < 0) return false;
            revision = uint64_t(parsed);
        } else {
            return false;
        }
        return revision > 0 && revision < UINT64_MAX;
    };
    uint64_t maximumRevision = 0;
    if (revisions.is_object()) {
        for (const char* key : kSessionSyncedKeys) {
            const auto revision = revisions.find(key);
            uint64_t parsed = 0;
            if (revision != revisions.end() && readRevision(*revision, parsed))
                maximumRevision = std::max(maximumRevision, parsed);
        }
    }
    uint64_t globalRevision = 0;
    bool validGlobalRevision = false;
    if (persisted.is_object()) {
        const auto revision = persisted.find("syncedSettingsRevision");
        validGlobalRevision = revision != persisted.end() && readRevision(*revision, globalRevision) && globalRevision > 0;
    }
    if (!validGlobalRevision || maximumRevision > globalRevision) {
        globalRevision = validGlobalRevision ? std::max(globalRevision, maximumRevision)
                                            : std::max(uint64_t(SyncedSettingsRevisionEpoch()), maximumRevision);
        persisted["syncedSettingsRevision"] = globalRevision;
        globalRevisionIncomplete = true;
    }
    try {
        m_settings.FromJson(persisted);
    } catch (const std::exception& e) {
        RC_LOGW("settings.json is corrupt (%s), using defaults", e.what());
        m_settings = Settings{};
        readFailedExisting = true;
    }
    for (const char* key : kSessionSyncedKeys) {
        const auto owner = owners.find(key);
        if (!owners.is_object() || owner == owners.end() || !owner->is_string() ||
            (owner->get<std::string>() != "pc" && owner->get<std::string>() != "headset")) {
            ownersIncomplete = true;
            continue;
        }
        if (owner->get<std::string>() != "pc") continue;
        const auto revision = revisions.find(key);
        uint64_t parsed = 0;
        const bool validRevision = revisions.is_object() && revision != revisions.end() && readRevision(*revision, parsed);
        revisionsIncomplete = revisionsIncomplete || !validRevision;
    }
    MigrateSyncedSettingOwners(m_settings);
    MigrateSyncedSettingRevisions(m_settings);
    for (const auto& entry : m_settings.syncedSettingRevisions) {
        if (entry.second <= m_settings.syncedSettingsRevision) continue;
        m_settings.syncedSettingsRevision = entry.second;
        globalRevisionIncomplete = true;
    }
    bool dirty = ownersIncomplete || revisionsIncomplete || globalRevisionIncomplete;
    if (m_settings.serverId.empty()) {
        uint8_t id[12];
        rc::RandomBytes(id, sizeof(id));
        m_settings.serverId = rc::HexEncode(id, sizeof(id));
        dirty = true;
    }
    if (m_settings.pcName.empty()) {
        m_settings.pcName = ComputerName();
        dirty = true;
    }
    if (dirty && !readFailedExisting && !SaveLocked())
        RC_LOGW("PC settings load-time repairs could not be saved; retrying on the next settings update");
    if (emitLog) RC_LOGI("PC settings loaded: %s", PcSettingsForLog(m_settings).dump(-1, ' ', false, json::error_handler_t::replace).c_str());
}

Settings SettingsStore::Snapshot() const {
    std::lock_guard lock(m_mutex);
    return m_settings;
}

bool SettingsStore::Update(const std::function<void(Settings&)>& mutate) {
    std::lock_guard lock(m_mutex);
    Settings before = m_settings;
    try {
        mutate(m_settings);
    } catch (...) {
        m_settings = std::move(before);
        throw;
    }
    if (!SaveLocked()) {
        RC_LOGW("Failed to save settings; rolled back in-memory changes");
        m_settings = std::move(before);
        return false;
    }
    const json after = PcSettingsForLog(m_settings);
    LogPcSettingsDiff(PcSettingsForLog(before), after);
    return true;
}

bool SettingsStore::SaveLocked() {
    try {
        return WriteFileAtomic(DataDir() / L"settings.json",
                               m_settings.ToJson(false).dump(2, ' ', false, json::error_handler_t::replace));
    } catch (const std::exception& e) {
        RC_LOGW("Failed to serialize settings (%s)", e.what());
        return false;
    }
}

}  // namespace rcs
