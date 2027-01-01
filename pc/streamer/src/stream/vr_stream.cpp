#include "vr_stream.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "foveator.h"
#include "motion_estimator.h"
#include "vr_diag_math.h"
#include "vr_device_gate.h"
#include "rc/fovea_placement.h"
#include "rc/frame_generation.h"
#include "rc/motion_field.h"
#include "rc/stale_flush.h"
#include "rc/tracking_cache.h"

#include <avrt.h>

#include "../encode/encode_time_budget.h"
#include "../encode/preset_cache.h"
#include "../vr/vr_bridge_host.h"
#include "rc/platform.h"

namespace rcs {

namespace {

// Rotates a direction seen from `now` into what it was seen as from `before`.
void HeadTurn(const rcvr::BridgePose& before, const rcvr::BridgePose& now, float m[9]) {
    const float* a = before.orientation;  // x, y, z, w; conjugated below
    const float* b = now.orientation;
    const float ax = -a[0], ay = -a[1], az = -a[2], aw = a[3];
    const float x = aw * b[0] + ax * b[3] + ay * b[2] - az * b[1];
    const float y = aw * b[1] - ax * b[2] + ay * b[3] + az * b[0];
    const float z = aw * b[2] + ax * b[1] - ay * b[0] + az * b[3];
    const float w = aw * b[3] - ax * b[0] - ay * b[1] - az * b[2];
    m[0] = 1 - 2 * (y * y + z * z);
    m[1] = 2 * (x * y - z * w);
    m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);
    m[4] = 1 - 2 * (x * x + z * z);
    m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);
    m[7] = 2 * (y * z + x * w);
    m[8] = 1 - 2 * (x * x + y * y);
}

// For what can go wrong on every frame: each reason at most once every 5 seconds, with how
// often it happened since it was last logged.
void WarnEvery5s(const char* reason) {
    static std::mutex mutex;
    static std::map<const char*, std::pair<int64_t, uint32_t>> seen;  // last logged, count since
    std::lock_guard lock(mutex);
    auto& [last, count] = seen[reason];
    count++;
    const int64_t now = rc::NowNs();
    if (last && now - last < 5'000'000'000LL) return;
    RC_LOGW("%s (%u times)", reason, count);
    last = now;
    count = 0;
}

// A26 (stale-frame flush): how long after the driver's submit the headset expects to
// show the frame, when the frame's exact prediction is unavailable. The same 40 ms
// client_session falls back to when no clock offset is known yet.
constexpr int64_t kStalePredictAheadNs = 40'000'000;
// A26: a prediction further before the driver's submit than this means the clock
// mapping behind it is off (a frame cannot be displayed before it was rendered);
// such a value is not trusted and the predict-ahead estimate is used instead.
constexpr int64_t kStaleClockGuardNs = 5'000'000;

bool AsyncMotionReadback() {
    static const bool enabled = [] {
        char text[2]{};
        return !(GetEnvironmentVariableA("RINCAST_ASYNC_MOTION", text, sizeof(text)) == 1 && text[0] == '0');
    }();
    return enabled;
}

bool SkipMotionWait() {
    static const bool enabled = [] {
        char text[16]{};
        const DWORD n = GetEnvironmentVariableA("RINCAST_SKIP_MOTION_WAIT", text, sizeof(text));
        if (n == 0 || n >= sizeof(text)) return false;
        size_t i = 0;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '1') return false;
        ++i;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '\0') return false;
        RC_LOGI("VR: skipping post-encode WaitForMotionField (RINCAST_SKIP_MOTION_WAIT=1)");
        return true;
    }();
    return enabled;
}

bool EnvDisabledByZero(const char* name) {
    char text[16]{};
    const DWORD n = GetEnvironmentVariableA(name, text, sizeof(text));
    if (n == 0 || n >= sizeof(text)) return false;
    size_t i = 0;
    while (text[i] == ' ' || text[i] == '\t') ++i;
    if (text[i] != '0') return false;
    ++i;
    while (text[i] == ' ' || text[i] == '\t') ++i;
    return text[i] == '\0';
}

bool MotionIdleGateEnabled() {
    static const bool enabled = [] {
        const bool on = !EnvDisabledByZero("RINCAST_MOTION_IDLE_GATE");
        if (on) RC_LOGI("VR: motion idle-FPS gate enabled by default (set RINCAST_MOTION_IDLE_GATE=0 to disable)");
        return on;
    }();
    return enabled;
}

uint32_t MotionStride() {
    static const uint32_t stride = []() -> uint32_t {
        char text[16]{};
        const DWORD n = GetEnvironmentVariableA("RINCAST_MOTION_STRIDE", text, sizeof(text));
        if (n == 0 || n >= sizeof(text)) return 1u;
        size_t i = 0;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '2') return 1u;
        ++i;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '\0') return 1u;
        RC_LOGI("VR: motion estimation stride set to 2 (RINCAST_MOTION_STRIDE=2)");
        return 2u;
    }();
    return stride;
}

bool EarlyJobHandoff() {
    static const bool enabled = [] {
        const bool on = !EnvDisabledByZero("RINCAST_EARLY_JOB_HANDOFF");
        if (on) RC_LOGI("VR: publishing encode job before motion readback by default (RINCAST_EARLY_JOB_HANDOFF=0 to disable)");
        return on;
    }();
    return enabled;
}

struct EncoderLifetime {
    std::mutex mutex;
    std::condition_variable cv;
    bool active = false;
    uint64_t drainSeq = 0;
    uint64_t drainAck = 0;
    // P0-5: lock-free per-stage diagnostic rings parallel to VrStream::m_diagEncUs[kDiagRing],
    // indexed by the exact same `idx` from m_diagEncIdx. Allocated once in Start() before
    // worker threads spawn and freed in ~VrStream() via EraseEncoderLifetime(this).
    size_t stageRingSize = 0;
    std::unique_ptr<std::atomic<uint32_t>[]> diagEncMapUs;
    std::unique_ptr<std::atomic<uint32_t>[]> diagEncSubUs;
    std::unique_ptr<std::atomic<uint32_t>[]> diagEncLockUs;
    std::unique_ptr<std::atomic<uint32_t>[]> diagEncOtherUs;
    std::unique_ptr<std::atomic<uint32_t>[]> diagEncSlotPic;
};

std::mutex& EncoderLifetimeTableMutex() {
    static std::mutex m;
    return m;
}

std::map<const VrStream*, std::shared_ptr<EncoderLifetime>>& EncoderLifetimeTable() {
    static std::map<const VrStream*, std::shared_ptr<EncoderLifetime>> table;
    return table;
}

std::shared_ptr<EncoderLifetime> GetEncoderLifetime(const VrStream* self) {
    std::lock_guard lock(EncoderLifetimeTableMutex());
    auto& entry = EncoderLifetimeTable()[self];
    if (!entry) entry = std::make_shared<EncoderLifetime>();
    return entry;
}

std::shared_ptr<EncoderLifetime> FindEncoderLifetime(const VrStream* self) {
    std::lock_guard lock(EncoderLifetimeTableMutex());
    auto it = EncoderLifetimeTable().find(self);
    return it != EncoderLifetimeTable().end() ? it->second : nullptr;
}

void EraseEncoderLifetime(const VrStream* self) {
    std::lock_guard lock(EncoderLifetimeTableMutex());
    EncoderLifetimeTable().erase(self);
}

}  // namespace

// The full-density square follows the eyes, but only moves once they look clearly elsewhere:
// while it stays put, the encoder can keep referring to the frames before. Without a recent
// gaze, it sits where each eye's lens is sharpest.
void VrStream::PlaceFovea(const float fovTan[2][4], uint32_t srcEyeW, uint32_t srcEyeH, uint32_t encEyeW,
                          uint32_t encEyeH, float start[2][2]) {
    rc::GazePayload g;
    int64_t at = 0;
    {
        std::lock_guard lock(m_gazeMutex);
        g = m_gaze;
        at = m_gazeNs;
    }
    const int64_t now = rc::NowNs();
    const int64_t ageNs = at ? (now - at) : 10'000'000'000LL;
    // 1) Gaze is fresh (< 800 ms): live track the eyes with One-Euro smoothing + CTU macroblock grid alignment.
    // 2) Gaze lost/blinking briefly (800 ms .. 4000 ms): hold last placed fovea, never snap to centre.
    // 3) Gaze lost for a long time (> 4000 ms): gracefully interpolate back to lens centre over 200 ms.
    const bool fresh = ageNs < 800'000'000LL;
    const bool holdGrace = m_foveaPlaced && (ageNs < 4'000'000'000LL);
    const bool tracking = fresh && (g.flags != 0);

    const float eyeW = srcEyeW > 0 ? float(srcEyeW) : (m_config.eyeWidth > 0 ? float(m_config.eyeWidth) : 2048.0f);
    const float eyeH = srcEyeH > 0 ? float(srcEyeH) : (m_config.eyeHeight > 0 ? float(m_config.eyeHeight) : 2048.0f);
    const float outEyeW =
        encEyeW > 0 ? float(encEyeW) : (m_config.foveatedEyeWidth > 0 ? float(m_config.foveatedEyeWidth) : eyeW);
    const float outEyeH =
        encEyeH > 0 ? float(encEyeH) : (m_config.foveatedEyeHeight > 0 ? float(m_config.foveatedEyeHeight) : eyeH);
    const float fSize = m_config.foveaSize;
    const float oneMinusF = std::max(1e-4f, 1.0f - fSize);
    const float densityX = std::clamp((outEyeW / eyeW - fSize) / oneMinusF, 1e-3f, 1.0f);
    const float densityY = std::clamp((outEyeH / eyeH - fSize) / oneMinusF, 1e-3f, 1.0f);
    // Ratio converting full-eye UV start `a` into encoded-frame pixel coordinate `e * outEye`:
    // e = (a * s) / (F + (1 - F) * s), so encPx = a * (s / (F + (1 - F) * s)) * outEye.
    const float uvToEncPxX = (densityX / (fSize + oneMinusF * densityX)) * outEyeW;
    const float uvToEncPxY = (densityY / (fSize + oneMinusF * densityY)) * outEyeH;

    const uint32_t snapEyeW = srcEyeW > 0 ? srcEyeW : m_config.eyeWidth;
    const uint32_t snapEyeH = srcEyeH > 0 ? srcEyeH : m_config.eyeHeight;

    int curMode = 0;  // 0=center, 1=track, 2=hold, 3=recenter
    if (tracking) {
        m_recenterStartNs = 0;
        m_wasTracking = true;
        curMode = 1;
    } else if (m_wasTracking && !holdGrace) {
        if (m_recenterStartNs == 0) {
            m_recenterStartNs = now;
            std::memcpy(m_recenterFrom, m_foveaStart, sizeof(m_foveaStart));
        }
        curMode = 3;
    } else if (holdGrace && m_wasTracking) {
        curMode = 2;
    }
    if (curMode == 2 && m_foveaDiagPrevMode != 2) ++m_foveaDiagHolds;
    if (curMode == 3 && m_foveaDiagPrevMode != 3) ++m_foveaDiagRecenters;
    m_foveaDiagPrevMode = curMode;
    const int64_t ageMs = at ? std::max<int64_t>(0, ageNs / 1'000'000LL) : -1;
    if (ageMs > m_foveaDiagMaxAgeMs) m_foveaDiagMaxAgeMs = ageMs;

    for (int eye = 0; eye < 2; eye++) {
        // The eye's own gaze, or the other one's while it blinks.
        const int from = (g.flags & (1 << eye)) ? eye : (g.flags & (1 << (1 - eye))) ? 1 - eye : -1;
        if (fresh && from >= 0) {
            // Pure ray-to-UV projection (placed=false): One-Euro + Schmitt CTU quantization handle stability.
            float target[2] = {};
            rc::FoveaSquare(fovTan[eye], g.gaze[from], fSize, false, target);
            // UV-space One-Euro tuning: minCutoff=0.7 Hz locks +-1.5 deg sensor noise,
            // beta=12.0 pushes cutoff >30 Hz during 2.5+ UV/s saccades (<5 ms lag).
            const float rawJump = std::hypot(target[0] - m_foveaStart[eye][0], target[1] - m_foveaStart[eye][1]);
            if (eye == 0 && rawJump > m_foveaDiagMaxJumpUv) m_foveaDiagMaxJumpUv = rawJump;
            float filteredX = target[0], filteredY = target[1];
            m_foveaFilter[eye].Filter(target[0], target[1], now, 0.7f, 12.0f, 1.5f, filteredX, filteredY);
            const bool rawSaccade = (rawJump > 0.08f) || (m_foveaFilter[eye].lastSpeed > 1.5f);
            // Require two consecutive consistent frames before bypassing One-Euro and CTU hysteresis:
            // single-frame eye-tracker blink dropouts must not snap the fovea window.
            const bool saccade = m_saccadeGate[eye].Confirm(rawSaccade, target[0], target[1],
                                                           m_foveaStart[eye][0], m_foveaStart[eye][1]);
            if (saccade) {
                if (eye == 0) ++m_foveaDiagSaccades;
                filteredX = target[0];
                filteredY = target[1];
                m_foveaFilter[eye].x = target[0];
                m_foveaFilter[eye].y = target[1];
                m_foveaFilter[eye].dx = 0.0f;
                m_foveaFilter[eye].dy = 0.0f;
                m_foveaFilter[eye].lastSpeed = 0.0f;
            }

            // 22px Schmitt trigger hysteresis around 32px HEVC CTU grid in encoded-frame pixels;
            // bypassed immediately on saccades so gaze lands on an already-sharp frame.
            auto alignAxis = [&](float val, float uvToEncPx, float& rememberedPx) {
                if (uvToEncPx <= 1.0f) return val;
                const float curPx = val * uvToEncPx;
                if (rememberedPx < 0.0f || saccade || std::fabs(curPx - rememberedPx) > 22.0f) {
                    rememberedPx = std::round(curPx / 32.0f) * 32.0f;
                }
                return rememberedPx / uvToEncPx;
            };
            const float ctuX = alignAxis(filteredX, uvToEncPxX, m_alignedEncPx[eye][0]);
            const float ctuY = alignAxis(filteredY, uvToEncPxY, m_alignedEncPx[eye][1]);
            m_foveaStart[eye][0] = rc::SnapFoveaOriginToEvenPixels(ctuX, fSize, densityX, snapEyeW);
            m_foveaStart[eye][1] = rc::SnapFoveaOriginToEvenPixels(ctuY, fSize, densityY, snapEyeH);
        } else if (holdGrace) {
            // Blink or brief tracking loss: hold fovea in place to prevent twitching/flicker.
            m_saccadeGate[eye].Reset();
        } else {
            m_saccadeGate[eye].Reset();
            // Lost tracking (> 4000 ms): smooth 200 ms interpolation back to lens centre
            float center[2] = {};
            rc::FoveaSquare(fovTan[eye], nullptr, fSize, false, center);
            center[0] = rc::SnapFoveaOriginToEvenPixels(center[0], fSize, densityX, snapEyeW);
            center[1] = rc::SnapFoveaOriginToEvenPixels(center[1], fSize, densityY, snapEyeH);
            if (m_recenterStartNs > 0 && (now - m_recenterStartNs) < 200'000'000LL) {
                const float t = std::clamp(float(double(now - m_recenterStartNs) / 200'000'000.0), 0.0f, 1.0f);
                const float s = t * t * (3.0f - 2.0f * t);  // smoothstep
                const float interpX = (1.0f - s) * m_recenterFrom[eye][0] + s * center[0];
                const float interpY = (1.0f - s) * m_recenterFrom[eye][1] + s * center[1];
                m_foveaStart[eye][0] = rc::SnapFoveaOriginToEvenPixels(interpX, fSize, densityX, snapEyeW);
                m_foveaStart[eye][1] = rc::SnapFoveaOriginToEvenPixels(interpY, fSize, densityY, snapEyeH);
            } else {
                m_foveaStart[eye][0] = center[0];
                m_foveaStart[eye][1] = center[1];
                m_foveaFilter[eye].Reset();
                m_alignedEncPx[eye][0] = m_alignedEncPx[eye][1] = -1.f;
                m_wasTracking = false;
            }
        }
        start[eye][0] = m_foveaStart[eye][0];
        start[eye][1] = m_foveaStart[eye][1];
    }
    m_foveaPlaced = true;
    if (m_foveaDiagWindowNs == 0) {
        m_foveaDiagWindowNs = now;
    } else if ((now - m_foveaDiagWindowNs) >= 10'000'000'000LL) {
        static constexpr const char* kModeNames[4] = {"center", "track", "hold", "recenter"};
        RC_LOGD("VR fovea 10s: mode=%s, maxAge=%lld ms, holds=%u, recenters=%u, saccades=%u, maxJump=%.3f, start0=(%.3f,%.3f)",
                kModeNames[curMode], static_cast<long long>(m_foveaDiagMaxAgeMs),
                m_foveaDiagHolds, m_foveaDiagRecenters, m_foveaDiagSaccades, m_foveaDiagMaxJumpUv,
                m_foveaStart[0][0], m_foveaStart[0][1]);
        m_foveaDiagWindowNs = now;
        m_foveaDiagMaxAgeMs = 0;
        m_foveaDiagHolds = 0;
        m_foveaDiagRecenters = 0;
        m_foveaDiagSaccades = 0;
        m_foveaDiagMaxJumpUv = 0.0f;
    }
}

VrStream::VrStream(rc::Connection* connection, VrBridgeHost* bridge, const VrStreamConfig& config,
                   StateHandler onState)
    : m_connection(connection),
      m_bridge(bridge),
      m_config(config),
      m_liveProfile(int(config.profile)),
      m_sender(connection, rc::kVrStreamId, config.codec, config.bitrateKbps, config.fecPercent, config.adaptive,
               config.profile),
      m_onState(std::move(onState)),
      m_motionWakeEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    if (config.startBitrateKbps) m_sender.StartAt(config.startBitrateKbps);
}

