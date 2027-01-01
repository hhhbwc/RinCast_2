// 编码器帧率阶梯、每帧预算及重配置门控。观测/请求与成功提交的状态分开保存。
// 纯计算，由编码线程传入时间；测试无需 GPU、设备或实际等待。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "rc/stream_profile.h"

namespace rc {

// 90 -> 120 for 120 Hz panels; 96 -> 144 for 144 Hz panels (144 Hz + 150% VBV has its
// exact fill floor at 96: 96 * 1.50 / 144 = 1.00, where the old ladder jumped to 120 at
// a 1.25x overshoot); 40/48/80 so the fill floor can land on a rung that keeps
// ratio = vbvPct/100 * rung / nominal >= 1 at every supported refresh tier
// (24-144 Hz nominal, panels above 144 clamp to the 144 top rung via the S1b snap).
constexpr int kFpsLadder[] = {24, 30, 40, 45, 48, 54, 60, 72, 80, 90, 96, 120, 144};
constexpr int kLadderLast = int(sizeof(kFpsLadder) / sizeof(kFpsLadder[0])) - 1;

// Picks the reconfigure target for a measured frame rate:
//   - below 21 fps is treated as a stall (a load screen, a hang): the budget must
//     not inflate to the ladder's bottom rung because of one bad second;
//   - within 15% of the current setting: keep the current (no reconfigure);
//   - otherwise the largest ladder step at or under the measured rate. Down is
//     deliberate: the per-frame budget is ceiling / frameRateNum, so a rung ABOVE
//     the real rate understates every frame's budget and the stream undershoots,
//     while a rung below it overshoots into the queue. The 15% window bounds how
//     far the truth can drift before the ladder follows it.
constexpr int QuantizeFps(double measured, int current) {
    if (!(measured >= 0.0 && measured <= 1e9)) return current > 0 ? current : 24;
    if (measured < 21.0) return 24;
    int rung = kFpsLadder[0];
    for (int step : kFpsLadder)
        if (step <= measured + 1e-6) rung = step;
    // S1b (generalized for the 24-144 ladder): a panel measures a couple of frames short
    // of its true refresh rate (117-119 on 120 Hz, 141-143 on 144 Hz). Measured fps can
    // never exceed the panel's refresh, so landing within 2% below a rung means the panel
    // is that rung's tier - snap up, or a temporary dip strands it one rung lower with
    // the wire at up to 1.31x the ceiling (the original 120 Hz-only form of this fix
    // stopped working for 120 Hz panels once 144 became the top rung).
    for (int step : kFpsLadder)
        if (measured < double(step) && measured >= double(step) * 0.98) {
            rung = step;
            break;
        }
    // Asymmetric stateless hysteresis (P0-2): hold -18% down / +15% up to curb oscillation.
    if (current > 0) {
        const double cur = double(current);
        if (measured >= cur * 0.82 && measured <= cur * 1.15) return current;
    }
    return rung;
}

// D-030：只向下修正，不能用比例下限或死区保留超额的每帧预算。
inline uint32_t ScaleRateToRealFps(uint32_t kbps, double rcFps, double realFps) {
    if (!kbps || !std::isfinite(rcFps) || !std::isfinite(realFps) || rcFps <= 0 || realFps < 1.0)
        return kbps;
    return uint32_t(double(kbps) * std::min(1.0, rcFps / realFps));
}

constexpr int64_t kRateStartupNs = 3'000'000'000LL;
constexpr int64_t kRateRetryNs = 1'000'000'000LL;
constexpr int64_t kRateGrowNs = 3'000'000'000LL;
constexpr double kCadenceMaxScale = 1.5;
constexpr double kCadenceVbvHeadroom = 0.95;

// L17 fill mode floor: the smallest ladder rung whose per-frame budget still fits the
// VBV bucket. ratio = (vbvPct/100) * rung / nominal >= 1  <=>  rung >= nominal*100/vbvPct.
// Derived, never hard-coded: 90 Hz + 200% -> 45 (ratio 1.00), 72 Hz + 150% -> 48 (1.00),
// 120 Hz + 200% -> 60 (1.00), 72 Hz + 200% -> 40 (1.11), 144 Hz + 150% -> 96 (1.00),
// 144 Hz + 200% -> 72 (1.00). A rung below this overflows the bucket (every frame larger
// than the bucket) - the D-034 QP-breathing root.
constexpr int FillFloorRung(int nominal, int vbvPct) {
    if (nominal <= 0 || vbvPct <= 0) return kFpsLadder[0];
    const double need = double(nominal) * 100.0 / double(vbvPct);
    for (int step : kFpsLadder)
        if (double(step) + 1e-9 >= need) return step;
    return kFpsLadder[kLadderLast];
}
constexpr bool LadderContainsStep(int step) {
    for (int s : kFpsLadder)
        if (s == step) return true;
    return false;
}
static_assert(LadderContainsStep(FillFloorRung(90, 200)), "the fill floor must be a ladder rung");
static_assert(FillFloorRung(90, 200) == 45, "90 Hz + 200% VBV must stay at 45 (the shipped default)");
static_assert(FillFloorRung(72, 150) == 48, "72 Hz + 150% VBV (CBR) must be 48");
static_assert(FillFloorRung(120, 200) == 60, "120 Hz + 200% VBV must be 60");

// Encoder-side hysteresis for the fill branch. Pressure must hold kHoldNs
// continuously before the branch turns on; once armed it stays armed for the
// session (only an encoder re-init or a settings change resets it). The rung
// itself still follows the slow EMA every call, clamped to [FillFloorRung(nominal, vbvPct), nominal]:
// recovery therefore raises the rung and shrinks the per-frame budget again. The
// cooldown is stamped once at arm time (Update's m_cooldownUntilNs = now +
// kCooldownNs) and never throttles anything again: while armed the m_active
// short-circuit returns before the cooldown is ever read, and Reset() clears
// m_cooldownUntilNs together with the rest, so a re-arm after a reset walks a
// fresh hold window with NO cooldown guard at all (A8 comment fix: the old
// "cooldown only guards a re-arm after a reset" wording contradicted Reset();
// behaviour pinned by the F4 case in core_tests.cpp TestFillModeGateEdges -
// armed at 6S, Reset() at 20S inside the old 36S window, re-armed at 25S).
// Pure state, so the core tests exercise it without the driver.
struct FillModeGate {
    static constexpr int64_t kHoldNs = 5'000'000'000LL;
    // re-arm guard only (armed state is sticky, so this does not throttle rung changes)
    static constexpr int64_t kCooldownNs = 30'000'000'000LL;

