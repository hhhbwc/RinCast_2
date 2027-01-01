// How much the diagnostic logs carry: the PC's three-tier "log detail" setting.
// Pure functions with no state and no Windows dependency, so the offline tests can
// drive them directly (tools/streamer-tests/main.cpp TestLogVerbosityFilter).
//
// Settings::logLevel (pc/streamer/src/settings.h) picks the tier:
//   0 minimal  - warnings and errors, plus the session milestones listed below
//   1 standard - Info and up (the default; the per-second telemetry logs at Debug)
//   2 full     - everything, including Debug
//
// The tiers are a FILTER on top of rc::LogLevel. That shared enum is untouched: the
// headset uses it too, and no call site had to change its level to make a tier work.
#pragma once

#include <cstddef>
#include <string>

#include "rc/platform.h"

namespace rcs {
namespace logfilter {

inline constexpr int kDetailMinimal = 0;
inline constexpr int kDetailStandard = 1;
inline constexpr int kDetailFull = 2;

// A persisted or wire value outside 0..2 means a hand-edited settings.json or an old
// headset; clamp rather than fall through to a threshold nobody chose.
inline constexpr int ClampDetail(int detail) {
    return detail < kDetailMinimal ? kDetailMinimal : detail > kDetailFull ? kDetailFull : detail;
}

// The lowest rc::LogLevel a tier writes. Minimal keeps Warn and Error; the milestone
// whitelist below is what lets a session's skeleton survive at that tier.
inline rc::LogLevel Threshold(int detail) {
    switch (ClampDetail(detail)) {
        case kDetailMinimal: return rc::LogLevel::Warn;
        case kDetailFull: return rc::LogLevel::Debug;
        default: return rc::LogLevel::Info;
    }
}

// The INFO lines that are the skeleton of a session: what started, what connected,
// what the stream was built as, what the user changed and how it ended. At the
// minimal tier the level filter alone would leave a file that says only "something
// went wrong" with no way to tell which session, which device or which setting it
// went wrong in - so the file sink lets these through by prefix. Everything on this
// list is written once per event, never per second: the per-second telemetry is what
// the tiers exist to drop.
inline constexpr const char* kMilestonePrefixes[] = {
    "RinCast Streamer",                    // "... starting on ..." / "... stopped"
    "PC settings loaded:",                 // the snapshot this run started from
    "Stream server listening",             // the socket is up
    "VR bridge ready",                     // shared memory to the driver
    "GPU: ",                               // chosen adapter and encoder capability
    "Headset ",                            // connected / initial settings / setting changed / log complete
    "Session with ",                       // closed, with its reason
    "Input route for this headset:",       // said once per session
    "Capturing ",                          // a desktop capture started
    "Desktop monitor ",                    // a monitor stream was built
    "Desktop: stopped ",
    "Streaming audio from ",
    "Audio: restored the Windows default devices",
    "VR stream: ",                         // device tune / resolution / backend / bitrate / foveation
    "VR encoder active: ",
    "VR state: ",                          // idle / launching / running / error transitions
    "VR: first frame from ",
    "VR: frames are reaching the headset",
    "NVENC ",                              // the encoder session that opened ("NVENC:", the rate lines, is not one)
    "AMF ",
    "MediaFoundation ",
    "SteamVR",                             // forced driver, close, resolution change
    "Launching ",                          // a game or SteamVR was launched
    "PC setting changed: ",                // the per-key settings diff
    "Settings batch: ",                    // which streams a settings batch rebuilt
};

inline bool StartsWith(const char* text, const char* prefix) {
    if (!text || !prefix) return false;
    for (size_t i = 0; prefix[i]; ++i) {
        if (text[i] != prefix[i]) return false;
    }
    return true;
}

inline bool IsMilestone(const char* message) {
    for (const char* prefix : kMilestonePrefixes) {
        if (StartsWith(message, prefix)) return true;
    }
    return false;
}

// The one decision the PC's own file sink makes per line.
inline bool KeepsOwnLine(int detail, rc::LogLevel level, const char* message) {
    if (level >= Threshold(detail)) return true;
    // Only the minimal tier needs the whitelist: at standard and full every INFO line
    // is already above the threshold.
    return ClampDetail(detail) == kDetailMinimal && level == rc::LogLevel::Info && IsMilestone(message);
}

// ---------------------------------------------------------------------------
// The headset's own log, relayed over the control channel (rc::msg::kHmdLog) and
// appended to logs/hmd-<pk>-<run>.log. The headset stamps every line
// "[YYYY-MM-DD HH:MM:SS.mmm] [D|I|W|E] message" (headset .../app/file_log.cpp Sink),
// so the tier applies to those lines too - otherwise "minimal" would still fill the
// disk with the wearer's per-second telemetry.
// ---------------------------------------------------------------------------

// The run's own frame rather than log content: the header the headset writes when the
// file starts, and the pump's note that it skipped the head of the previous run. Both
// are evidence about the completeness of the run, so every tier keeps them. (The
// closing "final" marker is not a line at all - it is a message field, and the caller
// always honours it.)
inline bool IsHmdRunEvidence(const std::string& line) {
    return line.compare(0, 3, "===") == 0 || line.rfind("[... truncated earlier ", 0) == 0;
}

// 'D', 'I', 'W' or 'E' for a stamped line; 0 when the line carries no level tag.
inline char HmdLineTag(const std::string& line) {
    // The level is the SECOND bracketed token; anchoring on the first two brackets
    // keeps a message that itself contains "] [D] " from being read as a tag.
    const size_t close = line.find(']');
    if (close == std::string::npos) return 0;
    const size_t open = line.find('[', close + 1);
    if (open == std::string::npos || open + 2 >= line.size() || line[open + 2] != ']') return 0;
    const char tag = line[open + 1];
    return (tag == 'D' || tag == 'I' || tag == 'W' || tag == 'E') ? tag : 0;
}

// Known limitation (review P2-4): the relay filter is tag-based only - at the minimal
// tier a headset run keeps its banners plus Warn/Error lines, but no session skeleton
// (device, mode changes, stream start/stop are all Info on the headset side). Pair a
// minimal-tier hmd-*.log with the PC streamer.log, whose milestone whitelist does keep
// the session skeleton, when forensic context is needed.
inline bool HmdLineKept(const std::string& line, int detail) {
    const int d = ClampDetail(detail);
    if (d == kDetailFull) return true;
    if (IsHmdRunEvidence(line)) return true;
    const char tag = HmdLineTag(line);
    // No recognizable level: keep it. A hole in the evidence is worse than a line too
    // many, and an unstamped line is either a banner or a fragment of one.
    if (!tag) return true;
    const rc::LogLevel level = tag == 'D' ? rc::LogLevel::Debug
                               : tag == 'I' ? rc::LogLevel::Info
                               : tag == 'W' ? rc::LogLevel::Warn
                                            : rc::LogLevel::Error;
    return level >= Threshold(d);
}

// A chunk that never shows a newline is held in `carry` rather than guessed at, but
// not without a bound: a relayed file with no newlines at all would otherwise grow
// the carry for the whole session.
inline constexpr size_t kMaxHmdCarryBytes = 64 * 1024;
// In-band carry sentinels used once a single line exceeds kMaxHmdCarryBytes without a
// newline: the head decides keep/drop, and the sentinel remembers that decision until '\n'.
inline constexpr const char* kCarryDropLine = "\x01\x1e";
inline constexpr const char* kCarryKeepLine = "\x02\x1e";

inline size_t Utf8SafeTruncateLen(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s.size();
    size_t len = maxBytes;
    while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) --len;
    return len;
}

// Filters one kHmdLog chunk down to the lines the tier keeps.
//
// The headset cuts its chunks on a UTF-8 CHARACTER boundary (rc::HmdLogBoundary), not
// on a newline, so a chunk routinely ends in the middle of a line and the next one
// starts in the middle of the same line. `carry` holds that unfinished tail between
// calls and is rewritten with whatever this chunk leaves behind; a tail held for a
// tag that has not arrived yet would otherwise be filtered as an unstamped line and
// leak half of a dropped line into the file. `last` is the chunk that closes the run
// (the message's "final"): there the tail is a whole line by definition and must be
// judged rather than held.
//
// When a single line runs past kMaxHmdCarryBytes without a newline (either standalone
// or as the trailing remainder after a newline), its head is classified once with
// HmdLineKept: dropped lines enter kCarryDropLine and discard all subsequent bytes
// until '\n' (zero tail leak even at minimal), while kept lines emit a UTF-8-safe
// prefix truncated to kMaxHmdCarryBytes and enter kCarryKeepLine until '\n'.
inline std::string FilterHmdLogChunk(const std::string& chunk, int detail, std::string& carry, bool last) {
    const int d = ClampDetail(detail);
    if (d == kDetailFull && carry.empty()) return chunk;

    std::string kept;
    kept.reserve(chunk.size());
    std::string text;
    if (carry == kCarryDropLine || carry == kCarryKeepLine) {
        const bool keepMode = (carry == kCarryKeepLine);
        carry.clear();
        const size_t nl = chunk.find('\n');
        if (nl == std::string::npos) {
            if (!last) carry = keepMode ? kCarryKeepLine : kCarryDropLine;
            if (!keepMode) return std::string{};
            if (!last) {
                // A keep-mode tail held past the previous line's sentinel must still respect the
                // per-line carry bound; truncate UTF-8-safe, same as the overflow keep prefix.
                const size_t safeLen = Utf8SafeTruncateLen(chunk, kMaxHmdCarryBytes);
                return chunk.substr(0, safeLen);
            }
            return chunk;
        }
        if (keepMode) kept.append(chunk, 0, nl + 1);
        text = chunk.substr(nl + 1);
    } else {
        text = carry + chunk;
        carry.clear();
    }

    const auto handleOverflow = [&](const std::string& overflow) {
        if (HmdLineKept(overflow, d)) {
            const size_t safeLen = Utf8SafeTruncateLen(overflow, kMaxHmdCarryBytes);
            kept.append(overflow, 0, safeLen);
            carry = kCarryKeepLine;
        } else {
            carry = kCarryDropLine;
        }
    };

    if (!last) {
        const size_t newline = text.rfind('\n');
        if (newline == std::string::npos) {
            if (text.size() <= kMaxHmdCarryBytes) {
                carry = std::move(text);
                return kept;
            }
            handleOverflow(text);
            return kept;
        }
        std::string remainder;
        if (newline + 1 < text.size()) {
            remainder = text.substr(newline + 1);
            text.erase(newline + 1);
        }
        size_t start = 0;
        while (start < text.size()) {
            const size_t nl = text.find('\n', start);
            const size_t end = nl == std::string::npos ? text.size() : nl + 1;
            if (HmdLineKept(text.substr(start, end - start), d)) {
                kept.append(text, start, end - start);
            }
            start = end;
        }
        if (!remainder.empty()) {
            if (remainder.size() <= kMaxHmdCarryBytes) {
                carry = std::move(remainder);
            } else {
                handleOverflow(remainder);
            }
        }
        return kept;
    }

    size_t start = 0;
    while (start < text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string::npos ? text.size() : newline + 1;
        if (HmdLineKept(text.substr(start, end - start), d)) {
            kept.append(text, start, end - start);
        }
        start = end;
    }
    return kept;
}

}  // namespace logfilter
}  // namespace rcs