VrStream::~VrStream() {
    Stop();
    EraseEncoderLifetime(this);
    if (m_motionWakeEvent) {
        CloseHandle(m_motionWakeEvent);
        m_motionWakeEvent = nullptr;
    }
}


bool VrStream::Start() {
    if (m_thread.joinable() || m_encodeThread.joinable() || m_sendThread.joinable()) return false;
    auto encLife = GetEncoderLifetime(this);
    {
        std::lock_guard lock(encLife->mutex);
        encLife->active = true;
        encLife->drainAck = encLife->drainSeq;
        if (encLife->stageRingSize != kDiagRing) {
            encLife->diagEncMapUs = std::make_unique<std::atomic<uint32_t>[]>(kDiagRing);
            encLife->diagEncSubUs = std::make_unique<std::atomic<uint32_t>[]>(kDiagRing);
            encLife->diagEncLockUs = std::make_unique<std::atomic<uint32_t>[]>(kDiagRing);
            encLife->diagEncOtherUs = std::make_unique<std::atomic<uint32_t>[]>(kDiagRing);
            encLife->diagEncSlotPic = std::make_unique<std::atomic<uint32_t>[]>(kDiagRing);
            for (size_t i = 0; i < kDiagRing; ++i) {
                encLife->diagEncMapUs[i].store(0, std::memory_order_relaxed);
                encLife->diagEncSubUs[i].store(0, std::memory_order_relaxed);
                encLife->diagEncLockUs[i].store(0, std::memory_order_relaxed);
                encLife->diagEncOtherUs[i].store(0, std::memory_order_relaxed);
                encLife->diagEncSlotPic[i].store(0, std::memory_order_relaxed);
            }
            encLife->stageRingSize = kDiagRing;
        }
    }
    m_running = true;
    m_sendThread = std::thread([this] { RunSender(); });
    m_encodeThread = std::thread([this] { RunEncoder(); });
    m_thread = std::thread([this] { Run(); });
    return true;
}

void VrStream::Quiet() {
    m_running = false;
    m_sender.RequestStop();
    // Under the locks: a thread between checking m_running and waiting would miss the wake-up.
    { std::lock_guard lock(m_jobMutex); }
    { std::lock_guard lock(m_sendMutex); }
    { std::lock_guard lock(m_motionSyncMutex); }
    if (auto encLife = FindEncoderLifetime(this)) {
        { std::lock_guard lock(encLife->mutex); }
        encLife->cv.notify_all();
    }
    m_jobReady.notify_all();
    m_jobTaken.notify_all();
    m_sendCv.notify_all();
    m_motionSyncCv.notify_all();
    if (m_motionWakeEvent) SetEvent(m_motionWakeEvent);
}

void VrStream::Stop() {
    Quiet();
    if (m_encodeThread.joinable()) m_encodeThread.join();
    if (m_thread.joinable()) m_thread.join();
    if (m_sendThread.joinable()) m_sendThread.join();
    {
        std::lock_guard lock(m_jobMutex);
        m_job.reset();
        m_encoding = nullptr;
        m_jobSinceNs.store(0, std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(m_sendMutex);
        m_send.reset();
        m_sendSinceNs.store(0, std::memory_order_relaxed);
    }
    m_motionHasPendingRead.store(false, std::memory_order_release);
}

static const char* ProducerName(rcvr::ProducerKind k) {
    switch (k) {
        case rcvr::ProducerKind::SteamVR: return "steamvr";
        case rcvr::ProducerKind::OpenXR: return "openxr";
        default: return "";
    }
}

void VrStream::LogFrameFlow(int64_t now) {
    // G10.1: a once-a-second line that puts every key quantity on ONE clock. The other
    // logs each run their own 5/10 s window with a different start, so they never line up;
    // this one is for correlating "when it pumped, what were target/queue/half-rate doing".
    if (!m_diagSinceNs) m_diagSinceNs = now;
    if (now - m_diagSinceNs >= 1'000'000'000LL) {
        const double diagSecs = double(now - m_diagSinceNs) / 1e9;
        m_diagSinceNs = now;
        const uint32_t given1s = m_diagGiven.exchange(0, std::memory_order_relaxed);
        const uint32_t encoded1s = m_diagEncoded.exchange(0, std::memory_order_relaxed);
        const uint32_t dropped1s = m_diagDropped.exchange(0, std::memory_order_relaxed);
        const uint32_t lost1s = m_diagLost.exchange(0, std::memory_order_relaxed);
        // Update live 1 s rates before Stats() so rc diag 1s, AUTO ClassifyBottleneck, and
        // the headset's 1 Hz LinkPolicy read current 1 s rates instead of a 10 s stale step
        // (which froze gameFps at 23/s for 9 s after a pause and falsely tripped half+generate).
        if (diagSecs > 0.0 && diagSecs <= 2.5) {
            m_lastGameFps.store(double(given1s) / diagSecs, std::memory_order_relaxed);
            m_lastEncFps.store(double(encoded1s) / diagSecs, std::memory_order_relaxed);
            m_lastDroppedFps.store(double(dropped1s) / diagSecs, std::memory_order_relaxed);
        }
        const VideoSenderStats s = Stats();
        // ROUND19 T1: frame-level identity + encode-time distribution for the window just
        // ended (telemetry only; reads the counters the send path keeps above).
        const uint32_t end = m_diagEncIdx.load(std::memory_order_relaxed);
        const uint32_t count = std::min<uint32_t>(m_diagEncCount.exchange(0, std::memory_order_relaxed), uint32_t(kDiagRing));
        const auto encLife = FindEncoderLifetime(this);
        const bool hasStageRings = encLife && encLife->stageRingSize == kDiagRing;
        std::vector<SlowFrameDiagSample> frames;  // window order
        frames.reserve(count);
        VisitDiagRing(end, count, uint32_t(kDiagRing), [&](uint32_t idx) {
            SlowFrameDiagSample sample;
            sample.seq = m_diagSeqRing[idx].load(std::memory_order_relaxed);
            sample.encodeMs = m_diagEncUs[idx].load(std::memory_order_relaxed) / 1000.0;
            if (hasStageRings) {
                sample.mapUs = encLife->diagEncMapUs[idx].load(std::memory_order_relaxed);
                sample.submitUs = encLife->diagEncSubUs[idx].load(std::memory_order_relaxed);
                sample.lockUs = encLife->diagEncLockUs[idx].load(std::memory_order_relaxed);
                sample.otherUs = encLife->diagEncOtherUs[idx].load(std::memory_order_relaxed);
                const uint32_t slotPic = encLife->diagEncSlotPic[idx].load(std::memory_order_relaxed);
                sample.inputBufferIndex = UnpackDiagInputSlot(slotPic);
                sample.outputBufferIndex = UnpackDiagOutputSlot(slotPic);
                sample.picType = UnpackDiagPicType(slotPic);
            }
            frames.push_back(sample);
        });
        const uint32_t seqMin = m_diagSeqMin.exchange(0, std::memory_order_relaxed);
        const uint32_t seqMax = m_diagSeqMax.exchange(0, std::memory_order_relaxed);
        std::vector<double> encSorted;
        encSorted.reserve(frames.size());
        for (const auto& f : frames) encSorted.push_back(f.encodeMs);
        std::sort(encSorted.begin(), encSorted.end());
        const double p50 = encSorted.empty() ? 0.0 : encSorted[size_t((encSorted.size() - 1) * 50 / 100)];
        const double p95 = encSorted.empty() ? 0.0 : encSorted[size_t((encSorted.size() - 1) * 95 / 100)];
        const double p99 = encSorted.empty() ? 0.0 : encSorted[size_t((encSorted.size() - 1) * 99 / 100)];
        const double periodMs = m_config.fps > 0 ? 1000.0 / m_config.fps : 0.0;
        char seqPart[32];
        if (seqMax) snprintf(seqPart, sizeof(seqPart), ", seq %u-%u", seqMin, seqMax);
        else snprintf(seqPart, sizeof(seqPart), ", seq -");
        // A79 phase M (stale-flush attribution, reading only): the send-side pacing
        // backlog and the burst-overrun counter on the same line (the pair that
        // separates "the clock was pushed ahead by debt" from "the socket held the
        // burst back"), plus the in-slot age of the frame now sitting in m_job and in
        // the send slot (-1.0 = the slot was empty at the tick). All are relaxed reads
        // of snapshots their owning threads store at the existing write points; no
        // lock, no new primitive. Appended AFTER the leading fields, which stay
        // byte-for-byte for tools/logpair.py PC_DIAG and analyze_dual.py RE_DIAG1S
        // (neither regex is end-anchored, so an append cannot break them).
        const double backlogMs = double(m_sender.SendBacklogNs()) / 1e6;
        const uint32_t overruns = m_sender.BudgetOverruns();
        // Sticky per-frame boundary debt (video_transport.h). sendBacklog above is read at
        // whatever phase this 1 s tick lands in, so it was 0.0 ms in 80 % of the 2026-12-10
        // session while the same field read 8.5 ms (p50) from the sender's own line; the
        // sticky value is the wait the last frame really incurred.
        const double boundaryDebtMs = double(m_sender.BoundaryDebtNs()) / 1e6;
        const int64_t jobSince = m_jobSinceNs.load(std::memory_order_relaxed);
        const int64_t sendSince = m_sendSinceNs.load(std::memory_order_relaxed);
        // Stamps come from other threads' NowNs(), so the caller's `now` can be behind one written
        // while this line was being built; a clock read after the stamps never can.
        const int64_t ageNow = rc::NowNs();
        const double jobAgeMs = jobSince ? double(ageNow - jobSince) / 1e6 : -1.0;
        const double sendAgeMs = sendSince ? double(ageNow - sendSince) / 1e6 : -1.0;
        // A83 phase M (reading only), appended at the END - logpair.py PC_DIAG :39 and
        // analyze_dual.py RE_DIAG1S :46 are not end-anchored. submitGap = deltas of
        // consecutive driver-written submitPcNs (driver.cpp:846): the producer's cadence,
        // independent of our pull loop, so it alone separates H4a (producer gave ~56/s)
        // from H4b (it gave 90/s, we took 56/s); arrival1s = our side, same window.
        // n/a = no valid sample (submitPcNs == 0 excluded, never a 0 min). Signed: a
        // negative falsifies the cross-process QPC assumption - never abs()'d. %.1f per M4.
        const auto fmtRange = [](char* b, size_t n, const char* name, uint32_t samples, int64_t minNs, int64_t maxNs) {
            if (samples) snprintf(b, n, ", %s %.1f-%.1f ms", name, double(minNs) / 1e6, double(maxNs) / 1e6);
            else snprintf(b, n, ", %s n/a", name);
        };
        char arrPart[64], subPart[64], s2jPart[64];
        fmtRange(arrPart, sizeof(arrPart), "arrival1s", m_cadArrivalSamples, m_cadArrivalMinNs, m_cadArrivalMaxNs);
        fmtRange(subPart, sizeof(subPart), "submitGap", m_cadSubmitSamples, m_cadSubmitMinNs, m_cadSubmitMaxNs);
        if (m_cadSubmitToJobSamples)
            snprintf(s2jPart, sizeof(s2jPart), ", submitToJob avg %.1f/max %.1f ms",
                     double(m_cadSubmitToJobSumNs) / m_cadSubmitToJobSamples / 1e6,
                     double(m_cadSubmitToJobMaxNs) / 1e6);
        else snprintf(s2jPart, sizeof(s2jPart), ", submitToJob n/a");
        const auto fmtAvgMax = [](char* b, size_t n, const char* name, const DiagTiming& t) {
            if (t.samples)
                snprintf(b, n, ", %s avg/max %.1f/%.1f ms", name,
                         double(t.sumNs) / t.samples / 1e6, double(t.maxNs) / 1e6);
            else snprintf(b, n, ", %s n/a", name);
        };
        DiagTiming sendWait;
        const uint32_t sendWaitEnd = m_diagSendWaitIdx.load(std::memory_order_relaxed);
        const uint32_t sendWaitCount =
            std::min<uint32_t>(m_diagSendWaitCount.exchange(0, std::memory_order_relaxed), uint32_t(kDiagRing));
        std::vector<double> sendWaitSorted;
        sendWaitSorted.reserve(sendWaitCount);
        VisitDiagRing(sendWaitEnd, sendWaitCount, uint32_t(kDiagRing), [&](uint32_t idx) {
            const uint32_t us = m_diagSendWaitUs[idx].load(std::memory_order_relaxed);
            sendWait.Add(int64_t(us) * 1000);
            sendWaitSorted.push_back(double(us) / 1000.0);
        });
        std::sort(sendWaitSorted.begin(), sendWaitSorted.end());
        const double sendWaitP99 =
            sendWaitSorted.empty() ? 0.0 : sendWaitSorted[size_t((sendWaitSorted.size() - 1) * 99 / 100)];
        // True 1 s P99 for lockWait / convertBlock / per-frame boundary debt: same ring+sort
        // pattern as sendWait above; the rings are written once per frame on the owning thread.
        const auto takeDiagRingP99Ms = [](const std::array<std::atomic<uint32_t>, kDiagRing>& ring,
                                          std::atomic<uint32_t>& idx, std::atomic<uint32_t>& count) {
            const uint32_t end = idx.load(std::memory_order_relaxed);
            const uint32_t n = std::min<uint32_t>(count.exchange(0, std::memory_order_relaxed), uint32_t(kDiagRing));
            std::vector<double> vals;
            vals.reserve(n);
            VisitDiagRing(end, n, uint32_t(kDiagRing), [&](uint32_t slot) {
                vals.push_back(double(ring[slot].load(std::memory_order_relaxed)) / 1000.0);
            });
            std::sort(vals.begin(), vals.end());
            return vals.empty() ? 0.0 : vals[size_t((vals.size() - 1) * 99 / 100)];
        };
        const double lockP99 = takeDiagRingP99Ms(m_diagLockWaitUs, m_diagLockWaitIdx, m_diagLockWaitCount);
        const double convertP99 = takeDiagRingP99Ms(m_diagConvertUs, m_diagConvertIdx, m_diagConvertCount);
        const double debtP99 = takeDiagRingP99Ms(m_diagDebtUs, m_diagDebtIdx, m_diagDebtCount);
        // Read-only 1 s stage-latency snapshot exported via VideoSenderStats::stageLatency.
        // P0-4: wire metadata pcEncodeStartNs/pcEncodeEndNs are rebased in RunSender()
        // right before m_sender.Send() so HMD downlink/QueueGuard excludes PC sendWait/sendBacklog.
        VideoSenderStats::StageLatencyMs stageLatency{};
        stageLatency.captureLockMaxMs = m_diagLock1s.samples ? double(m_diagLock1s.maxNs) / 1e6 : 0.0;
        stageLatency.convertMaxMs = m_diagConvertBlock.samples ? double(m_diagConvertBlock.maxNs) / 1e6 : 0.0;
        stageLatency.encodeP50 = p50;
        stageLatency.encodeP95 = p95;
        stageLatency.encodeP99 = p99;
        stageLatency.sendWaitP99 = sendWaitP99;
        stageLatency.lastBoundaryDebtMs = boundaryDebtMs;
        stageLatency.captureLockP99 = lockP99;
        stageLatency.convertP99 = convertP99;
        stageLatency.boundaryDebtP99 = debtP99;
        m_sender.SetStageLatency(stageLatency);
        char holdPart[96], lockPart[96], convertPart[96], motionPart[96], sendWaitPart[96], jobReplPart[40];
        fmtAvgMax(holdPart, sizeof(holdPart), "hold", m_diagHold);
        fmtAvgMax(lockPart, sizeof(lockPart), "lock", m_diagLock1s);
        fmtAvgMax(convertPart, sizeof(convertPart), "convertBlock", m_diagConvertBlock);
        fmtAvgMax(motionPart, sizeof(motionPart), "motionRead", m_diagMotionRead);
        fmtAvgMax(sendWaitPart, sizeof(sendWaitPart), "sendWait", sendWait);
        snprintf(jobReplPart, sizeof(jobReplPart), ", jobRepl %u", m_diagJobRepl);
        char headAngPart[32] = "n/a", headLinPart[32] = "n/a", headMovePart[32] = "n/a";
        if (m_diagHeadSampled) {
            snprintf(headAngPart, sizeof(headAngPart), "%.0f deg/s", m_diagHeadAngMaxDeg);
            if (m_diagHeadLinKnown)
                snprintf(headLinPart, sizeof(headLinPart), "%.1f cm/s", m_diagHeadLinMaxCmS);
            snprintf(headMovePart, sizeof(headMovePart), "%.1f cm", m_diagHeadMoveMaxCm);
        }
        const uint32_t overruns1s = m_diagOverrunsPrimed ? (overruns >= m_diagOverrunsPrev ? overruns - m_diagOverrunsPrev
                                                                                         : overruns)
                                                        : 0;
        m_diagOverrunsPrev = overruns;
        // Log tier Standard: 1 Hz telemetry is Debug (util_log_filter.h); text/fields unchanged.
        RC_LOGD("rc diag 1s: game %.0f/s enc %.0f/s drop %.0f/s, halfRate %s, target %u kbps, wire %.1f Mbps, "
                "queue %.0f ms, qp %.1f, render %ux%u enc %ux%u%s, enc p50/p95 %.1f/%.1f ms"
                ", sendBacklog %.1f ms, overruns %u, jobAge %.1f ms, sendAge %.1f ms%s%s%s"
                "%s%s%s%s%s%s, overruns1s %u, motionPending %u, boundaryDebt %.1f ms, encP99 %.1f ms, sendWaitP99 %.1f ms, lockP99=%.1f ms, convP99=%.1f ms, debtP99=%.1f ms, headAng %s, headLin %s, headMove %s",
                s.gameFps, s.encFps, s.droppedFps, m_halfRateActive.load(std::memory_order_relaxed) ? "ON" : "OFF",
                m_sender.TargetBitrateKbps(), s.mbps, s.queueMs, s.qp, s.srcWidth, s.srcHeight, s.encWidth, s.encHeight,
                seqPart, p50, p95, backlogMs, overruns, jobAgeMs, sendAgeMs, arrPart, subPart, s2jPart,
                holdPart, lockPart, convertPart, motionPart, jobReplPart, sendWaitPart, overruns1s, m_diagMotionPending,
                boundaryDebtMs, p99, sendWaitP99, lockP99, convertP99, debtP99,
                headAngPart, headLinPart, headMovePart);
        // Log detail (Settings::logLevel): 1 Hz telemetry is Debug - this companion line and
        // the `rc diag 1s:` / `rc motion 1s:` lines are all RC_LOGD, and the needles in
        // tools/test-generation-contracts.py were updated in the same change to pin the Debug
        // spelling with the field order unchanged. `drop above` refers to the drop field of
        // the `rc diag 1s:` line, which the full tier keeps.
        RC_LOGD("rc diag 1s lost: acquire/convert/encode drops %u (drop above is queue replacement only)", lost1s);
        m_diagHeadAngMaxDeg = 0.f;
        m_diagHeadLinMaxCmS = 0.f;
        m_diagHeadMoveMaxCm = 0.f;
        m_diagHeadSampled = false;
        m_diagHeadLinKnown = false;
        m_diagHold = {};
        m_diagLock1s = {};
        m_diagConvertBlock = {};
        m_diagMotionRead = {};
        m_diagMotionPending = 0;
        const uint32_t motionRequests = m_diagMotionRequests.exchange(0, std::memory_order_acq_rel);
        const rc::MotionMailboxStats motion = m_motionResults.Stats();
        const auto motionDelta = [&](auto member) { return motion.*member - m_diagMotionPrev.*member; };
        const bool hasMailboxActivity = rc::MotionMailboxHasActivity(motion, m_diagMotionPrev);
        const double oldestAgeMs = ElapsedPositiveNs(now, motion.oldestEnqueuedNs);
        const double newestAgeMs = ElapsedPositiveNs(now, motion.newestEnqueuedNs);
        if (rc::ShouldLogMotionDiagnostics(m_config.motionField, hasMailboxActivity,
                                          m_motionDiagStateKnown, m_motionDiagEnabled)) {
            // Log tier Standard: 1 Hz telemetry is Debug (util_log_filter.h); text/fields unchanged.
            RC_LOGD("rc motion 1s: enabled %d, encoded %u, fields %llu, attached %llu, missing %llu, expired %llu, "
                    "evicted %llu, cleared %llu, invalid %llu, pending %llu, oldestAge %.1f ms, newestAge %.1f ms, "
                    "skipped %llu (pressure %llu, resetGap %llu, idle %llu, stride %llu)",
                    int(m_config.motionField), motionRequests,
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::produced)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::hits)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::misses)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::expired)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::evicted)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::cleared)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::invalid)),
                    static_cast<unsigned long long>(motion.pending), oldestAgeMs / 1e6, newestAgeMs / 1e6,
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::skipped)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::skippedPressure)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::resetGap)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::skippedIdle)),
                    static_cast<unsigned long long>(motionDelta(&rc::MotionMailboxStats::skippedStride)));
        }
        m_motionDiagStateKnown = true;
        m_motionDiagEnabled = m_config.motionField;
        m_diagMotionPrev = motion;
        m_diagJobRepl = 0;
        m_cadArrivalSamples = 0; m_cadArrivalMinNs = m_cadArrivalMaxNs = 0;
        m_cadSubmitSamples = 0; m_cadSubmitMinNs = m_cadSubmitMaxNs = 0;
        m_cadSubmitToJobSamples = 0; m_cadSubmitToJobSumNs = m_cadSubmitToJobMaxNs = 0;
        // ROUND19 T1 + P0-5: sparse slow-frame trace, only under pressure, at most 8 per window.
        // Leading "slow-frames seq=... enc=... ms" stays byte-for-byte compatible; per-stage
        // microsecond breakdown and slot/picType for top3 slowest frames are appended at the end.
        if ((s.droppedFps > 0.0 || (periodMs > 0 && p95 > periodMs)) && !frames.empty()) {
            const std::string line = FormatSlowFramesDiag(frames);
            RC_LOGI("%s", line.c_str());
        }
    }

    if (!m_flowSinceNs) m_flowSinceNs = now;
    if (now - m_flowSinceNs < 10'000'000'000LL) return;
    const double secs = double(now - m_flowSinceNs) / 1e9;
    m_flowSinceNs = now;
    const uint32_t given = m_flowGiven.exchange(0), bridge = m_flowReplacedBridge.exchange(0),
                   queue = m_flowReplacedQueue.exchange(0), encoded = m_flowEncoded.exchange(0);
    const uint32_t staleDrops = m_flowStaleDrops.exchange(0);  // A26: the window's flush count
    const int64_t convertNs = m_flowConvertNs.exchange(0), encodeNs = m_flowEncodeNs.exchange(0),
                  heldNs = m_flowHeldNs.exchange(0);
    if (!given) return;
    const uint32_t converted = BoundedConvertedCount(given, bridge);
    // G10.3: arrival-gap and keyed-mutex wait spread, reset each 10 s window.
    const uint32_t gapMin = m_diagGapMin, gapMax = m_diagGapMax;
    const uint32_t lockN = m_diagLockSamples;
    const double lockAvgMs = lockN ? double(m_diagLockSumNs) / lockN / 1e6 : 0.0;
    const double lockMaxMs = double(m_diagLockMaxNs) / 1e6;
    m_diagGapMin = 0;
    m_diagGapMax = 0;
    m_diagLockSamples = 0;
    m_diagLockSumNs = 0;
    m_diagLockMaxNs = 0;
    RC_LOGI("VR frames: %.0f/s from the game, %.0f/s encoded; %.0f/s replaced before conversion, %.0f/s while "
            "the encoder was busy; conversion %.1f ms, encoding %.1f ms, held for the encoder %.1f ms, "
            "arrivalGap %u-%u ms, lockWait avg %.1f/max %.1f ms (%u)",
            given / secs, encoded / secs, bridge / secs, queue / secs,
            converted ? double(convertNs) / converted / 1e6 : 0.0, encoded ? double(encodeNs) / encoded / 1e6 : 0.0,
            converted ? double(heldNs) / converted / 1e6 : 0.0,
            gapMin, gapMax, lockAvgMs, lockMaxMs, lockN);
    // A26: the window's stale-flush count, on its own line and only when it fired -
    // the steady state's log stream stays byte-for-byte as it was.
    if (staleDrops)
        RC_LOGI("VR stale flush: %u frame(s) dropped past their display moment in this 10 s window", staleDrops);
}

