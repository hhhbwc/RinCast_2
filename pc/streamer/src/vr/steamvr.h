// SteamVR / Steam / OpenXR runtime integration helpers.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "../util.h"

namespace rcs::steamvr {

// Extracts and unescapes quoted "path" values from Steam's libraryfolders.vdf text.
// Avoids std::regex backtracking overhead and handles malformed or truncated VDF quotes safely.
// Called by SteamLibraries() in steamvr.cpp and unit-tested by rincast-streamer-tests.
inline std::vector<std::string> ParseSteamLibraryVdfPaths(const std::string& vdfText) {
    std::vector<std::string> out;
    static const std::string kKey = "\"path\"";
    for (size_t pos = vdfText.find(kKey); pos != std::string::npos; pos = vdfText.find(kKey, pos + kKey.size())) {
        size_t i = pos + kKey.size();
        while (i < vdfText.size() && (vdfText[i] == ' ' || vdfText[i] == '\t')) ++i;
        if (i >= vdfText.size() || vdfText[i] != '"') continue;
        ++i;
        std::string val;
        bool closed = false;
        while (i < vdfText.size()) {
            if (vdfText[i] == '\\' && i + 1 < vdfText.size() && (vdfText[i + 1] == '\\' || vdfText[i + 1] == '"')) {
                val += vdfText[i + 1];
                i += 2;
                continue;
            }
            if (vdfText[i] == '"') {
                closed = true;
                break;
            }
            if (vdfText[i] == '\r' || vdfText[i] == '\n') break;
            val += vdfText[i++];
        }
        if (closed && !val.empty()) out.push_back(std::move(val));
    }
    return out;
}

// Extracts all non-empty string entries from openvrpaths.vrpath's "external_drivers" array.
// Prevents a single malformed non-string entry from throwing and skipping valid drivers later in the list.
// Called by IsDriverRegistered() in steamvr.cpp and unit-tested by rincast-streamer-tests.
inline std::vector<std::string> ExtractExternalDriverPaths(const json& openvrPaths) {
    std::vector<std::string> out;
    if (!openvrPaths.is_object()) return out;
    const auto it = openvrPaths.find("external_drivers");
    if (it == openvrPaths.end() || !it->is_array()) return out;
    for (const auto& entry : *it) {
        if (entry.is_string()) {
            const std::string s = entry.get<std::string>();
            if (!s.empty()) out.push_back(s);
        }
    }
    return out;
}

std::optional<std::filesystem::path> SteamPath();
std::vector<std::filesystem::path> SteamLibraries();
std::optional<std::filesystem::path> SteamVrPath();

bool IsRunning();
// The compositor process (vrcompositor.exe) SteamVR renders through. vrserver/vrmonitor can
// stay up after SteamVR's own watchdog kills the compositor; a missing compositor means no
// frames will come even though IsRunning() still reports true.
bool IsCompositorRunning();
// Starts SteamVR with this streamer's driver: first among the RinCast copies registered, and
// named in SteamVR's settings ("forcedDriver") until SteamVR closes again.
void Launch();
// Puts SteamVR's own driver choice back if a forced one was left behind; call once at start.
void WatchForcedDriver();
void StopForcedDriverWatch();
void Shutdown();
void Restart();

// Directory containing driver.vrdrivermanifest (installed next to the streamer).
std::filesystem::path DriverDirectory();
bool IsDriverRegistered();
bool RegisterDriver();

}  // namespace rcs::steamvr

namespace rcs::openxr {

std::filesystem::path RinCastManifest();
std::optional<std::filesystem::path> SteamVrManifest();
std::wstring ActiveRuntime();
bool IsRinCastAvailable();  // public builds don't include RinCast XR
bool IsRinCastActive();
bool IsSteamVrActive();
// Requires elevation (UAC prompt). target: "rincast" | "steamvr"
bool SetActiveRuntime(const std::string& target);

}  // namespace rcs::openxr
