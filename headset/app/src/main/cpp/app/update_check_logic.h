// Pure update-check logic: semantic version comparison and GitHub latest-release parsing.
// No network or platform dependency so tools/headset-tests can verify it on the host.
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rv::update {

inline constexpr const char* kLatestReleaseApi =
    "https://api.github.com/repos/hhhbwc/RinCast_2/releases/latest";

enum class State { Idle = 0, Checking = 1, UpToDate = 2, Available = 3, Failed = 4 };

struct ReleaseInfo {
    std::string tag;
    std::string url;
};

// "v2.4.3" -> "2.4.3"; drops any prerelease/build suffix ("-rc1", "+meta").
inline std::string CleanVersion(std::string s) {
    while (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.erase(s.begin());
    const size_t cut = s.find_first_of("-+");
    if (cut != std::string::npos) s.resize(cut);
    return s;
}

// Parses a dotted numeric version into at most 4 components. Returns false if empty or malformed.
inline bool ParseVersion(const std::string& raw, std::vector<uint32_t>& parts) {
    const std::string s = CleanVersion(raw);
    if (s.empty()) return false;
    parts.clear();
    size_t pos = 0;
    while (pos <= s.size() && parts.size() < 4) {
        const size_t dot = s.find('.', pos);
        const std::string seg = s.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        if (seg.empty() || seg.size() > 9) return false;
        uint32_t v = 0;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + static_cast<uint32_t>(c - '0');
        }
        parts.push_back(v);
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return !parts.empty();
}

// True only when latest > current. Malformed versions never report an update.
inline bool IsNewerVersion(const std::string& current, const std::string& latest) {
    std::vector<uint32_t> a, b;
    if (!ParseVersion(current, a) || !ParseVersion(latest, b)) return false;
    const size_t n = a.size() > b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const uint32_t x = i < a.size() ? a[i] : 0;
        const uint32_t y = i < b.size() ? b[i] : 0;
        if (y != x) return y > x;
    }
    return false;
}

inline bool ValidReleaseUrl(const std::string& url) {
    constexpr const char* kPrefix = "https://github.com/";
    constexpr size_t kPrefixLen = 19;
    if (url.size() <= kPrefixLen || url.compare(0, kPrefixLen, kPrefix, kPrefixLen) != 0) return false;
    for (unsigned char c : url) {
        if (std::iscntrl(c) || std::isspace(c) || c == '"' || c == '\\' || c == '<' || c == '>') return false;
    }
    return true;
}

// Extracts a simple JSON string value for a top-level key. Returns false if absent or malformed.
inline bool JsonStringField(const std::string& json, const char* key, std::string& out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != ':') return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos >= json.size()) return false;
            const char e = json[pos++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: return false;
            }
        } else {
            if (static_cast<unsigned char>(c) < 0x20) return false;
            out.push_back(c);
        }
    }
    return false;
}

// Parses GitHub's /releases/latest JSON. Requires a valid version tag and a github.com URL.
inline bool ParseLatestRelease(const std::string& body, ReleaseInfo& out) {
    ReleaseInfo parsed;
    if (!JsonStringField(body, "tag_name", parsed.tag) || parsed.tag.empty()) return false;
    std::vector<uint32_t> parts;
    if (!ParseVersion(parsed.tag, parts)) return false;
    if (!JsonStringField(body, "html_url", parsed.url) || !ValidReleaseUrl(parsed.url)) return false;
    out = std::move(parsed);
    return true;
}

}  // namespace rv::update
