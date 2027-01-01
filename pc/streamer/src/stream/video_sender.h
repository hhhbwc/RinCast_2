// Shared plumbing for desktop and VR streams: packetizing, keyframe requests,
// pacing and statistics. Rate adaptation is min(queue guard, loss brake).
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <utility>
#include <thread>
#include <vector>

#include "../encode/encoder.h"
#include "rc/adaptive_fec.h"
#include "rc/connection.h"
#include "rc/loss_brake.h"
#include "rc/queue_guard.h"
#include "rc/stream_profile.h"
#include "rc/video_transport.h"
#include "rc/wire_ceiling.h"

namespace rcs {

struct VideoSenderStats {
    double fps = 0;
    double encodeMs = 0;
    double mbps = 0;
    uint32_t bitrateKbps = 0;
    uint32_t framesLost = 0;
    double clientDecodeMs = 0;
    double clientLatencyMs = 0;
    double queueMs = -1;  // queueing delay on the way to the headset, -1 = unknown
    double lossAvg = 0;   // measured loss fraction 0..1 (PLAN-AUTO-TUNE signal, read-only)
    float qp = -1;        // the encoder's rolling mean QP, -1 = unknown
    uint32_t encWidth = 0, encHeight = 0;  // what is actually being encoded, 0 = unknown
    uint32_t srcWidth = 0, srcHeight = 0;  // what the game renders (before encodeScale), 0 = unknown
    double gameFps = 0, encFps = 0, droppedFps = 0;  // 10 s averages from the frame-flow log
    int64_t lastFrameNs = 0;     // last encoded frame handed to the sender, 0 = none
    int64_t lastFeedbackNs = 0;  // last usable headset feedback, 0 = none
    double queueFloorMs = -1;  // device's own idle queue (QueueGuard floor input), -1 = no feedback yet
    struct StageLatencyMs {
        double captureLockMaxMs = 0;    // lockWait 1 s window max
        double convertMaxMs = 0;        // convertBlock 1 s window max
        double encodeP50 = 0;
        double encodeP95 = 0;
        double encodeP99 = 0;
        double sendWaitP99 = 0;         // m_sendCv wait
        double lastBoundaryDebtMs = 0;  // burst token-bucket wait, last frame sticky value
        double captureLockP99 = 0;      // lockWait 1 s P99
        double convertP99 = 0;          // convertBlock 1 s P99
        double boundaryDebtP99 = 0;     // burst token-bucket wait 1 s P99
    };
    StageLatencyMs stageLatency;
};

// R4.2 (TASK-COMBO-SWEEP-2026-11-21) & T-59: the wire bytes one frame costs on the
// path - its payload fragments, their per-fragment headers, and one parity datagram per
// FEC group of >= 2 fragments (exactly what the packetizer puts on the wire, headers
// and FEC included). Delegates to rc::VideoFrameWireBytes so wire-ceiling accounting,
// packetizer billing, and offline sweeps share the single source of truth.
inline size_t FrameWireBytes(size_t fragPayload, size_t totalPayload, int fecPercent) {
    return rc::VideoFrameWireBytes(fragPayload, totalPayload, fecPercent);
}

// A33 (TASK-PACE-FOLLOW-2026-11-22): the billing base one Send feeds the pacer (the
// call site bills base x 1.08). Extracted verbatim from VideoSender::Send as a pure
// inline - the same pattern as FrameWireBytes above - because the real selection reads
// private atoms (m_maxKbps and the inputs of TargetBitrateKbps) and drives a private
// packetizer, i.e. it is not injectable from a test. In burst mode (3) the billing
// rate now follows the ADAPTIVE target: when the guard/loss brake push the target
// under the user's ceiling (link collapse), the old "bill the ceiling" rule kept
// releasing frames at a rate the sinking link cannot carry - the real device's 479 ms
// send-side queue spike. Under A10's frame-granularity token bucket an encoded frame
// no longer has to leave within its own frame period, so that old rationale is
// obsolete. Adaptive off is a no-op: the target then IS the user's setting, so
// min(max, target) == max == exactly the old value. The follow modes (mode != 3) never
// used the ceiling and keep pacing from the target as they always have.
inline uint32_t PaceBaseKbps(int pacingMode, uint32_t maxKbps, uint32_t targetKbps) {
    return pacingMode == 3 ? std::min(maxKbps, targetKbps) : targetKbps;
}

// Converts an encoded-bitstream pacing base (kbps) into a wire pacing rate (kbps) that
// covers fragment headers (~3%) plus active XOR FEC parity (1 / groupSize), preventing
// pacing backlog runaway when FEC escalates to 8%-12%, while preserving the exact 1.08x
// legacy multiplier at 0%-5% FEC.
inline uint32_t PaceWireRateKbps(uint32_t paceBaseKbps, int fecPercent, double measuredOverhead = 0.0) {
    const uint8_t group = rc::VideoFecGroupSize(fecPercent);
    const double fecOverhead = group >= 2 ? (1.0 / double(group)) : 0.0;
    const double structuralOverhead = 1.03 + fecOverhead;
    const double overhead = (std::isfinite(measuredOverhead) && measuredOverhead > 1.0)
                                ? std::max(structuralOverhead, measuredOverhead * 1.01)
                                : structuralOverhead;
    const double multiplier = std::clamp(std::max(1.08, overhead), 1.08, 1.35);
    return uint32_t(double(paceBaseKbps) * multiplier + 0.5);
}

// Joint FEC + bitrate budget: reserves active XOR FEC parity (1 / groupSize) out of
// wireBudgetKbps immediately when FEC escalates, avoiding 1 s WireCeiling lag and
// covering congested (cap < max) and follow/slowPath modes where WireCeiling is inactive.
inline uint32_t JointFecEncoderBudgetKbps(uint32_t wireBudgetKbps, int fecPercent) {
    if (wireBudgetKbps == 0) return 0;
    const uint8_t group = rc::VideoFecGroupSize(fecPercent);
    if (group < 2) return wireBudgetKbps;
    const double denom = 1.0 + (1.0 / double(group));
    return std::max<uint32_t>(1000u, uint32_t(double(wireBudgetKbps) / denom + 0.5));
}

// Queue-aware pacing trim: gently trims pacing headroom (1.0 -> 0.92 across +4..+15 ms
// excess queue above floor) to drain AP queues proactively. No-op when queue <= floor + 4 ms
// or when queue telemetry is absent (< 0).
inline double QueuePacingScale(double queueMs, double queueFloorMs) {
    if (!std::isfinite(queueMs) || queueMs < 0.0) return 1.0;
    const double floor = (std::isfinite(queueFloorMs) && queueFloorMs > 0.0) ? queueFloorMs : 0.0;
    const double excess = queueMs - floor;
    if (excess <= 4.0) return 1.0;
    const double t = std::clamp((excess - 4.0) / 11.0, 0.0, 1.0);
    return 1.0 - 0.08 * t;
}

enum class SendFailureKind { None, Stopping, SocketRefused, OversizeOrInvalid };

inline SendFailureKind ClassifySendFailure(bool stopping, size_t sent,
                                           uint32_t refusedBefore, uint32_t refusedAfter) {
    if (stopping) return SendFailureKind::Stopping;
    if (sent > 0) return SendFailureKind::None;
    return refusedAfter != refusedBefore ? SendFailureKind::SocketRefused
                                         : SendFailureKind::OversizeOrInvalid;
}

// Elapsed seconds between consecutive feedback samples, bounded to [0, 1] s.
// First sample (prevNs <= 0) defaults to 0.1 s (legacy 10 Hz cadence); reverse
// or duplicate timestamps return 0.0 s so state cannot step backward.
inline double FeedbackDtSec(int64_t prevNs, int64_t nowNs) {
    if (prevNs <= 0) return 0.1;
    if (nowNs <= prevNs) return 0.0;
    return std::clamp(double(nowNs - prevNs) / 1e9, 0.0, 1.0);
}

// Time-normalized queue floor tracker: drops instantly with queueMs (or seeds when
// prevBaselineMs < 0), otherwise climbs at +0.1 ms/s (+0.01 ms per 100 ms step),
// preventing 5 ms urgent feedback bursts from inflating the floor 20x faster.
inline double StepQueueBaselineMs(double prevBaselineMs, double queueMs, double dtSec) {
    if (!std::isfinite(queueMs) || queueMs < 0.0) {
        return (std::isfinite(prevBaselineMs) && prevBaselineMs >= 0.0) ? prevBaselineMs : -1.0;
    }
    if (!std::isfinite(prevBaselineMs) || prevBaselineMs < 0.0 || queueMs < prevBaselineMs) {
        return queueMs;
    }
    const double dt = std::isfinite(dtSec) ? std::clamp(dtSec, 0.0, 1.0) : 0.0;
    return std::min(queueMs, prevBaselineMs + 0.1 * dt);
}

// Time-normalized queue EMA (tau = -0.1 / ln(0.6) ~= 0.1958 s -> alpha == 0.4 at
// 100 ms, matching legacy 0.6*prev + 0.4*sample while staying invariant to 5 ms bursts).
inline double UpdateQueueEmaMs(double prevQueueMs, double sampleQueueMs, double dtSec) {
    if (!std::isfinite(sampleQueueMs) || sampleQueueMs < 0.0) {
        return (std::isfinite(prevQueueMs) && prevQueueMs >= 0.0) ? prevQueueMs : -1.0;
    }
    if (!std::isfinite(prevQueueMs) || prevQueueMs < 0.0) return sampleQueueMs;
    const double dt = std::isfinite(dtSec) ? std::clamp(dtSec, 0.0, 1.0) : 0.0;
    if (dt <= 0.0) return prevQueueMs;
    const double tau = -0.1 / std::log(0.6);
    const double alpha = 1.0 - std::exp(-dt / tau);
    return prevQueueMs * (1.0 - alpha) + sampleQueueMs * alpha;
}

// Time-normalized loss EMA (tau = -0.1 / ln(0.8) ~= 0.4481 s -> alpha == 0.2 at
// 100 ms). Empty windows carry no evidence about the path: UpdateLossAvg receives
// dtSec == 0 during the kLossIdleHoldSec freeze window (short 5 ms urgent bursts must
// not decay real loss out of LossBrake / AdaptiveFec) and the incremental idle time
// beyond that window afterwards, which decays stale loss slowly (tau kLossIdleTauSec,
// P3-1) so it cannot hold LossBrake or the 30 s heavy-loss warning across an idle desktop.
inline constexpr double kLossIdleHoldSec = 0.5;
inline constexpr double kLossIdleTauSec = 5.0;

// Network-thread-only clock for the loss EMA (see kLossIdleHoldSec).
struct LossClockState {
    int64_t lastStepNs = 0;         // last non-empty loss sample
    int64_t idleStartNs = 0;        // first empty window after a non-empty sample
    int64_t idleDecayAnchorNs = 0;  // end of the freeze window; idle decay time runs from here
};

// Returns the dtSec to hand to UpdateLossAvg for this feedback and advances the clock:
//  - non-empty window: elapsed since the previous non-empty sample (legacy FeedbackDtSec)
//  - empty window during the first kLossIdleHoldSec of idle: 0.0 (freeze)
//  - empty window after that: incremental idle time past the freeze window (clamped to 1 s)
inline double AdvanceLossClock(LossClockState& st, bool hasSample, int64_t nowNs) {
    if (hasSample) {
        const double dt = FeedbackDtSec(st.lastStepNs, nowNs);
        if (st.lastStepNs <= 0 || nowNs > st.lastStepNs) st.lastStepNs = nowNs;
        st.idleStartNs = 0;
        st.idleDecayAnchorNs = 0;
        return dt;
    }
    if (st.lastStepNs <= 0 || nowNs <= st.lastStepNs) return 0.0;
    if (st.idleStartNs <= 0) st.idleStartNs = nowNs;
    const int64_t holdNs = int64_t(kLossIdleHoldSec * 1e9);
    if (nowNs - st.idleStartNs < holdNs) return 0.0;
    if (st.idleDecayAnchorNs <= 0) st.idleDecayAnchorNs = st.idleStartNs + holdNs;
    const double dt = double(nowNs - st.idleDecayAnchorNs) / 1e9;
    if (nowNs > st.idleDecayAnchorNs) st.idleDecayAnchorNs = nowNs;
    return std::isfinite(dt) ? std::clamp(dt, 0.0, 1.0) : 0.0;
}

inline double UpdateLossAvg(double prevLossAvg, uint64_t totalFrags, uint32_t lostFrags,
                            uint32_t framesLost, double dtSec) {
    const double safePrev = std::isfinite(prevLossAvg) ? std::clamp(prevLossAvg, 0.0, 1.0) : 0.0;
    const double dt = std::isfinite(dtSec) ? std::clamp(dtSec, 0.0, 1.0) : 0.0;
    if (totalFrags == 0 && framesLost == 0) {
        if (dt <= 0.0) return safePrev;  // short urgent empty window: freeze
        const double alpha = 1.0 - std::exp(-dt / kLossIdleTauSec);
        return std::clamp(safePrev * (1.0 - alpha), 0.0, 1.0);
    }
    const double lossRate = totalFrags ? std::clamp(double(lostFrags) / double(totalFrags), 0.0, 1.0) : 0.0;
    if (dt <= 0.0) return safePrev;
    const double tau = -0.1 / std::log(0.8);
    const double alpha = 1.0 - std::exp(-dt / tau);
    return std::clamp(safePrev * (1.0 - alpha) + lossRate * alpha, 0.0, 1.0);
}

// P5: adaptive ceiling-probe cadence helper shared by SetProfile, SetMaxBitrate, and
// OnFeedback. Before a congestion ceiling is found, adaptive probes quickly (10% / 5 s);
// once QueueGuard dips or LossBrake caps, it slows to soft-ceiling hysteresis (5% / 30 s).
inline void ApplyAdaptiveCeilingRiseConfig(rc::QueueGuardConfig& cfg, bool ceilingFound) {
    if (ceilingFound) {
        cfg.ceilingRiseNs = 30'000'000'000LL;
        cfg.ceilingRisePercent = 5;
    } else {
        cfg.ceilingRiseNs = 5'000'000'000LL;
        cfg.ceilingRisePercent = 10;
    }
}

// P5: pure state transition for m_adaptiveCeilingFound across QueueGuard and LossBrake.
// Enters slow-probe when either QueueGuard dips or LossBrake actively caps; returns to
// fast-probe only once both controllers are released (QueueGuard::Action::Released with
// LossBrake inactive, or LossBrake release while QueueGuard is not actively capping), so
// releasing one controller never drops slow-probe while the other is still capping.
inline bool NextAdaptiveCeilingFound(bool currentFound, rc::QueueGuard::Action guardAction,
                                     bool guardActive, bool brakeActive, bool brakeReleased) {
    if (guardAction == rc::QueueGuard::Action::Dip || brakeActive) {
        return true;
    }
    if (guardAction == rc::QueueGuard::Action::Released) {
        return false;
    }
    if (brakeReleased && !guardActive) {
        return false;
    }
    return currentFound;
}

class VideoSender {
   public:
    VideoSender(rc::Connection* connection, uint8_t streamId, rc::VideoCodec codec, uint32_t maxBitrateKbps,
                int fecPercent, bool adaptive, rc::StreamProfile profile = rc::StreamProfile::Balanced);
    ~VideoSender();

