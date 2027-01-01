// Pure decision logic for the PC-takeover headset log policy (the "log.control"
// control message: {"type":"log.control","record":<bool>,"level":<int>}).
// No Android, file or json dependencies, so this header compiles and tests on the
// host (tools/headset-tests). JSON parsing stays in app.cpp; only the decisions live here.
//
// Level settings, mirroring the PC's three-position log switch:
//   0 = brief    only Warn/Error lines reach the log file,
//   1 = standard Info and above (Debug is dropped),
//   2 = full     everything including Debug (the behavior before log.control existed).
// Until the first "log.control" arrives the headset runs record=true, level=2 —
// matching the pre-log.control filtering policy axes (recording enabled and Debug
// lines kept; telemetry lines separately demoted from RC_LOGI to RC_LOGD still
// print as [D] rather than [I], so output is level-policy equivalent, not byte-for-byte).
#pragma once

#include "rc/platform.h"  // rc::LogLevel only; header is declaration-light and host-safe

namespace rv {

// Defaults used until the PC takes over via "log.control": full recording on
// the policy axes (recording enabled and Debug lines kept; demoted telemetry
// lines remain [D] rather than [I]).
inline constexpr bool kDefaultLogRecord = true;
inline constexpr int kDefaultLogLevel = 2;

// Bounds the level setting to 0..2; out-of-range values fall back to 1 (standard),
// a deliberately mid position rather than the noisy legacy default.
inline int ClampLogLevel(int v) { return (v < 0 || v > 2) ? 1 : v; }

// One parsed "log.control" message: the two values to apply and which of the two fields, if
// either, arrived malformed. The flags are separate from the values on purpose - a malformed
// field still yields a value to apply (the one documented below), and the caller needs to know it
// was a guess so it can warn instead of logging a plain confirmation.
struct LogControlRequest {
    bool record = kDefaultLogRecord;
    int level = kDefaultLogLevel;
    bool recordMalformed = false;
    bool levelMalformed = false;
};

// Turns the SHAPE of an incoming "log.control" message into the policy to apply. The json stays
// with the caller: it reports whether each field is present and whether it has the type the
// protocol declares, plus the value when it does, and this function owns every decision. That
// split is what makes the 18 message shapes assertable on the host (tools/headset-tests) instead
// of being re-read out of App::HandleControl's branch each time.
//
// The decisions, unchanged from the branch this was extracted from (log audit P2-6 - "the field is
// missing" and "the field is there but is not the type the protocol says" must not collapse into
// one answer, which is what JsonBool/JsonInt did by returning their default for either case):
//   level missing          -> kDefaultLogLevel (2 = full), because that is an old PC that never
//                             learned the key, and the legacy behavior is what it expects.
//   level present, integer -> ClampLogLevel(levelValue), so an out-of-range integer takes the
//                             dirty path to 1 = standard rather than staying 7 or -3.
//   level present, NOT an integer -> malformed, and ClampLogLevel(-1) = 1 = standard. Never 2:
//                             {"level":"full"} must not silently re-open the debug firehose,
//                             which is the case where guessing loudest hurts.
//   record missing         -> kDefaultLogRecord (true), the same old-PC argument.
//   record present, boolean-> that value.
//   record present, NOT a boolean -> malformed, and the value already IN FORCE is kept. A field we
//                             cannot read is not a request to change anything, so {"record":"no"}
//                             must not arrive as record=true (the default) and start writing again
//                             on a headset the PC had just silenced.
// `recordValue` and `levelValue` are only read when the matching *IsBool / *IsInt flag is set; pass
// anything when it is not.
inline LogControlRequest ResolveLogControl(bool hasRecord, bool recordIsBool, bool recordValue,
                                           bool inForceRecord, bool hasLevel, bool levelIsInt,
                                           int levelValue) {
    LogControlRequest out;
    if (hasRecord) {
        if (recordIsBool) {
            out.record = recordValue;
        } else {
            out.record = inForceRecord;
            out.recordMalformed = true;
        }
    }
    if (hasLevel) {
        out.level = ClampLogLevel(levelIsInt ? levelValue : -1);
        out.levelMalformed = !levelIsInt;
    }
    return out;
}

// Whether a line of level `line` reaches the log file under `levelSetting`.
// `levelSetting` is expected to be clamped; unclamped values behave like standard (1),
// matching ClampLogLevel's fallback, so a missed clamp can never re-open full debug.
inline bool ShouldWriteLogLine(int levelSetting, rc::LogLevel line) {
    switch (levelSetting) {
        case 0:  // brief
            return line == rc::LogLevel::Warn || line == rc::LogLevel::Error;
        case 2:  // full
            return true;
        case 1:  // standard
        default:
            return line != rc::LogLevel::Debug;
    }
}

}  // namespace rv
