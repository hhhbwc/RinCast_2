// PC-side localhost UDP/OSC receiver for external eye tracking (e.g. PaperTracker / VRCFT).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "rc/protocol.h"

namespace rcs {

struct OscEyeStatus {
    bool enabled = false;
    bool listening = false;   // UDP socket bound to 127.0.0.1:port
    bool active = false;      // Valid eye-tracking packet received within last 500 ms
    uint16_t port = 9945;
    int bindError = 0;        // WSA error code (0 = ok)
    float rateHz = 0.0f;      // Valid packet rate over the last ~1 s
    float lastNormX = 0.0f;   // Estimated normalized gaze [-1, +1] (+right)
    float lastNormY = 0.0f;   // Estimated normalized gaze [-1, +1] (+up)
    std::string lastAddress;  // Most recent OSC address seen
    uint64_t unrecognizedPackets = 0;
};

struct OscEyeParserState {
    float leftX = 0.0f;
    float leftY = 0.0f;
    float rightX = 0.0f;
    float rightY = 0.0f;
    bool hasLeft = false;
    bool hasRight = false;
    float closedLeft = 0.0f;
    float closedRight = 0.0f;
    float eyesClosed = 0.0f;
    rc::GazePayload lastValidGaze{};
    bool hasValidGaze = false;
    uint32_t lastPaperTrackerSequence = 0;
    bool hasPaperTrackerSequence = false;
    bool isRepeatedGaze = false;
};

struct OscSubscribeScheduler {
    static constexpr int64_t kFastSubscribeIntervalNs = 200'000'000LL;     // 200 ms while waiting / after reset
    static constexpr int64_t kRenewSubscribeIntervalNs = 1'000'000'000LL;  // 1 s renewal while active
    static constexpr int64_t kActiveTimeoutNs = 500'000'000LL;             // 500 ms signal-loss threshold
    static constexpr int64_t kSocketRebindIdleNs = 15'000'000'000LL;       // 15 s idle -> rotate ephemeral port

    bool active = false;
    int64_t lastSubscribeNs = 0;
    int64_t nextSubscribeNs = 0;
    int64_t lastPacketNs = 0;
    int64_t waitingSinceNs = 0;

    bool ShouldSubscribe(int64_t nowNs) const { return nextSubscribeNs == 0 || nowNs >= nextSubscribeNs; }

    void OnSubscribeSent(int64_t nowNs) {
        lastSubscribeNs = nowNs;
        if (!active && waitingSinceNs == 0) waitingSinceNs = nowNs;
        nextSubscribeNs = nowNs + (active ? kRenewSubscribeIntervalNs : kFastSubscribeIntervalNs);
    }

    // Returns true on inactive -> active transition.
    bool OnPacketReceived(int64_t nowNs) {
        const bool becameActive = !active;
        active = true;
        lastPacketNs = nowNs;
        waitingSinceNs = 0;
        if (becameActive && lastSubscribeNs > 0) {
            const int64_t renewAt = lastSubscribeNs + kRenewSubscribeIntervalNs;
            if (nextSubscribeNs < renewAt) nextSubscribeNs = renewAt;
        }
        return becameActive;
    }

    // Returns true on active -> inactive timeout transition.
    bool OnTimeoutCheck(int64_t nowNs) {
        if (!active || lastPacketNs <= 0 || (nowNs - lastPacketNs) <= kActiveTimeoutNs) return false;
        active = false;
        waitingSinceNs = nowNs;
        const int64_t minRetryAt = lastSubscribeNs > 0 ? (lastSubscribeNs + kFastSubscribeIntervalNs) : nowNs;
        nextSubscribeNs = std::max(nowNs, minRetryAt);
        return true;
    }

    // Returns true if the receiver was active before WSAECONNRESET.
    bool OnConnReset(int64_t nowNs) {
        const bool wasActive = active;
        active = false;
        if (waitingSinceNs == 0) waitingSinceNs = nowNs;
        const int64_t minRetryAt = lastSubscribeNs > 0 ? (lastSubscribeNs + kFastSubscribeIntervalNs) : nowNs;
        nextSubscribeNs = std::max(nowNs, minRetryAt);
        return wasActive;
    }

    bool ShouldRebindSocket(int64_t nowNs) const {
        return !active && waitingSinceNs > 0 && (nowNs - waitingSinceNs) >= kSocketRebindIdleNs;
    }

    void OnSocketRebound(int64_t nowNs) {
        active = false;
        lastSubscribeNs = 0;
        nextSubscribeNs = nowNs;
        waitingSinceNs = nowNs;
    }
};

class OscEyeReceiver {
   public:
    using GazeCallback = std::function<void(const rc::GazePayload&)>;

    OscEyeReceiver() = default;
    ~OscEyeReceiver();

    OscEyeReceiver(const OscEyeReceiver&) = delete;
    OscEyeReceiver& operator=(const OscEyeReceiver&) = delete;

    void SetCallback(GazeCallback cb);
    void Configure(bool enabled, uint16_t port, bool invertX, bool invertY,
                   float offsetX = 0.0f, float offsetY = 0.0f, float gainX = 1.0f, float gainY = 1.0f);
    void Stop();

    OscEyeStatus Status() const;

    // Pure packet parser exposed for offline unit testing (no socket required).
    static bool ParsePacket(const uint8_t* data, size_t len, bool invertX, bool invertY,
                            OscEyeParserState& state, rc::GazePayload& outGaze,
                            std::string& outLastAddress, float& outNormX, float& outNormY,
                            bool& outUpdatedGaze,
                            float offsetX = 0.0f, float offsetY = 0.0f, float gainX = 1.0f, float gainY = 1.0f);

   private:
    void WorkerLoop(uint16_t port);
    void StopLocked();

    GazeCallback m_callback;
    std::mutex m_cbMutex;

    std::mutex m_lifecycleMutex;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_workerAlive{false};
    std::atomic<bool> m_invertX{false};
    std::atomic<bool> m_invertY{false};
    std::atomic<float> m_offsetX{0.0f};
    std::atomic<float> m_offsetY{0.0f};
    std::atomic<float> m_gainX{1.0f};
    std::atomic<float> m_gainY{1.0f};
    bool m_enabled = false;
    uint16_t m_port = 9945;
    std::thread m_thread;

    mutable std::mutex m_statusMutex;
    OscEyeStatus m_status;
    int64_t m_lastValidNs = 0;
    int64_t m_lastPacketNs = 0;
};

}  // namespace rcs