    // Sends one encoded frame with metadata. Returns false if dropped (>2048 fragments) or stopping.
    bool Send(const EncodedFrame& frame, const void* metadata, uint16_t metadataSize, uint8_t extraFlags,
              double encodeMs) {
        return Send(frame, metadata, metadataSize, extraFlags, encodeMs, TakeRecovery());
    }
    // For sending on another thread than the encoding: whether the frame BeginFrame was just
    // called for answers a loss (kVideoRecovery). Take it right after encoding, pass it to Send.
    bool TakeRecovery() { return std::exchange(m_nextIsRecovery, false); }
    bool Send(const EncodedFrame& frame, const void* metadata, uint16_t metadataSize, uint8_t extraFlags,
              double encodeMs, bool recovery);

    void RequestKeyframe() { m_keyframeRequested = true; }
    void RequestStop() {
        m_stopping.store(true, std::memory_order_release);
        m_packetizer.RequestStop();
    }
    bool IsStopping() const { return m_stopping.load(std::memory_order_acquire); }
    SendFailureKind LastSendFailure() const { return m_lastSendFailure.load(std::memory_order_relaxed); }
    void NotifyOversizeKeyframe() { m_oversizeKeyframe.store(true, std::memory_order_relaxed); }
    // A26 (stale-frame flush): after dropping an expired frame, the sender wipes the
    // pacer's billing so the next frame leaves at once instead of repaying the
    // backlog's debt (rc/stale_flush.h). Send-thread only, same as Send.
    void ResetPacingDebt(int64_t nowNs) { m_packetizer.ResetPacingDebtNs(nowNs); }
    // A79 phase M (stale-flush attribution, reading only): the packetizer's pacing
    // readouts, so the stream diag lines can print them. SendBacklogNs reads a relaxed
    // snapshot the send thread publishes at the burst-mode anchor point; BudgetOverruns
    // is an existing relaxed counter. Both are race-free from any thread, no new lock.
    int64_t SendBacklogNs() const { return m_packetizer.SendBacklogNs(); }
    uint32_t BudgetOverruns() const { return m_packetizer.BudgetOverruns(); }
    // Sticky boundary debt of the last burst-mode frame (video_transport.h): the wait the
    // frame actually incurred, readable from any thread at any phase.
    int64_t BoundaryDebtNs() const { return m_packetizer.LastBoundaryDebtNs(); }
    // True if the headset is waiting for a frame (keyframe or loss recovery), so one
    // should be encoded even if the picture didn't change.
    bool WantsFrame();
    // Call right before encoding; returns whether to force a keyframe. A loss the
    // headset reported is answered by invalidating the lost frames in the encoder when
    // it can, so the next frame is a normal-sized one flagged kVideoRecovery.
    bool BeginFrame(VideoEncoder& encoder);

