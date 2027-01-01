// Lists installed PC VR games (Steam VR manifest) and launches them.
#pragma once

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "../util.h"

namespace rcs {

// Returns true when s is non-empty and contains only ASCII decimal digits '0'..'9'.
// Avoids signed-char UB in ::isdigit and blocks path traversal in Steam appId lookups.
// Called by LastPlayedTimes()/Scan() in game_library.cpp and unit-tested by rincast-streamer-tests.
inline bool IsAsciiDigits(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// Parses a non-negative 64-bit integer timestamp without throwing on overflow or malformed text.
// Prevents corrupt Steam localconfig.vdf entries from raising uncaught std::out_of_range in Scan().
// Called by LastPlayedTimes() in game_library.cpp and unit-tested by rincast-streamer-tests.
inline bool ParseSafeEpochSeconds(const std::string& s, int64_t& out) {
    if (!IsAsciiDigits(s)) return false;
    int64_t val = 0;
    const char* begin = s.data();
    const char* end = begin + s.size();
    const auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc{} || res.ptr != end || val < 0) return false;
    out = val;
    return true;
}

// Validates that a VR game launch URL uses the steam scheme and contains no control chars or whitespace.
// Prevents a tampered steamapps.vrmanifest from passing arbitrary files or commands to ShellExecuteW.
// Called by GameLibrary::Scan()/Launch() in game_library.cpp and unit-tested by rincast-streamer-tests.
inline bool IsSafeSteamLaunchUrl(const std::string& url) {
    static const std::string kPrefix = std::string("steam") + "://";
    if (url.size() <= kPrefix.size() || url.rfind(kPrefix, 0) != 0) return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '\\') return false;
    }
    return true;
}

struct Game {
    std::string id;        // "steam.app.620980"
    std::string name;
    std::string source;    // steam
    std::string launchUrl;
    std::filesystem::path image;  // header/capsule art, may be empty
    int64_t lastPlayed = 0;
};

class GameLibrary {
   public:
    std::vector<Game> Scan();
    bool Launch(const std::string& id);
    // JPEG/PNG bytes of the game's capsule art (empty if none).
    std::vector<uint8_t> Image(const std::string& id);

   private:
    mutable std::mutex m_mutex;
    std::vector<Game> m_cache;
};

}  // namespace rcs
