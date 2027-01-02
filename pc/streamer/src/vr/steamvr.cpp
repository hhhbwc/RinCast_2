#include "steamvr.h"

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>

#include "../settings.h"
#include "../util.h"
#include "rc/platform.h"

namespace rcs::steamvr {

namespace fs = std::filesystem;

std::optional<fs::path> SteamPath() {
    std::error_code ec;
    if (auto p = RegReadString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath")) {
        fs::path path(*p);
        if (fs::exists(path, ec)) return path.make_preferred();
    }
    if (auto p = RegReadString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath")) {
        if (fs::exists(*p, ec)) return fs::path(*p);
    }
    return std::nullopt;
}

std::vector<fs::path> SteamLibraries() {
    std::vector<fs::path> libs;
    auto steam = SteamPath();
    if (!steam) return libs;
    libs.push_back(*steam);
    std::ifstream f(*steam / "steamapps" / "libraryfolders.vdf");
    if (!f) return libs;
    std::stringstream ss;
    ss << f.rdbuf();
    for (const std::string& unescaped : ParseSteamLibraryVdfPaths(ss.str())) {
        fs::path lib = fs::path(Widen(unescaped));
        std::error_code ec;
        bool dup = false;
        for (const auto& l : libs) {
            if (fs::equivalent(l, lib, ec)) dup = true;
        }
        if (!dup && fs::exists(lib, ec)) libs.push_back(lib);
    }
    return libs;
}

std::optional<fs::path> SteamVrPath() {
    for (const auto& lib : SteamLibraries()) {
        std::error_code ec;
        const auto p = lib / "steamapps" / "common" / "SteamVR";
        if (fs::exists(p / "bin" / "win64" / "vrserver.exe", ec)) return p;
    }
    return std::nullopt;
}

bool IsRunning() { return IsProcessRunning(L"vrserver.exe") || IsProcessRunning(L"vrmonitor.exe"); }
bool IsCompositorRunning() { return IsProcessRunning(L"vrcompositor.exe"); }

static fs::path OpenVrPathsFile();
static bool ReadJsonFile(const fs::path& path, json& out);
static bool RegisterDriverLocked();
static void ForceRinCastDriver();
static void StartForcedDriverWatch();
static std::mutex g_forceMutex;  // openvrpaths.vrpath, steamvr.vrsettings, and the forced-driver note
static std::atomic<int64_t> g_launchNs{0};

void Launch() {
    g_launchNs = rc::NowNs();
    // Register the resource-only driver (native controller models) before SteamVR scans
    // resource roots; same setting as the driver registration below.
    if (SettingsStore::Get().Snapshot().autoRegisterSteamVrDriver) RegisterDriver();
    ForceRinCastDriver();
    ShellExecuteW(nullptr, L"open", L"steam://rungameid/250820", nullptr, nullptr, SW_SHOWNORMAL);
}

void Shutdown() {
    static const wchar_t* procs[] = {L"vrmonitor.exe", L"vrcompositor.exe", L"vrdashboard.exe",
                                     L"vrwebhelper.exe", L"vrstartup.exe", L"vrserver.exe"};
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        for (auto* name : procs) {
            if (_wcsicmp(pe.szExeFile, name) == 0) {
                if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID)) {
                    TerminateProcess(h, 0);
                    CloseHandle(h);
                }
            }
        }
    }
    CloseHandle(snap);
}

void Restart() {
    g_launchNs = rc::NowNs();
    Shutdown();
    for (int i = 0; i < 50 && IsRunning(); i++) Sleep(100);
    Sleep(500);
    Launch();
}

fs::path DriverDirectory() {
    std::error_code ec;
    // Installed layout: <install>\RinCast Streamer.exe and <install>\steamvr\rincast\driver.vrdrivermanifest
    const fs::path installed = ExeDir() / "driver" / "rincast";
    if (fs::exists(installed / "driver.vrdrivermanifest", ec)) return installed;
    // Development build layout.
    const fs::path dev = ExeDir() / ".." / "driver" / "rincast";
    if (fs::exists(dev / "driver.vrdrivermanifest", ec)) {
        const fs::path canonical = fs::weakly_canonical(dev, ec);
        return ec ? dev : canonical;
    }
    return installed;
}

