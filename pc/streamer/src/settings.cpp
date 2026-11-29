#include "settings.h"

#include <algorithm>
#include <functional>
#include <iterator>

#include "rc/platform.h"
#include "rc/settings_bounds.h"

namespace rcs {

json Settings::ToJson(bool forUi) const {
    json devices = json::array();
    for (const auto& d : trustedDevices)
        devices.push_back({{"id", d.id}, {"name", d.name}, {"model", d.model}, {"firstSeen", d.firstSeen},
                           {"lastSeen", d.lastSeen}, {"publicKey", d.publicKey}});
    json j{
        {"serverId", serverId},
        {"pcName", pcName},
        {"startWithWindows", startWithWindows},
        {"startMinimized", startMinimized},
        {"preventSleep", preventSleep},
        {"requireApproval", requireApproval},
        {"desktopInput", desktopInput},
        {"recordLogs", recordLogs},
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
        {"foveaSize", foveaSize},
        {"foveaPeriphery", foveaPeriphery},
        {"cloudUrl", cloudUrl},
        {"allowRemote", allowRemote},
        {"cloudUserName", cloudUserName},
        {"cloudEmail", cloudEmail},
        // A84: the stamp every save carries, so FromJson can tell "this file was
        // written when autoTune still defaulted to off" from "the user chose it".
        // Written as the constant (not a field) so the UI's read-modify-write round
        // trip in app.cpp (merged = ToJson, patch, FromJson) always re-stamps.
        {"settingsSchema", kSettingsSchema},
        {"syncedSettingOwners", syncedSettingOwners},
    };
    if (!forUi) j["cloudRefreshTokenProtected"] = cloudRefreshTokenProtected;
    return j;
}

void Settings::FromJson(const json& j) {
    if (!j.is_object()) return;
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
    get("switchDefaultAudio", switchDefaultAudio);
    get("playOnPcToo", playOnPcToo);
    get("audioDevices", audioDevices);
    get("openxrRuntime", openxrRuntime);
    get("autoRegisterSteamVrDriver", autoRegisterSteamVrDriver);
    get("externalEyeOscPort", externalEyeOscPort);
    get("externalEyeInvertX", externalEyeInvertX);
    get("externalEyeInvertY", externalEyeInvertY);
    get("externalEyeOffsetX", externalEyeOffsetX);
    get("externalEyeOffsetY", externalEyeOffsetY);
    get("externalEyeGainX", externalEyeGainX);
    get("externalEyeGainY", externalEyeGainY);
    get("foveaSize", foveaSize);
    get("foveaPeriphery", foveaPeriphery);
    get("cloudUrl", cloudUrl);
    get("allowRemote", allowRemote);
    get("cloudRefreshTokenProtected", cloudRefreshTokenProtected);
    get("cloudUserName", cloudUserName);
    get("cloudEmail", cloudEmail);
    if (const auto owners = j.find("syncedSettingOwners"); owners != j.end() && owners->is_object()) {
        syncedSettingOwners.clear();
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
    vrBitrateMbps = std::clamp(vrBitrateMbps, rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
    desktopBitrateMbps = std::clamp(desktopBitrateMbps, rc::bounds::kDesktopBitrateMin, rc::bounds::kDesktopBitrateMax);
    fecPercent = std::clamp(fecPercent, 0, 25);
    externalEyeOscPort = std::clamp(externalEyeOscPort, 1024, 65535);
    externalEyeOffsetX = std::clamp(externalEyeOffsetX, -20.0f, 20.0f);
    externalEyeOffsetY = std::clamp(externalEyeOffsetY, -20.0f, 20.0f);
    externalEyeGainX = std::clamp(externalEyeGainX, 0.2f, 3.0f);
    externalEyeGainY = std::clamp(externalEyeGainY, 0.2f, 3.0f);
    if (foveaSize > 1.0f) foveaSize /= 100.0f;
    if (foveaPeriphery > 1.0f) foveaPeriphery /= 100.0f;
    if (foveaSize > 0.01f)
        foveaSize = std::clamp(foveaSize, rc::bounds::kFoveaSizeMin, rc::bounds::kFoveaSizeMax);
    if (foveaPeriphery > 0.01f)
        foveaPeriphery = std::clamp(foveaPeriphery, rc::bounds::kFoveaPeripheryMin, rc::bounds::kFoveaPeripheryMax);
    streamProfile = std::clamp(streamProfile, 0, 2);
    // 0 = follow the profile; otherwise clamp to the supported range.
    encodeScalePct = encodeScalePct > 0 ? std::clamp(encodeScalePct, 50, 100) : 0;
    if (codec != "auto" && codec != "h264" && codec != "hevc" && codec != "av1") codec = "auto";
    if (openxrRuntime != "rincast" && openxrRuntime != "steamvr") openxrRuntime = "steamvr";
    if (audioDevices != "auto" && audioDevices != "rincast" && audioDevices != "steam" && audioDevices != "system")
        audioDevices = "auto";
}

void MarkPcOwnedSyncedSettings(Settings& settings, const json& changed) {
    for (const char* key : kSessionSyncedKeys) {
        const std::string uiKey = std::string(key) == "gazeFoveation" ? "foveatedEncoding" : key;
        if (changed.contains(uiKey) || changed.contains(key)) settings.syncedSettingOwners[key] = "pc";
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
                change["old"].dump().c_str(), change["new"].dump().c_str());
}

}  // namespace

void SettingsStore::Load(bool emitLog) {
    std::lock_guard lock(m_mutex);
    std::vector<uint8_t> bytes;
    if (ReadFileBytes(DataDir() / L"settings.json", bytes)) {
        try {
            m_settings.FromJson(json::parse(bytes.begin(), bytes.end()));
        } catch (const std::exception& e) {
            RC_LOGW("settings.json is corrupt (%s), using defaults", e.what());
        }
    }
    bool dirty = false;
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
    if (dirty) SaveLocked();
    if (emitLog) RC_LOGI("PC settings loaded: %s", PcSettingsForLog(m_settings).dump().c_str());
}

Settings SettingsStore::Snapshot() const {
    std::lock_guard lock(m_mutex);
    return m_settings;
}

void SettingsStore::Update(const std::function<void(Settings&)>& mutate) {
    std::lock_guard lock(m_mutex);
    const json before = PcSettingsForLog(m_settings);
    mutate(m_settings);
    const json after = PcSettingsForLog(m_settings);
    SaveLocked();
    LogPcSettingsDiff(before, after);
}

void SettingsStore::SaveLocked() {
    if (!WriteFileAtomic(DataDir() / L"settings.json", m_settings.ToJson(false).dump(2)))
        RC_LOGW("Failed to save settings");
}

}  // namespace rcs
