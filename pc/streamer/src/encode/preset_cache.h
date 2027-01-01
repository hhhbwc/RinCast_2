// Persists lowered NVENC presets per (GPU LUID, size, fps, bit-depth, codec) so
// sessions skip repeating the 10 s P2 -> P1 rebuild. Kill switch: RINCAST_PRESET_CACHE=0.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "../util.h"
#include "rc/protocol.h"

namespace rcs {

inline bool PresetCacheEnabled() {
    char v[8] = {0};
    return !(GetEnvironmentVariableA("RINCAST_PRESET_CACHE", v, DWORD(sizeof(v))) == 1 && v[0] == '0');
}

inline std::string MakeNvencPresetCacheKey(LUID luid, uint32_t width, uint32_t height, float fps,
                                           bool tenBit, rc::VideoCodec codec) {
    char buf[160];
    const int fpsInt = (std::isfinite(fps) && fps > 0.0f) ? int(std::min<float>(fps, 1000.0f) + 0.5f) : 0;
    const char* c = codec == rc::VideoCodec::AV1 ? "av1" : codec == rc::VideoCodec::HEVC ? "hevc" : "h264";
    snprintf(buf, sizeof(buf), "%08lx:%08lx|%ux%u@%d|%d|%s",
             static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart),
             width, height, fpsInt, tenBit ? 10 : 8, c);
    return buf;
}

inline std::mutex& PresetCacheMutex() {
    static std::mutex m;
    return m;
}

inline int LoadCachedNvencPreset(const std::filesystem::path& path, const std::string& key) {
    if (key.empty() || !PresetCacheEnabled()) return 0;
    std::lock_guard<std::mutex> lock(PresetCacheMutex());
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes) || bytes.empty()) return 0;
    try {
        const json j = json::parse(bytes.begin(), bytes.end());
        if (!j.is_object()) return 0;
        const auto it = j.find(key);
        if (it == j.end() || !it->is_number_integer()) return 0;
        // get<int>() silently truncates 64-bit JSON integers (e.g. 4294967297 -> 1), bypassing
        // the range check; read int64_t before validating.
        const int64_t preset = it->get<int64_t>();
        return (preset >= 1 && preset <= 7) ? int(preset) : 0;
    } catch (...) {
        return 0;
    }
}

inline void SaveCachedNvencPreset(const std::filesystem::path& path, const std::string& key, int preset) {
    if (key.empty() || preset < 1 || preset > 7 || !PresetCacheEnabled()) return;
    std::lock_guard<std::mutex> lock(PresetCacheMutex());
    json j = json::object();
    std::vector<uint8_t> bytes;
    if (ReadFileBytes(path, bytes) && !bytes.empty()) {
        try {
            const json parsed = json::parse(bytes.begin(), bytes.end());
            if (parsed.is_object()) j = parsed;
        } catch (...) {
            j = json::object();
        }
    }
    j[key] = preset;
    WriteFileAtomic(path, j.dump(2));
}

}  // namespace rcs
