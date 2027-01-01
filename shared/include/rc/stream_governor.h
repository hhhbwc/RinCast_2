#pragma once

// AUTO stream governor (2026-12-26, r15). The stream profile's numbers (QP floor, the fill
// ladder's VBV floor rung, the queue brake line) are fixed guesses that fit one setup
// and cap better ones. The governor turns the telemetry the session already collects
// into three dynamic knobs:
//   Loop A - QP floor servo: when the encoder sits pinned at the floor while the wire
//            is far below the ceiling, the floor itself is costing picture quality.
//            Step it down slowly (10 s of continuous evidence). The rung's own floor is
//            the CEILING of the servo: pressure walks the floor back up to it, one step
//            per tick, and never past it. Raising a min-QP above the profile default is
//            not this loop's job (the profile ladder owns that) and a one-tick "pressure"
//            sample must never be able to ratchet the picture softer than the profile the
//            user is on. Dead band: fill 0.80..0.95, decode 0.85x..1.0x of its budget.
//   Loop B - frame-rate rung / VBV gate: fill mode may only drop the rung below
//            FillFloorRung(nominal, vbvPct) while the path is provably calm (5 s
//            continuous, immediate close on any pressure sign). VBV follows the rung
//            on that path so the per-frame budget can never exceed the bucket
//            (the D-034 QP-breathing root). Encoder and decoder are judged against the
//            frame interval at the MEASURED fps: at 24 fps a 14 ms decode keeps up, at
//            72 Hz the same number is a decoder at its wall. A fixed "x% of the nominal
//            period" budget kept this gate shut on a PC whose encoder needs 12 ms at any
//            preset.
//   Loop C - queue brake line: targetQueueMs = clamp(device idle queue + rung
//            floorExtraMs, 15, 60) instead of the profile constant. The baseline creeps
//            (min-tracker, +0.1 ms/s), so the line is only republished once it moved by
//            kBrakeStepMs - not on every 1e-6 ms of drift.
// Encode time is deliberately NOT evidence for the QP floor: min-QP does not change how
// long a frame takes to encode (the 2026-12-25 device log: 8-10 of the 12 ms per frame is
// the driver waiting for a game-loaded GPU, the same at every preset), so feeding it in
// can only ratchet. The preset latency gate (encode_time_budget.h) owns encode latency.
// Pure arithmetic + timers passed in as nowNs: no clock, no GPU, no device, so the
// offline core tests drive this exact class.

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "rc/stream_profile.h"