    void OnFeedback(const rc::VideoFeedbackPayload& fb, int64_t nowOverrideNs = 0);
    int CurrentFecPercent() const { return m_dynamicFec.load(std::memory_order_relaxed); }
    // Bitrate the encoder should use now (changes when the guard caps).
    uint32_t TargetBitrateKbps() const {
        const uint32_t cap = m_congestionKbps.load();
        const uint32_t t = m_targetKbps.load();
        const uint32_t base = cap ? std::min(cap, t) : t;
        // R4.2 (D-026): in burst mode the user's ceiling is a WIRE ceiling, so the
        // encoder target is the ceiling converted into encoded bytes. The cap is 0 in
        // the follow modes, so their behaviour is exactly as before.
        const uint32_t wire = m_wireCapKbps.load(std::memory_order_relaxed);
        uint32_t effective = wire && wire < base ? wire : base;
        if (m_jointFecBudget) {
            const uint32_t joint = JointFecEncoderBudgetKbps(base, CurrentFecPercent());
            if (joint < effective) effective = joint;
        }
        return effective;
    }
    void SetMaxBitrate(uint32_t kbps);
    // The preference behind the automatic-bitrate switch. Maps to the guard's
    // latency budget before the first frame; the UI can call it at runtime too.
    void SetProfile(rc::StreamProfile profile);
    // AUTO loop C: override the guard's queue brake line (targetQueueMs). 0 or a
    // non-positive value returns the guard to the rung's own targetQueueMs.
    void SetTargetQueueMsOverride(double targetMs);
    rc::StreamProfile Profile() const {
        std::lock_guard lock(m_guardMutex);
        return m_profile;
    }
    // 把每帧的包铺开在时间上发，而不是一口气打出去（局域网和互联网都用）：
    // Wi-Fi 的浅队列会被整帧突发打爆。必须在 Start 之前设好。
    void SetPacing(bool pace) { m_pace = pace; }
    // Pacing mode (PLAN-pacing-fix, burst semantics A10): 0 auto (session resolves),
    // 1 off, 2 follow the guard cap (the legacy self-locking behavior), 3 burst (frame
    // budget: the frame's fragments leave back-to-back and the user's ceiling is kept
    // BETWEEN frames as a frame-granularity token bucket - the next frame starts no
    // earlier than the running frame's wire bytes at the ceiling).
    // frameBudgetNs > 0 is an explicit override (bench); 0 = the sender's measured fps.
    void SetPacingMode(int mode, int64_t frameBudgetNs);
    // Adaptive only: begin below the maximum and let the guard explore upward. The ceiling
    // is where the climb stops, so seeding it is what makes the start point mean anything.
    void StartAt(uint32_t kbps);

