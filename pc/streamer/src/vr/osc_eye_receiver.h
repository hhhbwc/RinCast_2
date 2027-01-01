// PC-side localhost UDP/OSC receiver for external eye tracking (PaperTracker / VRCFT),
// supporting multiple concurrent sources (Subscribe + passive Listen) on one WSAPoll worker.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "rc/protocol.h"

namespace rcs {

// Aggregated compatibility status (app.cpp serializes exactly these 10 fields).
struct OscEyeStatus {
    bool enabled = false;
    bool listening = false;   // primary source socket currently bound
    bool active = false;      // arbitrated winning source has valid gaze within last kActiveTimeoutNs
    uint16_t port = 9945;     // primary (first configured) source fixed port
    int bindError = 0;        // primary source last bind WSA error (0 = ok)
    float rateHz = 0.0f;      // winning (or primary) source valid packet rate over ~1 s
    float lastNormX = 0.0f;   // winning (or primary) estimated normalized gaze [-1, +1] (+right)
    float lastNormY = 0.0f;   // winning (or primary) estimated normalized gaze [-1, +1] (+up)
    std::string lastAddress;  // most recent OSC address on winning (or primary) source
    uint64_t unrecognizedPackets = 0;
};

enum class OscTransportMode : uint8_t { Subscribe = 0, Listen = 1 };

struct OscEyeSourceConfig {
    std::string id;
    OscTransportMode mode = OscTransportMode::Subscribe;
    uint16_t port = 9945;                   // Subscribe: PaperTracker target port; Listen: fixed local bind port
    int priority = 0;                       // smaller value wins; ties broken by config order
    bool enabled = true;
    std::string bindAddress = "127.0.0.1";  // Listen local bind address; IPv4 literal only (IPv6 literals are rejected). Subscribe keeps INADDR_ANY local bind for PT replies
};

struct OscEyeSourceStatus {
    std::string id;
    OscTransportMode mode = OscTransportMode::Subscribe;
    uint16_t port = 9945;                   // configured FIXED port (never replaced by an ephemeral port)
    int priority = 0;
    bool enabled = true;
    bool listening = false;                 // local socket currently bound
    bool active = false;                    // valid tracked gaze within kActiveTimeoutNs, while session active
    bool selected = false;                  // current arbiter winner
    int bindError = 0;                      // last bind() WSA error (0 on success)
    uint16_t localPort = 0;                 // actual getsockname port (0 when unbound; == port for Listen when listening)
    uint64_t bindAttempts = 0;              // total bind() syscall attempts (initial + retries, success or failure)
    uint64_t bindCount = 0;                 // total successful bind() calls
    // Socket replacement / rotation count after initial bind: increments on Subscribe idle ephemeral
    // port rotation (per successful socket swap) and on Listen fixed-port re-binds after an earlier
    // successful bind was lost. Always 0 delta while !m_sessionActive. Never changes Listen's port.
    uint64_t rebindCount = 0;
    uint64_t subscribeCount = 0;            // kSubscribeMsg datagrams successfully sent (Subscribe only)
    uint64_t unsubscribeCount = 0;          // kUnsubscribeMsg datagrams successfully sent (Subscribe only)
    int64_t lastPacketNs = 0;               // last received OSC datagram time (rc::NowNs() clock)
    int64_t lastGazeNs = 0;                 // last valid/repeated tracked gaze time
    float rateHz = 0.0f;
    float lastNormX = 0.0f;
    float lastNormY = 0.0f;
    std::string lastAddress;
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
    bool lastGazeFullValid = false;  // last emitted gaze carried ptFlags == 7 (left+right+fused)
};

// Dual-timer PaperTracker Subscribe scheduler:
// (a) gaze liveness timeout kActiveTimeoutNs = 3000 ms base; full-confidence (ptFlags == 7,
//     left+right+fused all valid) samples get the longer kFullValidTimeoutNs grace;
// (b) inactive resubscribe backoff ladder 1.5s -> 2s -> 2s -> 2s (capped at 2s), so every
//     renewal interval stays < the ~3s PaperTracker subscription lease; active keepalive renewal
//     kRenewSubscribeIntervalNs = 1 s, plus idle socket ephemeral port rotation (Subscribe mode
//     only, never invoked by Listen sources).
struct OscSubscribeScheduler {
    inline static constexpr int64_t kBackoffLadderNs[4] = {
        1'500'000'000LL, 2'000'000'000LL, 2'000'000'000LL, 2'000'000'000LL};
    static constexpr int kBackoffLadderLastStep = 3;
    static constexpr int64_t kRenewSubscribeIntervalNs = 1'000'000'000LL;  // 1 s renewal while active
    static constexpr int64_t kActiveTimeoutNs = 3'000'000'000LL;             // 3 s base signal-loss threshold
    static constexpr int64_t kFullValidTimeoutNs = 3'500'000'000LL;        // 3.5 s grace for ptFlags==7 samples
    static constexpr int64_t kSocketRebindIdleNs = 60'000'000'000LL;       // 60 s idle -> rotate ephemeral port
    static constexpr int64_t kMaxSocketRebindIdleNs = 300'000'000'000LL;   // 5 min cap after repeated idle rebinds