static fs::path OpenVrPathsFile() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return fs::path(buf) / "openvr" / "openvrpaths.vrpath";
}

static bool IsDriverPathRegistered(const fs::path& wanted) {
    const fs::path pathsFile = OpenVrPathsFile();
    if (pathsFile.empty()) return false;
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(pathsFile, bytes)) return false;
    try {
        const json j = json::parse(bytes.begin(), bytes.end());
        for (const std::string& d : ExtractExternalDriverPaths(j)) {
            std::error_code ec;
            if (fs::equivalent(fs::path(Widen(d)), wanted, ec)) return true;
        }
    } catch (...) {
    }
    return false;
}

bool IsDriverRegistered() { return IsDriverPathRegistered(DriverDirectory()); }

// Adds `dir` to openvrpaths.vrpath's external_drivers. Caller holds g_forceMutex.
static bool RegisterDriverPathLocked(const fs::path& dir) {
    if (IsDriverPathRegistered(dir)) return true;
    std::error_code ec;
    if (!fs::exists(dir / "driver.vrdrivermanifest", ec)) {
        RC_LOGW("SteamVR driver not found at %s", Narrow(dir.wstring()).c_str());
        return false;
    }
    // Preferred: vrpathreg, which also handles SteamVR's own bookkeeping.
    if (auto svr = SteamVrPath()) {
        const fs::path vrpathreg = *svr / "bin" / "win64" / "vrpathreg.exe";
        if (fs::exists(vrpathreg, ec)) {
            RunHidden(L"\"" + vrpathreg.wstring() + L"\" adddriver \"" + dir.wstring() + L"\"");
            if (IsDriverPathRegistered(dir)) return true;
        }
    }
    // Fallback: edit openvrpaths.vrpath directly.
    const fs::path pathsFile = OpenVrPathsFile();
    if (pathsFile.empty()) return false;
    json j = json::object();
    // A file that exists but cannot be parsed is not an empty one: replacing it with an
    // external_drivers-only object would drop SteamVR's runtime, config and log paths.
    if (fs::exists(pathsFile, ec) && !ReadJsonFile(pathsFile, j)) {
        RC_LOGW("openvrpaths.vrpath at %s could not be parsed; not rewriting it",
                Narrow(pathsFile.wstring()).c_str());
        return false;
    }
    if (ec) return false;
    auto drivers = j.contains("external_drivers") && j["external_drivers"].is_array() ? j["external_drivers"] : json::array();
    drivers.push_back(Narrow(dir.wstring()));
    j["external_drivers"] = drivers;
    fs::create_directories(pathsFile.parent_path(), ec);
    return WriteFileAtomic(pathsFile, j.dump(1, '\t'));
}

static bool RegisterDriverLocked() { return RegisterDriverPathLocked(DriverDirectory()); }

// The native controller models (PICO) are a resource-only SteamVR driver of their own: SteamVR
// only loads them once this manifest is registered next to our real driver.
static bool RegisterNativeControllerResources() {
    const auto root = DataDir() / L"native-controller-resources";
    std::error_code error;
    fs::create_directories(root / L"resources" / L"rendermodels", error);
    if (error || !WriteFileAtomic(root / L"driver.vrdrivermanifest", json{{"name", "rincast_native"},
                                                                          {"directory", ""},
                                                                          {"resourceOnly", true},
                                                                          {"alwaysActivate", true},
                                                                          {"hmd_presence", json::array()}}
                                                                         .dump(2)))
        return false;
    return RegisterDriverPathLocked(root);
}

bool RegisterDriver() {
    std::lock_guard lock(g_forceMutex);
    const bool resourcesRegistered = RegisterNativeControllerResources();
    if (!resourcesRegistered) RC_LOGW("Could not register native controller model resources");
    const bool driverRegistered = RegisterDriverLocked();
    if (!driverRegistered) RC_LOGW("Could not register RinCast SteamVR driver");
    return resourcesRegistered && driverRegistered;
}