    // pressure: real fps below nominal*0.85, non-desktop, switch on, past startup.
    bool Update(bool pressure, int64_t now) {
        if (m_active) return true;  // armed for the session; the rung keeps following the slow EMA (see above)
        if (m_cooldownUntilNs && now < m_cooldownUntilNs) return false;
        if (!pressure) {
            m_holdSinceNs = 0;
            return false;
        }
        if (!m_holdSinceNs) m_holdSinceNs = now;
        if (now - m_holdSinceNs < kHoldNs) return false;
        m_active = true;
        m_cooldownUntilNs = now + kCooldownNs;
        m_holdSinceNs = 0;
        return true;
    }

    bool Active() const { return m_active; }
    bool InCooldown(int64_t now) const { return m_cooldownUntilNs && now < m_cooldownUntilNs; }
    void Reset() { m_active = false; m_holdSinceNs = 0; m_cooldownUntilNs = 0; }

   private:
    bool m_active = false;
    int64_t m_holdSinceNs = 0;
    int64_t m_cooldownUntilNs = 0;
};

// 重配置时候选桶可能小于已提交的 initial delay（降码率、升档都会缩小桶），
// 而 initial delay 必须落在桶内。夹紧而不是重置，避免重新灌满桶造成突发。
inline uint32_t ClampVbvInitialDelay(uint32_t initialDelay, uint32_t vbvBufferSize) {
    return vbvBufferSize ? std::min(initialDelay, vbvBufferSize) : initialDelay;
}

// 编码线程持有；快观测在加速时立即跟随，减速则平滑，单次长停顿不参与估计。
struct EncoderRateTracker {
    double fastIntervalNs = 0;
    double slowIntervalNs = 0;