namespace rc {

// r33 T2.4 (D2): motion-pressure policy. The default keeps the legacy burst floor-up / gate
// veto; PreserveMotionQuality leaves the motion signal as a diagnostic only (no floor-up, no
// gate close/open veto).
enum class MotionPressurePolicy {
    CapBurstFloorUp,
    PreserveMotionQuality,
};

struct StreamGovernorInput {
    double wireMbps = -1.0;        // measured wire rate, <= 0 unknown
    double ceilingKbps = 0.0;      // user ceiling, <= 0 unknown
    double qp = -1.0;              // rolling mean QP on the H.264/HEVC scale (AV1 /4 upstream), < 0 unknown
    double queueMs = -1.0;         // headset-reported queueing delay, < 0 unknown
    double loss = -1.0;            // measured loss fraction 0..1, < 0 unknown
    double decodeMs = -1.0;        // headset decode cost, <= 0 unknown
    double decodeBudgetMs = 0.0;   // <= 0 unknown. Loop A compares against it as given:
                                   // pass the budget at the delivered fps (autoscale.h
                                   // EffectiveDecodeBudgetMs), not always the nominal one.
    double encodeMs = -1.0;        // PC encode mean, <= 0 unknown (Loop B utilisation)
    double encodeBudgetMs = 0.0;   // carried for the caller's log line only; not evidence
    double fps = 0.0;              // measured encoded fps: the rate encoder AND decoder keep up with
    double nominalFps = 0.0;       // requested fps (the fallback when fps is unknown)
    double queueBaselineMs = -1.0; // device's own idle queue (QueueGuard baseline), < 0 unknown
    bool streamActive = false;     // false while paused / disconnected: no stepping
    int rungId = -1;               // 0 LowLatency / 1 Balanced / 2 Quality; invalid = keep current
    uint32_t floorMin = 0;         // device tune: lowest floor the servo may try, 0 = kMinFloor
    bool fillModeEnabled = true;   // false closes Loop B and suppresses gate opens (default true for compatibility)
    double motionPressure = 0.0;    // optional content-movement / complexity signal, normalised 0..1; 0 = unknown /
                                   // disabled (default: existing callers do not assign it, and the governor
                                   // behaves exactly as before this hook). Future producer: the motion-field
                                   // aggregation (r33 P1-5); do not wire it into vr_stream / client_session
                                   // until a real-device A/B has validated the threshold. Counts as pressure
                                   // only inside the on/off hysteresis band; NaN / negative / >1.0 are 0.
    MotionPressurePolicy motionPolicy = MotionPressurePolicy::CapBurstFloorUp;
};

struct StreamGovernorOutput {
    // Loop A. qpFloor is an OVERRIDE: 0 means "the rung default applies". When the
    // servo's floor equals the rung default the override is 0, so a session that never
    // leaves the defaults sends nothing new to the encoder.
    uint32_t qpFloor = 0;
    uint32_t qpFloorPrev = 0;      // actual floor number before this tick (for the log)
    uint32_t qpFloorNow = 0;       // actual floor number after this tick
    bool qpFloorChanged = false;
    bool floorDown = false;        // this tick stepped the floor down
    bool floorUp = false;          // this tick stepped the floor up (pressure, towards the rung default)
    // Loop B.
    bool rateGateOpen = false;
    bool rateGateChanged = false;
    // Loop C. targetQueueMs is an override: 0 means "no baseline yet, keep the rung's".
    double targetQueueMs = 0.0;
    bool targetQueueChanged = false;
    // Evidence for logs.
    double fill = -1.0;            // wireMbps / (ceilingKbps / 1000), < 0 unknown
    double encodeUtil = -1.0;      // encodeMs / frame interval at the measured fps, < 0 unknown
    double decodeUtil = -1.0;      // decodeMs / frame interval at the measured fps, < 0 unknown
    const char* reason = "";       // Loop A transition reason (falls back to gateReason only if empty)
    const char* gateReason = "";   // Loop B transition reason (never clobbers Loop A's reason)
    bool motionPressure = false;   // diagnostic only: this tick's motion signal counted as pressure (Loop A/B)
};

class StreamGovernor {
   public:
    static constexpr int64_t kWindowNs = 5'000'000'000LL;
    // Loop A: two consecutive 5 s windows of clean evidence; also the per-step pace.
    static constexpr int64_t kFloorDownHoldNs = 2 * kWindowNs;
    static constexpr uint32_t kMinFloor = 1;
    // Loop A thresholds. One QP step is about 12% of the rate, and the up line is 0.95:
    // a step taken below 0.80 can land at 0.90 but never across 0.95, so the floor cannot
    // saw-tooth between two values on a one-step boundary (0.85 * 1.12 = 0.952 could).
    static constexpr double kFloorDownFillMax = 0.80;
    static constexpr double kFloorUpFillMin = 0.95;
    static constexpr double kQpAtFloorSlack = 0.5;
    static constexpr double kFloorDownQueueShare = 0.4;
    static constexpr double kFloorDownQueueMinMs = 8.0;
    // Decode cost grows with the bits a frame carries (PICO 4: ~0.029 ms per KB), so a
    // step down buys its bits with decode time. Only step while decode keeps 15% slack;
    // "over budget" walks back up. The band between the two is the hysteresis.
    static constexpr double kFloorDownDecodeShare = 0.85;
    // Replay (2026-12-25, B segment): 15/17 decode-over-budget up-steps were 1-tick spikes
    // of 1.001x-1.069x. Requiring 2 s elapsed (3 consecutive ~1 Hz ticks) cuts decode-driven
    // up-steps from 17 to 1 while still reacting promptly to sustained overload; fill, queue
    // and loss pressure stay immediate.
    static constexpr int64_t kFloorUpDecodeHoldNs = 2'000'000'000LL;
    static constexpr double kFloorDownLossMax = 0.01;
    static constexpr double kFloorUpLossMin = 0.02;
    // Loop B: 5 s continuous calm before the rung may go below FillFloorRung. Encoder and
    // decoder are read as a share of the frame interval at the measured fps (< 1 keeps up).
    static constexpr int64_t kGateOpenHoldNs = 5'000'000'000LL;
    static constexpr double kGateOpenFillMax = 0.80;
    static constexpr double kGateOpenQueueMaxMs = 10.0;   // above the device's idle queue
    static constexpr double kGateOpenEncodeUtil = 0.85;
    static constexpr double kGateOpenDecodeUtil = 0.70;
    static constexpr double kGateOpenLossMax = 0.01;
    static constexpr double kGateCloseQueueMs = 25.0;     // above the device's idle queue
    static constexpr double kGateCloseLossMin = 0.01;
    static constexpr double kGateCloseEncodeUtil = 1.0;   // encode no longer fits the interval
    static constexpr double kGateCloseDecodeUtil = 1.15;  // the 1.15x pipelined-decode line
    // Loop C: the brake line follows the device's idle queue.
    static constexpr double kBrakeMinMs = 15.0;
    static constexpr double kBrakeMaxMs = 60.0;
    static constexpr double kBrakeStepMs = 2.5;  // republish only once the line moved this far
    // Optional motion-pressure evidence (r33 P1-5 hook only). Normalised 0..1. The on/off
    // thresholds form a hysteresis band: enter pressure at/above kMotionPressureOn, leave at or
    // below kMotionPressureOff, the middle band keeps the current state. Entry must hold
    // kMotionPressureHoldNs continuously. NaN, negatives and values > 1.0 are "no motion
    // evidence", so the default 0 path is unchanged.
    static constexpr double kMotionPressureOn = 0.65;
    static constexpr double kMotionPressureOff = 0.45;
    static constexpr int64_t kMotionPressureHoldNs = 2'000'000'000LL;

