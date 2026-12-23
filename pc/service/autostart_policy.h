#pragma once

#include <cstddef>
#include <string_view>

namespace rc_ipc {

namespace detail {

inline bool IsJsonWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool IsJsonTokenDelimiter(char c) {
    return IsJsonWhitespace(c) || c == ',' || c == '}' || c == ']';
}

inline void SkipWhitespace(std::string_view text, size_t& i) {
    while (i < text.size() && IsJsonWhitespace(text[i])) ++i;
}

// Parses a JSON string starting at text[i] == '"'.
// On success, advances i past the closing '"' and outputs the raw unescaped slice
// (sufficient for ASCII keys like "startWithWindows"). Returns false if malformed.
inline bool ConsumeJsonString(std::string_view text, size_t& i, std::string_view& outRaw) {
    if (i >= text.size() || text[i] != '"') return false;
    const size_t contentStart = ++i;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\\') {
            if (i + 1 >= text.size()) return false;
            i += 2;
            continue;
        }
        if (c == '"') {
            outRaw = text.substr(contentStart, i - contentStart);
            ++i;
            return true;
        }
        ++i;
    }
    return false;
}

}  // namespace detail

// Parses the top-level boolean "startWithWindows" field from settings.json without
// pulling a JSON library dependency into RinCastService. Falls back to defaultValue
// when the file is empty, malformed, truncated, or lacks a boolean top-level key.
inline bool ParseStartWithWindowsJson(std::string_view jsonText, bool defaultValue = true) {
    size_t i = 0;
    // Strip optional UTF-8 BOM.
    if (jsonText.size() >= 3 && static_cast<unsigned char>(jsonText[0]) == 0xEF &&
        static_cast<unsigned char>(jsonText[1]) == 0xBB &&
        static_cast<unsigned char>(jsonText[2]) == 0xBF) {
        i = 3;
    }
    detail::SkipWhitespace(jsonText, i);
    if (i >= jsonText.size() || jsonText[i] != '{') return defaultValue;

    int objDepth = 1;
    int arrDepth = 0;
    bool expectKeyAtRoot = true;
    bool found = false;
    bool value = defaultValue;
    ++i;

    while (i < jsonText.size() && objDepth > 0) {
        detail::SkipWhitespace(jsonText, i);
        if (i >= jsonText.size()) break;

        const char c = jsonText[i];
        if (c == '"') {
            std::string_view raw;
            if (!detail::ConsumeJsonString(jsonText, i, raw)) return defaultValue;
            if (objDepth == 1 && arrDepth == 0 && expectKeyAtRoot) {
                expectKeyAtRoot = false;
                detail::SkipWhitespace(jsonText, i);
                if (i >= jsonText.size() || jsonText[i] != ':') return defaultValue;
                ++i;
                detail::SkipWhitespace(jsonText, i);
                if (raw == "startWithWindows") {
                    if (jsonText.substr(i).rfind("true", 0) == 0 &&
                        (i + 4 == jsonText.size() || detail::IsJsonTokenDelimiter(jsonText[i + 4]))) {
                        found = true;
                        value = true;
                        i += 4;
                    } else if (jsonText.substr(i).rfind("false", 0) == 0 &&
                               (i + 5 == jsonText.size() || detail::IsJsonTokenDelimiter(jsonText[i + 5]))) {
                        found = true;
                        value = false;
                        i += 5;
                    }
                }
            }
            continue;
        }
        if (c == '{') {
            ++objDepth;
            ++i;
            continue;
        }
        if (c == '}') {
            --objDepth;
            ++i;
            continue;
        }
        if (c == '[') {
            ++arrDepth;
            ++i;
            continue;
        }
        if (c == ']') {
            if (arrDepth == 0) return defaultValue;
            --arrDepth;
            ++i;
            continue;
        }
        if (c == ',') {
            if (objDepth == 1 && arrDepth == 0) expectKeyAtRoot = true;
            ++i;
            continue;
        }
        ++i;
    }

    if (objDepth != 0 || arrDepth != 0) return defaultValue;
    return found ? value : defaultValue;
}

// Pure decision gate for RinCastService user-streamer auto-launch / restart.
constexpr bool ShouldAutoLaunchUserStreamer(bool userLoggedIn, bool hasTrackedUserProcess,
                                            bool startWithWindows,
                                            bool hasExistingStreamerInSession) {
    return userLoggedIn && !hasTrackedUserProcess && startWithWindows &&
           !hasExistingStreamerInSession;
}

// Pure decision gate for HKCU\...\Run\RinCast Streamer ownership.
// When supervised or when RinCastService is configured for auto-start, the service
// owns autostart and the per-user Run key must stay removed to avoid racing it.
constexpr bool ShouldWritePerUserRunKey(bool supervised, bool autostartServiceInstalled,
                                        bool startWithWindows) {
    return !supervised && !autostartServiceInstalled && startWithWindows;
}

}  // namespace rc_ipc