    void SetStageLatency(const VideoSenderStats::StageLatencyMs& stageLatency) {
        std::lock_guard lock(m_statsMutex);
        m_stats.stageLatency = stageLatency;
    }
    VideoSenderStats Stats();
    uint8_t StreamId() const { return m_streamId; }

   private:
    rc::Connection* m_connection;
    rc::VideoPacketizer m_packetizer;
    const uint8_t m_streamId;
    const rc::VideoCodec m_codec;
    std::atomic<bool> m_keyframeRequested{true};
    std::atomic<bool> m_oversizeKeyframe{false};
    std::atomic<bool> m_stopping{false};
    std::atomic<SendFailureKind> m_lastSendFailure{SendFailureKind::None};
    std::atomic<uint32_t> m_targetKbps;
    // Protects m_guard and m_profile across SetProfile/Send (sender thread) and OnFeedback
    // (network receive thread). Leaf mutex: never acquire other locks while held.
    mutable std::mutex m_guardMutex;
    // Fixed-bitrate guard (OnFeedback): holds the rate under what the path carries by
    // watching the queue the headset reports. Its law and the measurements behind it live
    // in rc/queue_guard.h; this class only owns the timing and the logging around it.
    rc::QueueGuard m_guard;
    // Loss-side brake (loss_brake.h): the guard watches the queue, this watches
    // actual loss and HOLDS the rate down after a loss cut. Both caps are taken
    // together; neither one's climb may override the other's hold.
    rc::LossBrakeState m_brake;
    int64_t m_lossHeavySinceNs = 0;  // when the current >5% loss episode began
    std::atomic<uint32_t> m_congestionKbps{0};  // mirror of m_guard.Cap() for the sender side
    int64_t m_lastDipNs = 0;         // network thread only
    int m_baseFecPercent = -1;       // the setting's FEC; network thread only
    rc::AdaptiveFecState m_fecState; // network thread only (startup guard + stepped hold/cooldown)
    std::atomic<int> m_dynamicFec{-1};  // what the packetizer currently runs; written on network thread
    int64_t m_floorLogNs = 0;        // network thread only
    double m_queueBaselineMs = -1;   // the device's own queue floor; network thread only
    int64_t m_lastQueueStepNs = 0;   // network thread only
    int64_t m_lastBaselineStepNs = 0;  // network thread only
    LossClockState m_lossClock;      // network thread only (P3-1 loss EMA clock)
    std::atomic<uint32_t> m_maxKbps;  // read from two threads (feedback and send)
    bool m_adaptive;
    bool m_jointFecBudget = false;
    bool m_queuePacing = false;
    rc::StreamProfile m_profile = rc::StreamProfile::Balanced;
    double m_targetQueueMsOverride = 0.0;  // guarded by m_guardMutex; 0 = rung default (AUTO loop C)
    bool m_adaptiveCeilingFound = false;  // guarded by m_guardMutex: slows ABR ceiling probes after first dip
    std::atomic<bool> m_pace{false};
    std::atomic<int> m_pacingMode{0};
    std::atomic<int64_t> m_pacingBudgetNs{0};
    std::atomic<double> m_measuredFps{0};  // the send-side copy of the stats fps
    // A64: written on the network thread (OnFeedback), read by the send thread's 3 s
    // log and by Stats() on the stats thread (auto-tune). Relaxed is right: this is a
    // smoothed measurement, not a happens-before edge.
    std::atomic<double> m_lossAvg{0};
    uint32_t m_frameIndex = 0;
    int64_t m_lastSendFailLogNs = 0;  // send thread only; throttles the frame-not-sent warning