// ---- Making sure SteamVR started by RinCast runs RinCast's driver ----
//
// SteamVR loads the first registered driver of each name and skips later ones, and picks
// whichever driver finds a headset first unless steamvr.vrsettings names one ("forcedDriver").
// With a second RinCast copy registered (an older install, a development build) or another
// streaming app's driver, it could load a driver that doesn't match this streamer, or none of
// ours. Before RinCast launches it: this streamer's driver goes first in the list, and the
// setting names it. The setting is put back once SteamVR has closed, so SteamVR started
// without RinCast picks its headset as before.

static fs::path ForcedNoteFile() { return DataDir() / L"steamvr-forced-driver.json"; }

static fs::path SteamVrSettingsFile() {
    const fs::path pathsFile = OpenVrPathsFile();
    std::vector<uint8_t> bytes;
    if (!pathsFile.empty() && ReadFileBytes(pathsFile, bytes)) {
        try {
            const json j = json::parse(bytes.begin(), bytes.end());
            if (j.is_object()) {
                const auto it = j.find("config");
                if (it != j.end() && it->is_array() && !it->empty() && (*it)[0].is_string()) {
                    const std::string cfg = (*it)[0].get<std::string>();
                    if (!cfg.empty()) return fs::path(Widen(cfg)) / "steamvr.vrsettings";
                }
            }
        } catch (...) {
        }
    }
    if (auto steam = SteamPath()) return *steam / "config" / "steamvr.vrsettings";
    return {};
}

static bool ReadJsonFile(const fs::path& path, json& out) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) return false;
    try {
        out = json::parse(bytes.begin(), bytes.end());
        return out.is_object();
    } catch (...) {
        return false;
    }
}

static std::string DriverName(const fs::path& dir) {
    json manifest;
    if (!ReadJsonFile(dir / "driver.vrdrivermanifest", manifest)) return {};
    // A malformed manifest (a non-string name) must not throw here: this runs on a
    // detached thread, where an exception would abort the streamer.
    const auto name = manifest.find("name");
    return name != manifest.end() && name->is_string() ? name->get<std::string>() : std::string();
}

// This streamer's driver first among the registered ones (registered if it isn't). Others stay
// registered: a duplicate after it is skipped by SteamVR, and their own streamer moves its copy
// first again when it launches SteamVR.
static void PutOurDriverFirst() {
    const fs::path ours = DriverDirectory();
    std::error_code ec;
    if (!fs::exists(ours / "driver.vrdrivermanifest", ec)) return;
    if (!IsDriverRegistered() && !RegisterDriverLocked()) return;
    const fs::path pathsFile = OpenVrPathsFile();
    if (pathsFile.empty()) return;
    json j;
    if (!ReadJsonFile(pathsFile, j)) return;
    auto driversIt = j.find("external_drivers");
    if (driversIt == j.end() || !driversIt->is_array()) return;
    auto drivers = *driversIt;
    json reordered = json::array();
    std::string ourEntry;
    int ourIndex = -1, firstRinCast = -1;
    for (size_t i = 0; i < drivers.size(); i++) {
        if (!drivers[i].is_string()) continue;
        const fs::path dir(Widen(drivers[i].get<std::string>()));
        std::error_code ec;
        if (fs::equivalent(dir, ours, ec)) {
            ourIndex = int(i);
            ourEntry = drivers[i].get<std::string>();
        } else if (firstRinCast < 0 && DriverName(dir) == "rincast") {
            firstRinCast = int(i);
        }
    }
    if (ourIndex < 0 || firstRinCast < 0 || ourIndex < firstRinCast) return;  // already the one loaded
    reordered.push_back(ourEntry);
    for (size_t i = 0; i < drivers.size(); i++)
        if (int(i) != ourIndex) reordered.push_back(drivers[i]);
    j["external_drivers"] = reordered;
    if (WriteFileAtomic(pathsFile, j.dump(1, '\t')))
        RC_LOGI("SteamVR: RinCast's driver at %s now comes before the other RinCast copy registered",
                Narrow(ours.wstring()).c_str());
}

