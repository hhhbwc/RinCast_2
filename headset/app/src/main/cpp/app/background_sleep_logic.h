#pragma once

#include <cstdint>

#include "../net/stream_client.h"

namespace rv {

// Whether App::UpdateBackgroundSleep's 20 s disconnect runs on this tick of the background loop.
// A client that is still live re-arms the disconnect until it actually leaves the live states;
// a dead (Failed) or already idle one triggers the cleanup once. Failed is terminal:
// StreamClient::Disconnect() deliberately keeps it so the status text still says why the
// session ended, so "not Idle" must not be read as "still alive" - that re-ran the whole
// disconnect on every tick for as long as the headset stayed in the background.
inline bool ShouldRunBackgroundDisconnect(int64_t elapsedNs, int64_t thresholdNs, bool disconnectRequested,
                                          StreamClient::State state) {
    const bool live = state == StreamClient::State::Connecting || state == StreamClient::State::WaitingApproval ||
                      state == StreamClient::State::Connected;
    return elapsedNs >= thresholdNs && (live || !disconnectRequested);
}

}  // namespace rv
