#include "video_sender.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>

#include "rc/platform.h"

namespace rcs {

namespace {

// Default-on knobs with an env opt-out: only "0" disables; unset (or any other value) keeps on.
bool ReadEnvFlagDefaultOn(const char* name) {
    char* val = nullptr;
    if (_dupenv_s(&val, nullptr, name) != 0 || !val) { free(val); return true; }
    bool off = val[0] == '0' && val[1] == '\0';
    free(val);
    return !off;
}

struct PacingSync {
    std::mutex mutex;
    uint64_t epoch = 0;
};

std::mutex& PacingSyncTableMutex() {
    static std::mutex m;
    return m;
}

std::map<const VideoSender*, std::shared_ptr<PacingSync>>& PacingSyncTable() {
    static std::map<const VideoSender*, std::shared_ptr<PacingSync>> table;
    return table;
}

std::shared_ptr<PacingSync> GetPacingSync(const VideoSender* self) {
    std::lock_guard lock(PacingSyncTableMutex());
    auto& entry = PacingSyncTable()[self];
    if (!entry) entry = std::make_shared<PacingSync>();
    return entry;
}

void ErasePacingSync(const VideoSender* self) {
    std::lock_guard lock(PacingSyncTableMutex());
    PacingSyncTable().erase(self);
}

}  // namespace

VideoSender::VideoSender(rc::Connection* connection, uint8_t streamId, rc::VideoCodec codec, uint32_t maxBitrateKbps,
                         int fecPercent, bool adaptive, rc::StreamProfile profile)
    : m_connection(connection),
      m_packetizer(connection),
      m_streamId(streamId),
      m_codec(codec),
      m_targetKbps(maxBitrateKbps),
      m_maxKbps(maxBitrateKbps),
      m_adaptive(adaptive) {
    // On by default (see video_sender.h for the math); RINCAST_FEC_JOINT_BUDGET=0 /
    // RINCAST_QUEUE_PACING=0 turn either knob off for A/B.
    m_jointFecBudget = ReadEnvFlagDefaultOn("RINCAST_FEC_JOINT_BUDGET");
    m_queuePacing = ReadEnvFlagDefaultOn("RINCAST_QUEUE_PACING");
    m_baseFecPercent = fecPercent;
    const int64_t initNow = rc::NowNs();
    if (fecPercent >= 0) {
        m_fecState.Init(fecPercent, initNow);
        m_packetizer.SetFecPercent(m_fecState.currentPercent);
        m_dynamicFec.store(m_fecState.currentPercent, std::memory_order_relaxed);
    } else {
        m_packetizer.SetFecPercent(0);
        m_dynamicFec.store(0, std::memory_order_relaxed);
    }
    if (m_jointFecBudget || m_queuePacing) {
        RC_LOGI("Stream %u: experimental net opts jointFecBudget=%d queuePacing=%d",
                m_streamId, int(m_jointFecBudget), int(m_queuePacing));
    }
    SetProfile(profile);
    m_windowStartNs = initNow;
}

void VideoSender::SetProfile(rc::StreamProfile profile) {
    // The user's "how much delay do I accept" is the brake line, not an arbitrary
    // constant. The device's own idle queue is still added on top inside the guard.
    rc::QueueGuardConfig cfg = rc::GuardConfigFor(profile);
    // Adaptive explores quickly before the first congestion dip (10% per clean 5 s), then
    // settles into soft-ceiling hysteresis (5% per clean 30 s) to avoid periodic overshoot
    // around real link capacity; fixed bitrate creeps at 3% per minute.
    std::lock_guard lock(m_guardMutex);
    m_profile = profile;
    if (m_adaptive) {
        ApplyAdaptiveCeilingRiseConfig(cfg, m_adaptiveCeilingFound);
    }
    if (m_targetQueueMsOverride > 0.0) cfg.targetMs = m_targetQueueMsOverride;
    m_guard.Configure(cfg);
}

void VideoSender::SetTargetQueueMsOverride(double targetMs) {
    std::lock_guard lock(m_guardMutex);
    m_targetQueueMsOverride = (std::isfinite(targetMs) && targetMs > 0.0) ? targetMs : 0.0;
    rc::QueueGuardConfig cfg = rc::GuardConfigFor(m_profile);
    if (m_adaptive) {
        ApplyAdaptiveCeilingRiseConfig(cfg, m_adaptiveCeilingFound);
    }
    if (m_targetQueueMsOverride > 0.0) cfg.targetMs = m_targetQueueMsOverride;
    m_guard.Configure(cfg);
}

VideoSender::~VideoSender() {
    RequestStop();
    ErasePacingSync(this);
}

void VideoSender::StartAt(uint32_t kbps) {
    if (!m_adaptive) return;
    std::lock_guard lock(m_guardMutex);
    m_guard.SeedCeiling(std::min(kbps, m_maxKbps.load()), rc::NowNs());
}

void VideoSender::SetMaxBitrate(uint32_t kbps) {
    // The whole transition (new ceiling + guard config) runs under m_guardMutex so an
    // OnFeedback tick cannot overwrite the slow-probe reset with a state computed from the
    // previous ceiling.
    std::lock_guard lock(m_guardMutex);
    const uint32_t oldMax = m_maxKbps.exchange(kbps, std::memory_order_relaxed);
    m_targetKbps.store(kbps, std::memory_order_relaxed);
    if (m_adaptive && kbps > oldMax) {
        m_adaptiveCeilingFound = false;
        rc::QueueGuardConfig cfg = m_guard.Config();
        ApplyAdaptiveCeilingRiseConfig(cfg, false);
        m_guard.Configure(cfg);
    }
}

void VideoSender::SetPacingMode(int mode, int64_t frameBudgetNs) {
    auto pacing = GetPacingSync(this);
    std::lock_guard lock(pacing->mutex);
    ++pacing->epoch;
    m_pacingMode.store(mode, std::memory_order_relaxed);
    m_pacingBudgetNs.store(frameBudgetNs, std::memory_order_relaxed);
    switch (mode) {
        case 1: SetPacing(false); m_packetizer.SetPacingKbps(0); m_packetizer.SetPacingFrameBudgetNs(0); break;
        case 3:
            SetPacing(true);
            m_packetizer.SetPacingFrameBudgetNs(frameBudgetNs);
            break;
        default: SetPacing(true); m_packetizer.SetPacingFrameBudgetNs(0); break;  // follow
    }
    // The wire ceiling belongs to the burst mode only: leaving it behind would change
    // the follow modes' encoder target, and their behaviour must stay as it was.
    if (mode != 3) {
        m_wireCeiling.Reset();
        m_wireCapKbps.store(0, std::memory_order_relaxed);
    }
}

bool VideoSender::Send(const EncodedFrame& frame, const void* metadata, uint16_t metadataSize, uint8_t extraFlags,
                       double encodeMs, bool lossAnswer) {
    if (m_stopping.load(std::memory_order_acquire)) {
        m_lastSendFailure.store(SendFailureKind::Stopping, std::memory_order_relaxed);
        return false;
    }
    uint8_t flags = extraFlags;
    if (frame.keyframe) flags |= rc::kVideoKeyframe;
    const bool recovery = lossAnswer && !frame.keyframe;
    if (recovery) flags |= rc::kVideoRecovery;
    const uint32_t nextIndex = m_frameIndex + 1;
    // A33 (TASK-PACE-FOLLOW-2026-11-22, 2026-11-22): burst pacing bills min(the USER's
    // ceiling, the ADAPTIVE target), i.e. the billing rate follows the adaptive target
    // when it is pushed under the ceiling. The old rule - bill the user's ceiling
    // unconditionally - predates the A10 frame-granularity token bucket: back then an
    // encoded frame had to leave within its own frame period or the capacity-1 send
    // slot back-pressured the encoder and the queue climbed (205 ms at a 100 Mbps
    // ceiling). Under burst + token-bucket billing a frame no longer must, so keeping
    // the inflated rate only mattered when it hurt: with rate adaptation holding the
    // target under the ceiling on a collapsed link, the pacer kept releasing frames the
    // link could not carry - the real device's 479 ms send-side queue spike. Adaptive
    // off is a no-op: the target then IS the user's setting, so min(max, target) == max
    // == exactly the old bill. The selection lives in PaceBaseKbps (video_sender.h,
    // pure + tested); the legacy follow modes keep pacing from TargetBitrateKbps() so
    // remote paths and the follow control retain the old behavior. The encoder's
    // budget still obeys the guard in both modes.
    auto pacing = GetPacingSync(this);
    int paceMode = 0;
    uint64_t paceEpoch = 0;
    {
        std::lock_guard lock(pacing->mutex);
        paceMode = m_pacingMode.load(std::memory_order_relaxed);
        paceEpoch = pacing->epoch;
        if (m_pace) {
            const uint32_t paceBase = PaceBaseKbps(paceMode, m_maxKbps.load(), TargetBitrateKbps());
            const double measuredOverhead = paceMode == 3 ? m_wireCeiling.Overhead() : 0.0;
            uint32_t paceWireKbps = PaceWireRateKbps(paceBase, CurrentFecPercent(), measuredOverhead);
            if (m_queuePacing) {
                const double scale = QueuePacingScale(m_queueMs.load(std::memory_order_relaxed),
                                                      m_queueFloorMs.load(std::memory_order_relaxed));
                paceWireKbps = std::max<uint32_t>(1000u, uint32_t(double(paceWireKbps) * scale + 0.5));
            }
            m_packetizer.SetPacingKbps(paceWireKbps);
            if (paceMode == 3) {
                int64_t budgetNs = m_pacingBudgetNs.load(std::memory_order_relaxed);
                if (budgetNs <= 0) {
                    const double fps = m_measuredFps.load(std::memory_order_relaxed);
                    budgetNs = fps > 1.0 ? int64_t(1e9 / fps) : 11'100'000LL;
                }
                m_packetizer.SetPacingFrameBudgetNs(budgetNs);
            }
        }
    }
    // R4.2 & T-59: 1 s sliding-window wire-byte ceiling (burst mode only). The window
    // counts wire bytes (headers + FEC parity), returned directly from SendFrame under the
    // same single fecPct snapshot used to emit datagrams on the path.
    const uint32_t capKbps = m_maxKbps.load();
    const uint32_t refusedBefore = m_packetizer.SendFailures();
    size_t frameWireBytes = 0;
    const size_t sent = m_packetizer.SendFrame(m_streamId, m_codec, flags, nextIndex, metadata, metadataSize,
                                               frame.data.data(), frame.data.size(), &frameWireBytes);
    if (sent == 0) {
        if (!m_stopping.load(std::memory_order_acquire)) {
            const bool socketRefused = m_packetizer.SendFailures() != refusedBefore;
            if (!socketRefused) m_keyframeRequested = true;
            if (frame.keyframe || lossAnswer) {
                // The recovery frame left the pipeline without being committed: let the
                // next feedback arm a fresh episode instead of waiting out the window.
                std::lock_guard lossLock(m_lossMutex);
                m_recoveryArmedNs = 0;
            }
            m_lastSendFailure.store(
                socketRefused ? SendFailureKind::SocketRefused : SendFailureKind::OversizeOrInvalid,
                std::memory_order_relaxed);
            const int64_t now = rc::NowNs();
            if (now - m_lastSendFailLogNs > 5'000'000'000LL) {
                m_lastSendFailLogNs = now;
                if (socketRefused) {
                    RC_LOGW("Stream %u: frame not sent due to socket refusal (bytes=%zu, keyframe=%d, wire=%zu); skipping keyframe request",
                            m_streamId, frame.data.size(), int(frame.keyframe), frameWireBytes);
                } else {
                    RC_LOGW("Stream %u: frame not sent (bytes=%zu, keyframe=%d, wire=%zu); re-requesting keyframe",
                            m_streamId, frame.data.size(), int(frame.keyframe), frameWireBytes);
                }
            }
        } else {
            m_lastSendFailure.store(SendFailureKind::Stopping, std::memory_order_relaxed);
        }
        // A later fragment can fail after earlier ones already left. The headset keeps
        // assembling that index, so the next frame must not reuse it.
        if (m_packetizer.LastSendWasPartial()) ++m_frameIndex;
        return false;
    }
    m_frameIndex = nextIndex;
    {
        // 丢包恢复簿记：仅在帧成功发送后提交，避免超限被拒帧污染参考链恢复状态。
        std::lock_guard lossLock(m_lossMutex);
        if (frame.timestamp != ~uint64_t(0)) {
            m_sent[nextIndex % std::size(m_sent)] = {nextIndex, frame.timestamp};
        }
        if (frame.keyframe) m_lastKeyframe = nextIndex;
        if (frame.keyframe || lossAnswer) {
            m_lastRecovery = nextIndex;
            m_lastRecoveryNs = rc::NowNs();
            m_recoveryArmedNs = 0;
        }
    }
    // R4.2 (D-026): the ceiling acts on the ENCODER TARGET, never on already-encoded
    // frames. An earlier revision delayed a frame whose wire bytes would push the
    // trailing second over the ceiling: that held the wire ceiling but walked bench
    // submit->sent 5.88 -> 8.25 ms avg / 11.4 -> 49.0 ms p99 (G4.3 FAIL). The target
    // route keeps the latency untouched: the encoder is simply told what the wire
    // ceiling means in encoded bytes, and the NEXT frames are smaller.
    // T-59: skip WireCeiling accounting when SendFrame rejected early (frameWireBytes == 0)
    // so oversized (>2048 fragments) frames never pollute the overhead window with 0/enc.
    if (paceMode == 3 && capKbps > 0 && frameWireBytes > 0) {
        std::lock_guard paceLock(pacing->mutex);
        if (pacing->epoch == paceEpoch && m_pacingMode.load(std::memory_order_relaxed) == 3) {
            rc::WireCeiling::Snapshot snap;
            if (m_wireCeiling.OnFrame(rc::NowNs(), frameWireBytes, frame.data.size(), capKbps, snap))
                m_wireCapKbps.store(snap.encoderTargetKbps, std::memory_order_relaxed);
        }
    }

    const int64_t now = rc::NowNs();
    std::lock_guard lock(m_statsMutex);
    m_windowFrames++;
    m_windowBytes += frame.data.size();
    m_windowEncodeMs += encodeMs;
    const double elapsed = double(now - m_windowStartNs) / 1e9;
    if (elapsed >= 1.0) {
        m_stats.fps = m_windowFrames / elapsed;
        m_measuredFps.store(m_stats.fps, std::memory_order_relaxed);
        m_stats.mbps = double(m_windowBytes) * 8 / 1e6 / elapsed;
        m_stats.encodeMs = m_windowFrames ? m_windowEncodeMs / m_windowFrames : 0;
        m_stats.bitrateKbps = m_targetKbps;
        if (now - m_lastStatsLogNs > 3'000'000'000LL) {
            m_lastStatsLogNs = now;
            // Datagrams the socket refused never reached the path: they look like loss on
            // the headset and like nothing at all here. Worth showing in the regular line.
            // G10.4: the trailing network triad makes the picture complete on one
            // timeline - effective encoder target, queue the headset reports, and
            // measured loss. Leading fields stay byte-for-byte for the log parsers.
            const uint32_t refusedTotal = m_packetizer.SendFailures();
            const uint32_t refusedDelta =
                refusedTotal >= m_lastLoggedRefused ? (refusedTotal - m_lastLoggedRefused) : refusedTotal;
            m_lastLoggedRefused = refusedTotal;
            const uint32_t effectiveTarget = TargetBitrateKbps();
            const uint32_t wireCap = m_wireCapKbps.load(std::memory_order_relaxed);
            const double queueMs = m_queueMs.load(std::memory_order_relaxed);
            const double lossAvg = m_lossAvg.load(std::memory_order_relaxed);
            // A79 phase M (reading only): the send-side pacing backlog and the burst
            // overrun counter on the same line - the pair that separates "the clock was
            // pushed ahead by debt" (backlog high, overruns flat) from "the socket held
            // the burst back" (overruns climb). Appended after the leading fields, which
            // stay byte-for-byte for the log parsers (tools/logpair.py PC_THROUGHPUT,
            // tools/diagnostics/analyze_dual.py RE_THROUGHPUT - neither is end-anchored).
            const double backlogMs = double(m_packetizer.SendBacklogNs()) / 1e6;
            const uint32_t overruns = m_packetizer.BudgetOverruns();
            // Sticky per-frame boundary debt, appended last: what the last frame actually
            // waited for. sendBacklog above cannot say that from here - sampled right after
            // SendFrame it is this frame's own wire time minus its burst duration, so it is
            // positive for 89 % of samples whatever the link is doing.
            const double boundaryDebtMs = double(m_packetizer.LastBoundaryDebtNs()) / 1e6;
            // Log detail (Settings::logLevel): a fixed-period telemetry line, so it is
            // Debug and the standard tier drops it. The text is untouched - the leading
            // fields stay byte-for-byte for tools/logpair.py PC_THROUGHPUT and
            // tools/diagnostics/analyze_dual.py RE_THROUGHPUT, which read a log taken
            // at the "full" tier.
            if (refusedDelta) {
                RC_LOGD("Stream %u throughput: %.1f Mbps actual, %.0f fps, target %u kbps, %u datagrams refused, effective %u kbps, wireCap %u kbps, queue %.0f ms, loss %.1f%%, sendBacklog %.1f ms, overruns %u, boundaryDebt %.1f ms",
                        m_streamId, m_stats.mbps, m_stats.fps, m_targetKbps.load(), refusedDelta,
                        effectiveTarget, wireCap, queueMs, lossAvg * 100, backlogMs, overruns, boundaryDebtMs);
            } else {
                RC_LOGD("Stream %u throughput: %.1f Mbps actual, %.0f fps, target %u kbps, effective %u kbps, wireCap %u kbps, queue %.0f ms, loss %.1f%%, sendBacklog %.1f ms, overruns %u, boundaryDebt %.1f ms",
                        m_streamId, m_stats.mbps, m_stats.fps, m_targetKbps.load(),
                        effectiveTarget, wireCap, queueMs, lossAvg * 100, backlogMs, overruns, boundaryDebtMs);
            }
            // A81 M1+M2 (TASK-A81-LATENCY-BUDGET-UNITS-2026-11-23): what the profile trade
            // costs, and where the brake line actually sits. clientDecodeMs/clientLatencyMs
            // were collected into m_stats in OnFeedback and never printed; the capability
            // line lies (streamer.log 2026-11-23 01:43:33 pc.streamProfile=2 while
            // latency-first was in effect from 01:44:55 - 1407 dips against a 21 ms line).
            // dipAt mirrors queue_guard.h Update() from the LIVE config and the floor the
            // guard last saw - never a cached copy. cap 0 kbps = uncapped. n/a, not 0, when
            // the headset does not report: an old APK zero-fills decodeMs/totalLatencyMs
            // (client_session.cpp memcpys the truncated payload over the -1 defaults).
            rc::QueueGuardConfig cfg{};
            rc::StreamProfile profile = rc::StreamProfile::Balanced;
            {
                std::lock_guard guardLock(m_guardMutex);
                cfg = m_guard.Config();
                profile = m_profile;
            }
            const double floorMs = m_queueFloorMs.load(std::memory_order_relaxed);
            const double dipAt = std::max(cfg.targetMs + cfg.bandMs,
                                          (floorMs < 0 ? 0.0 : floorMs) + cfg.floorExtraMs);
            const char* profileName = profile == rc::StreamProfile::LowLatency ? "LowLatency"
                                    : profile == rc::StreamProfile::Quality    ? "Quality"
                                                                               : "Balanced";
            char decBuf[16], latBuf[16];
            if (m_stats.clientDecodeMs > 0) snprintf(decBuf, sizeof(decBuf), "%.1f", m_stats.clientDecodeMs);
            else snprintf(decBuf, sizeof(decBuf), "n/a");
            if (m_stats.clientLatencyMs > 0) snprintf(latBuf, sizeof(latBuf), "%.1f", m_stats.clientLatencyMs);
            else snprintf(latBuf, sizeof(latBuf), "n/a");
            // Same 3 s window as the throughput line above, so the same tier applies.
            RC_LOGD("Stream %u latency: clientDec %s ms, clientLat %s ms, queue %.1f ms, "
                    "profile=%s dipAt %.1f ms cap %u kbps aim %u kbps",
                    m_streamId, decBuf, latBuf, queueMs, profileName, dipAt,
                    m_congestionKbps.load(std::memory_order_relaxed),
                    m_adaptive ? m_maxKbps.load() : m_targetKbps.load());
        }
        m_windowFrames = 0;
        m_windowBytes = 0;
        m_windowEncodeMs = 0;
        m_windowStartNs = now;
    }
    m_lastSendFailure.store(SendFailureKind::None, std::memory_order_relaxed);
    m_lastFrameNs.store(now, std::memory_order_release);
    return true;
}

bool VideoSender::WantsFrame() {
    if (m_stopping.load(std::memory_order_acquire)) return false;
    if (m_keyframeRequested) return true;
    std::lock_guard lock(m_lossMutex);
    return m_lossPending;
}

bool VideoSender::BeginFrame(VideoEncoder& encoder) {
    if (m_stopping.load(std::memory_order_acquire)) {
        m_nextIsRecovery = false;
        return false;
    }
    if (m_oversizeKeyframe.exchange(false, std::memory_order_relaxed)) {
        encoder.OnOversizeKeyframe();
    }
    m_nextIsRecovery = false;
    bool keyframe = m_keyframeRequested.exchange(false);
    uint32_t good;
    uint64_t timestamp = 0;
    bool known = false;
    {
        std::lock_guard lock(m_lossMutex);
        if (!m_lossPending) return keyframe;
        m_lossPending = false;
        good = m_lossGoodFrame;
        const SentFrame& s = m_sent[good % std::size(m_sent)];
        // Frames before the newest keyframe can't be referenced any more.
        known = good != 0 && s.index == good && good >= m_lastKeyframe;
        timestamp = s.timestamp;
    }
    if (keyframe) return true;
    if (known && encoder.InvalidateAfter(timestamp)) {
        m_nextIsRecovery = true;
        return false;
    }
    return true;
}

void VideoSender::OnFeedback(const rc::VideoFeedbackPayload& rawFb, int64_t nowOverrideNs) {
    const int64_t now = nowOverrideNs > 0 ? nowOverrideNs : rc::NowNs();
    rc::VideoFeedbackPayload fb = rawFb;
    if (!std::isfinite(fb.queueDelayMs)) fb.queueDelayMs = -1.0f;
    if (!std::isfinite(fb.decodeMs) || fb.decodeMs < 0.0f) fb.decodeMs = 0.0f;
    if (!std::isfinite(fb.networkMs) || fb.networkMs < 0.0f) fb.networkMs = 0.0f;
    if (!std::isfinite(fb.totalLatencyMs) || fb.totalLatencyMs < 0.0f) fb.totalLatencyMs = 0.0f;

    // Only a request that actually starts a recovery is a new loss episode. Passing every
    // repetition straight to the guard bypassed the in-flight de-dup below and made one
    // lost frame look like sustained congestion (the 34 <-> 40 Mbps sawtooth, S3).
    bool keyframeEpisode = false;
    if (fb.requestKeyframe) {
        std::lock_guard lock(m_lossMutex);
        // The headset asks again until it gets something to resume from. If a keyframe
        // or recovery frame is already on its way (it hasn't completed anything that
        // new yet), this request predates it: answering again would only send another
        // one. If that frame got lost, the headset completes newer frames, or the
        // timeout passes, and the request counts again.
        // Scale in-flight dedup window with RTT (80 ms on LAN .. 300 ms on WAN) so a lost
        // IDR/recovery frame on low-RTT Wi-Fi recovers ~3.75x faster instead of freezing 300 ms.
        int64_t inFlightWindowNs = 300'000'000LL;
        if (m_connection) {
            const double rttMs = m_connection->Stats().rttMs;
            if (std::isfinite(rttMs) && rttMs > 0.0) {
                inFlightWindowNs = std::clamp(int64_t((rttMs * 3.0 + 60.0) * 1e6), 80'000'000LL, 300'000'000LL);
            }
        }
        // While the accepted recovery is still pending, being encoded or on the wire its
        // frame has not been committed yet (m_lastRecovery/m_lastRecoveryNs only move in
        // Send), so the armed timestamp covers that gap; repeats in it are the same
        // episode and must not arm a second recovery or feed the guard again.
        const bool pendingOrEncoding = m_lossPending ||
                                       (m_recoveryArmedNs != 0 && now - m_recoveryArmedNs < inFlightWindowNs);
        const bool inFlight = pendingOrEncoding ||
                              (m_lastRecovery != 0 && int32_t(fb.lastCompleteFrame - m_lastRecovery) < 0 &&
                               now - m_lastRecoveryNs < inFlightWindowNs);
        if (!inFlight) {
            m_lossPending = true;
            m_lossGoodFrame = fb.lastGoodFrame;
            m_recoveryArmedNs = now;
            keyframeEpisode = true;
        }
    }
    {
        std::lock_guard lock(m_statsMutex);
        m_stats.framesLost += fb.framesLost;
        m_stats.clientDecodeMs = fb.decodeMs;
        m_stats.clientLatencyMs = fb.totalLatencyMs;
    }
    // Signals for both modes: the queueing delay the headset measures is the main one
    // (a busy AP or an internet hop queues packets; the delay grows to hundreds of ms
    // before anything drops - loss alone is a late signal). Loss and the arrival rate
    // back it up (headsets that don't measure the delay have only lost frames).
    const uint64_t total = uint64_t(fb.fragmentsReceived) + uint64_t(fb.fragmentsLost);
    const double lossRate = total ? std::clamp(double(fb.fragmentsLost) / double(total), 0.0, 1.0) : 0.0;
    const bool measured = fb.queueDelayMs >= 0;
    if (measured) {
        const double queueDtSec = FeedbackDtSec(m_lastQueueStepNs, now);
        if (m_lastQueueStepNs <= 0 || now > m_lastQueueStepNs) m_lastQueueStepNs = now;
        const double prev = m_queueMs.load(std::memory_order_relaxed);
        m_queueMs.store(UpdateQueueEmaMs(prev, double(fb.queueDelayMs), queueDtSec),
                        std::memory_order_relaxed);
    }
    // Without frames in this report (a still desktop) there is nothing to judge by.
    const double q = measured ? m_queueMs.load(std::memory_order_relaxed) : -1;
    // The device's own floor: some decode queues run 10-15 ms even when the link is
    // idle. Absolute thresholds would ratchet the guard down forever on those. The
    // baseline jumps down instantly with q, and creeps up very slowly if a queue
    // stays high (a sustained floor raise is real, just slow to accept).
    if (q >= 0) {
        const double baselineDtSec = FeedbackDtSec(m_lastBaselineStepNs, now);
        if (m_lastBaselineStepNs <= 0 || now > m_lastBaselineStepNs) m_lastBaselineStepNs = now;
        m_queueBaselineMs = StepQueueBaselineMs(m_queueBaselineMs, q, baselineDtSec);
    }
    // Keep -1 until a real queue sample arrives so StreamGovernor Loop C does not mistake
    // "no telemetry yet" for a measured 0 ms idle baseline and slash targetQueueMs in half.
    const double queueFloor = m_queueBaselineMs;
    // Publish the exact queueFloor Update() receives; consumed by send-thread queue
    // pacing (QueuePacingScale), VideoSender::Stats() / StreamGovernor, and latency readout.
    m_queueFloorMs.store(queueFloor, std::memory_order_relaxed);
    if (fb.receivedKbps) m_receivedKbps = m_receivedKbps ? m_receivedKbps * 0.7 + fb.receivedKbps * 0.3 : fb.receivedKbps;
    {
        std::lock_guard lock(m_statsMutex);
        m_stats.queueMs = m_queueMs.load(std::memory_order_relaxed);
    }
    // Wi-Fi and mobile links lose the odd packet without being full: only sustained or
    // heavy loss counts. (Headsets that measure no delay have nothing better than lost frames.)
    const double prevLoss = m_lossAvg.load(std::memory_order_relaxed);
    // P3-1: short empty urgent windows freeze lossAvg (dt 0); after kLossIdleHoldSec of
    // idle the clock hands over incremental idle time so stale loss decays slowly.
    const double lossDtSec = AdvanceLossClock(m_lossClock, total > 0 || fb.framesLost > 0, now);
    const double lossAvg = UpdateLossAvg(prevLoss, total, fb.fragmentsLost, fb.framesLost, lossDtSec);
    m_lossAvg.store(lossAvg, std::memory_order_relaxed);
    // Loss-coupled parity (rc/adaptive_fec.h): guards the initial SteamVR/stream-start
    // burst, escalates immediately on even sub-1% fragment loss, and steps down with
    // hold + quiet hysteresis so micro-loss cannot trigger whole-frame IDR stalls.
    if (m_baseFecPercent >= 0 && (measured || total > 0 || fb.framesLost > 0)) {
        const auto fecRes = rc::AdaptiveFecStep(m_fecState, lossAvg, lossRate, fb.fragmentsLost, fb.framesLost,
                                                fb.fragmentsRecovered, now);
        if (fecRes.fecPercent != m_dynamicFec.exchange(fecRes.fecPercent)) {
            m_packetizer.SetFecPercent(fecRes.fecPercent);
            RC_LOGI("Stream %u: FEC %d%% (loss %.1f %%)", m_streamId, fecRes.fecPercent, lossAvg * 100);
        }
    }

    // One controller for both modes. Fixed bitrate aims at what the user asked for and the
    // guard only goes under it; adaptive aims at the maximum and lets the same guard find
    // what the path carries. The law, and why it is a target with a dead band rather than a
    // threshold, is in rc/queue_guard.h - it is simulated there too.
    //
    // The old adaptive branch (an AIMD with "cut when the queue passes floor+15, grow when
    // it drops under 5") is gone: on a device whose own queue runs at 10-30 ms the grow
    // condition never came true, so it cut forever and sank to its floor, and its cuts were
    // sized by the arrival rate - the spiral that walked 119 Mb/s to 17.5 in four steps.
    // The loss brake runs beside the guard: whichever cap is lower wins, and neither
    // side's climb can override the other's hold (the real link oscillated 88 <-> 99
    // Mbps for 12 minutes on loss-driven dips that the climb instantly undid).
    const uint32_t prevBrakeCap = m_brake.capKbps;
    rc::LossBrakeResult brake{};
    rc::QueueGuard::Result res{};
    uint32_t aim = 0;
    uint32_t minDivisor = 8;
    {
        std::lock_guard guardLock(m_guardMutex);
        // Read the ceiling under the same lock SetMaxBitrate writes it with, then step the
        // brake and guard from that snapshot: a concurrent SetMaxBitrate reset can no longer
        // be overwritten by a tick computed from the previous ceiling.
        aim = m_adaptive ? m_maxKbps.load(std::memory_order_relaxed) : m_targetKbps.load(std::memory_order_relaxed);
        brake = rc::LossBrakeStep(m_brake, lossAvg, aim, now);
        res = m_guard.Update(aim, q, queueFloor, keyframeEpisode, now, lossRate);
        if (m_adaptive) {
            const bool guardActive = res.capKbps > 0;
            const bool brakeActive = !brake.released && brake.capKbps > 0;
            const bool nextFound =
                NextAdaptiveCeilingFound(m_adaptiveCeilingFound, res.action, guardActive, brakeActive, brake.released);
            if (nextFound != m_adaptiveCeilingFound) {
                m_adaptiveCeilingFound = nextFound;
                rc::QueueGuardConfig cfg = m_guard.Config();
                ApplyAdaptiveCeilingRiseConfig(cfg, m_adaptiveCeilingFound);
                m_guard.Configure(cfg);
            }
        }
        minDivisor = std::max<uint32_t>(m_guard.Config().minDivisor, 1u);
    }
    const uint32_t guardCap = res.capKbps ? res.capKbps : UINT32_MAX;
    const uint32_t brakeCap = (!brake.released && brake.capKbps) ? brake.capKbps : UINT32_MAX;
    const uint32_t finalCap = guardCap < brakeCap ? guardCap : brakeCap;
    // R4.2 (D-026): the wire ceiling is NOT folded in here. The congestion cap stays
    // exactly what it was - the guard's cap and the brake's cap - so the follow modes
    // and the guard's own law are untouched. The wire ceiling rides on top of it in
    // TargetBitrateKbps() instead: that way it does not depend on the headset's
    // feedback cadence (the feedback-gated version never reached the encoder when
    // the reports were slow or absent - measured appliedKbps stayed at 100000).
    m_congestionKbps.store(finalCap == UINT32_MAX ? 0 : finalCap);
    // Sustained heavy loss means the path is below the user's ceiling - say it once
    // every 30 s so the setting vs. reality mismatch shows up in the log.
    if (lossAvg > 0.05) {
        if (!m_lossHeavySinceNs) m_lossHeavySinceNs = now;
        else if (now - m_lossHeavySinceNs > 30'000'000'000LL) {
            RC_LOGW("Stream %u: loss still %.1f %% at the 70 %% brake (path below the user's ceiling)",
                    m_streamId, lossAvg * 100);
            m_lossHeavySinceNs = now;
        }
    } else {
        m_lossHeavySinceNs = 0;
    }
    if (brake.changed) {
        if (brake.released) {
            RC_LOGI("Stream %u: loss brake released, back to %u kbps (loss %.1f %%)", m_streamId, aim,
                    lossAvg * 100);
        } else if (prevBrakeCap != 0 && brake.capKbps > prevBrakeCap) {
            RC_LOGD("Stream %u: loss brake climbed to %u kbps (loss %.1f %%)", m_streamId, brake.capKbps,
                    lossAvg * 100);
        } else {
            const int64_t holdSecs =
                std::max<int64_t>(0, (m_brake.holdUntilNs - now + 500'000'000LL) / 1'000'000'000LL);
            RC_LOGI("Stream %u: loss brake %s %u kbps (loss %.1f %%, hold %lld s)", m_streamId,
                    brake.capKbps < res.capKbps || res.capKbps == 0 ? "cut to" : "holds", brake.capKbps,
                    lossAvg * 100, (long long)holdSecs);
        }
    }
    if (res.action == rc::QueueGuard::Action::Dip) {
        m_lastDipNs = now;
        RC_LOGI("Stream %u: guard dip to %u kbps (queue %.0f ms, floor %.0f, loss %.1f %%)", m_streamId,
                res.capKbps, q, queueFloor, lossRate * 100);
    } else if (res.action == rc::QueueGuard::Action::Climb) {
        RC_LOGD("Stream %u: guard climbed to %u kbps", m_streamId, res.capKbps);
    } else if (res.action == rc::QueueGuard::Action::Released) {
        RC_LOGI("Stream %u: congestion guard released, back to %u kbps", m_streamId, aim);
    }
    // A guard that sits at the floor otherwise leaves nothing behind. The queue alone
    // cannot say whether the path is full or the estimate is stale - the arrival rate
    // can, so log both and let the next test answer it.
    if (res.capKbps && res.capKbps <= aim / minDivisor &&
        now - m_floorLogNs > 5'000'000'000LL) {
        m_floorLogNs = now;
        RC_LOGI("Stream %u: guard at the floor, queue %.0f ms, sending %u of %u kbps, arriving %.0f kbps",
                m_streamId, q, res.capKbps, aim, m_receivedKbps);
    }
    if (measured) m_lastFeedbackNs.store(now, std::memory_order_release);
}

VideoSenderStats VideoSender::Stats() {
    std::lock_guard lock(m_statsMutex);
    VideoSenderStats s = m_stats;
    s.lastFrameNs = m_lastFrameNs.load(std::memory_order_acquire);
    s.lastFeedbackNs = m_lastFeedbackNs.load(std::memory_order_acquire);
    s.queueFloorMs = m_queueFloorMs.load(std::memory_order_acquire);
    s.lossAvg = m_lossAvg.load(std::memory_order_relaxed);  // PLAN-AUTO-TUNE: the same read the throughput log already makes
    // framesLost stays a monotonic count of this sender's session; the one consumer that
    // shows it as a per-report delta (ClientSession's _tick) subtracts it there, so the
    // other Stats() readers (status JSON, auto-tune, 1 s diagnostics) no longer steal it.
    return s;
}

}  // namespace rcs