static void ForceRinCastDriver() {
    StartForcedDriverWatch();
    if (IsRunning()) return;  // it keeps its settings in memory and would write them back
    std::lock_guard lock(g_forceMutex);
    if (SettingsStore::Get().Snapshot().autoRegisterSteamVrDriver) PutOurDriverFirst();
    if (!IsDriverRegistered()) return;  // forcing a driver it can't find leaves it without a headset
    const fs::path file = SteamVrSettingsFile();
    if (file.empty()) return;
    json settings = json::object();
    std::error_code ec;
    // Missing is fine (SteamVR never ran with settings changed); present but unreadable is
    // not: writing an object rebuilt from nothing would drop every setting the user has.
    if (fs::exists(file, ec) && !ReadJsonFile(file, settings)) {
        RC_LOGW("SteamVR settings at %s could not be parsed; leaving them untouched",
                Narrow(file.wstring()).c_str());
        return;
    }
    if (ec) return;
    json& steamvr = settings["steamvr"];
    if (!steamvr.is_object()) steamvr = json::object();
    // What to put back: noted only once, so a launch after one that wasn't cleaned up (the
    // streamer closed while SteamVR ran) doesn't take our own value for the user's.
    bool createdNote = false;
    if (!fs::exists(ForcedNoteFile(), ec)) {
        if (ec) return;
        const json previous = steamvr.contains("forcedDriver") ? steamvr["forcedDriver"] : json();
        if (!WriteFileAtomic(ForcedNoteFile(), json{{"previous", previous}}.dump())) return;
        createdNote = true;
    }
    steamvr["forcedDriver"] = "rincast";
    // A driver SteamVR blocked after a crash (safe mode) or that was turned off stays off.
    json& ours = settings["driver_rincast"];
    if (!ours.is_object()) ours = json::object();
    ours["enable"] = true;
    ours["blocked_by_safe_mode"] = false;
    fs::create_directories(file.parent_path(), ec);
    if (WriteFileAtomic(file, settings.dump(3))) {
        RC_LOGI("SteamVR: starting with RinCast's driver forced");
    } else if (createdNote) {
        fs::remove(ForcedNoteFile(), ec);
    }
}

static bool RestoreForcedDriver(int64_t quietNs) {
    std::lock_guard lock(g_forceMutex);
    // Launched again meanwhile: that launch needs it.
    if (IsRunning() || rc::NowNs() - g_launchNs.load() < quietNs) return false;
    json note;
    if (!ReadJsonFile(ForcedNoteFile(), note)) return false;
    const fs::path file = SteamVrSettingsFile();
    if (file.empty()) return false;  // settings path unavailable: keep the note to retry
    std::error_code ec;
    const bool exists = fs::exists(file, ec);
    if (ec) return false;  // couldn't stat settings file: keep the note to retry
    if (exists) {
        json settings;
        if (!ReadJsonFile(file, settings)) return false;  // temporarily unreadable/rewritten: keep the note to retry
        if (settings.contains("steamvr") && settings["steamvr"].is_object()) {
            json& steamvr = settings["steamvr"];
            // Changed since (in SteamVR's settings, by the user): theirs stays.
            const auto forced = steamvr.find("forcedDriver");
            if (forced != steamvr.end() && forced->is_string() && forced->get<std::string>() == "rincast") {
                const json previous = note.value("previous", json());
                if (previous.is_null()) steamvr.erase("forcedDriver");
                else steamvr["forcedDriver"] = previous;
                if (!WriteFileAtomic(file, settings.dump(3))) return false;  // the note stays: tried again
                RC_LOGI("SteamVR closed: its driver choice is back to what it was");
            }
        }
    }
    fs::remove(ForcedNoteFile(), ec);
    return true;
}

// One thread for the streamer's lifetime: once SteamVR started by RinCast has closed (or never
// came up), the forced driver is put back. Also cleans up after a streamer that closed while
// SteamVR ran.
static std::mutex g_watchMutex;
static std::condition_variable g_watchCv;
static bool g_watchStop = false;
static std::thread g_watchThread;