    // R4.2: the 1 s wire-byte ceiling (burst mode only). The user's setting is a WIRE
    // ceiling, so the encoder has to be given the encoded equivalent; the conversion
    // (and the hysteresis that keeps the encoder from being reconfigured ten times a
    // second) lives in rc/wire_ceiling.h. The controller is send-thread only; the
    // target it publishes is read by whoever asks the encoder for a bitrate.
    rc::WireCeiling m_wireCeiling;
    std::atomic<uint32_t> m_wireCapKbps{0};  // 0 = no wire cap; >0 = the encoder target

    // Loss recovery (OnFeedback runs on the network thread, the rest on the stream thread).
    std::mutex m_lossMutex;
    bool m_lossPending = false;
    uint32_t m_lossGoodFrame = 0;      // newest frame the headset decoded cleanly
    uint32_t m_lastKeyframe = 0;       // frame index of the newest keyframe sent
    uint32_t m_lastRecovery = 0;       // newest keyframe or recovery frame sent
    int64_t m_lastRecoveryNs = 0;
    int64_t m_recoveryArmedNs = 0;     // newest recovery episode accepted, until its frame is sent or refused
    bool m_nextIsRecovery = false;
    struct SentFrame {
        uint32_t index = 0;
        uint64_t timestamp = 0;  // EncodedFrame::timestamp
    };
    SentFrame m_sent[64];

    std::mutex m_statsMutex;
    int64_t m_windowStartNs = 0;
    uint32_t m_windowFrames = 0;
    uint64_t m_windowBytes = 0;
    double m_windowEncodeMs = 0;
    VideoSenderStats m_stats;
    int64_t m_lastStatsLogNs = 0;
    uint32_t m_lastLoggedRefused = 0;
    std::atomic<double> m_queueMs{-1};  // smoothed queueing delay reported by the headset
    // Exact queueFloor passed to the guard's Update(); drives send-thread queue pacing,
    // AUTO StreamGovernor baseline, and the latency readout (m_queueBaselineMs is network-thread only).
    std::atomic<double> m_queueFloorMs{-1};  // -1 = no feedback report yet
    std::atomic<int64_t> m_lastFrameNs{0};
    std::atomic<int64_t> m_lastFeedbackNs{0};
    double m_receivedKbps = 0;        // smoothed rate that actually arrives
};

}  // namespace rcs
