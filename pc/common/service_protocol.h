// Service <-> Streamer process-exit protocol. Shared by pc/service/main.cpp (reads the code
// with GetExitCodeProcess) and pc/streamer/src/main.cpp (returns it after a tray Quit).
#pragma once

#include <cstdint>

namespace rc_ipc {

// RinCast Streamer returns this from main() after a tray Quit. RinCast Service reads it via
// GetExitCodeProcess to suppress auto-relaunch for the rest of the session. Single source of
// truth: if the two sides drift, the service treats a deliberate Quit as a crash and relaunches
// the Streamer against the user's wishes, with nothing in the log to explain it.
inline constexpr uint32_t kExitUserQuit = 42;

}  // namespace rc_ipc