    void Observe(double intervalNs) {
        if (!std::isfinite(intervalNs) || intervalNs < 1.0 || intervalNs > 1e12) return;
        if (fastIntervalNs > 0 && intervalNs > std::max(250'000'000.0, fastIntervalNs * 4.0)) return;
        fastIntervalNs = fastIntervalNs <= 0 || intervalNs < fastIntervalNs
                             ? intervalNs : fastIntervalNs * 0.4 + intervalNs * 0.6;
        slowIntervalNs = slowIntervalNs > 0 ? slowIntervalNs * 0.9 + intervalNs * 0.1 : intervalNs;
    }

    double RealFps(double nominal) const {
        return fastIntervalNs > 0 ? 1e9 / fastIntervalNs : nominal;
    }
};

struct EncoderRatePlan {
    uint32_t requestedKbps = 0;
    uint32_t rateNum = 0;  // 分母固定为 1000，保留标称小数帧率。
    CappedVbrParams budget{};
};

inline bool SameRatePlan(const EncoderRatePlan& a, const EncoderRatePlan& b) {
    return a.requestedKbps == b.requestedKbps && a.rateNum == b.rateNum &&
           a.budget.averageBitrate == b.budget.averageBitrate && a.budget.maxBitrate == b.budget.maxBitrate &&
           a.budget.vbvBufferSize == b.budget.vbvBufferSize;
}

// 2026-12-26 (AUTO loop B): a rate-gate-open plan lets the fill rung drop below
// FillFloorRung down to the ladder bottom (24 fps). VBV then follows rateNum instead of
// nominal so the per-frame budget can never exceed the bucket; with the gate closed the
// arithmetic is byte-identical to the frozen D-034 plan (existing goldens untouched).
namespace detail {

// A gate-open bucket grows as 1 / rung (kbps * vbvPct% / rateNum), so a high ceiling on a
// slow rung would let one frame outgrow the transport: a frame needs kMaxFragmentsPerFrame
// (2048) datagrams of ~1352 payload bytes, about 2.77 MB, and a frame past that is dropped
// and answered with a keyframe request - the largest frame of all. 2.5 MB keeps every
// bucket under it; only the gate-open path is bounded (the closed-gate arithmetic is the
// frozen D-034 plan and stays byte-identical).
constexpr uint32_t kGateOpenVbvMaxBits = 20'000'000;

inline EncoderRatePlan PlanEncoderRateImpl(uint32_t kbps, double nominal, bool desktop, bool startup,
                                           const EncoderRateTracker& tracker, uint32_t currentRateNum,
                                           uint32_t averagePercent, uint32_t vbvFramesPercent,
                                           bool fillMode, bool cadenceFill, bool rateGateOpen,
                                           uint32_t maxFrameKb = 0) {
    // 帧率补偿已冻结（D-034）：不再让 frameRateNum 跟随实时 fps 降档。降档会把每帧预算放大
    // real/rung 倍（真机 38fps@30档 = 390KB/帧、124Mbps、190-215ms 的根因），再和标称 VBV 互相
    // 打架造成 QP「呼吸」。冻结在标称后：每帧预算 = kbps/nominal（恒定小帧），VBV = 标称线上
    // 时间上限，预算恒小于桶 → 既不爆队列也不泵。低帧率时码率自然降低，这是延迟优先的物理取舍。
    nominal = std::isfinite(nominal) && nominal >= 1.0 ? std::min(nominal, 1000.0) : 72.0;  // ROUND18 L4 fallback
    uint32_t rateNum = uint32_t(nominal * 1000.0);
    const uint32_t vbvPct = std::clamp(vbvFramesPercent, 25u, 400u);
    const int nominalFillFloor = FillFloorRung(int(nominal + 0.5), int(vbvPct));
    // L17 opt-in fill branch (default off = byte-identical to the frozen path): only
    // the frame-rate rung follows the slow fps EMA, floored at FillFloorRung(nominal, vbvPct) and never
    // above nominal. `scaled` and the VBV formula below stay on the frozen D-034
    // deep bucket - that is what keeps per-frame budget <= VBV at this rung.
    if (fillMode && !cadenceFill && !desktop && !startup) {
        const double slow = tracker.slowIntervalNs > 0 ? 1e9 / tracker.slowIntervalNs : nominal;
        int rung = QuantizeFps(slow, int(currentRateNum / 1000));
        const int floorRung = rateGateOpen ? kFpsLadder[0] : nominalFillFloor;
        const int lo = std::min(floorRung, int(nominal));
        rung = std::clamp(rung, lo, int(nominal));
        rateNum = uint32_t(rung) * 1000u;
    }
    const bool gateActive = rateGateOpen && fillMode && !cadenceFill && !desktop && !startup &&
                            (rateNum < uint32_t(nominalFillFloor) * 1000u);
    const uint32_t scaled = kbps;
    auto budget = ComputeCappedVbr(scaled, 1, averagePercent, vbvFramesPercent);
    // 桶的线上时间跨度：仅在门开且 rung 真正低于 FillFloorRung 时切到 rateNum 算
    // 并受 kGateOpenVbvMaxBits 约束，保证每帧预算 ≤ 桶（否则就是 D-034 的 QP 呼吸根）；
    // rateNum >= FillFloorRung 时与门关公式字节一致，避免低负载段反复开关切 VBV 重配。
    const double vbvDenom = gateActive ? (double(rateNum) / 1000.0) : nominal;
    const double rawVbv = double(kbps) * 1000.0 * vbvPct / 100.0 / vbvDenom;
    const uint32_t vbv = uint32_t(
        std::min({rawVbv, gateActive ? double(kGateOpenVbvMaxBits) : double(UINT32_MAX), double(UINT32_MAX)}));
    budget.vbvBufferSize = vbv;
    if (cadenceFill && !desktop && !startup && tracker.slowIntervalNs > 0 && vbv > 0) {
        const double slowFps = 1e9 / tracker.slowIntervalNs;
        if (std::isfinite(slowFps) && slowFps > 0 && slowFps < nominal * 0.85) {
            // Preserve 5% bucket headroom; the nominal denominator is never lowered.
            const double scale = std::min({kCadenceMaxScale, nominal / slowFps,
                                           double(vbvPct) / 100.0 * kCadenceVbvHeadroom});
            if (scale > 1.0) {
                const auto scaledRate = [scale](uint32_t value) {
                    return uint32_t(std::min(double(value) * scale, double(UINT32_MAX)));
                };
                budget.maxBitrate = scaledRate(budget.maxBitrate);
                budget.averageBitrate = std::min(budget.maxBitrate, scaledRate(budget.averageBitrate));
            }
        }
    }
    if (gateActive) {
        // Per-frame budget <= bucket, the gate's own invariant (the D-034 QP-breathing
        // root). With vbvPct >= 100 and an unclamped bucket this is already true to the
        // bit, so it changes nothing there; it matters once the bucket hit the cap above.
        const double frameInBucket = double(budget.vbvBufferSize) * (double(rateNum) / 1000.0);
        if (frameInBucket < double(budget.maxBitrate)) {
            budget.maxBitrate = uint32_t(frameInBucket);
            budget.averageBitrate = std::min(budget.averageBitrate, budget.maxBitrate);
        }
    }
    if (maxFrameKb > 0 && rateNum > 0) {
        // Device tune (rc/device_tune.h): this headset's decode grows with the bits a
        // frame carries, so bound what one frame may spend - maxBitrate / rungFps is the
        // per-frame budget the encoder plans with. 0 (the default) leaves the plan
        // byte-identical; with a cap the user's ceiling stays what the wire, the guard and
        // the telemetry all read.
        const double capBits = double(maxFrameKb) * 8000.0 * (double(rateNum) / 1000.0);
        if (capBits < double(budget.maxBitrate)) {
            budget.maxBitrate = uint32_t(capBits);
            budget.averageBitrate = std::min(budget.averageBitrate, budget.maxBitrate);
        }
        // P0-1 (2026-12-27): unconditionally clamp VBV whenever maxFrameKb > 0 using
        // effectiveVbvCapPct = 120% (480 KB for PICO 4's 400 KB cap) without altering
        // global vbvPct (preserves FillFloorRung and D-034 when maxFrameKb == 0).
        constexpr uint32_t kEffectiveVbvCapPct = 120u;
        const double cappedVbv = double(maxFrameKb) * 8000.0 * double(kEffectiveVbvCapPct) / 100.0;
        budget.vbvBufferSize = uint32_t(std::min(double(budget.vbvBufferSize), cappedVbv));
    }
    return {kbps, rateNum, budget};
}

}  // namespace detail

inline EncoderRatePlan PlanEncoderRate(uint32_t kbps, double nominal, bool desktop, bool startup,
                                      const EncoderRateTracker& tracker, uint32_t currentRateNum,
                                      uint32_t averagePercent, uint32_t vbvFramesPercent,
                                      bool fillMode = false, bool cadenceFill = false, uint32_t maxFrameKb = 0) {
    return detail::PlanEncoderRateImpl(kbps, nominal, desktop, startup, tracker, currentRateNum,
                                       averagePercent, vbvFramesPercent, fillMode, cadenceFill, false, maxFrameKb);
}

// AUTO loop B: same plan with the rate gate open (fill rung may reach kFpsLadder[0];
// VBV switches to rateNum and kGateOpenVbvMaxBits only once rateNum drops below
// FillFloorRung(nominal, vbvPct) * 1000). Byte-identical to PlanEncoderRate otherwise.
inline EncoderRatePlan PlanEncoderRateGated(uint32_t kbps, double nominal, bool desktop, bool startup,
                                            const EncoderRateTracker& tracker, uint32_t currentRateNum,
                                            uint32_t averagePercent, uint32_t vbvFramesPercent,
                                            bool fillMode, bool cadenceFill, uint32_t maxFrameKb = 0) {
    return detail::PlanEncoderRateImpl(kbps, nominal, desktop, startup, tracker, currentRateNum,
                                       averagePercent, vbvFramesPercent, fillMode, cadenceFill, true, maxFrameKb);
}

// applied 只在 API 成功后改变；attempt 在失败时也记账，避免逐帧失败重试。
struct EncoderRateState {
    static constexpr int64_t kRungHoldNs = 4'000'000'000LL;