    bool active = false;
    int64_t lastSubscribeNs = 0;
    int64_t nextSubscribeNs = 0;
    int64_t lastPacketNs = 0;
    bool lastPacketFullValid = false;  // last tracked sample carried ptFlags == 7 (full confidence)
    int64_t lastEmptyPacketNs = 0;
    int64_t waitingSinceNs = 0;
    int waitingRebinds = 0;
    int backoffStep = 0;  // next inactive interval index into kBackoffLadderNs (0..3)

    bool ShouldSubscribe(int64_t nowNs) const { return nextSubscribeNs == 0 || nowNs >= nextSubscribeNs; }

    void OnSubscribeSent(int64_t nowNs) {
        lastSubscribeNs = nowNs;
        if (!active) {
            if (waitingSinceNs == 0) waitingSinceNs = nowNs;
            nextSubscribeNs = nowNs + kBackoffLadderNs[backoffStep];
            backoffStep = std::min(backoffStep + 1, kBackoffLadderLastStep);
        } else {
            // Active keepalive renewal does not advance the inactive backoff ladder.
            nextSubscribeNs = nowNs + kRenewSubscribeIntervalNs;
        }
    }

    // Returns true on inactive -> active transition. Call ONLY for valid or repeated gaze packets.
    // fullValid marks a ptFlags == 7 sample (left+right+fused all valid); it selects the longer
    // kFullValidTimeoutNs grace on the next timeout check. Packets without any valid eye bit never
    // reach here (they go through OnEmptyPacketReceived), so a source cannot be activated by an
    // empty/untracked sample.
    bool OnPacketReceived(int64_t nowNs, bool fullValid = false) {
        const bool becameActive = !active;
        active = true;
        lastPacketNs = nowNs;
        lastPacketFullValid = fullValid;
        lastEmptyPacketNs = 0;
        waitingSinceNs = 0;
        waitingRebinds = 0;
        backoffStep = 0;
        if (becameActive) {
            const int64_t renewBase = lastSubscribeNs > 0 ? lastSubscribeNs : nowNs;
            nextSubscribeNs = renewBase + kRenewSubscribeIntervalNs;
            if (nextSubscribeNs < nowNs) nextSubscribeNs = nowNs;
        }
        return becameActive;
    }

    // Records a non-gaze/empty OSC reply (e.g. ptFlags == 0): keeps track of peer liveness without
    // falsely transitioning active -> inactive every timeout cycle or resetting subscribe backoff.
    void OnEmptyPacketReceived(int64_t nowNs) { lastEmptyPacketNs = nowNs; }

    // Returns true on active -> inactive timeout transition (strictly past the active gaze
    // threshold: kFullValidTimeoutNs for a ptFlags==7 sample, otherwise kActiveTimeoutNs).
    // Next resubscribe is +kBackoffLadderNs[0] from the timeout transition; backoffStep advances
    // past that consumed rung so the wire retry cadence is 1.5s -> 2s -> 2s -> 2s with no repeat rung.
    bool OnTimeoutCheck(int64_t nowNs) {
        if (!active || lastPacketNs <= 0) return false;
        const int64_t threshold = lastPacketFullValid ? kFullValidTimeoutNs : kActiveTimeoutNs;
        if ((nowNs - lastPacketNs) <= threshold) return false;
        active = false;
        lastPacketFullValid = false;
        waitingSinceNs = nowNs;
        nextSubscribeNs = nowNs + kBackoffLadderNs[0];
        backoffStep = 1;
        return true;
    }

    // WSAECONNRESET (ICMP port unreachable): marks inactive and schedules next subscribe no earlier
    // than max(nowNs, lastSubscribeNs + kBackoffLadderNs[0]) so ICMP resets never cause sub-rung
    // busy retry spins.
    // Returns true if the receiver was active before the reset.
    bool OnConnReset(int64_t nowNs) {
        const bool wasActive = active;
        active = false;
        lastPacketFullValid = false;
        if (waitingSinceNs == 0) waitingSinceNs = nowNs;
        const int64_t base = lastSubscribeNs > 0 ? lastSubscribeNs : nowNs;
        nextSubscribeNs = std::max(nowNs, base + kBackoffLadderNs[0]);
        backoffStep = 1;
        return wasActive;
    }

