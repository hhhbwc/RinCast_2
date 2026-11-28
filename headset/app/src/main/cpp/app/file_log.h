// Persists rc::Log output to a file in FilesDir(), so a headset session leaves
// evidence on the device even when the adb link drops mid-run.
#pragma once

#include <cstdint>
#include <string>

namespace rv {

// Installs the log sink that writes <dir>/rincast-hmd.log (rotating; one .old
// file kept). Logcat on Android, stderr elsewhere, keeps receiving the same
// lines. Call once at startup; a no-op if it already started.
void StartFileLog(const std::string& dir);

// The active log file path, or empty when file logging isn't running.
std::string FileLogPath();

// The previous run's log (moved aside at startup), or empty when there is none.
std::string FileLogPrevPath();

// When this app session's log started, as "YYYYMMDD-HHMMSS"; names the run when
// the log is sent to the PC over the control channel (rc::msg::kHmdLog).
std::string FileLogRunId();

// Incremented whenever the active log file rotates to .old and a new file is opened.
uint32_t FileLogGeneration();

}  // namespace rv