static void StartForcedDriverWatch() {
    std::lock_guard lock(g_watchMutex);
    if (g_watchThread.joinable()) return;
    g_watchStop = false;
    g_watchThread = std::thread([] {
        bool seenRunning = false;
        int64_t lastLaunchNs = 0;
        for (;;) {
            {
                std::unique_lock lock(g_watchMutex);
                if (g_watchCv.wait_for(lock, std::chrono::seconds(2), [] { return g_watchStop; })) break;
            }
            const int64_t launchNs = g_launchNs.load();
            if (launchNs != lastLaunchNs) {
                lastLaunchNs = launchNs;
                seenRunning = false;
            }
            std::error_code ec;
            if (!fs::exists(ForcedNoteFile(), ec)) {
                seenRunning = false;
                continue;
            }
            if (IsRunning()) {
                seenRunning = true;
                continue;
            }
            // Steam takes a while to start it; and a restart (Restart) closes it first.
            const int64_t quiet = seenRunning ? 20'000'000'000LL : 120'000'000'000LL;
            if (rc::NowNs() - g_launchNs.load() < quiet) continue;
            if (RestoreForcedDriver(quiet)) seenRunning = false;
        }
    });
}

void WatchForcedDriver() { StartForcedDriverWatch(); }

void StopForcedDriverWatch() {
    std::thread t;
    {
        std::lock_guard lock(g_watchMutex);
        g_watchStop = true;
        t.swap(g_watchThread);
    }
    g_watchCv.notify_all();
    if (t.joinable()) t.join();
}

}  // namespace rcs::steamvr

namespace rcs::openxr {

namespace fs = std::filesystem;
static const wchar_t* kKey = L"SOFTWARE\\Khronos\\OpenXR\\1";

fs::path RinCastManifest() {
    std::error_code ec;
    const fs::path installed = ExeDir() / "openxr" / "rincast-openxr.json";
    if (fs::exists(installed, ec)) return installed;
    const fs::path dev = ExeDir() / ".." / "openxr" / "rincast-openxr.json";
    const fs::path canonical = fs::weakly_canonical(dev, ec);
    return ec ? dev : canonical;
}

std::optional<fs::path> SteamVrManifest() {
    if (auto svr = steamvr::SteamVrPath()) {
        std::error_code ec;
        const auto p = *svr / "steamxr_win64.json";
        if (fs::exists(p, ec)) return p;
    }
    return std::nullopt;
}

std::wstring ActiveRuntime() { return RegReadString(HKEY_LOCAL_MACHINE, kKey, L"ActiveRuntime").value_or(L""); }

static bool SamePath(const std::wstring& a, const fs::path& b) {
    std::error_code ec;
    return !a.empty() && fs::equivalent(fs::path(a), b, ec);
}

bool IsRinCastAvailable() {
    std::error_code ec;
    return fs::exists(RinCastManifest(), ec);
}

bool IsRinCastActive() { return SamePath(ActiveRuntime(), RinCastManifest()); }

bool IsSteamVrActive() {
    auto m = SteamVrManifest();
    return m && SamePath(ActiveRuntime(), *m);
}

bool SetActiveRuntime(const std::string& target) {
    fs::path manifest;
    if (target == "rincast") {
        manifest = RinCastManifest();
        // Public builds don't include it. Pointing Windows at a missing manifest would
        // break OpenXR for every app.
        std::error_code ec;
        if (!fs::exists(manifest, ec)) return false;
    } else if (target == "steamvr") {
        auto m = SteamVrManifest();
        if (!m) return false;
        manifest = *m;
    } else {
        return false;
    }
    if (SamePath(ActiveRuntime(), manifest)) return true;
    wchar_t system[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(system, MAX_PATH);
    if (sysLen == 0 || sysLen >= MAX_PATH) return false;
    const std::wstring args = L"add \"HKLM\\SOFTWARE\\Khronos\\OpenXR\\1\" /v ActiveRuntime /t REG_SZ /d \"" +
                              manifest.wstring() + L"\" /f /reg:64";
    RunElevated(std::wstring(system) + L"\\reg.exe", args, true);
    return SamePath(ActiveRuntime(), manifest);
}

}  // namespace rcs::openxr