    bool ShouldRebindSocket(int64_t nowNs) const {
        if (active || waitingSinceNs <= 0) return false;
        if (lastEmptyPacketNs > 0 && (nowNs - lastEmptyPacketNs) < kSocketRebindIdleNs) return false;
        const int64_t idleInterval = waitingRebinds >= 2 ? kMaxSocketRebindIdleNs : kSocketRebindIdleNs;
        return (nowNs - waitingSinceNs) >= idleInterval;
    }

    void OnSocketRebound(int64_t nowNs) {
        active = false;
        lastSubscribeNs = 0;
        nextSubscribeNs = nowNs;
        waitingSinceNs = nowNs;
        lastPacketFullValid = false;
        backoffStep = 0;
        if (waitingRebinds < 100) ++waitingRebinds;
    }

    // P1-8 session-inactive pause: clears active/waiting/idle timers idempotently so while the
    // session is inactive no timeout/rebind state accumulates and on resume the first subscribe
    // fires immediately (nextSubscribeNs = 0). WorkerLoop never calls ShouldSubscribe while paused.
    void ResetForSessionPause(int64_t nowNs) {
        (void)nowNs;
        active = false;
        lastSubscribeNs = 0;
        nextSubscribeNs = 0;
        lastPacketNs = 0;
        lastPacketFullValid = false;
        lastEmptyPacketNs = 0;
        waitingSinceNs = 0;
        waitingRebinds = 0;
        backoffStep = 0;
    }
};

// Pure transport decision actions shared by OscEyeReceiver::WorkerLoop and deterministic tests.
struct OscSourceTickActions {
    bool resetParserOnTimeout = false;  // Subscribe active->inactive timeout transition happened
    bool sendSubscribe = false;         // send kSubscribeMsg to 127.0.0.1:<source.port>
    bool rotateSocket = false;          // rotate Subscribe ephemeral local socket port
    bool pauseForSession = false;       // session inactive: subscriptions paused this tick
};

// Production transport policy used directly by WorkerLoop each iteration:
// - Listen hard isolation: NEVER touches scheduler (no ShouldSubscribe / ShouldRebindSocket /
//   OnTimeoutCheck / OnConnReset), never subscribes, never rotates/rebinds ports.
// - Subscribe while !sessionActive (P1-8): resets scheduler waiting/backoff state via
//   ResetForSessionPause and returns zero subscribe/rotate/timeout actions across any advance.
// - Subscribe while sessionActive: evaluates timeout, idle port rotation, then subscribe timer.
inline OscSourceTickActions TickOscSourceTransport(OscTransportMode mode, bool sessionActive,
                                                   OscSubscribeScheduler& scheduler, int64_t nowNs) {
    OscSourceTickActions actions{};
    if (mode == OscTransportMode::Listen) {
        return actions;  // Listen hard isolation: scheduler untouched, zero subscribe/rebind
    }
    if (!sessionActive) {
        scheduler.ResetForSessionPause(nowNs);
        actions.pauseForSession = true;
        return actions;
    }
    actions.resetParserOnTimeout = scheduler.OnTimeoutCheck(nowNs);
    actions.rotateSocket = scheduler.ShouldRebindSocket(nowNs);
    actions.sendSubscribe = actions.rotateSocket || scheduler.ShouldSubscribe(nowNs);
    return actions;
}

// Pure deterministic multi-source gaze arbiter: no sockets, no sleeps, all time via nowNs.
// Selection: among enabled sources with tracked gaze age in [0, threshold] (kActiveTimeoutNs base,
// kFullValidTimeoutNs for a ptFlags==7 full-confidence sample), smallest priority wins (ties
// broken by lowest config index). Poll() emits when winner changes or winner produced fresh gaze;
// on active->none transition emits center untracked ONCE.
class OscGazeArbiter {
   public:
    static constexpr int64_t kActiveTimeoutNs = OscSubscribeScheduler::kActiveTimeoutNs;
    static constexpr int64_t kFullValidTimeoutNs = OscSubscribeScheduler::kFullValidTimeoutNs;

