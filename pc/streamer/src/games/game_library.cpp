#include "game_library.h"

#include <shellapi.h>


#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>

#include "../vr/steamvr.h"
#include "rc/platform.h"

namespace rcs {

namespace fs = std::filesystem;

static bool IsRegularNonSymlinkFile(const fs::path& p) {
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    return !ec && fs::is_regular_file(st);
}

static bool IsNonSymlinkDirectory(const fs::path& p) {
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    return !ec && fs::is_directory(st);
}

static bool HasSafeJsonDepth(const std::vector<uint8_t>& bytes, size_t maxDepth) {
    size_t depth = 0;
    bool inString = false;
    bool escaped = false;
    for (uint8_t b : bytes) {
        if (inString) {
            if (escaped) {
                escaped = false;
            } else if (b == '\\') {
                escaped = true;
            } else if (b == '"') {
                inString = false;
            }
            continue;
        }
        if (b == '"') {
            inString = true;
        } else if (b == '{' || b == '[') {
            if (++depth > maxDepth) return false;
        } else if (b == '}' || b == ']') {
            if (depth > 0) --depth;
        }
    }
    return true;
}

static fs::path FindArt(const fs::path& steam, const std::string& appId) {
    if (appId.empty() || appId.size() > 16 || !IsAsciiDigits(appId)) return {};
    const fs::path appcache = steam / "appcache";
    const fs::path cache = appcache / "librarycache";
    if (!IsNonSymlinkDirectory(appcache) || !IsNonSymlinkDirectory(cache)) return {};
    std::error_code ec;
    // Classic layout: <appid>_library_600x900.jpg, newer: <appid>/library_600x900.jpg (possibly nested).
    for (const char* name : {"_library_600x900.jpg", "_header.jpg"}) {
        const fs::path p = cache / (appId + name);
        if (IsRegularNonSymlinkFile(p)) return p;
    }
    const fs::path dir = cache / appId;
    if (IsNonSymlinkDirectory(dir)) {
        fs::path header;
        size_t visited = 0;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
            if (++visited > 512) break;
            if (it.depth() >= 4) it.disable_recursion_pending();
            const fs::path fn = it->path().filename();
            if (fn == L"library_600x900.jpg" && IsRegularNonSymlinkFile(it->path())) return it->path();
            if (fn == L"header.jpg" && IsRegularNonSymlinkFile(it->path())) header = it->path();
        }
        if (!header.empty()) return header;
    }
    return {};
}

static std::map<std::string, int64_t> LastPlayedTimes(const fs::path& steam) {
    // userdata/<id>/config/localconfig.vdf contains "LastPlayed" per app.
    constexpr uintmax_t kMaxVdfBytes = 32ull * 1024ull * 1024ull;
    constexpr size_t kMaxBackscanBytes = 64ull * 1024ull;
    std::map<std::string, int64_t> out;
    const fs::path userdata = steam / "userdata";
    if (!IsNonSymlinkDirectory(userdata)) return out;
    std::error_code ec;
    fs::directory_iterator userIt(userdata, fs::directory_options::skip_permission_denied, ec);
    for (const fs::directory_iterator end; !ec && userIt != end; userIt.increment(ec)) {
        std::error_code fileEc;
        const auto userSt = fs::symlink_status(userIt->path(), fileEc);
        if (fileEc || !fs::is_directory(userSt)) continue;
        const fs::path configDir = userIt->path() / "config";
        if (!IsNonSymlinkDirectory(configDir)) continue;
        const fs::path vdfPath = configDir / "localconfig.vdf";
        if (!IsRegularNonSymlinkFile(vdfPath)) continue;
        const uintmax_t fileSize = fs::file_size(vdfPath, fileEc);
        if (fileEc || fileSize == 0 || fileSize > kMaxVdfBytes) continue;
        std::ifstream f(vdfPath, std::ios::binary);
        if (!f) continue;
        std::string text(static_cast<size_t>(fileSize), '\0');
        f.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<size_t>(f.gcount()));
        if (text.empty()) continue;
        // Hand-rolled scan (the file can be several MB; std::regex would be slow).
        static const std::string kKey = "\"LastPlayed\"";
        for (size_t pos = text.find(kKey); pos != std::string::npos; pos = text.find(kKey, pos + 1)) {
            size_t v = text.find('"', pos + kKey.size());
            if (v == std::string::npos) break;
            const size_t vEnd = text.find('"', v + 1);
            if (vEnd == std::string::npos) break;
            const std::string value = text.substr(v + 1, vEnd - v - 1);
            // Walk back to the '{' opening this block, skipping nested blocks.
            int depth = 0;
            size_t i = pos;
            const size_t minI = (pos > kMaxBackscanBytes) ? (pos - kMaxBackscanBytes) : 0;
            bool foundBrace = false;
            while (i > minI) {
                i--;
                if (text[i] == '}') depth++;
                if (text[i] == '{') {
                    if (depth == 0) {
                        foundBrace = true;
                        break;
                    }
                    depth--;
                }
            }
            if (!foundBrace) continue;
            size_t q2 = text.rfind('"', i);
            if (q2 == std::string::npos || q2 == 0) continue;
            size_t q1 = text.rfind('"', q2 - 1);
            if (q1 == std::string::npos) continue;
            const std::string appId = text.substr(q1 + 1, q2 - q1 - 1);
            int64_t ts = 0;
            if (!IsAsciiDigits(appId) || !ParseSafeEpochSeconds(value, ts)) continue;
            auto& slot = out[appId];
            slot = std::max(slot, ts);
        }
    }
    return out;
}