    StreamGovernor() = default;

    // One tick (the session calls it at its stats cadence, ~1 Hz).
    StreamGovernorOutput Update(const StreamGovernorInput& in, int64_t nowNs) {
        StreamGovernorOutput out{};
        const int rung = (in.rungId >= 0 && in.rungId <= 2) ? in.rungId : (m_rung >= 0 ? m_rung : 1);
        const StreamProfileParams p = ProfileParams(ProfileFromId(rung));
        // The servo lives in [floorMin, the rung's own floor]. The upper end is a hard
        // ceiling (see the header): a tick can walk the floor back to the profile default,
        // never above it. All profile floors are >= 1, but clamp() is UB on a reversed
        // range, so the cap can never drop under kMinFloor.
        const uint32_t floorCap = std::max(p.minQp, kMinFloor);
        const uint32_t floorLow = std::clamp(in.floorMin ? in.floorMin : kMinFloor, kMinFloor, floorCap);
        if (rung != m_rung) {
            // A rung change re-seeds the servo at the new rung's default floor and
            // closes the rate gate: the VBV percentage moved with the rung, so the old
            // gate's evidence (and any floor override) belongs to the previous tier.
            const bool hadRung = m_rung >= 0;
            m_rung = rung;
            m_floor = floorCap;
            m_cleanSinceNs = 0;
            m_decOverSinceNs = 0;
            m_lastFloorStepNs = 0;
            m_gateCleanSinceNs = 0;
            m_motionActive = false;
            m_motionSinceNs = 0;
            if (hadRung && m_rateGateOpen) {
                m_rateGateOpen = false;
                out.rateGateChanged = true;
                out.gateReason = "rung change";
                if (!out.reason || !*out.reason) out.reason = "rung change";
            }
        }
        // A device-tune floorMin that moved past the live floor narrows the window under it.
        m_floor = std::clamp(m_floor, floorLow, floorCap);
        const uint32_t prevFloor = m_floor;

        // ---- Loop C: queue brake line ----------------------------------------------
        // Computed first: Loop A's queue evidence is measured against this line.
        const double targetDefaultMs = p.targetQueueMs;
        const bool baselineKnown = std::isfinite(in.queueBaselineMs) && in.queueBaselineMs >= 0.0;
        double targetMs = targetDefaultMs;
        if (baselineKnown) {
            const double raw = std::clamp(in.queueBaselineMs + p.floorExtraMs, kBrakeMinMs, kBrakeMaxMs);
            if (m_publishedTargetMs < 0.0 || std::fabs(raw - m_publishedTargetMs) >= kBrakeStepMs) {
                m_publishedTargetMs = raw;
                out.targetQueueChanged = true;
            }
            targetMs = m_publishedTargetMs;
        }
        out.targetQueueMs = baselineKnown ? targetMs : 0.0;

        // Sanitised signals (NaN / wrong domain / sentinel -> unknown = "not evidence").
        const bool ceilingKnown = std::isfinite(in.ceilingKbps) && in.ceilingKbps > 0.0;
        const bool wireKnown = std::isfinite(in.wireMbps) && in.wireMbps > 0.0;
        const double fill = (ceilingKnown && wireKnown) ? in.wireMbps / (in.ceilingKbps / 1000.0) : -1.0;
        const bool fillKnown = std::isfinite(fill) && fill >= 0.0;
        const bool qpKnown = std::isfinite(in.qp) && in.qp >= 0.0;
        const bool queueKnown = std::isfinite(in.queueMs) && in.queueMs >= 0.0;
        const bool lossKnown = std::isfinite(in.loss) && in.loss >= 0.0 && in.loss <= 1.0;
        const bool decBudgetKnown = std::isfinite(in.decodeBudgetMs) && in.decodeBudgetMs > 0.0;
        const bool decSampled = std::isfinite(in.decodeMs) && in.decodeMs > 0.0;
        const bool decKnown = decSampled && decBudgetKnown;
        const bool encKnown = std::isfinite(in.encodeMs) && in.encodeMs > 0.0;
        // Optional motion evidence (D2 hysteresis): NaN / negative / >1.0 are "no motion
        // evidence". Pressure latches only after kMotionPressureHoldNs on-threshold samples; it
        // releases immediately below the off-threshold; the middle band keeps the state. The
        // PreserveMotionQuality policy leaves the signal diagnostic-only (no floor-up / gate veto).
        const int64_t nowMotion = nowNs < 0 ? 0 : nowNs;
        const bool motionValid = MotionSampleValid(in);
        if (m_motionActive) {
            if (!motionValid || in.motionPressure <= kMotionPressureOff) {
                m_motionActive = false;
                m_motionSinceNs = 0;
            }
        } else if (motionValid && in.motionPressure >= kMotionPressureOn) {
            if (m_motionSinceNs == 0) m_motionSinceNs = nowMotion;
            if (nowMotion - m_motionSinceNs >= kMotionPressureHoldNs) m_motionActive = true;
        } else {
            m_motionSinceNs = 0;
        }
        const bool motionOn = m_motionActive && in.motionPolicy != MotionPressurePolicy::PreserveMotionQuality;

        // The rate the encoder and the decoder actually have to keep up with: what is
        // being encoded now, else the nominal request. A frame interval is 1000 / rate ms.
        const double frameRate = (std::isfinite(in.fps) && in.fps > 0.0)    ? in.fps
                                 : (std::isfinite(in.nominalFps) && in.nominalFps > 0.0) ? in.nominalFps
                                                                                          : 0.0;
        const bool rateKnown = frameRate > 0.0;
        out.fill = fill;
        const double encUtil = (encKnown && rateKnown) ? in.encodeMs * frameRate / 1000.0 : -1.0;
        const double decUtil = (decSampled && rateKnown) ? in.decodeMs * frameRate / 1000.0 : -1.0;
        out.encodeUtil = std::isfinite(encUtil) ? encUtil : -1.0;
        out.decodeUtil = std::isfinite(decUtil) ? decUtil : -1.0;
        // Diagnostic reports the raw latched state; the policy filter only gates Loop A/B action.
        out.motionPressure = m_motionActive;

        if (!in.streamActive) {
            // Not streaming: telemetry is stale. Keep the current knobs, restart the
            // evidence holds, and do not step anything.
            m_cleanSinceNs = 0;
            m_decOverSinceNs = 0;
            m_gateCleanSinceNs = 0;
            m_motionActive = false;
            m_motionSinceNs = 0;
            out.qpFloorPrev = m_floor;
            out.qpFloorNow = m_floor;
            out.qpFloor = (m_floor != floorCap) ? m_floor : 0;
            out.rateGateOpen = m_rateGateOpen;
            return out;
        }
        if (nowNs < 0) nowNs = 0;

        // ---- Loop A: QP floor servo -------------------------------------------------
        bool floorUp = false, floorDown = false;
        const bool decOver = decKnown && in.decodeMs > in.decodeBudgetMs;
        if (!decOver || m_floor >= floorCap) {
            m_decOverSinceNs = 0;
        } else if (!m_decOverSinceNs || m_decOverSinceNs > nowNs) {
            m_decOverSinceNs = nowNs;
        }
        // Pressure first: fill, queue and loss walk the floor back towards the rung default
        // immediately; decode over budget requires kFloorUpDecodeHoldNs continuous confirmation
        // so single-tick spikes do not saw-tooth the picture. At the default nothing moves up.
        if (m_floor < floorCap) {
            if (fillKnown && fill > kFloorUpFillMin) {
                floorUp = true;
                out.reason = "fill above dead band";
            } else if (queueKnown && in.queueMs >= targetMs) {
                floorUp = true;
                out.reason = "queue at brake line";
            } else if (lossKnown && in.loss > kFloorUpLossMin) {
                floorUp = true;
                out.reason = "loss";
            } else if (motionOn) {
                // Immediate pressure, same class as fill / queue / loss: walk the floor back up
                // to the rung default one step per tick; never past it. No down step is added.
                floorUp = true;
                out.reason = "motion pressure";
            } else if (decOver && nowNs - m_decOverSinceNs >= kFloorUpDecodeHoldNs) {
                floorUp = true;
                out.reason = "decode over budget";
            }
        }
        if (floorUp) {
            ++m_floor;
            m_cleanSinceNs = 0;
            m_decOverSinceNs = 0;
            m_lastFloorStepNs = nowNs;
        } else {
            // Down: fill < 0.80, encoder pinned at the floor, queue well under the brake
            // line, decode with slack inside its budget, loss under 1%; unknown signals
            // are not evidence and never veto a step down (qp and fill must be known).
            // Must hold continuously for 10 s (two 5 s windows) and at most one step per
            // 10 s.
            const bool qpPinned = qpKnown && (in.qp - double(m_floor)) <= kQpAtFloorSlack + 1e-9;
            const bool fillLow = fillKnown && fill < kFloorDownFillMax;
            const bool queueOk = !queueKnown || in.queueMs < std::max(kFloorDownQueueShare * targetMs, kFloorDownQueueMinMs);
            const bool decOk = !decKnown || in.decodeMs < kFloorDownDecodeShare * in.decodeBudgetMs;
            const bool lossOk = !lossKnown || in.loss < kFloorDownLossMax;
            const bool clean = qpPinned && fillLow && queueOk && decOk && lossOk;
            if (!clean) {
                m_cleanSinceNs = 0;
            } else {
                if (!m_cleanSinceNs || m_cleanSinceNs > nowNs) m_cleanSinceNs = nowNs;
                const bool held = nowNs - m_cleanSinceNs >= kFloorDownHoldNs;
                const bool paced = !m_lastFloorStepNs || m_lastFloorStepNs > nowNs ||
                                   nowNs - m_lastFloorStepNs >= kFloorDownHoldNs;
                if (m_floor > floorLow && held && paced) {
                    --m_floor;
                    floorDown = true;
                    out.reason = "pinned at floor with low fill";
                    m_cleanSinceNs = nowNs;
                    m_lastFloorStepNs = nowNs;
                }
            }
        }
        out.floorUp = floorUp;
        out.floorDown = floorDown;
        out.qpFloorChanged = floorUp || floorDown;
        out.qpFloorPrev = prevFloor;
        out.qpFloorNow = m_floor;
        out.qpFloor = (m_floor != floorCap) ? m_floor : 0;

        // ---- Loop B: frame-rate rung / VBV gate ------------------------------------
        // Queue thresholds sit above the device's OWN idle queue when it is known: a
        // headset whose pipeline idles at 12 ms is not "10 ms from the brake line".
        const double queueOverMs =
            queueKnown ? (baselineKnown ? std::max(0.0, in.queueMs - in.queueBaselineMs) : in.queueMs) : -1.0;
        const bool encSaturated = out.encodeUtil >= 0.0 && out.encodeUtil >= kGateCloseEncodeUtil;
        const bool decSaturated = out.decodeUtil >= 0.0 && out.decodeUtil >= kGateCloseDecodeUtil;
        const bool gateCloseNow = (queueKnown && queueOverMs >= kGateCloseQueueMs) || encSaturated || decSaturated ||
                                  (lossKnown && in.loss >= kGateCloseLossMin) || motionOn;
        if (!in.fillModeEnabled) {
            m_gateCleanSinceNs = 0;
            if (m_rateGateOpen) {
                m_rateGateOpen = false;
                out.rateGateChanged = true;
                out.gateReason = "fill mode off";
                if (!out.reason || !*out.reason) out.reason = "fill mode off";
            }
        } else if (m_rateGateOpen) {
            if (gateCloseNow) {
                m_rateGateOpen = false;
                m_gateCleanSinceNs = 0;
                out.rateGateChanged = true;
                // Primary-cause attribution: queue / encoder / decoder / loss outrank motion, so a
                // dropped-packet or queue condition is never masked behind "motion".
                const char* closeReason = "rate gate pressure";
                if (queueKnown && queueOverMs >= kGateCloseQueueMs) closeReason = "queue over budget";
                else if (encSaturated) closeReason = "encoder saturated";
                else if (decSaturated) closeReason = "decoder saturated";
                else if (lossKnown && in.loss >= kGateCloseLossMin) closeReason = "loss";
                else if (motionOn) closeReason = "motion";
                out.gateReason = closeReason;
                if (!out.reason || !*out.reason) out.reason = closeReason;
            }
        } else {
            if (gateCloseNow) {
                m_gateCleanSinceNs = 0;
            } else {
                const bool openOk = !motionOn && fillKnown && fill < kGateOpenFillMax &&
                                    queueKnown && queueOverMs < kGateOpenQueueMaxMs &&
                                    (out.decodeUtil < 0.0 || out.decodeUtil < kGateOpenDecodeUtil) &&
                                    (out.encodeUtil < 0.0 || out.encodeUtil < kGateOpenEncodeUtil) &&
                                    (!lossKnown || in.loss < kGateOpenLossMax);
                if (!openOk) {
                    m_gateCleanSinceNs = 0;
                } else {
                    if (!m_gateCleanSinceNs || m_gateCleanSinceNs > nowNs) m_gateCleanSinceNs = nowNs;
                    if (nowNs - m_gateCleanSinceNs >= kGateOpenHoldNs) {
                        m_rateGateOpen = true;
                        out.rateGateChanged = true;
                        out.gateReason = "rate gate calm";
                        if (!out.reason || !*out.reason) out.reason = "rate gate calm";
                    }
                }
            }
        }
        out.rateGateOpen = m_rateGateOpen;

        return out;
    }

    // Introspection for tests / diagnostics.
    uint32_t Floor() const { return m_floor; }
    int Rung() const { return m_rung; }
    bool RateGateOpen() const { return m_rateGateOpen; }

    void Reset() { *this = StreamGovernor{}; }

   private:
    // NaN / negative / above 1.0 -> not motion evidence; the default 0 therefore behaves as
    // if the field did not exist.
    static bool MotionSampleValid(const StreamGovernorInput& in) {
        return std::isfinite(in.motionPressure) && in.motionPressure >= 0.0 && in.motionPressure <= 1.0;
    }

    int m_rung = -1;
    uint32_t m_floor = 0;
    int64_t m_cleanSinceNs = 0;
    int64_t m_decOverSinceNs = 0;
    int64_t m_lastFloorStepNs = 0;
    int64_t m_gateCleanSinceNs = 0;
    bool m_rateGateOpen = false;
    double m_publishedTargetMs = -1.0;  // last brake line handed out (-1 = none yet)
    bool m_motionActive = false;
    int64_t m_motionSinceNs = 0;
};

}  // namespace rc