void VrStream::WaitForMotionField(uint64_t frameIndex, uint64_t headsetTargetNs, double encodeMs) {
    if (!frameIndex || !headsetTargetNs || m_motionResults.HasTimestamp(frameIndex, headsetTargetNs)) return;
    if (!m_motionHasPendingRead.load(std::memory_order_acquire)) return;
    const bool jobPending = m_jobSinceNs.load(std::memory_order_relaxed) != 0;
    const double budgetMs = rc::MotionReadbackWaitBudgetMs(m_config.fps, encodeMs, jobPending);
    if (budgetMs <= 0.0) return;
    m_motionWaiters.fetch_add(1, std::memory_order_acq_rel);
    if (m_motionWakeEvent) SetEvent(m_motionWakeEvent);
    {
        std::unique_lock lock(m_motionSyncMutex);
        m_motionSyncCv.wait_for(lock, std::chrono::microseconds(static_cast<int64_t>(budgetMs * 1000.0)), [&] {
            return !m_running || m_motionResults.HasTimestamp(frameIndex, headsetTargetNs) ||
                   !m_motionHasPendingRead.load(std::memory_order_acquire) ||
                   m_jobSinceNs.load(std::memory_order_relaxed) != 0;
        });
    }
    m_motionWaiters.fetch_sub(1, std::memory_order_acq_rel);
}