    void ConfigurePriorities(const std::vector<int>& priorities, const std::vector<bool>& enabled = {}) {
        m_slots.assign(priorities.size(), Slot{});
        for (size_t i = 0; i < priorities.size(); ++i) {
            m_slots[i].priority = priorities[i];
            m_slots[i].enabled = enabled.empty() ? true : (i < enabled.size() ? enabled[i] : true);
        }
        m_selectedIndex = -1;
        m_prevPollWinner = -1;
        m_emittingActive = false;
    }

    void Configure(const std::vector<OscEyeSourceConfig>& sources) {
        std::vector<int> prios;
        std::vector<bool> enab;
        prios.reserve(sources.size());
        enab.reserve(sources.size());
        for (const auto& s : sources) {
            prios.push_back(s.priority);
            enab.push_back(s.enabled);
        }
        ConfigurePriorities(prios, enab);
    }

    void SetSourceEnabled(size_t index, bool enabled) {
        if (index >= m_slots.size()) return;
        m_slots[index].enabled = enabled;
        if (!enabled) ClearSourceGaze(index);
    }

    // Drops cached gaze for one source (e.g. socket rotation, rebind or timeout) without
    // changing its configured priority or enabled flag.
    void ClearSourceGaze(size_t index) {
        if (index >= m_slots.size()) return;
        m_slots[index].hasGaze = false;
        m_slots[index].active = false;
        m_slots[index].lastGazeFullValid = false;
        m_slots[index].lastGazeNs = 0;
        m_slots[index].lastGaze = {};
    }

    // Feeds valid tracked gaze (flags with at least one valid-eye bit). Untracked/flagless packets
    // never activate or refresh a source. fullValid marks a ptFlags==7 sample and selects the
    // longer kFullValidTimeoutNs grace in Select().
    void OnGaze(size_t index, const rc::GazePayload& gaze, int64_t nowNs, bool fullValid = false) {
        if (index >= m_slots.size() || !m_slots[index].enabled) return;
        if ((gaze.flags & (rc::kGazeLeftValid | rc::kGazeRightValid)) == 0) return;
        Slot& s = m_slots[index];
        s.lastGaze = gaze;
        s.lastGazeNs = nowNs;
        s.lastGazeFullValid = fullValid;
        s.hasGaze = true;
        ++s.seq;
    }

    // Updates slot active flags for nowNs and returns winning source index or -1. Does not
    // consume emission state.
    int Select(int64_t nowNs) {
        int best = -1;
        for (size_t i = 0; i < m_slots.size(); ++i) {
            Slot& s = m_slots[i];
            const int64_t age = nowNs - s.lastGazeNs;
            const int64_t threshold = s.lastGazeFullValid ? kFullValidTimeoutNs : kActiveTimeoutNs;
            s.active = s.enabled && s.hasGaze && age >= 0 && age <= threshold;
            // Priority smaller wins; strict '<' preserves lowest config index on equal priority.
            if (s.active && (best < 0 || s.priority < m_slots[best].priority)) best = int(i);
        }
        return best;
    }

    bool IsSourceActive(size_t index) const {
        return index < m_slots.size() && m_slots[index].active;
    }

    int SelectedIndex() const { return m_selectedIndex; }

    // Drives callback/selection decisions. Returns true (and fills outGaze) iff caller should
    // emit a callback: winner changed or winner produced a fresh packet, or active->none center.
    bool Poll(int64_t nowNs, rc::GazePayload& outGaze) {
        const int winner = Select(nowNs);
        m_selectedIndex = winner;
        if (winner >= 0) {
            Slot& s = m_slots[winner];
            const bool changed = (winner != m_prevPollWinner) || !m_emittingActive;
            const bool fresh = (s.seq != s.lastEmittedSeq);
            m_prevPollWinner = winner;
            m_emittingActive = true;
            if (changed || fresh) {
                s.lastEmittedSeq = s.seq;
                outGaze = s.lastGaze;
                return true;
            }
            return false;
        }
        m_prevPollWinner = -1;
        if (m_emittingActive) {
            m_emittingActive = false;
            outGaze = CenterUntrackedGaze();
            return true;
        }
        return false;
    }

    // Clears all per-source gaze/active state (used on SetSessionActive(false) pause). Returns
    // true and writes center untracked payload into outCenter iff an active winner was latched.
    bool Reset(rc::GazePayload& outCenter) {
        const bool hadActive = m_emittingActive;
        for (auto& s : m_slots) {
            s.active = false;
            s.hasGaze = false;
            s.lastGazeFullValid = false;
            s.lastGazeNs = 0;
            s.lastGaze = {};
            s.seq = 0;
            s.lastEmittedSeq = 0;
        }
        m_selectedIndex = -1;
        m_prevPollWinner = -1;
        m_emittingActive = false;
        if (hadActive) {
            outCenter = CenterUntrackedGaze();
            return true;
        }
        return false;
    }

