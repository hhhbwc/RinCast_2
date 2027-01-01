#pragma once

// Auto-reconnect pacing and lifecycle policy for a session that dropped on its own.
// Pure arithmetic on App::m_time (seconds): no clock, sockets or UI, so headset-tests
// drive the exact production functions on synthetic timelines.
//
// Why this exists (the pre-2.4.0 failure modes):
//   1. Drop code set `m_lastRetry = m_time - 3.f` with the comment "first try almost
//      at once" while ReconnectTick() demanded a 4 s interval: the first retry always
//      waited 1.0 s of dead air after the drop was detected.
//   2. The 20 s retry window was shorter than a remote handshake timeout (25 s,
//      stream_client.cpp) and barely longer than a LAN one (15 s). Attempt #2 started
//      at t=16 s lost Reconnecting() at t=20 s mid-handshake: the UI flipped from
//      "Reconnecting" to "Couldn't connect" while still connecting, and an attempt
//      finishing after the deadline lost its reconnect identity - on a desktop drop
//      recovery that meant `autoLaunchSteamVr` could launch SteamVR uninvited.
//   3. Reconnecting() is now true for the whole retry window AND while an attempt that
//      started inside it is still in Mode::Connecting, and the window is 60 s so both
//      LAN (15 s timeout) and remote (25 s timeout) get multiple full attempts.

namespace rc {

constexpr float kReconnectWindowSec = 60.f;
constexpr float kReconnectRetryIntervalSec = 4.f;

// Is the timed retry window still open for launching another attempt?
inline bool ReconnectWindowOpen(float retryUntil, float nowSec) {
    return retryUntil > nowSec;
}

// Should the UI, music and SteamVR auto-launch guard treat the session as
// auto-reconnecting? `autoConnecting` is only honored while App is actually in
// Mode::Connecting (the caller ANDs it with `m_mode == Mode::Connecting`).
inline bool ReconnectActive(float retryUntil, float nowSec, bool autoConnecting) {
    return ReconnectWindowOpen(retryUntil, nowSec) || autoConnecting;
}

// Open a fresh retry window after an involuntary drop. lastRetry is seeded one full
// interval in the past so the very next ReconnectTick launches attempt #1.
inline void ReconnectStartWindow(float nowSec, float& retryUntil, float& lastRetry, int& attempt) {
    retryUntil = nowSec + kReconnectWindowSec;
    lastRetry = nowSec - kReconnectRetryIntervalSec;
    attempt = 0;
}

// ReconnectTick gate. Clock rollback (`nowSec < lastRetry`) counts as due, matching
// StaleFlushDecide's monotonic-clock defense.
inline bool ReconnectShouldAttempt(float retryUntil, float lastRetry, float nowSec) {
    if (!ReconnectWindowOpen(retryUntil, nowSec)) return false;
    return nowSec < lastRetry || nowSec - lastRetry >= kReconnectRetryIntervalSec;
}

// Cancel / Dismiss / DisconnectNow / background disconnect: stop all auto retries.
inline void ReconnectCancel(float& retryUntil, bool& autoConnecting) {
    retryUntil = 0.f;
    autoConnecting = false;
}

}  // namespace rc
