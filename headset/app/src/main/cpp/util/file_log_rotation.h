#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace rv {

inline constexpr int kMaxFileLogBackups = 3;  // .old, .old2, .old3 (4 files total with current)

// Rotates currentPath -> .old -> .old2 -> .old3 without altering log line format.
// Keeps .old as the newest backup for backward compatibility with existing tooling.
inline void RotateFileLogSlots(const std::filesystem::path& currentPath,
                               int maxBackups = kMaxFileLogBackups) {
    std::error_code ec;
    if (maxBackups < 1) maxBackups = 1;
    auto slotPath = [&](int idx) -> std::filesystem::path {
        if (idx == 1) return std::filesystem::path(currentPath.string() + ".old");
        return std::filesystem::path(currentPath.string() + ".old" + std::to_string(idx));
    };
    std::filesystem::remove(slotPath(maxBackups), ec);
    for (int i = maxBackups - 1; i >= 1; --i) {
        const auto src = slotPath(i);
        if (std::filesystem::exists(src, ec)) {
            std::filesystem::rename(src, slotPath(i + 1), ec);
        }
    }
    if (std::filesystem::exists(currentPath, ec)) {
        std::filesystem::rename(currentPath, slotPath(1), ec);
    }
}

}  // namespace rv