    static rc::GazePayload CenterUntrackedGaze() {
        rc::GazePayload g{};
        g.flags = 0;
        g.reserved[0] = 0;
        g.reserved[1] = 0;
        g.reserved[2] = 0;
        g.gaze[0][0] = 0.0f;
        g.gaze[0][1] = 0.0f;
        g.gaze[0][2] = -1.0f;
        g.gaze[1][0] = 0.0f;
        g.gaze[1][1] = 0.0f;
        g.gaze[1][2] = -1.0f;
        return g;
    }

   private:
    struct Slot {
        int priority = 0;
        bool enabled = true;
        bool hasGaze = false;
        bool active = false;
        bool lastGazeFullValid = false;
        int64_t lastGazeNs = 0;
        rc::GazePayload lastGaze{};
        uint64_t seq = 0;
        uint64_t lastEmittedSeq = 0;
    };

    std::vector<Slot> m_slots;
    int m_selectedIndex = -1;
    int m_prevPollWinner = -1;
    bool m_emittingActive = false;
};

class OscEyeReceiver {
   public:
    using GazeCallback = std::function<void(const rc::GazePayload&)>;

    OscEyeReceiver() = default;
    ~OscEyeReceiver();

    OscEyeReceiver(const OscEyeReceiver&) = delete;
    OscEyeReceiver& operator=(const OscEyeReceiver&) = delete;

    struct Calibration {
        bool invertX = false;
        bool invertY = false;
        float offsetX = 0.0f;
        float offsetY = 0.0f;
        float gainX = 1.0f;
        float gainY = 1.0f;
    };

    void SetCallback(GazeCallback cb);
    void SetSessionActive(bool active) { m_sessionActive.store(active, std::memory_order_release); }
    // Live calibration update without tearing down sockets or restarting the worker thread (OSC-1).
    void UpdateCalibration(bool invertX, bool invertY, float offsetX, float offsetY, float gainX, float gainY);
    // Single-source Subscribe shortcut (priority 0). Delegates to ConfigureSources.
    void Configure(bool enabled, uint16_t port, bool invertX, bool invertY,
                   float offsetX = 0.0f, float offsetY = 0.0f, float gainX = 1.0f, float gainY = 1.0f);
    void ConfigureSources(const std::vector<OscEyeSourceConfig>& sources, bool invertX, bool invertY,
                          float offsetX = 0.0f, float offsetY = 0.0f,
                          float gainX = 1.0f, float gainY = 1.0f);
    void Stop();

    OscEyeStatus Status() const;
    std::vector<OscEyeSourceStatus> SourceStatuses() const;

    // Pure packet parser exposed for offline unit testing (no socket required).
    static bool ParsePacket(const uint8_t* data, size_t len, bool invertX, bool invertY,
                            OscEyeParserState& state, rc::GazePayload& outGaze,
                            std::string& outLastAddress, float& outNormX, float& outNormY,
                            bool& outUpdatedGaze,
                            float offsetX = 0.0f, float offsetY = 0.0f, float gainX = 1.0f, float gainY = 1.0f);

   private:
    // Single worker thread for all enabled sources. Sockets, parser states, schedulers and the
    // arbiter are owned exclusively by this worker thread. Worker never touches m_lifecycleMutex.
    void WorkerLoop(std::vector<OscEyeSourceConfig> sources);
    void StopLocked();  // requires m_lifecycleMutex held; never holds m_statusMutex/m_cbMutex across join
    Calibration ReadCalibration() const;

    // Lock order: m_lifecycleMutex -> m_statusMutex; m_lifecycleMutex -> m_calWriteMutex
    // (m_calWriteMutex, m_statusMutex, and m_cbMutex are leaf locks and never nested with each other).
    // Worker reads calibration via m_calSeq seqlock with a bounded m_calWriteMutex fallback and never touches m_lifecycleMutex.
    GazeCallback m_callback;
    std::mutex m_cbMutex;

    std::mutex m_lifecycleMutex;
    mutable std::mutex m_calWriteMutex;
    std::atomic<uint32_t> m_calSeq{0};
    Calibration m_cal{};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_workerAlive{false};
    std::atomic<bool> m_sessionActive{true};
    bool m_enabled = false;
    std::thread m_thread;

    mutable std::mutex m_statusMutex;
    OscEyeStatus m_status;
    std::vector<OscEyeSourceStatus> m_sourceStatuses;
    int64_t m_lastSelectedGazeNs = 0;
};

}  // namespace rcs