std::vector<Game> GameLibrary::Scan() {
    std::vector<Game> games;
    auto steam = steamvr::SteamPath();
    if (!steam) return games;
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(*steam / "config" / "steamapps.vrmanifest", bytes)) return games;
    if (!HasSafeJsonDepth(bytes, 32)) {
        RC_LOGW("steamapps.vrmanifest exceeds max JSON nesting depth");
        return games;
    }
    const auto lastPlayed = LastPlayedTimes(*steam);
    try {
        const json j = json::parse(bytes.begin(), bytes.end());
        if (!j.is_object() || !j.contains("applications") || !j["applications"].is_array()) return games;
        for (const auto& app : j["applications"]) {
            if (!app.is_object()) continue;
            const auto keyIt = app.find("app_key");
            if (keyIt == app.end() || !keyIt->is_string()) continue;
            const std::string key = keyIt->get<std::string>();
            if (key.rfind("steam.app.", 0) != 0) continue;
            const std::string appId = key.substr(10);
            if (!IsAsciiDigits(appId) || appId == "250820") continue;  // SteamVR itself
            Game g;
            g.id = key;
            g.source = "steam";
            const std::string defaultUrl = std::string("steam") + "://launch/" + appId + "/VR";
            const auto urlIt = app.find("url");
            const std::string rawUrl = (urlIt != app.end() && urlIt->is_string()) ? urlIt->get<std::string>() : "";
            g.launchUrl = IsSafeSteamLaunchUrl(rawUrl) ? rawUrl : defaultUrl;
            const auto stringsIt = app.find("strings");
            if (stringsIt != app.end() && stringsIt->is_object()) {
                const auto& strings = *stringsIt;
                if (auto en = strings.find("en_us"); en != strings.end() && en->is_object()) {
                    if (auto n = en->find("name"); n != en->end() && n->is_string()) g.name = n->get<std::string>();
                }
                if (g.name.empty()) {
                    for (auto it = strings.begin(); it != strings.end(); ++it) {
                        if (!it.value().is_object()) continue;
                        if (auto n = it.value().find("name"); n != it.value().end() && n->is_string() && !n->get<std::string>().empty()) {
                            g.name = n->get<std::string>();
                            break;
                        }
                    }
                }
            }
            if (g.name.empty()) continue;
            g.image = FindArt(*steam, appId);
            if (auto it = lastPlayed.find(appId); it != lastPlayed.end()) g.lastPlayed = it->second;
            games.push_back(std::move(g));
        }
    } catch (const std::exception& e) {
        RC_LOGW("steamapps.vrmanifest parse error: %s", e.what());
    }
    std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) {
        if (a.lastPlayed != b.lastPlayed) return a.lastPlayed > b.lastPlayed;
        return a.name < b.name;
    });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cache = games;
    }
    return games;
}

bool GameLibrary::Launch(const std::string& id) {
    if (IsRunningAsSystem()) {
        RC_LOGW("Refusing game launch (%s) under SYSTEM context", id.c_str());
        return false;
    }
    Game matched;
    bool found = false;
    bool needScan = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cache.empty()) {
            needScan = true;
        } else {
            for (const auto& g : m_cache) {
                if (g.id == id) {
                    matched = g;
                    found = true;
                    break;
                }
            }
        }
    }
    if (needScan) {
        const auto games = Scan();
        for (const auto& g : games) {
            if (g.id == id) {
                matched = g;
                found = true;
                break;
            }
        }
    }
    if (found) {
        if (!IsSafeSteamLaunchUrl(matched.launchUrl)) {
            RC_LOGW("Refusing unsafe game launch URL for %s", matched.id.c_str());
            return false;
        }
        RC_LOGI("Launching %s", matched.name.c_str());
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", Widen(matched.launchUrl).c_str(), nullptr,
                                                       nullptr, SW_SHOWNORMAL)) > 32;
    }
    return false;
}

std::vector<uint8_t> GameLibrary::Image(const std::string& id) {
    fs::path imagePath;
    bool needScan = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cache.empty()) {
            needScan = true;
        } else {
            for (const auto& g : m_cache) {
                if (g.id == id && !g.image.empty()) {
                    imagePath = g.image;
                    break;
                }
            }
        }
    }
    if (needScan) {
        const auto games = Scan();
        for (const auto& g : games) {
            if (g.id == id && !g.image.empty()) {
                imagePath = g.image;
                break;
            }
        }
    }
    std::vector<uint8_t> bytes;
    if (!imagePath.empty() && IsRegularNonSymlinkFile(imagePath)) ReadFileBytes(imagePath, bytes);
    return bytes;
}

}  // namespace rcs