int64_t VrStream::WaitForEncoder(int64_t convertAvgNs, const std::function<bool()>& pollMotion) {
    const int64_t start = rc::NowNs();
    const auto finish = [&] {
        const int64_t heldNs = rc::NowNs() - start;
        m_flowHeldNs += heldNs;
        m_diagHold.Add(heldNs);
        return heldNs;
    };
    {
        std::unique_lock lock(m_jobMutex);
        // The frame before still waits for the encoder: one converted now would only replace it.
        if (m_job) {
            const int64_t waitEndNs = rc::NowNs() + 100'000'000LL;
            while (m_running && m_job) {
                if (rc::NowNs() >= waitEndNs) break;
                bool morePending = false;
                if (pollMotion) {
                    lock.unlock();
                    morePending = pollMotion();
                    lock.lock();
                }
                if (!m_running || !m_job) break;
                const int64_t remNs = waitEndNs - rc::NowNs();
                if (remNs <= 0) break;
                const int sliceMs = morePending ? 1 : int((remNs + 999'999) / 1'000'000);
                m_jobTaken.wait_for(lock, std::chrono::milliseconds(std::max(1, sliceMs)),
                                    [this] { return !m_running || !m_job; });
            }
        }
        if (!m_encoding || m_job) {
            lock.unlock();
            if (pollMotion) (void)pollMotion();
            return finish();
        }
    }
    // The encoder is busy: take the game's next frame so its conversion ends about when the
    // encoder is free. Taken sooner, it would wait for the encoder and arrive older. Meanwhile the
    // frame stays in the bridge, and the driver holds the game until it's taken: the game renders
    // at the rate the encoder keeps up with, not frames that would be thrown away.
    const int64_t readyAt = m_encodeStartNs + m_encodeAvgNs - convertAvgNs - 1'000'000;
    const int64_t sleepUntil = std::min(readyAt, rc::NowNs() + 20'000'000);
    bool useTimer = m_holdTimer.Valid();
    while (m_running) {
        {
            std::lock_guard lock(m_jobMutex);
            if (!m_encoding) break;  // encoder finished early: feed it immediately instead of oversleeping
        }
        const int64_t floorNs = useTimer ? 300'000 : 1'000'000;
        const int64_t remainingNs = sleepUntil - rc::NowNs();
        if (remainingNs < floorNs) break;
        const bool morePending = pollMotion && pollMotion();
        const int64_t remAfterNs = sleepUntil - rc::NowNs();
        if (remAfterNs < floorNs) break;
        if (useTimer) {
            const int64_t wakeTargetNs = morePending ? std::min(sleepUntil, rc::NowNs() + 1'000'000) : sleepUntil;
            const int64_t waitNs = wakeTargetNs - rc::NowNs();
            if (waitNs <= 300'000) {
                while (m_running && rc::NowNs() < wakeTargetNs) YieldProcessor();
                continue;
            }
            if (m_holdTimer.ArmRelativeNs(waitNs - 300'000)) {
                const DWORD timeoutMs = DWORD(waitNs / 1'000'000) + 2u;
                if (m_motionWakeEvent) {
                    HANDLE handles[2] = {m_holdTimer.Handle(), m_motionWakeEvent};
                    WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
                } else {
                    WaitForSingleObject(m_holdTimer.Handle(), timeoutMs);
                }
                continue;
            }
            useTimer = false;  // arm failed: fall back to the coarse event wait for the rest of this hold
        }
        const DWORD sleepMs = DWORD(morePending ? 1 : int(remAfterNs / 1'000'000));
        if (m_motionWakeEvent)
            WaitForSingleObject(m_motionWakeEvent, sleepMs);
        else
            rc::SleepMs(int(sleepMs));
    }
    if (pollMotion) (void)pollMotion();
    return finish();
}

void VrStream::Run() {
    ScopedCoInit com;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);  // highest MMCSS class
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);

    ID3D11Device* device = m_bridge ? m_bridge->Device() : nullptr;
    rcvr::Shared* shared = m_bridge ? m_bridge->Shared() : nullptr;
    if (!device || !shared) {
        RC_LOGE("VR: bridge device or shared memory unavailable; aborting VR capture loop");
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) {
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }
    // The conversion queues behind the game's GPU work otherwise; with a busy GPU it waits most
    // of a frame. A relative priority, within this process's class: no privilege needed.
    {
        static std::once_flag logged;
        ComPtr<IDXGIDevice> dxgi;
        const HRESULT hr = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ? dxgi->SetGPUThreadPriority(7) : E_NOINTERFACE;
        std::call_once(logged, [hr] { RC_LOGI("VR: GPU priority for conversion %s", SUCCEEDED(hr) ? "raised" : "unchanged (refused)"); });
    }

    // Three YUV targets: one the encoder reads, one waiting for it, one being converted into.
    ColorConverter converters[3];
    auto encLife = GetEncoderLifetime(this);
    // Destroyed before converters[3]: ensures RunEncoder() has destroyed its VideoEncoder
    // (unregistering NVENC D3D11 resource handles) before converter textures are freed.
    struct EncoderExitBarrier {
        std::shared_ptr<EncoderLifetime> life;
        ~EncoderExitBarrier() {
            if (!life) return;
            std::unique_lock lock(life->mutex);
            life->cv.wait(lock, [&] { return !life->active; });
        }
    } encoderExitBarrier{encLife};
    Foveator foveator;
    const bool foveated = m_config.foveatedEyeWidth && m_config.foveatedEyeHeight;
    uint32_t srcWidth = 0, srcHeight = 0;  // the frame from the game
    uint32_t encWidth = 0, encHeight = 0;  // what's encoded: smaller when foveated
    bool convertersReady = false;
    uint64_t converterGen = 0;
    uint32_t lastConfigGen = shared->configGeneration;
    uint32_t lastFoveatorConfigGen = lastConfigGen;
    rc::HalfRateState halfRateState;
    bool motionSkipPending = false;
    // Hysteresis state for the GPU-pressure motion gate: kept stack-local to Run() so
    // single-thread ownership is compiler-enforced and every session start begins clean.
    bool skipMotionForPressureState = false;
    const bool motionIdleGate = MotionIdleGateEnabled();
    const uint32_t motionStride = MotionStride();
    bool skipMotionForIdleState = false;
    uint32_t motionStrideOrdinal = 0;
    m_sender.SetPacingMode(m_config.pacingMode, 0);
    m_diagOverrunsPrev = m_sender.BudgetOverruns();
    m_diagOverrunsPrimed = true;
    uint64_t lastFrameIndex = 0;
    int64_t lastFrameNs = 0;
    bool streaming = false;
    rcvr::ProducerKind lastProducer = rcvr::ProducerKind::None;
    std::string lastApp;
    MotionEstimator motion;
    const bool asyncMotion = AsyncMotionReadback();
    bool motionReady = false;
    uint64_t lastMotionFrameIndex = 0;
    std::map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> motionViews;
    rcvr::BridgePose motionPose{};
    uint64_t motionPreviousTimestamp = 0;
    int64_t motionPrevSubmitNs = 0;
    uint64_t motionLastIntervalNs = 0;
    std::vector<float> motionField;
    // A18: the quantized grid lives on in m_motionGridPrev (the hysteresis state) instead of
    // a local, per the card: the cross-frame state belongs to VrStream.
    uint32_t lastTextureGeneration = m_bridge->TextureGeneration();
    // A61: a producer that restarted starts its frame counter over (driver.cpp resets it
    // per vrserver process) and the textures may be a new generation. Everything derived
    // from the old producer's frames has to go with it - above all lastFrameIndex, which
    // otherwise rejects every new frame as stale for the rest of the session.
    const auto resetProducerCaches = [&] {
        lastFrameIndex = 0;
        m_diagArrivalPrevNs = 0;
        m_cadPrevSubmitNs = 0;  // A83: the next frame becomes the cadence baseline again
        motionViews.clear();  // the SRVs pin the previous generation's textures
        for (auto& c : converters) c.ResetInputCache();
        if (foveated && convertersReady &&
            !foveator.Init(device, srcWidth / 2, srcHeight, encWidth / 2, encHeight, m_config.foveaSize,
                           m_config.tenBit)) {
            convertersReady = false;
        }
        motion.Reset();
        m_motionHasPendingRead.store(false, std::memory_order_release);
        if (m_motionWaiters.load(std::memory_order_acquire) > 0) {
            std::lock_guard lock(m_motionSyncMutex);
            m_motionSyncCv.notify_all();
        }
        lastMotionFrameIndex = 0;
        motionSkipPending = false;
        skipMotionForPressureState = false;
        skipMotionForIdleState = false;
        motionStrideOrdinal = 0;
        m_motionGridPrev.clear();
        m_motionResults.Clear();
        motionPose = rcvr::BridgePose{};
        motionPreviousTimestamp = 0;
        m_diagHeadMotion = {};
        motionPrevSubmitNs = 0;
        motionLastIntervalNs = 0;
    };

    m_onState("waiting", "", "");
    bool firstFrameLogged = false;
    int64_t lastWaitReportNs = rc::NowNs();
    int64_t convertAvgNs = 0;
    // Drain any finished async GPU motion readbacks before RunEncoder reaches AttachMotionField,
    // instead of leaving them unread until the next game frame wakes this loop.
    const auto pollPendingMotion = [&]() -> bool {
        if (!streaming || m_paused || !asyncMotion || !motionReady) return false;
        bool publishedAny = false;
        if (motion.HasPendingRead()) {
            bool slotConsumed = false;
            do {
                rc::MotionReadbackTiming timing;
                slotConsumed = false;
                if (motion.TryRead(ctx.Get(), motionField, timing, slotConsumed)) {
                    const uint64_t publishedNs = uint64_t(rc::NowNs());
                    if (rc::PublishMotionField(m_motionResults, true, timing, uint16_t(motion.GridWidth()),
                                               uint16_t(motion.GridHeight()), uint16_t(MotionEstimator::kBlockSize),
                                               motionField, m_motionGridPrev, publishedNs)) {
                        publishedAny = true;
                    }
                }
            } while (slotConsumed && motion.HasPendingRead());
        }
        const bool stillPending = motion.HasPendingRead();
        m_motionHasPendingRead.store(stillPending, std::memory_order_release);
        if (publishedAny || (!stillPending && m_motionWaiters.load(std::memory_order_acquire) > 0)) {
            std::lock_guard lock(m_motionSyncMutex);
            m_motionSyncCv.notify_all();
        }
        return stillPending;
    };
    while (m_running) {
        const int64_t waitStartNs = rc::NowNs();
        for (;;) {
            const bool wasPending = pollPendingMotion();
            const int64_t elapsedMs = (rc::NowNs() - waitStartNs) / 1'000'000;
            if (!wasPending && elapsedMs >= 50) break;
            const DWORD timeoutMs = wasPending ? 1u : DWORD(50 - elapsedMs);
            HANDLE waitHandles[2] = {m_bridge->FrameEvent(), m_motionWakeEvent};
            const DWORD waitCount = m_motionWakeEvent ? 2u : 1u;
            const DWORD waitRes = WaitForMultipleObjects(waitCount, waitHandles, FALSE, timeoutMs);
            if (!m_running) break;
            (void)pollPendingMotion();
            if (waitRes == WAIT_OBJECT_0 || !wasPending) break;
            const LONG64 ready = shared->latestReadySlot;
            if (ready >= 0) {
                const int readySlot = int(ready & 0xFF);
                if (readySlot < rcvr::kFrameSlots && shared->slots[readySlot].state == rcvr::kSlotReady) break;
            }
            if (rc::NowNs() - waitStartNs >= 50'000'000LL) break;
        }
        if (!m_running) break;
        // Not before the encoder is about to want it; the frame waits in the bridge, the game with it.
        const auto hasReadyBridgeFrame = [&]() -> bool {
            const LONG64 ready = shared->latestReadySlot;
            if (ready < 0) return false;
            const int readySlot = int(ready & 0xFF);
            return readySlot < rcvr::kFrameSlots && shared->slots[readySlot].state == rcvr::kSlotReady;
        };
        int64_t frameHoldNs = -1;
        if (streaming && !m_paused && hasReadyBridgeFrame())
            frameHoldNs = WaitForEncoder(convertAvgNs, pollPendingMotion);
        const int64_t now = rc::NowNs();
        // A61: dead-producer recovery and a resolution change both hand out new textures.
        if (const uint32_t generation = m_bridge->TextureGeneration(); generation != lastTextureGeneration) {
            RC_LOGI("VR: bridge textures recreated (generation %u -> %u), restarting frame accounting",
                    lastTextureGeneration, generation);
            lastTextureGeneration = generation;
            resetProducerCaches();
        }
        // No picture: say every 10 s what the bridge looks like, so a log shows whether the
        // driver never sent a frame or frames arrive and get dropped here.
        if (!streaming && now - lastWaitReportNs > 10'000'000'000LL) {
            lastWaitReportNs = now;
            RC_LOGW("VR: no frame sent for 10 s. Producer %s (pid %ld), latest slot %lld, slots %ld/%ld/%ld, "
                    "heartbeat %.1f s ago, encoder %s",
                    ProducerName(m_bridge->ActiveProducer()), long(shared->producerPid), (long long)shared->latestReadySlot,
                    long(shared->slots[0].state), long(shared->slots[1].state), long(shared->slots[2].state),
                    shared->producerHeartbeatNs ? double(rcvr::QpcNowNs() - shared->producerHeartbeatNs) / 1e9 : -1.0,
                    convertersReady ? "ready" : "not created");
        }
        if (streaming && !m_paused) {
            LogFrameFlow(now);
        } else {
            m_diagSinceNs = 0;
            m_diagGiven.store(0, std::memory_order_relaxed);
            m_diagEncoded.store(0, std::memory_order_relaxed);
            m_diagDropped.store(0, std::memory_order_relaxed);
            m_diagLost.store(0, std::memory_order_relaxed);
        }

        const rcvr::ProducerKind producer = m_bridge->ActiveProducer();
        const std::string app = m_bridge->ApplicationName();
        // A88: one second was too eager. A tier rebuild (A87 no longer does one),
        // a SteamVR resolution settle or a single slow game frame (the 10:17 log
        // has 801 ms gaps) used to trip "waiting" and send the headset to the
        // desktop view; coming back meant another visible hitch. Three seconds
        // still reports a real dead producer, and the 10 s WARN below is unchanged.
        const bool fresh = now - lastFrameNs < 3'000'000'000LL;
        if (streaming && !fresh) {
            streaming = false;
            m_streaming = false;
            lastWaitReportNs = now;
            m_onState("waiting", ProducerName(producer), app);
        }
        if (producer != lastProducer || app != lastApp) {
            lastProducer = producer;
            lastApp = app;
            m_onState(streaming ? "running" : "waiting", ProducerName(producer), app);
        }

        const LONG64 latest = shared->latestReadySlot;
        if (latest < 0) continue;
        const int slot = int(latest & 0xFF);
        if (slot >= rcvr::kFrameSlots) continue;
        rcvr::FrameSlot& fs = shared->slots[slot];
        if (InterlockedCompareExchange(&fs.state, rcvr::kSlotReading, rcvr::kSlotReady) != rcvr::kSlotReady) continue;
        float headAngDeg = -1.f;
        float headLinCmS = -1.f;
        float headMoveCm = -1.f;
        {
            rcvr::TrackingSnapshot tracking{};
            const bool haveTracking = rcvr::ReadTracking(shared, tracking);
            const HeadMotionSample head = SampleHeadMotion(
                m_diagHeadMotion, haveTracking && (tracking.flags & rc::kTrackHmdValid), tracking.hmd.position,
                tracking.hmd.orientation, tracking.hmd.linearVelocity, tracking.hmd.angularVelocity,
                tracking.receivedPcNs);
            if (head.valid) {
                m_diagHeadSampled = true;
                headAngDeg = head.angDegS;
                headMoveCm = head.moveCm;
                if (head.linKnown) {
                    m_diagHeadLinKnown = true;
                    headLinCmS = head.linCmS;
                    if (headLinCmS > m_diagHeadLinMaxCmS) m_diagHeadLinMaxCmS = headLinCmS;
                }
                if (headAngDeg > m_diagHeadAngMaxDeg) m_diagHeadAngMaxDeg = headAngDeg;
                if (headMoveCm > m_diagHeadMoveMaxCm) m_diagHeadMoveMaxCm = headMoveCm;
            }
        }
        // A61: a restarted producer's counter runs backwards. Read only after a successful
        // CAS: before it, the slot's index is whatever the last wake already consumed.
        if (lastFrameIndex != 0 && fs.frameIndex <= lastFrameIndex) {
            RC_LOGI("VR: producer restarted (frame %llu -> %llu), restarting frame accounting",
                    (unsigned long long)lastFrameIndex, (unsigned long long)fs.frameIndex);
            resetProducerCaches();
        }
        // Frames the game finished that were replaced before this one was taken.
        if (lastFrameIndex && !m_paused) {
            const uint64_t given = fs.frameIndex - lastFrameIndex;
            m_flowGiven += uint32_t(given);
            m_diagGiven.fetch_add(uint32_t(given), std::memory_order_relaxed);
            m_flowReplacedBridge += uint32_t(given - 1);
            // G10.3: arrival gap distribution. A steady fps with a bimodal gap is
            // hidden by the mean; min..max in the 10 s line makes it visible.
            if (m_diagArrivalPrevNs) {
                const uint32_t gapMs = uint32_t((now - m_diagArrivalPrevNs) / 1'000'000);
                if (m_diagGapMin == 0 || gapMs < m_diagGapMin) m_diagGapMin = gapMs;
                if (gapMs > m_diagGapMax) m_diagGapMax = gapMs;
                // A83 phase M: our-side gap on the 1 s diag window (the 10 s %u-%u above untouched).
                const int64_t gapNs = now - m_diagArrivalPrevNs;
                if (!m_cadArrivalSamples || gapNs < m_cadArrivalMinNs) m_cadArrivalMinNs = gapNs;
                if (!m_cadArrivalSamples || gapNs > m_cadArrivalMaxNs) m_cadArrivalMaxNs = gapNs;
                m_cadArrivalSamples++;
            }
            m_diagArrivalPrevNs = now;
            // A83 phase M: the producer's own cadence - the driver writes submitPcNs
            // (driver.cpp:846) whether or not our loop keeps up, which is why this delta
            // separates H4a/H4b while arrivalGap cannot. submitPcNs == 0 drops the
            // baseline instead of entering the statistics as 0; the delta stays signed.
            if (fs.submitPcNs == 0) {
                m_cadPrevSubmitNs = 0;
            } else {
                if (m_cadPrevSubmitNs) {
                    const int64_t d = fs.submitPcNs - m_cadPrevSubmitNs;
                    if (!m_cadSubmitSamples || d < m_cadSubmitMinNs) m_cadSubmitMinNs = d;
                    if (!m_cadSubmitSamples || d > m_cadSubmitMaxNs) m_cadSubmitMaxNs = d;
                    m_cadSubmitSamples++;
                }
                m_cadPrevSubmitNs = fs.submitPcNs;
            }
        }

        if (m_paused) {
            lastFrameIndex = fs.frameIndex;
            lastFrameNs = now;
            rcvr::ReleaseReadingSlot(&fs.state);
            motion.Reset();
            m_motionHasPendingRead.store(false, std::memory_order_release);
            if (m_motionWaiters.load(std::memory_order_acquire) > 0) {
                std::lock_guard lock(m_motionSyncMutex);
                m_motionSyncCv.notify_all();
            }
            lastMotionFrameIndex = 0;
            motionSkipPending = false;
            skipMotionForPressureState = false;
            skipMotionForIdleState = false;
            motionStrideOrdinal = 0;
            // A18: the hysteresis state follows the estimator's - the next frame compares
            // against nothing, so every block starts over from still.
            m_motionGridPrev.clear();
            m_motionResults.Clear();
            if (!streaming) {
                streaming = true;
                m_streaming = true;
                m_onState("running", ProducerName(producer), app);
            }
            continue;
        }

        ComPtr<ID3D11Texture2D> texRef = m_bridge->SlotTexture(slot);
        ID3D11Texture2D* tex = texRef.Get();
        if (!tex) {
            WarnEvery5s("VR frame dropped: the frame's texture isn't available");
            m_diagLost.fetch_add(1, std::memory_order_relaxed);
            rcvr::ReleaseReadingSlot(&fs.state);
            continue;
        }
        const uint32_t currentConfigGen = shared->configGeneration;
        if (currentConfigGen != lastConfigGen) {
            lastConfigGen = currentConfigGen;
            motionViews.clear();
        }
        if (currentConfigGen != lastFoveatorConfigGen) {
            lastFoveatorConfigGen = currentConfigGen;
            for (auto& c : converters) c.ResetInputCache();
            if (foveated && convertersReady &&
                !foveator.Init(device, srcWidth / 2, srcHeight, encWidth / 2, encHeight, m_config.foveaSize,
                               m_config.tenBit)) {
                convertersReady = false;
            }
        }
        D3D11_TEXTURE2D_DESC desc;
        tex->GetDesc(&desc);
        if (!firstFrameLogged) {
            firstFrameLogged = true;
            RC_LOGI("VR: first frame from %s (%ux%u, format %u)", ProducerName(producer), desc.Width, desc.Height,
                    unsigned(desc.Format));
        }
        if (!convertersReady || srcWidth != (desc.Width & ~1u) || srcHeight != (desc.Height & ~1u)) {
            srcWidth = desc.Width & ~1u;
            srcHeight = desc.Height & ~1u;
            // ROUND18 L2: encWidth/Height are what the ENCODER sees; srcWidth/Height
            // stay the render size (displayed on the headset, and logged separately).
            // encodeScale is applied to the final encode size, after foveation, so a
            // single rule covers both paths. NV12/P010 need even dimensions.
            {
                const uint32_t baseW = foveated ? m_config.foveatedEyeWidth * 2 : srcWidth;
                const uint32_t baseH = foveated ? m_config.foveatedEyeHeight : srcHeight;
                // ROUND18 L2-FIX2: same helper as the foveation/coded-size metadata,
                // so what we tell the headset is byte-for-byte what the encoder sees.
                encWidth = std::max<uint32_t>(4u, rc::ScaledEncodeSize(baseW, m_config.encodeScale) & ~3u);
                encHeight = rc::ScaledEncodeSize(baseH, m_config.encodeScale);
            }
            m_statSrcW.store(srcWidth, std::memory_order_relaxed);
            m_statSrcH.store(srcHeight, std::memory_order_relaxed);
            convertersReady = false;
            if (foveated && !foveator.Init(device, srcWidth / 2, srcHeight, encWidth / 2, encHeight, m_config.foveaSize, m_config.tenBit)) {
                const HRESULT remHr = device->GetDeviceRemovedReason();
                if (FAILED(remHr)) RC_LOGE("VR foveator init: D3D11 device removed (0x%08lX)", static_cast<unsigned long>(remHr));
                WarnEvery5s("VR frame dropped: foveated encoding didn't start");
                rcvr::ReleaseReadingSlot(&fs.state);
                continue;
            }
            if (converterGen > 0) {
                // Release NVENC's registered handles to the previous converter textures
                // before c.Init() destroys and recreates them.
                uint64_t targetDrain = 0;
                {
                    std::lock_guard lock(encLife->mutex);
                    targetDrain = ++encLife->drainSeq;
                }
                {
                    std::lock_guard lock(m_jobMutex);
                    m_job = EncodeJob{};
                    m_jobSinceNs.store(0, std::memory_order_relaxed);
                }
                m_jobReady.notify_one();
                {
                    std::unique_lock lock(encLife->mutex);
                    encLife->cv.wait(lock, [&] {
                        return !m_running || !encLife->active || encLife->drainAck >= targetDrain;
                    });
                }
                if (!m_running) {
                    rcvr::ReleaseReadingSlot(&fs.state);
                    break;
                }
            }
            bool ok = true;
            ++converterGen;
            const bool amdChromaLeftAligned = m_bridge && m_bridge->VendorId() == 0x1002;
            for (auto& c : converters)
                ok = ok && c.Init(device, encWidth, encHeight, m_config.tenBit, true, amdChromaLeftAligned);
            if (!ok) {
                const HRESULT remHr = device->GetDeviceRemovedReason();
                if (FAILED(remHr)) RC_LOGE("VR color converter init: D3D11 device removed (0x%08lX)", static_cast<unsigned long>(remHr));
                WarnEvery5s("VR frame dropped: the colour converter didn't start");
                rcvr::ReleaseReadingSlot(&fs.state);
                continue;
            }
            convertersReady = true;
            motionViews.clear();
            motionReady = m_config.motionField && motion.Init(device, srcWidth, srcHeight);
            m_motionHasPendingRead.store(false, std::memory_order_release);
            lastMotionFrameIndex = 0;
            motionSkipPending = false;
            motionPose = rcvr::BridgePose{};
            motionPreviousTimestamp = 0;
            motionPrevSubmitNs = 0;
            motionLastIntervalNs = 0;
            if (m_config.motionField && !motionReady) RC_LOGW("Frame generation: the motion estimator didn't start");
            // A18: a new estimator geometry invalidates the old grid's blocks - the hysteresis
            // state restarts from all-still with it (the next AppendMotion resizes it fresh).
            m_motionGridPrev.clear();
            m_motionResults.Clear();
        }
        // On a narrow path a clean image at half the frames beats a smeared one at all of
        // them: the headset keeps reprojecting the last frame to the current head pose.
        // Decide before acquiring IDXGIKeyedMutex so skipped frames never stall on the driver.
        const uint32_t target = m_sender.TargetBitrateKbps();
        const double bitsPerPixel = target * 1000.0 / (double(encWidth) * encHeight * m_config.fps);
        const bool halfRateBefore = halfRateState.active;
        halfRateState = rc::StepHalfRate(halfRateState, bitsPerPixel);
        const bool halfRate = halfRateState.active;
        if (halfRate != halfRateBefore)
            RC_LOGI("VR half-rate %s: effective target %u kbps, bpp %.4f (%ux%u @ %.0f nominal fps)",
                    halfRate ? "ON" : "OFF", target, bitsPerPixel, encWidth, encHeight, double(m_config.fps));
        // Publish for the 1 s timeline; this is a copy of the existing decision, not a new one.
        m_halfRateActive.store(halfRate, std::memory_order_relaxed);
        if (halfRateState.skipNext) {
            if (asyncMotion) motionSkipPending = true;
            lastFrameIndex = fs.frameIndex;
            rcvr::ReleaseReadingSlot(&fs.state);
            continue;
        }
        ComPtr<IDXGIKeyedMutex> mutex;
        tex->QueryInterface(IID_PPV_ARGS(&mutex));
        // G10.3: time the keyed-mutex acquire (observation only - timeout and the
        // success/failure decision are untouched). A long acquire is the direct sign
        // the driver still holds the shared texture, which used to be invisible.
        // The encoder uses this same multithread-protected device. AcquireSync waits
        // for the device lock before its timeout starts, so the encoder stays off the
        // device until this acquire returns or the 100 ms budget is spent.
        const int64_t lockWaitStart = rc::NowNs();
        bool deviceGateHeld = false;
        bool lockOk = true;
        if (mutex) {
            const VrKeyedGateAcquire gateAcquire =
                AcquireKeyedWithGate(m_bridge->DeviceGate(), mutex.Get(), kVrDeviceGateBudgetMs);
            deviceGateHeld = gateAcquire.gateHeld;
            lockOk = gateAcquire.acquired;
            if (gateAcquire.abandoned) {
                if (deviceGateHeld) m_bridge->DeviceGate().unlock();
                deviceGateHeld = false;
                WarnEvery5s("VR frame dropped: keyed mutex was abandoned; recreating shared textures");
                m_diagLost.fetch_add(1, std::memory_order_relaxed);
                if (!m_bridge->RecreateSharedTextures())
                    RC_LOGE("VR bridge: texture recreate after abandoned mutex failed");
                rcvr::ReleaseReadingSlot(&fs.state);
                continue;
            }
        }
        // A83 phase M (reading only): this frame's OWN acquire wait, for the flush line -
        // the 10 s avg/max below cannot attribute a single late frame. The 100 ms budget
        // covers both the encoder gate and the keyed-mutex acquire. -1 = no keyed mutex,
        // printed n/a.
        int64_t frameLockWaitNs = -1;
        if (mutex) {
            const int64_t waited = rc::NowNs() - lockWaitStart;
            frameLockWaitNs = waited;
            ++m_diagLockSamples;
            m_diagLockSumNs += waited;
            if (waited > m_diagLockMaxNs) m_diagLockMaxNs = waited;
            m_diagLock1s.Add(waited);
            const uint32_t lwIdx = uint32_t(m_diagLockWaitIdx.fetch_add(1, std::memory_order_relaxed) % kDiagRing);
            m_diagLockWaitUs[lwIdx].store(uint32_t(std::max<int64_t>(0, waited) / 1000),
                                          std::memory_order_relaxed);
            m_diagLockWaitCount.fetch_add(1, std::memory_order_relaxed);
            if (waited > 20'000'000 && now - m_diagHeadAngLogNs >= 1'000'000'000LL) {
                m_diagHeadAngLogNs = now;
                if (headAngDeg < 0.f) {
                    RC_LOGI("VR lock wait %.1f ms, head angular n/a, linear n/a, move n/a", double(waited) / 1e6);
                } else if (headLinCmS < 0.f) {
                    RC_LOGI("VR lock wait %.1f ms, head angular %.0f deg/s, linear n/a, move %.1f cm",
                            double(waited) / 1e6, headAngDeg, headMoveCm);
                } else {
                    RC_LOGI("VR lock wait %.1f ms, head angular %.0f deg/s, linear %.1f cm/s, move %.1f cm",
                            double(waited) / 1e6, headAngDeg, headLinCmS, headMoveCm);
                }
            }
        }
        if (deviceGateHeld) m_bridge->DeviceGate().unlock();
        if (!lockOk) {
            WarnEvery5s(deviceGateHeld
                            ? "VR frame dropped: the driver kept the frame locked for over 100 ms"
                            : "VR frame dropped: the encoder kept the graphics device for over 100 ms");
            m_diagLost.fetch_add(1, std::memory_order_relaxed);
            rcvr::ReleaseReadingSlot(&fs.state);
            continue;
        }

        bool motionResetGap = false;
        // A delayed field must stay per-frame; only the deliberate half-rate skip may span two.
        if (asyncMotion && motionReady && lastMotionFrameIndex &&
            rc::ShouldResetMotionPrevious(fs.frameIndex, lastMotionFrameIndex, motionSkipPending)) {
            motion.ResetPrevious();
            m_motionGridPrev.clear();
            lastMotionFrameIndex = 0;
            motionResetGap = true;
        }
        motionSkipPending = false;

        // A target neither the encoder nor the frame waiting for it uses.
        ColorConverter* converter = nullptr;
        {
            std::lock_guard lock(m_jobMutex);
            for (auto& c : converters)
                if (c.Output() != m_encoding && (!m_job || c.Output() != m_job->yuv.Get())) converter = &c;
        }
        const int64_t convertStart = rc::NowNs();
        float foveaStart[2][2] = {};
        if (foveated) PlaceFovea(fs.fovTan, srcWidth / 2, srcHeight, encWidth / 2, encHeight, foveaStart);
        // QP-only foveation (PC foveatedEncoding QP-map switch on, no geometric squeeze): place
        // with 1:1 density on this Run() thread so job.foveaStart follows the live arbitrated
        // gaze (and PlaceFovea's hold + 200 ms smoothstep recenter on FallbackCenter). Never
        // touches coded sizes, m_config.foveaSize or job.foveated / foveation metadata.
        if (!foveated && m_config.foveated) {
            PlaceFovea(fs.fovTan, srcWidth / 2, srcHeight, srcWidth / 2, srcHeight, foveaStart);
        }
        const bool converted =
            converter && (foveated ? foveator.Squeeze(ctx.Get(), tex, foveaStart) && converter->Convert(ctx.Get(), foveator.Output())
                                   : converter->Convert(ctx.Get(), tex));
        bool motionValid = false;
        // A delayed field keeps the source interval it measured, including a half-rate two-frame gap.
        uint64_t motionIntervalNs = 0;
        bool motionQueued = false;
        rc::MotionSkipReason motionSkipReason = rc::MotionSkipReason::None;
        const double liveGameFps = m_lastGameFps.load(std::memory_order_relaxed);
        const double motionPressureFps = rc::EffectiveMotionPressureFps(m_config.fps, liveGameFps);
        const bool skipMotionForPressure = motionReady && rc::ShouldSkipMotionForGpuPressure(
                                                               m_encodeAvgNs, motionPressureFps, skipMotionForPressureState);
        const bool skipMotionForIdle =
            motionReady && motionIdleGate &&
            (skipMotionForIdleState = rc::StepMotionIdleGate(liveGameFps, m_config.fps, skipMotionForIdleState));
        if (skipMotionForPressure || skipMotionForIdle) {
            motion.ResetPrevious();
            lastMotionFrameIndex = 0;
            m_motionGridPrev.clear();
            motionStrideOrdinal = 0;
            motionSkipReason = skipMotionForPressure ? rc::MotionSkipReason::Pressure : rc::MotionSkipReason::Idle;
        }
        const bool skipMotionForStride =
            converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && motionStride > 1u &&
            rc::ShouldSkipMotionByStride(motionStride, motionStrideOrdinal++);
        if (skipMotionForStride) {
            if (asyncMotion) motionSkipPending = true;
            motionSkipReason = rc::MotionSkipReason::Stride;
        }
        if (converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && !skipMotionForStride) {
            // Hand the GPU the YUV conversion first so NVENC/AMF/MFT can start right after
            // job handoff instead of waiting behind the 6 motion-estimation compute passes.
            ctx->Flush();
            ComPtr<ID3D11ShaderResourceView>& view = motionViews[tex];
            if (!view) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS      ? DXGI_FORMAT_R8G8B8A8_UNORM
                            : desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS    ? DXGI_FORMAT_B8G8R8A8_UNORM
                            : desc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM
                            : desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                                              : desc.Format;
                sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(tex, &sd, &view);
            }
            if (view) {
                const bool hadPrevious = lastMotionFrameIndex != 0;
                float turn[9];
                HeadTurn(motionPose, fs.renderPose, turn);
                motionIntervalNs = rc::ResolveMotionIntervalNs(fs.headsetTargetNs, motionPreviousTimestamp,
                                                               fs.submitPcNs, motionPrevSubmitNs, motionLastIntervalNs);
                motionValid = motion.Process(ctx.Get(), view.Get(), turn, fs.fovTan);
                if (motionValid && asyncMotion) {
                    const rc::MotionReadbackTiming timing{fs.headsetTargetNs, motionIntervalNs, fs.frameIndex};
                    if (!motion.QueueRead(ctx.Get(), timing))
                        WarnEvery5s("VR motion readback unavailable");
                    else
                        motionQueued = true;
                } else if (!motionValid && (motionResetGap || !hadPrevious)) {
                    motionSkipReason = rc::MotionSkipReason::ResetGap;
                }
                motionPose = fs.renderPose;
                lastMotionFrameIndex = fs.frameIndex;
                motionPreviousTimestamp = fs.headsetTargetNs;
                motionPrevSubmitNs = fs.submitPcNs;
                if (motionIntervalNs) motionLastIntervalNs = motionIntervalNs;
            }
        }
        if (converted && asyncMotion && !motionQueued) {
            if (motionSkipReason == rc::MotionSkipReason::None) {
                motionSkipReason = motionResetGap ? rc::MotionSkipReason::ResetGap : rc::MotionSkipReason::Other;
            }
            m_motionResults.MarkSkipped(fs.frameIndex, motionSkipReason);
        }
        // The encoder is on another thread: hand the GPU the conversion (or trailing motion work) now,
        // before releasing the keyed mutex back to the SteamVR driver.
        ctx->Flush();
        if (mutex) mutex->ReleaseSync(0);
        m_motionHasPendingRead.store(motion.HasPendingRead(), std::memory_order_release);
        const int64_t convertBlockNs = rc::NowNs() - convertStart;
        m_diagConvertBlock.Add(convertBlockNs);
        const uint32_t cvIdx = uint32_t(m_diagConvertIdx.fetch_add(1, std::memory_order_relaxed) % kDiagRing);
        m_diagConvertUs[cvIdx].store(uint32_t(std::max<int64_t>(0, convertBlockNs) / 1000),
                                     std::memory_order_relaxed);
        m_diagConvertCount.fetch_add(1, std::memory_order_relaxed);

        const rcvr::FrameSlot slotCopy = fs;
        rcvr::ReleaseReadingSlot(&fs.state);
        lastFrameIndex = slotCopy.frameIndex;
        lastFrameNs = rc::NowNs();
        if (!converted) {
            WarnEvery5s("VR frame dropped: colour conversion failed");
            m_diagLost.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        // The shared bridge keeps only the newest tracking sample. A rendered frame can
        // carry an older sequence, so recover its target from the bridge's bounded cache.
        int64_t trackedDisplayPcNs = 0;
        bool trackingClockValid = false;
        const bool trackingHit =
            m_bridge->LookupTracking(slotCopy.trackingSequence, trackedDisplayPcNs, trackingClockValid);
        const rc::PredictedDisplay prediction = rc::SelectPredictedDisplay(
            trackingHit, trackedDisplayPcNs, trackingClockValid, slotCopy.submitPcNs,
            kStaleClockGuardNs, kStalePredictAheadNs);

        EncodeJob job;
        job.yuv = converter->Output();
        job.converterGen = converterGen;
        job.format = converter->Format();
        job.width = encWidth;
        job.height = encHeight;
        job.srcWidth = srcWidth;
        job.srcHeight = srcHeight;
        job.halfRate = halfRate;
        job.foveated = foveated;
        job.motionQueued = motionQueued;
        std::memcpy(job.foveaStart, foveaStart, sizeof(foveaStart));
        job.frameIndex = slotCopy.frameIndex;
        job.headsetTargetNs = slotCopy.headsetTargetNs;
        job.submitPcNs = slotCopy.submitPcNs;
        job.predictedDisplayPcNs = prediction.pcNs;
        // A75: the flush judges both prediction sources with the same grace; the source
        // and cache/clock state travel with the frame only to explain a later drop line.
        job.predictedDisplayExact = prediction.exact;
        job.predictedDisplayClockValid = prediction.clockValid;
        job.predictedDisplayTrackHit = prediction.trackHit;
        std::memcpy(job.renderOrientation, slotCopy.renderPose.orientation, sizeof(job.renderOrientation));
        std::memcpy(job.renderPosition, slotCopy.renderPose.position, sizeof(job.renderPosition));
        std::memcpy(job.fovTan, slotCopy.fovTan, sizeof(job.fovTan));
        // The async path never waits for a field: a miss sends explicit zero motion.
        int64_t frameMotionReadNs = -1;
        const auto readAndPublishMotion = [&] {
            if (!motionValid) return;
            const int64_t motionReadStart = rc::NowNs();
            bool motionRead = false;
            rc::MotionReadbackTiming motionTiming;
            [[maybe_unused]] bool slotConsumed = false;
            if (asyncMotion) {
                motionRead = motion.TryRead(ctx.Get(), motionField, motionTiming, slotConsumed);
                if (!motionRead) ++m_diagMotionPending;
            } else {
                motionRead = motion.Read(ctx.Get(), motionField);
                motionTiming = {slotCopy.headsetTargetNs, motionIntervalNs, slotCopy.frameIndex};
            }
            frameMotionReadNs = rc::NowNs() - motionReadStart;
            m_diagMotionRead.Add(frameMotionReadNs);
            const bool publishedMotion = rc::PublishMotionField(m_motionResults, motionRead, motionTiming, uint16_t(motion.GridWidth()),
                                                                 uint16_t(motion.GridHeight()), uint16_t(MotionEstimator::kBlockSize), motionField,
                                                                 m_motionGridPrev, uint64_t(rc::NowNs()));
            (void)pollPendingMotion();
            if (publishedMotion) {
                std::lock_guard lock(m_motionSyncMutex);
                m_motionSyncCv.notify_all();
            }
        };
        const auto publishJob = [&] {
            const int64_t convertNs = rc::NowNs() - convertStart;
            m_flowConvertNs += convertNs;
            convertAvgNs = convertAvgNs ? (convertAvgNs * 7 + convertNs) / 8 : convertNs;
            // A83 phase M (reading only): this frame's age over the segment A79's jobAge cannot
            // see - driver submit (driver.cpp:846) until m_job entry. rc::NowNs() and
            // rcvr::QpcNowNs() (vr_bridge.h:231) are the same QPC conversion, so the
            // cross-process subtraction holds; kept signed so a negative falsifies it at
            // runtime. submitPcNs == 0 -> -1 (n/a), out of the statistics.
            const int64_t jobEnterNs = rc::NowNs();
            const int64_t submitToJobNs = slotCopy.submitPcNs ? jobEnterNs - slotCopy.submitPcNs : -1;
            job.submitToJobNs = submitToJobNs;
            job.lockWaitNs = frameLockWaitNs;
            job.holdNs = frameHoldNs;
            job.convertBlockNs = convertBlockNs;
            job.motionReadNs = frameMotionReadNs;
            if (submitToJobNs >= 0) {
                m_cadSubmitToJobSumNs += submitToJobNs;
                if (!m_cadSubmitToJobSamples || submitToJobNs > m_cadSubmitToJobMaxNs)
                    m_cadSubmitToJobMaxNs = submitToJobNs;
                m_cadSubmitToJobSamples++;
            }
            {
                std::lock_guard lock(m_jobMutex);
                // The encoder hasn't taken the one before: this newer frame replaces it.
                if (m_job) {
                    m_flowReplacedQueue++;
                    m_diagDropped.fetch_add(1, std::memory_order_relaxed);
                    m_diagJobRepl++;
                }
                m_job = std::move(job);
                // A79 phase M: stamp the slot-entry moment at the slot's only write point
                // (the lock is the existing one; the diag reader never takes it). A83: taken
                // once above, so submitToJob ends exactly where jobAge begins.
                m_jobSinceNs.store(jobEnterNs, std::memory_order_relaxed);
            }
            m_jobReady.notify_one();
            if (m_motionWaiters.load(std::memory_order_acquire) > 0) {
                std::lock_guard lock(m_motionSyncMutex);
                m_motionSyncCv.notify_all();
            }
        };
        if (EarlyJobHandoff()) {
            publishJob();
            readAndPublishMotion();
        } else {
            readAndPublishMotion();
            publishJob();
        }

        if (!streaming) {
            streaming = true;
            m_streaming = true;
            m_onState("running", ProducerName(m_bridge->ActiveProducer()), m_bridge->ApplicationName());
        }
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void VrStream::RunEncoder() {
    auto encLife = GetEncoderLifetime(this);
    // Declared before `encoder` so it runs strictly after ~VideoEncoder() completes.
    struct EncoderLifetimeGuard {
        std::shared_ptr<EncoderLifetime> life;
        ~EncoderLifetimeGuard() {
            if (!life) return;
            {
                std::lock_guard lock(life->mutex);
                life->active = false;
            }
            life->cv.notify_all();
        }
    } encoderLifetimeGuard{encLife};
    ScopedCoInit com;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
    ID3D11Device* device = m_bridge ? m_bridge->Device() : nullptr;
    rcvr::Shared* shared = m_bridge ? m_bridge->Shared() : nullptr;
    if (!device || !shared) {
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }
    // Same relative GPU priority the conversion thread uses: the sampler showed the
    // NVENC engine at 13% while frames waited ~7 ms in queue - the encode thread was
    // last in line for GPU time. Failure here is cosmetic (logged once).
    {
        static std::once_flag logged;
        ComPtr<IDXGIDevice> dxgi;
        const HRESULT hr = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ? dxgi->SetGPUThreadPriority(7) : E_NOINTERFACE;
        std::call_once(logged, [hr] { RC_LOGI("VR: GPU priority for encoding %s", SUCCEEDED(hr) ? "raised" : "unchanged (refused)"); });
    }
    std::unique_ptr<VideoEncoder> encoder;
    auto destroyEncoderGuarded = [&] {
        if (!encoder) return;
        std::unique_lock<std::timed_mutex> d3dGate(m_bridge->DeviceGate(), std::defer_lock);
        int64_t shutdownWaitStartNs = 0;
        bool warned = false;
        while (!d3dGate.owns_lock()) {
            if (d3dGate.try_lock() || d3dGate.try_lock_for(std::chrono::milliseconds(kVrDeviceGateBudgetMs))) break;
            if (!m_running) {
                const int64_t nowNs = rc::NowNs();
                if (shutdownWaitStartNs == 0) shutdownWaitStartNs = nowNs;
                constexpr int64_t kWarnAfterNs = 10LL * int64_t(kVrDeviceGateBudgetMs) * 1'000'000LL;
                if (!warned && nowNs - shutdownWaitStartNs >= kWarnAfterNs) {
                    warned = true;
                    RC_LOGW("VR: waiting over %lld ms for device gate during encoder teardown",
                            static_cast<long long>(kWarnAfterNs / 1'000'000LL));
                }
            }
        }
        encoder.reset();
    };
    uint32_t encWidth = 0, encHeight = 0;
    uint32_t srcW = 0, srcH = 0;
    DXGI_FORMAT encFormat = DXGI_FORMAT_UNKNOWN;
    uint64_t encConverterGen = 0;
    uint32_t appliedKbps = 0;
    rc::StreamProfile appliedProfile = rc::StreamProfile::Balanced;
    int64_t profileAttemptNs = 0;
    // AUTO dynamic governor (rc/stream_governor.h): live QP-floor override / rate gate
    // state applied to this encoder. A fresh encoder starts at the rung defaults; a
    // SetProfile handoff resets the floor override, same as a rebuild above.
    uint32_t appliedQpFloorOverride = 0;
    int64_t qpFloorAttemptNs = 0;
    uint32_t refusedQpFloor = 0xFFFFFFFFu;
    bool rateGateApplied = false;
    int appliedPreset = (m_config.initialPreset >= 1 && m_config.initialPreset <= 7) ? m_config.initialPreset : 0;
    int64_t presetWindowStartNs = 0;
    std::vector<double> presetEncodeMs;
    presetEncodeMs.reserve(2048);
    rcs::PresetLatencyGate presetLatencyGate;
    rcs::EncodeAvgEstimator encodeAvgEstimator;
    EncodedFrame out;
    std::vector<uint8_t> frameMeta;
    // MF encoders with a 1-2 frame pipeline emit startup priming outputs whose pixels come
    // from the first job's texture, so one Encode() call can return the output of an older
    // job. Carry a FIFO of unreturned jobs so pose and timestamps always describe the
    // pixels actually in the bitstream; a priming output (timestamp ~0) reuses the first
    // job's metadata.
    struct PendingEncoded {
        std::vector<uint8_t> meta;
        uint64_t encodeSeq = 0;  // 0-based Encode() call index since this encoder was created
        uint64_t frameIndex = 0;
        int64_t headsetTargetNs = 0;
        bool motionQueued = false;
        int64_t predictedDisplayPcNs = 0;
        bool predictedDisplayExact = false;
        bool predictedDisplayClockValid = false;
        bool predictedDisplayTrackHit = false;
        int64_t submitToJobNs = -1;
        int64_t lockWaitNs = -1;
        int64_t holdNs = -1;
        int64_t convertBlockNs = -1;
        int64_t motionReadNs = -1;
    };
    std::deque<PendingEncoded> pendingMeta;
    std::optional<PendingEncoded> firstJobMeta;
    uint64_t nextEncodeSeq = 0;
    while (m_running) {
        EncodeJob job;
        {
            std::unique_lock lock(m_jobMutex);
            m_encoding = nullptr;
            if (!m_job && m_motionWakeEvent) SetEvent(m_motionWakeEvent);
            m_jobReady.wait(lock, [this] { return !m_running || m_job.has_value(); });
            if (!m_running) break;
            job = std::move(*m_job);
            m_job.reset();
            m_jobSinceNs.store(0, std::memory_order_relaxed);  // A79 phase M: slot empty again
            m_encoding = job.yuv.Get();
            m_encodeStartNs = rc::NowNs();
        }
        m_jobTaken.notify_one();
        if (!job.yuv) {
            nextEncodeSeq = 0;
            pendingMeta.clear();
            firstJobMeta.reset();
            destroyEncoderGuarded();
            encWidth = 0;
            encHeight = 0;
            srcW = 0;
            srcH = 0;
            encFormat = DXGI_FORMAT_UNKNOWN;
            encConverterGen = 0;
            {
                std::lock_guard lock(encLife->mutex);
                encLife->drainAck = encLife->drainSeq;
            }
            encLife->cv.notify_all();
            continue;
        }
        // Held across encoder rebuild and Encode: both use the VR device, and the
        // capture thread will not call AcquireSync until this section ends. The wait
        // is bounded so a stuck acquire cannot pin this thread, including during Stop.
        std::unique_lock<std::timed_mutex> d3dGate(m_bridge->DeviceGate(), std::defer_lock);
        if (!d3dGate.try_lock() && !d3dGate.try_lock_for(std::chrono::milliseconds(kVrDeviceGateBudgetMs))) {
            WarnEvery5s("VR frame dropped: the capture thread kept the graphics device for over 100 ms");
            NoteVrEncoderGateTimeout(rc::NowNs());
            std::lock_guard lock(m_jobMutex);
            m_encoding = nullptr;
            continue;
        }
        rcs::ResetVrEncoderGateTimeout(m_encGateBlockedSinceNs, m_encGateBlockedCount);
        // A62: the NVENC backend caches nvEncRegisterResource per input texture pointer.
        // Those registrations live exactly as long as the converter outputs do, so the
        // encoder must be rebuilt whenever the converters were rebuilt - and they are
        // rebuilt on any SOURCE size change, even when the encoded size stays the same
        // (foveated sizes are derived from the config and round to 16 px). Without this,
        // a rebuilt texture that lands on a freed address is handed to NVENC as its dead
        // predecessor's registration.
        const rc::StreamProfile liveProfile = rc::ProfileFromId(m_liveProfile.load(std::memory_order_relaxed));
        if (!encoder || encWidth != job.width || encHeight != job.height || encFormat != job.format ||
            srcW != job.srcWidth || srcH != job.srcHeight || encConverterGen != job.converterGen) {
            encWidth = job.width;
            encHeight = job.height;
            encFormat = job.format;
            srcW = job.srcWidth;
            srcH = job.srcHeight;
            encConverterGen = job.converterGen;
            EncoderConfig ec;
            ec.codec = m_config.codec;
            ec.width = encWidth;
            ec.height = encHeight;
            ec.fps = m_config.fps;
            ec.bitrateKbps = m_sender.TargetBitrateKbps();
            ec.profile = liveProfile;
            ec.tenBit = m_config.tenBit;
            ec.inputFormat = encFormat;
            // True dual-track foveation: geometric squeeze + dynamic gaze-aligned QP map.
            ec.foveated = m_config.foveated || job.foveated;
            ec.adaptiveQuant = m_config.adaptiveQuant;
            ec.twoPass = m_config.twoPass;
            ec.sliceCount = (m_config.sliceCount > 1 && ec.bitrateKbps >= 40000) ? m_config.sliceCount : 1;
            ec.cappedVbr = m_config.cappedVbr;
            ec.fillMode = m_config.fillMode;
            ec.maxFrameKb = m_config.maxFrameKb;
            if (appliedPreset > 0) ec.preset = appliedPreset;
            // Release the previous NVENC session and its registered D3D11 resources before opening a new one.
            m_encoderSelfHealRequested.store(false, std::memory_order_relaxed);
            nextEncodeSeq = 0;
            pendingMeta.clear();
            firstJobMeta.reset();
            encoder.reset();
            encoder = CreateEncoder(device, m_bridge->VendorId(), ec);
            if (encoder) {
                appliedPreset = encoder->Preset();
                RC_LOGI("VR encoder active: backend=%s codec=%s%s %ux%u @%.0f fps preset=P%d", encoder->Name(),
                        CodecName(ec.codec), ec.tenBit ? " 10-bit" : "", ec.width, ec.height, ec.fps, appliedPreset);
            }
            presetLatencyGate = rcs::PresetLatencyGate{};
            encodeAvgEstimator.Reset();
            m_encodeAvgNs.store(0, std::memory_order_relaxed);
            presetEncodeMs.clear();
            presetWindowStartNs = 0;
            // The stats path reads these from any thread; the encoder is local to
            // RunEncoder, so its QP and size travel out through atomics.
            m_statEncW.store(ec.width, std::memory_order_relaxed);
            m_statEncH.store(ec.height, std::memory_order_relaxed);
            appliedKbps = ec.bitrateKbps;
            appliedProfile = liveProfile;
            if (encoder) m_pendingProfile.store(int(liveProfile), std::memory_order_relaxed);
            appliedQpFloorOverride = 0;
            refusedQpFloor = 0xFFFFFFFFu;
            qpFloorAttemptNs = 0;
            rateGateApplied = false;
            m_sender.RequestKeyframe();
            if (!encoder) {
                const HRESULT remHr = device->GetDeviceRemovedReason();
                if (FAILED(remHr)) RC_LOGE("VR encoder init: D3D11 device removed (0x%08lX)", static_cast<unsigned long>(remHr));
                WarnEvery5s("VR frame dropped: the encoder didn't start");
                d3dGate.unlock();
                rc::SleepMs(500);
                continue;
            }
        }

        // A87/A99: the live rung owns both encoder RC parameters. Apply them together so
        // Quality's deeper VBV cannot lag behind its QP floor. Refusals are retried at
        // most once a second, and an internal rebuild above starts at the same live rung.
        const int64_t profileNow = rc::NowNs();
        if (liveProfile != appliedProfile && (!profileAttemptNs || profileNow - profileAttemptNs >= 1'000'000'000LL)) {
            profileAttemptNs = profileNow;
            if (encoder->SetProfile(liveProfile)) {
                appliedProfile = liveProfile;
                appliedQpFloorOverride = 0;
                m_pendingProfile.store(int(liveProfile), std::memory_order_relaxed);
            } else {
                const auto q = rc::ProfileParams(liveProfile);
                RC_LOGW("VR: encoder refused profile rung %d (QP floor %u, VBV %u%%); keeping the old profile, no rebuild",
                        m_liveProfile.load(std::memory_order_relaxed), q.minQp, q.vbvFramesPercent);
            }
        }

        // AUTO dynamic governor (rc/stream_governor.h): the session thread publishes the
        // QP-floor override and the rate gate through atomics; they land on the live
        // encoder here, retried at most once a second like the rung handoff.
        const bool wantRateGate = m_rateGateOpen.load(std::memory_order_relaxed);
        if (wantRateGate != rateGateApplied && encoder->SetRateGate(wantRateGate)) rateGateApplied = wantRateGate;
        const uint32_t wantQpFloor = m_qpFloorOverride.load(std::memory_order_relaxed);
        if (wantQpFloor != appliedQpFloorOverride && (!qpFloorAttemptNs || profileNow - qpFloorAttemptNs >= 1'000'000'000LL)) {
            qpFloorAttemptNs = profileNow;
            if (encoder->SetQpFloor(wantQpFloor)) {
                appliedQpFloorOverride = wantQpFloor;
                refusedQpFloor = 0xFFFFFFFFu;
            } else if (refusedQpFloor != wantQpFloor) {
                refusedQpFloor = wantQpFloor;
                RC_LOGW("VR: encoder refused dynamic QP floor %u; keeping the rung default floor", wantQpFloor);
            }
        }

        // Half rate pays nothing extra here. The encoder tracks the interval between the
        // frames it actually sees (the slow EMA in nvenc_encoder reconfigures frameRateNum
        // to the real rate), so halving the frames already doubles the per-frame budget by
        // itself. Doubling the bitrate as well paid it twice: whenever the guard sat low
        // enough to trip half rate, the encoder produced twice what the pacer was allowed
        // to send (17.5 -> 35 Mb/s against a 26 Mb/s pacer) and the frame rate fell to
        // 29-33 fps. The handoff is bounded anyway - RunEncoder waits for the previous
        // SendJob to be taken - so 2x output would only queue against a 1x wire.
        const uint32_t target = m_sender.TargetBitrateKbps();
        const uint32_t encoderKbps = target;
        if (encoderKbps != appliedKbps) {
            encoder->SetBitrate(encoderKbps);
            appliedKbps = encoderKbps;
        }
        if (job.foveated) {
            const float F = m_config.foveaSize;
            const float oneMinusF = std::max(1e-4f, 1.0f - F);
            const uint32_t refEyeW = job.srcWidth > 0 ? job.srcWidth / 2 : m_config.eyeWidth;
            const uint32_t refEyeH = job.srcHeight > 0 ? job.srcHeight : m_config.eyeHeight;
            const float densityX = refEyeW > 0
                                       ? std::clamp((float(job.width / 2) / refEyeW - F) / oneMinusF, 1e-3f, 1.0f)
                                       : 1.0f;
            const float densityY = refEyeH > 0
                                       ? std::clamp((float(job.height) / refEyeH - F) / oneMinusF, 1e-3f, 1.0f)
                                       : 1.0f;
            encoder->SetDynamicFoveation(job.foveaStart, F, densityX, densityY, appliedKbps);
        } else if (m_config.foveated) {
            // QP-only foveation on an unsqueezed frame: job.foveaStart is 1:1 UV placed on
            // Run(), so density 1.0 maps [a, a + F] straight to encoded UV. NVENC takes
            // pic.qpDeltaMap = m_qpMap.data() per frame (no reconfigure/IDR/rebuild) and AMF
            // uploads the matching ROI surface; MF's default SetDynamicFoveation is a no-op.
            encoder->SetDynamicFoveation(job.foveaStart, m_config.foveaSize, 1.0f, 1.0f, appliedKbps);
        }
        const bool keyframe = m_sender.BeginFrame(*encoder);
        const int64_t encStart = rc::NowNs();
        const bool selfHeal = m_encoderSelfHealRequested.exchange(false, std::memory_order_acq_rel);
        auto makePendingEncoded = [&](int64_t encodeEndNs) {
            PendingEncoded pending;
            rc::VrFrameMetadata meta{};
            meta.trackingTimestampNs = job.headsetTargetNs;
            std::memcpy(meta.renderPose.orientation, job.renderOrientation, sizeof(job.renderOrientation));
            std::memcpy(meta.renderPose.position, job.renderPosition, sizeof(job.renderPosition));
            std::memcpy(meta.fovTan, job.fovTan, sizeof(job.fovTan));
            meta.ipd = shared->config.ipd;
            meta.eyeWidth = job.srcWidth / 2;
            meta.eyeHeight = job.srcHeight;
            meta.pcSubmitNs = job.submitPcNs;
            meta.pcEncodeStartNs = encStart;
            meta.pcEncodeEndNs = encodeEndNs;
            pending.meta.assign(reinterpret_cast<const uint8_t*>(&meta),
                                reinterpret_cast<const uint8_t*>(&meta) + sizeof(meta));
            if (job.foveated) {
                rc::VrFoveationMetadata fm{};
                std::memcpy(fm.foveaStart, job.foveaStart, sizeof(fm.foveaStart));
                pending.meta.insert(pending.meta.end(), reinterpret_cast<const uint8_t*>(&fm),
                                    reinterpret_cast<const uint8_t*>(&fm) + sizeof(fm));
            }
            pending.frameIndex = job.frameIndex;
            pending.headsetTargetNs = job.headsetTargetNs;
            pending.motionQueued = job.motionQueued;
            pending.predictedDisplayPcNs = job.predictedDisplayPcNs;
            pending.predictedDisplayExact = job.predictedDisplayExact;
            pending.predictedDisplayClockValid = job.predictedDisplayClockValid;
            pending.predictedDisplayTrackHit = job.predictedDisplayTrackHit;
            pending.submitToJobNs = job.submitToJobNs;
            pending.lockWaitNs = job.lockWaitNs;
            pending.holdNs = job.holdNs;
            pending.convertBlockNs = job.convertBlockNs;
            pending.motionReadNs = job.motionReadNs;
            return pending;
        };
        if (selfHeal || !encoder->Encode(job.yuv.Get(), keyframe, out)) {
            if (!selfHeal && encoder->LastEncodeNeededMoreInput()) {
                // Keep encodeSeq and pendingMeta aligned with the encoder's internal frame counter.
                PendingEncoded pending = makePendingEncoded(rc::NowNs());
                pending.encodeSeq = nextEncodeSeq++;
                pendingMeta.push_back(std::move(pending));
                if (!firstJobMeta.has_value()) firstJobMeta = pendingMeta.back();
                continue;
            }
            if (selfHeal) {
                RC_LOGW("VR encode: self-healing encoder after prolonged device-gate stall");
            } else {
                const HRESULT remHr = device->GetDeviceRemovedReason();
                if (FAILED(remHr)) RC_LOGE("VR encode: D3D11 device removed (0x%08lX)", static_cast<unsigned long>(remHr));
                m_diagLost.fetch_add(1, std::memory_order_relaxed);
                WarnEvery5s("VR frame dropped: encoding failed; restarting the encoder");
            }
            nextEncodeSeq = 0;
            pendingMeta.clear();
            firstJobMeta.reset();
            encoder.reset();
            continue;
        }
        const int64_t encEnd = rc::NowNs();
        const bool recovery = m_sender.TakeRecovery();
        int presetToPersist = 0;
        m_flowEncoded++;
        m_diagEncoded.fetch_add(1, std::memory_order_relaxed);
        m_statQp.store(encoder->AverageQp(), std::memory_order_relaxed);
        m_flowEncodeNs += encEnd - encStart;
        m_encodeAvgNs = encodeAvgEstimator.Observe(encEnd - encStart);

        if (std::strcmp(encoder->Name(), "NVENC") == 0) {
            if (!presetWindowStartNs) presetWindowStartNs = encStart;
            // Use full wall encode time so blocking driver time inside nvEncEncodePicture is counted.
            presetEncodeMs.push_back(rc::NsToMs(encEnd - encStart));
            if (encEnd - presetWindowStartNs >= 5'000'000'000LL) {
                const double p50Ms = rcs::Median(presetEncodeMs);
                const int next = presetLatencyGate.Observe(appliedPreset, p50Ms, m_config.fps);
                if (next != appliedPreset) {
                    RC_LOGW("VR: encode p50 %.2f ms exceeds %.2f ms at %.0f Hz for two 5 s windows; lowering P%d -> P%d",
                            p50Ms, rcs::PresetLatencyThresholdMs(m_config.fps), m_config.fps,
                            appliedPreset, next);
                    if (!encoder->LowerPreset()) {
                        RC_LOGW("VR: NVENC preset reconfiguration refused; rebuilding encoder once at P%d", next);
                        presetToPersist = next;
                        appliedPreset = next;
                        nextEncodeSeq = 0;
                        pendingMeta.clear();
                        firstJobMeta.reset();
                        encoder.reset();
                        presetEncodeMs.clear();
                        presetWindowStartNs = 0;
                    } else {
                        presetToPersist = next;
                        appliedPreset = next;
                        presetEncodeMs.clear();
                        presetWindowStartNs = encEnd;
                    }
                } else {
                    presetEncodeMs.clear();
                    presetWindowStartNs = encEnd;
                }
            }
        }
        // Encode and any NVENC rebuild are done. Release the device before packet send
        // so the next capture can acquire; holding it across send stalled AcquireSync.
        d3dGate.unlock();

        if (presetToPersist > 0) {
            // Disk I/O for the learned preset happens outside the device gate so capture never blocks on it.
            rcs::SaveCachedNvencPreset(DataDir() / L"nvenc_preset_cache.json", m_config.presetCacheKey, presetToPersist);
        }

        PendingEncoded encoded;
        {
            rc::VrFrameMetadata meta{};
            meta.trackingTimestampNs = job.headsetTargetNs;
            std::memcpy(meta.renderPose.orientation, job.renderOrientation, sizeof(job.renderOrientation));
            std::memcpy(meta.renderPose.position, job.renderPosition, sizeof(job.renderPosition));
            std::memcpy(meta.fovTan, job.fovTan, sizeof(meta.fovTan));
            meta.ipd = shared->config.ipd;
            meta.eyeWidth = job.srcWidth / 2;
            meta.eyeHeight = job.srcHeight;
            meta.pcSubmitNs = job.submitPcNs;
            meta.pcEncodeStartNs = encStart;
            meta.pcEncodeEndNs = encEnd;
            encoded.meta.assign(reinterpret_cast<const uint8_t*>(&meta),
                                reinterpret_cast<const uint8_t*>(&meta) + sizeof(meta));
            if (job.foveated) {
                rc::VrFoveationMetadata fm{};
                std::memcpy(fm.foveaStart, job.foveaStart, sizeof(fm.foveaStart));
                encoded.meta.insert(encoded.meta.end(), reinterpret_cast<const uint8_t*>(&fm),
                                    reinterpret_cast<const uint8_t*>(&fm) + sizeof(fm));
            }
            encoded.frameIndex = job.frameIndex;
            encoded.headsetTargetNs = job.headsetTargetNs;
            encoded.motionQueued = job.motionQueued;
            encoded.predictedDisplayPcNs = job.predictedDisplayPcNs;
            encoded.predictedDisplayExact = job.predictedDisplayExact;
            encoded.predictedDisplayClockValid = job.predictedDisplayClockValid;
            encoded.predictedDisplayTrackHit = job.predictedDisplayTrackHit;
            encoded.submitToJobNs = job.submitToJobNs;
            encoded.lockWaitNs = job.lockWaitNs;
            encoded.holdNs = job.holdNs;
            encoded.convertBlockNs = job.convertBlockNs;
            encoded.motionReadNs = job.motionReadNs;
        }
        encoded.encodeSeq = nextEncodeSeq++;
        pendingMeta.push_back(std::move(encoded));
        if (!firstJobMeta) firstJobMeta = pendingMeta.back();
        const bool primingOutput = out.timestamp == ~uint64_t(0);
        PendingEncoded matched;
        if (primingOutput && firstJobMeta) {
            matched = *firstJobMeta;
            matched.motionQueued = false;  // already consumed on the first output; don't wait twice
        } else if (!pendingMeta.empty()) {
            // Encoders stamp each output with the 0-based sequence of the job that produced
            // it. A frame the pipeline dropped silently leaves its older FIFO entry behind,
            // so drop stale entries instead of handing this output another frame's pose.
            while (pendingMeta.size() > 1 && pendingMeta.front().encodeSeq < out.timestamp)
                pendingMeta.pop_front();
            matched = std::move(pendingMeta.front());
            pendingMeta.pop_front();
        } else if (firstJobMeta) {
            matched = *firstJobMeta;
        }
        frameMeta = std::move(matched.meta);
        if (m_config.motionField && matched.motionQueued && !SkipMotionWait())
            WaitForMotionField(matched.frameIndex, matched.headsetTargetNs, rc::NsToMs(encEnd - encStart));
        bool motionRejectedOversize = false;
        rc::AttachMotionField(m_config.motionField, m_motionResults, matched.frameIndex, matched.headsetTargetNs,
                              frameMeta, &motionRejectedOversize, matched.motionQueued);
        if (motionRejectedOversize)
            WarnEvery5s("VR motion field omitted: metadata exceeds the uint16 wire limit");
        m_diagMotionRequests.fetch_add(1, std::memory_order_release);
        SendJob send;
        send.frame = std::move(out);
        send.meta = std::move(frameMeta);
        send.flags = rc::kVideoHasPose | (m_config.tenBit ? rc::kVideoHdr10 : 0);
        send.encodeMs = rc::NsToMs(encEnd - encStart);
        // A55: the producer counts in 64 bits, the wire's diag seq field is 32 bits by design
        // (it is a wrapping sequence number). Say so instead of letting the compiler warn.
        send.frameIndex = static_cast<uint32_t>(matched.frameIndex);  // ROUND19 T1: pass the existing counter through
        send.recovery = recovery;
        send.predictedDisplayPcNs = matched.predictedDisplayPcNs;  // A26: the flush gate judges this
        send.predictedDisplayExact = matched.predictedDisplayExact;  // A75: the flush log line names it
        send.predictedDisplayClockValid = matched.predictedDisplayClockValid;
        send.predictedDisplayTrackHit = matched.predictedDisplayTrackHit;
        send.submitToJobNs = matched.submitToJobNs;  // A83 phase M: the flush line reports this frame's own upstream ages
        send.lockWaitNs = matched.lockWaitNs;
        send.holdNs = matched.holdNs;
        send.convertBlockNs = matched.convertBlockNs;
        send.motionReadNs = matched.motionReadNs;
        {
            // The one before still going out (a paced send): wait, a dropped frame would break
            // the ones referencing it.
            const int64_t sendWaitStart = rc::NowNs();
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || !m_send; });
            if (!m_running) break;
            send.sendWaitNs = std::max<int64_t>(0, rc::NowNs() - sendWaitStart);
            const uint32_t idx = uint32_t(m_diagSendWaitIdx.fetch_add(1, std::memory_order_relaxed) % kDiagRing);
            m_diagSendWaitUs[idx].store(uint32_t(send.sendWaitNs / 1000), std::memory_order_relaxed);
            m_diagSendWaitCount.fetch_add(1, std::memory_order_relaxed);
            m_send = std::move(send);
            out.data = std::move(m_spareBitstream);
            frameMeta = std::move(m_spareMeta);
            out.data.clear();
            out.mapUs = 0;
            out.submitUs = 0;
            out.lockUs = 0;
            out.otherUs = 0;
            out.inputBufferIndex = 0;
            out.outputBufferIndex = 0;
            out.picType = 0;
            frameMeta.clear();
            // A79 phase M: stamp the send-slot entry moment at the slot's only fill point.
            m_sendSinceNs.store(rc::NowNs(), std::memory_order_relaxed);
        }
        m_sendCv.notify_all();
    }
    destroyEncoderGuarded();
    {
        std::lock_guard lock(m_jobMutex);
        m_encoding = nullptr;
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void VrStream::RunSender() {
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
    const auto encLife = FindEncoderLifetime(this);
    bool firstSent = false;
    int64_t socketRefusedProbeUntilNs = 0;
    // AUTO loop C: the queue brake line override applied to this sender. 0 = the rung's
    // own targetQueueMs; tracked here so the guard is only reconfigured when it moves.
    double appliedQueueTargetMs = 0.0;
    while (m_running) {
        // A87/A99: VideoSender::m_guard is not locked, so the tier's new queue-brake
        // line is installed here on the sender's own thread. The encoder thread reads
        // the same persistent live rung for QP/VBV; neither path stops the transport.
        const int pendingProfile = m_pendingProfile.exchange(-1, std::memory_order_relaxed);
        if (pendingProfile >= 0) {
            m_sender.SetProfile(rc::ProfileFromId(pendingProfile));
            // A93/A99: the encoder reports the QP/VBV half on its own thread. This
            // line confirms the sender actually consumed the queued brake change.
            RC_LOGI("VR: queue brake retargeted in place to rung %d (target %.0f ms, no stream rebuild)",
                    pendingProfile, rc::ProfileParams(rc::ProfileFromId(pendingProfile)).targetQueueMs);
        }
        // AUTO loop C: the queue brake line follows the device's idle queue (dynamic
        // targetQueueMs). 0 = back to the rung's own target; applied on the sender thread
        // because the guard config is not thread-safe.
        const double wantQueueTargetMs = m_queueTargetOverrideMs.load(std::memory_order_relaxed);
        if (std::fabs(wantQueueTargetMs - appliedQueueTargetMs) > 1e-6) {
            appliedQueueTargetMs = wantQueueTargetMs;
            m_sender.SetTargetQueueMsOverride(wantQueueTargetMs);
            RC_LOGI("VR: queue brake line retargeted in place to %.1f ms (dynamic, %s, no stream rebuild)",
                    wantQueueTargetMs, wantQueueTargetMs > 0.0 ? "device idle queue + rung headroom" : "rung default");
        }
        SendJob send;
        {
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || m_send.has_value(); });
            if (!m_running) break;
            send = std::move(*m_send);
            m_send.reset();
            m_sendSinceNs.store(0, std::memory_order_relaxed);  // A79 phase M: slot empty again
        }
        m_sendCv.notify_all();
        struct BufferRecycler {
            std::mutex& mutex;
            std::vector<uint8_t>& spareBit;
            std::vector<uint8_t>& spareMeta;
            SendJob& job;
            ~BufferRecycler() {
                std::lock_guard lock(mutex);
                if (job.frame.data.capacity() <= (4u << 20)) spareBit = std::move(job.frame.data);
                if (job.meta.capacity() <= (128u << 10)) spareMeta = std::move(job.meta);
            }
        } recycler{m_sendMutex, m_spareBitstream, m_spareMeta, send};
        // A26 (stale-frame flush) + A72 (the chain rule) + A75 (the grace period): a frame
        // whose display moment passed more than rc::kFlushGraceNs ago is late no matter how
        // fast it goes out, and a frame whose references were dropped with it decodes
        // against a stale picture. So: drop the expired one, and while the chain is broken
        // let only repair frames (IDR / recovery) leave - freezing on the last good picture
        // beats one more artifact. The debt wipe, the two throttles and the log line are
        // A26's, unchanged. In the steady state nothing here fires: normal frames' display
        // moment sits in the future, and the 0-8 ms of slip the pre-A75 rule turned into
        // runs of 8/14/16 dropped frames is inside the grace by design.
        const int64_t nowNs = rc::NowNs();
        const rc::FlushGate gate =
            rc::StaleFlushGate(send.frame.keyframe || send.recovery, send.predictedDisplayPcNs,
                               nowNs, m_staleFlush);
        if (!gate.send) {
            m_flowStaleDrops.fetch_add(1, std::memory_order_relaxed);
            if (gate.requestKeyframe) m_sender.RequestKeyframe();
            // Read the debt BEFORE the wipe: ResetPacingDebtNs publishes the reset clock,
            // so afterwards SendBacklogNs() is 0 by construction and the line below would
            // print 0.0 ms for exactly the frames whose debt was wiped (3 of 3 stale-flush
            // lines in the 2026-12-10 session did).
            const double backlogBeforeWipeMs = double(m_sender.SendBacklogNs()) / 1e6;
            // The old billing lives in the packetizer and is unknown here; the wipe is
            // unconditional, so the argument is irrelevant (rc/stale_flush.h).
            if (gate.resetDebt) m_sender.ResetPacingDebt(rc::FlushSendDebtNs(0, nowNs));
            m_staleLogCount++;
            if (gate.log) {
                // A72 review: a drop is either late (A26's reason) or held back because the
                // frames it references were dropped with it. Calling the second one "display
                // moment had passed" sends the next reader chasing a clock fault that never
                // happened, and "keyframe requested" was a lie whenever the throttle held.
                const bool late = rc::FrameExpiredForSend(send.predictedDisplayPcNs, nowNs);
                // A75 (TASK-A75-FLUSH-GRACE-2026-11-22): the moment has two sources - the
                // headset's exact target mapped into the PC clock, or the submit + 40 ms
                // predict-ahead estimate - and a "0-8 ms late" batch means a different bug
                // in each. One appended word says which produced the number this line
                // reports; the rule it was judged by, and the grace in it, are the same.
                // A79 phase M (reading only): the same four pacing/age readouts the 1 s
                // diag line carries, measured at the flush instant itself, appended after
                // the leading fields (byte-for-byte preserved; no parser is end-anchored
                // on this line). sendBacklog is the debt the dropped frame arrived under,
                // captured above BEFORE the wipe - ResetPacingDebtNs publishes the reset
                // clock, so reading it here would report the forgiven debt as 0.
                const int64_t flushJobSince = m_jobSinceNs.load(std::memory_order_relaxed);
                const int64_t flushSendSince = m_sendSinceNs.load(std::memory_order_relaxed);
                // A83 phase M (reading only): the dropped frame's OWN upstream values -
                // the diag window averages hide single-shot events. n/a: submitPcNs was 0
                // / no keyed mutex. Appended at the END; no parser matches this line.
                const auto fmtMs = [](char* b, size_t n, int64_t v) {
                    if (v >= 0) snprintf(b, n, "%.1f ms", double(v) / 1e6);
                    else snprintf(b, n, "n/a");
                };
                char s2jPart[32], lwPart[32], holdPart[32], convertPart[32], motionPart[32], sendWaitPart[32];
                fmtMs(s2jPart, sizeof(s2jPart), send.submitToJobNs);
                fmtMs(lwPart, sizeof(lwPart), send.lockWaitNs);
                fmtMs(holdPart, sizeof(holdPart), send.holdNs);
                fmtMs(convertPart, sizeof(convertPart), send.convertBlockNs);
                fmtMs(motionPart, sizeof(motionPart), send.motionReadNs);
                fmtMs(sendWaitPart, sizeof(sendWaitPart), send.sendWaitNs);
                RC_LOGI("VR stale flush: dropped %u frame(s) since the last line; last one %s "
                        "(%lld ms from its display moment, %s); pacer debt wiped, repair %s"
                        "; sendBacklog %.1f ms, overruns %u, jobAge %.1f ms, sendAge %.1f ms"
                        ", submitToJob %s, lockWait %s, hold %s, convertBlock %s, motionRead %s, sendWait %s"
                        ", clockValid %s, trackHit %s",
                        m_staleLogCount, late ? "expired" : "held, chain broken",
                        (long long)((nowNs - send.predictedDisplayPcNs) / 1'000'000),
                        send.predictedDisplayExact ? "exact" : "estimated",
                        gate.requestKeyframe ? "requested" : "already pending",
                        backlogBeforeWipeMs, m_sender.BudgetOverruns(),
                        flushJobSince ? double(nowNs - flushJobSince) / 1e6 : -1.0,
                        flushSendSince ? double(nowNs - flushSendSince) / 1e6 : -1.0,
                        s2jPart, lwPart, holdPart, convertPart, motionPart, sendWaitPart,
                        send.predictedDisplayClockValid ? "yes" : "no",
                        send.predictedDisplayTrackHit ? "yes" : "no");
                m_staleLogCount = 0;
            }
            if (gate.breaker)
                RC_LOGW("VR stale flush circuit breaker: chain broken, %u consecutive frame(s) "
                        "dropped; forcing a repair request instead of sending a broken frame",
                        rc::kStaleFlushBreakerDrops);
            continue;
        }
        // Last line of defence for the wire's uint16 metadata length.  AttachMotionField()
        // already gates the motion payload, but if the protocol ever grows the BASE metadata
        // past 65535 B (motionField off ⇒ no gate runs), uint16_t() would silently truncate
        // and emit a corrupt frame.  Drop it instead and throttle the warning; wire format
        // and byte order are untouched.
        if (send.meta.size() > static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
            m_staleFlush.chainBroken = true;
            static int64_t s_metaOversizeWarnNs = 0;
            const int64_t warnNow = rc::NowNs();
            if (!s_metaOversizeWarnNs || warnNow - s_metaOversizeWarnNs >= 5'000'000'000LL) {
                s_metaOversizeWarnNs = warnNow;
                RC_LOGW("VR metadata oversize: dropped frame %u (%zu bytes > 65535); "
                        "check base metadata growth / motion gate", send.frameIndex, send.meta.size());
                // A dropped encoded frame breaks the decoder's reference chain, so ask for a
                // repair frame - but once per throttle window, not per dropped frame.  While
                // the base metadata stays oversize every frame is dropped for the same
                // reason, and a per-frame request would force a continuous IDR stream that
                // is thrown away unencoded-to-wire anyway (keyframe storm).
                m_sender.RequestKeyframe();
            }
            continue;
        }
        // P0-4: rebase wire encode timestamps to the actual wire-dispatch moment right before
        // Send(), separating WaitForMotionField/sendWait/sendBacklog from HMD downlink and
        // DelayTracker queueDelayMs while preserving encode duration and pcSubmitNs.
        if (send.meta.size() >= sizeof(rc::VrFrameMetadata)) {
            rc::VrFrameMetadata wireMeta{};
            std::memcpy(&wireMeta, send.meta.data(), sizeof(wireMeta));
            rc::RebaseFrameTimestampsForSend(wireMeta.pcEncodeStartNs, wireMeta.pcEncodeEndNs,
                                             rc::NowNs(), m_sender.SendBacklogNs());
            std::memcpy(send.meta.data(), &wireMeta, sizeof(wireMeta));
        }
        if (!m_sender.Send(send.frame, send.meta.data(), uint16_t(send.meta.size()), send.flags, send.encodeMs, send.recovery)) {
            const SendFailureKind fail = m_sender.LastSendFailure();
            if (fail == SendFailureKind::Stopping) break;
            m_staleFlush.chainBroken = true;
            if (fail == SendFailureKind::SocketRefused) {
                const int64_t failNow = rc::NowNs();
                if (rc::ShouldProbeSocketRefusedKeyframe(send.frame.keyframe || send.recovery, failNow,
                                                         socketRefusedProbeUntilNs)) {
                    m_sender.RequestKeyframe();
                }
                m_staleFlush.keyframeSuppressUntilNs = failNow + rc::kSocketRefusedBackoffNs;
            } else if (fail == SendFailureKind::OversizeOrInvalid) {
                m_sender.RequestKeyframe();
                if (send.frame.keyframe) m_sender.NotifyOversizeKeyframe();
            }
            continue;
        }
        // ROUND19 T1: feed the diag window (telemetry only; relaxed stores, the same cost
        // class as the flow counters). The CAS makes the window's first seq its minimum.
        {
            uint32_t expected = 0;
            m_diagSeqMin.compare_exchange_strong(expected, send.frameIndex, std::memory_order_relaxed);
            m_diagSeqMax.store(send.frameIndex, std::memory_order_relaxed);
            const uint32_t idx = uint32_t(m_diagEncIdx.fetch_add(1, std::memory_order_relaxed) % kDiagRing);
            m_diagEncUs[idx].store(uint32_t(send.encodeMs * 1000.0 + 0.5), std::memory_order_relaxed);
            m_diagSeqRing[idx].store(send.frameIndex, std::memory_order_relaxed);
            if (encLife && encLife->stageRingSize == kDiagRing) {
                encLife->diagEncMapUs[idx].store(send.frame.mapUs, std::memory_order_relaxed);
                encLife->diagEncSubUs[idx].store(send.frame.submitUs, std::memory_order_relaxed);
                encLife->diagEncLockUs[idx].store(send.frame.lockUs, std::memory_order_relaxed);
                encLife->diagEncOtherUs[idx].store(send.frame.otherUs, std::memory_order_relaxed);
                encLife->diagEncSlotPic[idx].store(
                    PackDiagSlotPic(send.frame.inputBufferIndex, send.frame.outputBufferIndex, send.frame.picType),
                    std::memory_order_relaxed);
            }
            m_diagEncCount.fetch_add(1, std::memory_order_relaxed);
            // Per-frame boundary-debt sample for the true 1 s debt P99.
            const uint32_t dIdx = uint32_t(m_diagDebtIdx.fetch_add(1, std::memory_order_relaxed) % kDiagRing);
            m_diagDebtUs[dIdx].store(
                uint32_t(std::max<int64_t>(0, m_sender.BoundaryDebtNs()) / 1000), std::memory_order_relaxed);
            m_diagDebtCount.fetch_add(1, std::memory_order_relaxed);
        }
        if (!firstSent) {
            firstSent = true;
            RC_LOGI("VR: frames are reaching the headset");
        }
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void VrStream::NoteVrEncoderGateTimeout(int64_t nowNs) {
    if (!m_running) return;
    int64_t blockedMs = 0;
    if (rcs::NoteVrEncoderGateTimeout(nowNs, m_encGateBlockedSinceNs, m_encSelfHealLastNs, m_encGateBlockedCount,
                                      &blockedMs)) {
        RC_LOGW("VR encode: device gate stayed blocked for %lld ms; scheduling encoder self-heal",
                static_cast<long long>(blockedMs));
        m_encoderSelfHealRequested.store(true, std::memory_order_release);
    }
}

}  // namespace rcs