    EncoderRatePlan applied{};
    int64_t lastAttemptNs = 0;
    int64_t growSinceNs = 0;
    uint32_t pendingRateNum = 0;
    int64_t pendingRateSinceNs = 0;
    bool failed = false;

    bool ShouldAttempt(const EncoderRatePlan& next, int64_t now) {
        if (SameRatePlan(applied, next)) {
            growSinceNs = 0;
            pendingRateNum = 0;
            pendingRateSinceNs = 0;
            return false;
        }
        const double oldFrame = double(applied.budget.maxBitrate) / std::max(1u, applied.rateNum);
        const double newFrame = double(next.budget.maxBitrate) / std::max(1u, next.rateNum);
        const bool requested = next.requestedKbps != applied.requestedKbps;
        const bool grows = newFrame > oldFrame || next.budget.vbvBufferSize > applied.budget.vbvBufferSize;
        const bool growDeadband =
            !requested && grows && newFrame >= oldFrame &&
            newFrame <= oldFrame * 1.02 &&
            next.budget.vbvBufferSize <= double(applied.budget.vbvBufferSize) * 1.02;
        if (!requested && grows && newFrame >= oldFrame && !growDeadband) {
            if (!growSinceNs) growSinceNs = now;
        } else {
            growSinceNs = 0;
        }
        // P0-2 / RATE-1: hold rung oscillations for kRungHoldNs (4 s) in parallel with kRateGrowNs (3 s)
        // when frame budget does not shrink, avoiding 4s + 3s = 7s serial stacking.
        if (next.rateNum != applied.rateNum && !requested && newFrame >= oldFrame) {
            if (pendingRateNum != next.rateNum) {
                pendingRateNum = next.rateNum;
                pendingRateSinceNs = now;
                return false;
            }
            if (now - pendingRateSinceNs < kRungHoldNs) return false;
        } else {
            pendingRateNum = 0;
            pendingRateSinceNs = 0;
        }
        if (!requested && grows && newFrame >= oldFrame) {
            // 恢复至少变化 2% 且持续需要增加三秒；缩小每帧预算优先，不套这个死区。
            if (growDeadband) return false;
            if (now - growSinceNs < kRateGrowNs) return false;
        } else {
            growSinceNs = 0;
        }
        // 所有成功/失败尝试共用节流，频繁的外层请求也不能绕过它。
        return !lastAttemptNs || now - lastAttemptNs >= kRateRetryNs;
    }
};

template <typename Submit>
bool ApplyEncoderRateTransaction(EncoderRateState& state, const EncoderRatePlan& candidate,
                                 int64_t now, Submit submit) {
    state.lastAttemptNs = now;
    state.failed = !submit();
    if (state.failed) return false;
    state.applied = candidate;
    state.growSinceNs = 0;
    state.pendingRateNum = 0;
    state.pendingRateSinceNs = 0;
    return true;
}

// QP telemetry validity. NVENC reports frameAvgQP as uint32_t. A real quantiser
// lives in a small codec-specific domain; a garbage value (adjacent-field leak,
// sign extension, uninitialised memory) is typically hundreds of millions. We
// do NOT guess why a value is wrong or clamp it into a plausible QP - we reject
// samples outside the codec's domain and keep the first raw value for diagnosis.
// This is display/telemetry only; it never feeds rate control.
//
// Domains are deliberately per-codec, not one shared ceiling: H.264/HEVC use
// 0..51, AV1 uses 0..255.
constexpr uint32_t kMaxValidQpH264Hevc = 51;
constexpr uint32_t kMaxValidQpAv1 = 255;

constexpr uint32_t MaxValidQp(int codec) {
    // rc::VideoCodec: H264=0, HEVC=1, AV1=2.
    return codec == 2 ? kMaxValidQpAv1 : kMaxValidQpH264Hevc;
}

struct QpStats {
    uint64_t sum = 0;           // sum of VALID samples only
    uint32_t valid = 0;
    uint32_t rejected = 0;
    uint32_t firstBadRaw = 0;   // first rejected raw value, kept for diagnosis
    // Min/max of VALID samples: the mean alone hides the swings that look like
    // "breathing". 0 when there is no usable sample (see Mean() for unknown).
    uint32_t min = 0, max = 0;

    void Add(uint32_t raw, uint32_t maxValid) {
        if (raw <= maxValid) {
            sum += raw;
            if (valid == 0 || raw < min) min = raw;
            if (valid == 0 || raw > max) max = raw;
            ++valid;
        } else {
            ++rejected;
            if (rejected == 1) firstBadRaw = raw;
        }
    }
    // -1 = unknown when there is no usable sample (matches VideoSender's qp=-1).
    float Mean() const { return valid ? float(double(sum) / valid) : -1.0f; }
    void Reset() { sum = 0; valid = 0; rejected = 0; firstBadRaw = 0; min = 0; max = 0; }
};

}  // namespace rc
