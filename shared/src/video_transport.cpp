#include "rc/video_transport.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

#include "rc/platform.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION is Win10 1803+; older SDKs lack it.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace rc {

namespace {
inline bool FrameNewer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }

// UB-free word-at-a-time XOR for FEC parity generation and recovery.
inline void XorInto(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t i = 0;
    for (; i + sizeof(uint64_t) <= n; i += sizeof(uint64_t)) {
        uint64_t a = 0, b = 0;
        std::memcpy(&a, dst + i, sizeof(a));
        std::memcpy(&b, src + i, sizeof(b));
        a ^= b;
        std::memcpy(dst + i, &a, sizeof(a));
    }
    for (; i < n; ++i) dst[i] ^= src[i];
}

// A45 §1.7: the largest slice of wire-time billing one frame may push into the
// future (~2-3 frame periods at VR rates). A single huge IDR frame at a low kbps
// must not park m_nextSendNs hundreds of ms ahead and stall the next frame.
constexpr int64_t kMaxFrameDebtNs = 40'000'000;
// A45 §1.5: bounds for the receive-side pending table (paired with
// rc::kMaxFragmentsPerFrame in video_transport.h) - a malformed fragment with
// fragmentCount=65535 must not allocate ~1.5 MB of vector headers per frame index,
// and a flood of distinct frame indices must not grow m_pending without limit.
constexpr size_t kMaxPendingFrames = 64;

// Inside this window to the due time, send right away instead of waiting.
// The high-resolution cancelable wait wakes with ~1.0 ms accuracy on this machine
// (measured: a 0.5 ms period timer ticks at 1.0 ms), so the threshold stays small:
// a batch emits ~(wake error + threshold) x pacing rate, ~22 KB at 0.2 ms.
constexpr int64_t kPaceWaitThresholdNs = 200'000;
// At most this much of a late send clock is repaid; beyond it the debt is dropped
constexpr int64_t kPaceMaxDebtNs = 600'000;
// (better to send less than to repay a stall as one burst).
constexpr int64_t kPaceIdleResetNs = 50'000'000;
}  // namespace

VideoPacketizer::VideoPacketizer(Connection* connection) : m_connection(connection) {
#ifdef _WIN32
    // High-resolution cancelable wait: a high-resolution timer (~0.5 ms real accuracy)
    // plus the stop event, waited on together, so shutdown need not wait out a packet.
    m_paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!m_paceTimer) m_paceTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#endif
}

VideoPacketizer::~VideoPacketizer() {
#ifdef _WIN32
    if (m_paceTimer) CloseHandle(static_cast<HANDLE>(m_paceTimer));
    if (m_stopEvent) CloseHandle(static_cast<HANDLE>(m_stopEvent));
    m_paceTimer = nullptr;
    m_stopEvent = nullptr;
#endif
}

void VideoPacketizer::RequestStop() {
    m_stopRequested.store(true, std::memory_order_relaxed);
#ifdef _WIN32
    if (m_stopEvent) SetEvent(static_cast<HANDLE>(m_stopEvent));
#endif
}

int64_t VideoPacketizer::SendBacklogNs() const {
    // A79 phase M (reading only): the snapshot decays against the caller's now, so an
    // idle or legacy-paced stream reads 0 once the last burst billing has elapsed.
    const int64_t remain = m_nextSendNsPublished.load(std::memory_order_relaxed) - NowNs();
    return remain > 0 ? remain : 0;
}

bool VideoPacketizer::WaitDue(int64_t dueNs, bool precise) {
    if (m_stopRequested.load(std::memory_order_relaxed)) return false;
    // Legacy mode keeps the 0.2 ms "due now" window (fragments inside it leave together).
    // Precise mode (ROUND4 R4.1 shaping) waits down to ~0 so fragments are placed at the
    // computed sub-ms interval instead of clumping into a micro-burst after each timer wake.
    const int64_t threshold = precise ? 0 : kPaceWaitThresholdNs;
    if (dueNs - NowNs() <= threshold) return true;  // due now, send at once
#ifdef _WIN32
    if (precise) {
        // The high-resolution waitable timer still quantizes to ~1 ms on this machine, which
        // is coarser than a fragment interval (~50-100 us). Sleep the bulk of a long wait via
        // the timer (so shutdown stays responsive and CPU is not burned on long gaps), then
        // spin the final tail for precise placement. Short waits spin outright.
        constexpr int64_t kSpinTailNs = 400'000;
        const int64_t remain = dueNs - NowNs();
        if (remain > kSpinTailNs + 1'000'000 && m_paceTimer && m_stopEvent) {
            LARGE_INTEGER li;
            li.QuadPart = -std::max<int64_t>(1, (remain - kSpinTailNs) / 100);
            if (SetWaitableTimerEx(static_cast<HANDLE>(m_paceTimer), &li, 0, nullptr, nullptr, nullptr, 0)) {
                const HANDLE handles[2] = {static_cast<HANDLE>(m_paceTimer), static_cast<HANDLE>(m_stopEvent)};
                const DWORD r = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (r == WAIT_OBJECT_0 + 1) return false;
            }
        }
        while (!m_stopRequested.load(std::memory_order_relaxed)) {
            if (dueNs - NowNs() <= 0) break;
            YieldProcessor();
        }
        return !m_stopRequested.load(std::memory_order_relaxed);
    }
    if (m_paceTimer && m_stopEvent) {
        const int64_t remain = dueNs - NowNs();
        if (remain <= kPaceWaitThresholdNs) return true;
        LARGE_INTEGER li;
        li.QuadPart = -std::max<int64_t>(1, remain / 100);  // negative = relative, in 100 ns units
        if (SetWaitableTimerEx(static_cast<HANDLE>(m_paceTimer), &li, 0, nullptr, nullptr, nullptr, 0)) {
            const HANDLE handles[2] = {static_cast<HANDLE>(m_paceTimer), static_cast<HANDLE>(m_stopEvent)};
            const DWORD r = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (r == WAIT_OBJECT_0 + 1) return false;  // the stop event came first
            return true;
        }
    }
#endif
    // Fallback when the timer is unavailable: coarse sleeps (still an order of magnitude
    // coarser than the timer path). A45 §1.7: clamp to int before the cast (a huge
    // remain used to overflow int) and sleep in short slices so RequestStop() is
    // honoured instead of blocking the whole wait.
    const int64_t remain = dueNs - NowNs();
    if (remain > 1'000'000) {
        constexpr int64_t kMaxSliceNs = 10'000'000;  // 10 ms slices: stop latency bound
        const int64_t maxIntMs = std::numeric_limits<int>::max();
        int64_t left = std::min<int64_t>(remain, maxIntMs * 1'000'000LL);
        while (left > 0 && !m_stopRequested.load(std::memory_order_relaxed)) {
            const int64_t slice = std::min<int64_t>(left, kMaxSliceNs);
            SleepMs(int(slice / 1'000'000));
            left -= slice;
        }
    }
    return !m_stopRequested.load(std::memory_order_relaxed);
}

size_t VideoPacketizer::SendFrame(uint8_t streamId, VideoCodec codec, uint8_t frameFlags, uint32_t frameIndex,
                                  const void* metadata, uint16_t metadataSize, const uint8_t* bitstream,
                                  size_t bitstreamSize, size_t* outWireBytes) {
    m_lastPartialSend = false;
    // A45 §1.2: MaxPayload() must leave room for the LARGER of the two headers -
    // the parity datagram carries VideoParityHeader + fragPayload. Equal/smaller
    // used to divide by zero, wrap unsigned, and later underflow lastSize.
    // (Both headers are 16 bytes on the wire, so legitimate payloads are unchanged.)
    const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
    const size_t maxPayload = m_connection->MaxPayload();
    if (maxPayload <= maxHdr) {
        if (outWireBytes) *outWireBytes = 0;
        m_lastBilledWireBytes = 0;
        return 0;
    }
    const size_t fragPayload = maxPayload - maxHdr;
    const size_t headerPrefix = size_t(2) + size_t(metadataSize);
    if (bitstreamSize > std::numeric_limits<size_t>::max() - headerPrefix) {
        RC_LOGE("Video frame too large (%zu bytes, overflow > max %u)", bitstreamSize,
                unsigned(kMaxFragmentsPerFrame));
        if (outWireBytes) *outWireBytes = 0;
        m_lastBilledWireBytes = 0;
        return 0;
    }
    const size_t total = headerPrefix + bitstreamSize;
    const size_t count = (total + fragPayload - 1) / fragPayload;
    if (count > kMaxFragmentsPerFrame) {
        RC_LOGE("Video frame too large (%zu bytes, %zu fragments > max %u)", total, count,
                unsigned(kMaxFragmentsPerFrame));
        if (outWireBytes) *outWireBytes = 0;
        m_lastBilledWireBytes = 0;
        return 0;
    }

    m_frame.resize(total);
    std::memcpy(m_frame.data(), &metadataSize, 2);
    if (metadataSize) std::memcpy(m_frame.data() + 2, metadata, metadataSize);
    if (bitstreamSize) std::memcpy(m_frame.data() + 2 + metadataSize, bitstream, bitstreamSize);

    // A45 §1.3 & T-59: one relaxed snapshot - no TOCTOU divide-by-zero if another
    // thread flips FEC off, and one shared FEC/parity/wireBytes derivation for packet
    // emission, token-bucket billing, and caller wire-ceiling accounting.
    const int fecPct = m_fecPercent.load(std::memory_order_relaxed);
    const uint8_t group = VideoFecGroupSize(fecPct);
    const size_t nParity = VideoParityFragmentCount(count, group);
    const size_t wireBytes = VideoFrameWireBytesFromCounts(fragPayload, total, count, nParity);
    if (outWireBytes) *outWireBytes = wireBytes;

    VideoFragmentHeader h{};
    h.streamId = streamId;
    h.codec = uint8_t(codec);
    h.frameFlags = frameFlags;
    h.fecGroupSize = group;
    h.frameIndex = frameIndex;
    h.fragmentCount = uint16_t(count);
    h.frameSize = uint32_t(total);

    if (group && m_parity.size() != fragPayload) m_parity.resize(fragPayload);
    size_t sent = 0;
    // A datagram the socket refuses (send buffer full, SO_SNDTIMEO expired) never reaches
    // the path at all: the headset counts it as loss, while the sender's stats and the
    // congestion guard see nothing - the one loss source neither of them can explain.
    // Count it and say so now and then, so a local stall leaves a trace.
    const auto send = [this, streamId](PacketType type, const void* header, size_t headerSize, const uint8_t* data,
                                       size_t len) -> bool {
        if (m_connection->Send2(type, header, headerSize, data, len)) return true;
        m_sendFailures.fetch_add(1, std::memory_order_relaxed);
        const int64_t now = NowNs();
        if (now - m_lastSendFailLogNs > 5'000'000'000LL) {
            m_lastSendFailLogNs = now;
            RC_LOGW("Stream %u: %u datagrams refused by the socket so far (the path never saw them)", streamId,
                    m_sendFailures.load());
        }
        return false;
    };
    const size_t lastSize = total - (count - 1) * fragPayload;
    const uint32_t kbps = m_pacingKbps.load(std::memory_order_relaxed);
    const int64_t budgetNs = m_frameBudgetNs.load(std::memory_order_relaxed);
    const bool paced = kbps != 0;
    // Every byte (headers and FEC parity included) takes wire time: this is that count.
    double nsPerByte = paced ? 8e6 / double(kbps) : 0.0;
    int64_t frameStartNs = 0;
    // Token-bucket burst mode (frame budget armed, A10): small frames (<= 64 datagrams)
    // leave back-to-back, while large frames are micro-spread across a bounded fraction of
    // their own wire time (see burstSpreadNs below) so Wi-Fi AP / Android rmem_max rings
    // don't tail-drop. The pacing budget is kept BETWEEN frames: the frame bills its wire
    // bytes at the average ceiling (m_pacingKbps, the user's setting x 1.08) and the NEXT frame may not start before
    // that billing elapses. A frame that arrives under budget starts at once (no credit
    // accumulates across idle, and none is needed); an over-budget one delays the next
    // frame as a WHOLE - its natural frame-size/rate interval - never as a stretched-out
    // frame. Sustained over-ceiling output is the encoder target's job (wire ceiling,
    // adaptive bitrate, loss brake); the send layer only keeps the mean and never
    // manufactures intra-frame delay. Frames are never dropped here: the wait sits at
    // the frame boundary, in front of the first fragment, and a shutdown cancels it.
    // The legacy clock (budget 0 - the desktop stream and remote paths) still spreads
    // fragments at kbps below, byte-for-byte as before.
    bool burstTokens = false;
    // A45 §1.7: leaving burst mode (budget -> 0) re-baselines the clock. The last
    // burst may have left m_nextSendNs future-dated; the legacy pacer only resets a
    // 0 / too-old clock, so without this the mode switch would stall on stale debt.
    if (m_wasBurstMode && !(budgetNs > 0 && paced)) {
        ResetPacingDebtNs(NowNs());
        m_modeSwitchResets++;
        m_lastBoundaryDebtNs.store(0, std::memory_order_relaxed);
    }
    m_wasBurstMode = (budgetNs > 0 && paced);
    if (budgetNs > 0 && paced) {
        burstTokens = true;
        m_lastBilledWireBytes = wireBytes;  // A45 test observability
        // The previous frame's billing may still be running: wait it out once, here at
        // the frame boundary (RequestStop cancels it for shutdown), then send whole.
        // Measure that debt before waiting it out: it is the only phase-independent
        // statement of whether the sender is billing more wire time per frame than the
        // frames arrive, and after the wait it is gone by construction.
        const int64_t boundaryNow = NowNs();
        m_lastBoundaryDebtNs.store(m_nextSendNs > boundaryNow ? m_nextSendNs - boundaryNow : 0,
                                   std::memory_order_relaxed);
        if (m_nextSendNs > NowNs() && !WaitDue(m_nextSendNs, false)) {
            RC_LOGD("Video pacing: stopping before frame %u (token-bucket wait)", frameIndex);
            return 0;
        }
        frameStartNs = NowNs();
        // A45 §1.7: cap a single frame's billing so one huge frame cannot push the
        // next-frame start arbitrarily far into the future (A26 stale-flush intent).
        m_nextSendNs = frameStartNs + std::min<int64_t>(int64_t(double(wireBytes) * nsPerByte), kMaxFrameDebtNs);
        // A79 phase M (reading only): publish the re-anchored clock as a relaxed snapshot
        // for SendBacklogNs(). Debt resets publish the same field through ResetPacingDebtNs;
        // m_nextSendNs itself stays send-thread-only, so stats/diag never read the raw field.
        m_nextSendNsPublished.store(m_nextSendNs, std::memory_order_relaxed);
    } else if (paced) {
        const int64_t now = NowNs();
        if (m_nextSendNs == 0 || m_nextSendNs < now - kPaceIdleResetNs) m_nextSendNs = now;
    }

    // Micro-spread inside the frame so a Wi-Fi AP / Android rmem_max ring is never handed the
    // whole frame at once. The target is a fraction of the frame's OWN wire time (its bytes at
    // the pacing rate), so a small frame still leaves almost at once and a big one is laid out
    // instead of dumped.
    //
    // The old target was `min(count * 1500 ns, 1.5 ms)` - 1500 ns per datagram, so at a real
    // frame size it never got near its 1.5 ms ceiling. Derived 2026-12-09 from the source
    // formulas at the user's operating point (90.1 Mbps encoder target, 48 fps, LAN):
    // fragPayload = 1400-16-16-16 = 1352 (connection.h:77, :171 here), bitstream 234,635 B +
    // 2 + 104 metadata = 234,741 total -> count = 174, billed wire 249,837 B
    // (VideoFrameWireBytesFromCounts) -> HEAD spread = 174 * 1500 ns = 0.261 ms = ~7.7 Gbps
    // instantaneous into a link that carries ~100 Mbps. Wire-time-relative sizing is what
    // makes the spread scale with the frame: 35% of this frame's 19.8 ms wire time is 6.9 ms,
    // which the 4.5 ms ceiling clamps, giving ~444 Mbps.
    //
    // The cost, stated plainly: this raises the wait before a frame's LAST datagram from
    // 0.26 ms to 4.5 ms, i.e. +4.2 ms of added tail latency per frame, and it is not yet
    // measured on-device whether that buys anything. It cannot delay the NEXT frame: mode 3
    // charges the whole frame's wire time to the token bucket up front, so frame N+1 is gated
    // by frameStart + wireTime (19.8 ms here), far outside any spread in this range.
    //
    // 35% rather than 100% because mode 3 exists to send a frame as one burst - full wire-time
    // spacing IS mode 2 (the legacy per-datagram clock below). The 4.5 ms ceiling is NEW (3x
    // the old 1.5 ms) and is the binding term for any frame billing more than ~162 KB of wire
    // at 101 Mbps pacing, which includes the frame above.
    const int64_t frameWireNs = int64_t(double(wireBytes) * nsPerByte);
    const int64_t burstSpreadNs =
        (burstTokens && count > 64)
            ? std::clamp<int64_t>(frameWireNs * 35 / 100,
                                  1'500'000LL,
                                  std::min<int64_t>(std::max<int64_t>(budgetNs * 35 / 100, 1'500'000LL), 4'500'000LL))
            : 0;
    m_lastBurstSpreadNs = burstSpreadNs;  // test observability; 0 outside burst mode
    const size_t totalDatagrams = count + nParity;

    for (size_t i = 0; i < count; i++) {
        const size_t offset = i * fragPayload;
        const size_t len = std::min(fragPayload, total - offset);
        h.fragmentIndex = uint16_t(i);
        if (paced && !burstTokens) {
            if (!WaitDue(m_nextSendNs, false)) {
                RC_LOGD("Video pacing: stopping mid-frame (%zu of %zu datagrams sent)", sent, count);
                if (outWireBytes) *outWireBytes = 0;
                m_lastBilledWireBytes = 0;
                m_lastPartialSend = sent > 0;
                return 0;
            }
            // A big lag drops the extra debt (no burst after a stall); a small lag keeps it, so
            // the pacing rate is not eaten by the wake error.
            const int64_t now = NowNs();
            if (m_nextSendNs < now - kPaceMaxDebtNs) m_nextSendNs = now - kPaceMaxDebtNs;
        } else if (burstSpreadNs > 0 && sent > 0 && (sent % 24) == 0 && totalDatagrams > 0) {
            // Micro-spread huge IDR bursts across the frame's burstSpreadNs window (see above)
            // so Wi-Fi AP / Android rmem_max rings don't tail-drop.
            const int64_t batchDueNs =
                frameStartNs + (burstSpreadNs * int64_t(std::min(sent, totalDatagrams))) / int64_t(totalDatagrams);
            if (!WaitDue(batchDueNs, true)) {
                if (outWireBytes) *outWireBytes = 0;
                m_lastBilledWireBytes = 0;
                m_lastPartialSend = sent > 0;
                return 0;
            }
        }
        if (!send(PacketType::Video, &h, sizeof(h), m_frame.data() + offset, len)) {
            // A refused data datagram means the headset cannot reassemble this frame.
            // Stop immediately so later fragments do not each wait out SO_SNDTIMEO, and
            // report the frame as unsent so VideoSender does not commit the index.
            if (outWireBytes) *outWireBytes = 0;
            m_lastBilledWireBytes = 0;
            m_lastPartialSend = sent > 0;
            return 0;
        }
        sent++;
        if (paced && !burstTokens) m_nextSendNs += int64_t(double(sizeof(h) + len) * nsPerByte);
        if (group) {
            if ((i % group) == 0) {
                std::memcpy(m_parity.data(), m_frame.data() + offset, len);
                if (len < fragPayload) std::memset(m_parity.data() + len, 0, fragPayload - len);
            } else {
                XorInto(m_parity.data(), m_frame.data() + offset, len);
            }
            const bool groupEnd = ((i + 1) % group == 0) || (i + 1 == count);
            if (groupEnd) {
                VideoParityHeader ph{};
                ph.streamId = streamId;
                ph.fecGroupSize = group;
                ph.groupIndex = uint16_t(i / group);
                ph.frameIndex = frameIndex;
                ph.fragmentCount = uint16_t(count);
                ph.lastFragmentSize = uint16_t(lastSize);
                ph.frameSize = uint32_t(total);
                // Only send parity when the group has more than one member.
                const size_t groupMembers = i - size_t(ph.groupIndex) * group + 1;
                if (groupMembers > 1) {
                    // Parity packets cost the same wire time as data ones and go out at the same pace.
                    if (paced && !burstTokens) {
                        if (!WaitDue(m_nextSendNs, false)) {
                            RC_LOGD("Video pacing: stopping mid-frame (%zu of %zu datagrams sent)", sent, count);
                            if (outWireBytes) *outWireBytes = 0;
                            m_lastBilledWireBytes = 0;
                            m_lastPartialSend = sent > 0;
                            return 0;
                        }
                        const int64_t now = NowNs();
                        if (m_nextSendNs < now - kPaceMaxDebtNs) m_nextSendNs = now - kPaceMaxDebtNs;
                    } else if (burstSpreadNs > 0 && sent > 0 && (sent % 24) == 0 && totalDatagrams > 0) {
                        const int64_t batchDueNs =
                            frameStartNs +
                            (burstSpreadNs * int64_t(std::min(sent, totalDatagrams))) / int64_t(totalDatagrams);
                        if (!WaitDue(batchDueNs, true)) {
                            if (outWireBytes) *outWireBytes = 0;
                            m_lastBilledWireBytes = 0;
                            m_lastPartialSend = sent > 0;
                            return 0;
                        }
                    }
                    if (send(PacketType::VideoParity, &ph, sizeof(ph), m_parity.data(), fragPayload)) sent++;
                    if (paced && !burstTokens) m_nextSendNs += int64_t(double(sizeof(ph) + fragPayload) * nsPerByte);
                }
            }
        }
    }
    if (frameStartNs) {
        // The token-bucket billing set at the frame boundary stands (the next frame's
        // earliest start); only the burst DURATION is judged against the budget here:
        // overruns mean the socket/path backed the burst up, not that the bucket is spent.
        const int64_t took = NowNs() - frameStartNs;
        const int64_t budget = m_frameBudgetNs.load(std::memory_order_relaxed);
        if (took > budget + 1'000'000LL) {
            m_budgetOverruns.fetch_add(1, std::memory_order_relaxed);
            RC_LOGD("Video pacing: frame %u burst took %.1f ms for a %lld ms budget", frameIndex,
                    double(took) / 1e6, (long long)(budget / 1000000));
        }
    }
    return sent;
}

void VideoReassembler::Reset() {
    std::lock_guard lock(m_mutex);
    m_pending.clear();
    m_lastComplete = 0;
    m_hasComplete = false;
    m_lastCountedFrame = 0;
    m_hasCountedFrame = false;
    m_lostSinceExpire = false;
    m_hasPendingLoss.store(false, std::memory_order_release);
}

ReassemblyStats VideoReassembler::TakeStats() {
    std::lock_guard lock(m_mutex);
    ReassemblyStats s = m_stats;
    m_stats = {};
    return s;
}

void VideoReassembler::HandleFragment(const uint8_t* payload, size_t size) {
    if (size < sizeof(VideoFragmentHeader)) return;
    VideoFragmentHeader h;
    std::memcpy(&h, payload, sizeof(h));
    const uint8_t* data = payload + sizeof(h);
    const size_t len = size - sizeof(h);
    if (h.fragmentCount == 0 || h.fragmentIndex >= h.fragmentCount) return;

    std::unique_lock lock(m_mutex);
    if (m_hasComplete && !FrameNewer(h.frameIndex, m_lastComplete)) return;  // stale
    // A45 §1.5: a malformed fragmentCount must not resize() a per-frame vector table
    // into OOM territory; the pending table itself is bounded too.
    if (h.fragmentCount > kMaxFragmentsPerFrame) {
        m_stats.packetsDropped++;
        return;
    }
    EnsurePendingCapacity(h.frameIndex);

    auto& a = m_pending[h.frameIndex];
    if (a.fragmentCount == 0) {
        a.streamId = h.streamId;
        a.fragmentCount = h.fragmentCount;
        a.fecGroupSize = h.fecGroupSize;
        a.frameSize = h.frameSize;
        a.fragments.resize(h.fragmentCount);
        a.present.assign(h.fragmentCount, false);
        a.firstNs = NowNs();
    } else if (a.streamId != h.streamId || a.fragmentCount != h.fragmentCount ||
               a.fecGroupSize != h.fecGroupSize || a.frameSize != h.frameSize) {
        // Reject fragments claiming conflicting frame geometry/FEC/stream on an existing assembly.
        return;
    }
    if (h.fragmentIndex >= a.fragmentCount) return;
    // A45 §1.4: duplicate / rejected fragments must not pollute codec/flags or
    // inflate the receive stats - validate BEFORE mutating any of that state.
    if (a.present[h.fragmentIndex]) return;
    a.codec = VideoCodec(h.codec);
    a.flags = h.frameFlags;
    m_stats.fragmentsReceived++;
    m_stats.bytesReceived += size;
    if (h.fragmentIndex == 0 || h.fragmentIndex + 1 < h.fragmentCount) a.fragmentPayload = std::max(a.fragmentPayload, len);
    a.fragments[h.fragmentIndex].assign(data, data + len);
    a.present[h.fragmentIndex] = true;
    a.received++;
    if (a.fecGroupSize) TryRecover(h.frameIndex, a, uint16_t(h.fragmentIndex / a.fecGroupSize));
    TryComplete(h.frameIndex, lock);
}

void VideoReassembler::HandleParity(const uint8_t* payload, size_t size) {
    if (size <= sizeof(VideoParityHeader)) return;  // A45 §1.4: need at least 1 parity byte
    VideoParityHeader h;
    std::memcpy(&h, payload, sizeof(h));
    // A45 §1.4: reject malformed parity at the gate. Otherwise fragmentCount=0 or a
    // groupIndex past the frame leaves a zombie pending entry until timeout, and an
    // arbitrary groupIndex grows a.parity without bound.
    if (h.fragmentCount == 0 || h.fecGroupSize < 2) return;
    if (size_t(h.groupIndex) * h.fecGroupSize >= h.fragmentCount) return;
    if (h.fragmentCount > kMaxFragmentsPerFrame) {
        std::lock_guard lock(m_mutex);
        m_stats.packetsDropped++;
        return;
    }

    std::unique_lock lock(m_mutex);
    if (m_hasComplete && !FrameNewer(h.frameIndex, m_lastComplete)) return;
    EnsurePendingCapacity(h.frameIndex);
    auto& a = m_pending[h.frameIndex];
    if (a.fragmentCount == 0) {
        a.streamId = h.streamId;
        a.fragmentCount = h.fragmentCount;
        a.fecGroupSize = h.fecGroupSize;
        a.frameSize = h.frameSize;
        a.lastFragmentSize = h.lastFragmentSize;
        a.fragments.resize(h.fragmentCount);
        a.present.assign(h.fragmentCount, false);
        a.firstNs = NowNs();
    } else if (a.streamId != h.streamId || a.fragmentCount != h.fragmentCount ||
               a.fecGroupSize != h.fecGroupSize || a.frameSize != h.frameSize ||
               (a.lastFragmentSize != 0 && h.lastFragmentSize != 0 && a.lastFragmentSize != h.lastFragmentSize)) {
        // A parity packet claiming a different stream/geometry for the same frame would
        // index outside the tables or corrupt FEC recovery - ignore it.
        return;
    }
    if (a.lastFragmentSize == 0) a.lastFragmentSize = h.lastFragmentSize;
    a.fragmentPayload = std::max(a.fragmentPayload, size - sizeof(h));
    if (a.parity.find(h.groupIndex) != a.parity.end()) return;
    a.parity[h.groupIndex].assign(payload + sizeof(h), payload + size);
    TryRecover(h.frameIndex, a, h.groupIndex);
    TryComplete(h.frameIndex, lock);
}

void VideoReassembler::TryRecover(uint32_t frameIndex, Assembly& a, uint16_t group) {
    auto it = a.parity.find(group);
    if (it == a.parity.end() || !a.fecGroupSize) return;
    const size_t first = size_t(group) * a.fecGroupSize;
    const size_t last = std::min<size_t>(first + a.fecGroupSize, a.fragmentCount);
    // A45 §1.4: a single-member group carries no parity on the wire; a crafted
    // parity packet must not be able to complete a frame out of nothing.
    if (first >= last || last - first <= 1) return;
    int missing = -1;
    for (size_t i = first; i < last; i++) {
        if (!a.present[i]) {
            if (missing >= 0) return;  // more than one missing: can't recover
            missing = int(i);
        }
    }
    if (missing < 0) {
        a.parity.erase(it);
        return;
    }
    size_t len = a.fragmentPayload;
    if (size_t(missing) + 1 == a.fragmentCount) {
        // A45 §1.4: guard the unsigned subtraction (a lying frameSize or an inflated
        // fragmentPayload used to wrap len to ~SIZE_MAX) and cross-check the tail
        // length against lastFragmentSize - sent in every parity header, unused until now.
        const size_t prefix = (size_t(a.fragmentCount) - 1) * a.fragmentPayload;
        if (a.frameSize <= prefix) return;
        len = a.frameSize - prefix;
        if (a.lastFragmentSize != 0 && len != size_t(a.lastFragmentSize)) return;
    }
    std::vector<uint8_t> rec = std::move(it->second);
    a.parity.erase(it);
    for (size_t i = first; i < last; i++) {
        if (int(i) == missing) continue;
        const auto& f = a.fragments[i];
        const size_t n = std::min(f.size(), rec.size());
        XorInto(rec.data(), f.data(), n);
    }
    rec.resize(std::min(len, rec.size()));
    a.fragments[missing] = std::move(rec);
    a.present[missing] = true;
    a.received++;
    m_stats.fragmentsRecovered++;
    (void)frameIndex;
}

void VideoReassembler::TryComplete(uint32_t frameIndex, std::unique_lock<std::mutex>& lock) {
    auto it = m_pending.find(frameIndex);
    if (it == m_pending.end()) return;
    auto& a = it->second;
    if (a.received != a.fragmentCount || a.fragmentCount == 0) return;
    // Codec/flags are only known from data fragments; a frame fully rebuilt from parity
    // alone (single fragment groups never have parity) can't happen, so this is safe.

    size_t totalBytes = 0;
    for (const auto& f : a.fragments) totalBytes += f.size();
    if (totalBytes < 2) {
        MarkLost(frameIndex, a.fragmentCount, a.received);
        m_pending.erase(it);
        return;
    }
    uint8_t hdrBytes[2]{};
    size_t hdrGot = 0;
    for (const auto& f : a.fragments) {
        for (uint8_t byte : f) {
            hdrBytes[hdrGot++] = byte;
            if (hdrGot == 2) break;
        }
        if (hdrGot == 2) break;
    }
    uint16_t metaSize = 0;
    std::memcpy(&metaSize, hdrBytes, 2);
    if (2u + metaSize > totalBytes) {
        MarkLost(frameIndex, a.fragmentCount, a.received);
        m_pending.erase(it);
        return;
    }

    ReceivedFrame out;
    out.streamId = a.streamId;
    out.codec = a.codec;
    out.flags = a.flags;
    out.frameIndex = frameIndex;
    out.metadata.resize(metaSize);
    out.bitstream.resize(totalBytes - 2u - metaSize);
    size_t skip = 2;
    size_t metaOff = 0;
    size_t bitOff = 0;
    for (const auto& f : a.fragments) {
        size_t pos = 0;
        const size_t n = f.size();
        if (skip > 0) {
            const size_t take = std::min(skip, n);
            pos += take;
            skip -= take;
        }
        if (pos < n && metaOff < metaSize) {
            const size_t take = std::min(n - pos, size_t(metaSize) - metaOff);
            std::memcpy(out.metadata.data() + metaOff, f.data() + pos, take);
            metaOff += take;
            pos += take;
        }
        if (pos < n) {
            const size_t rem = n - pos;
            std::memcpy(out.bitstream.data() + bitOff, f.data() + pos, rem);
            bitOff += rem;
        }
    }
    out.firstFragmentNs = a.firstNs;
    out.completeNs = NowNs();
    m_stats.spreadMsSum += NsToMs(out.completeNs - out.firstFragmentNs);

    // Detect gaps in frame numbering (whole frames lost without a single fragment) BEFORE
    // evicting older partial m_pending entries so a higher pending frame (e.g. 102) cannot
    // advance m_lastCountedFrame past completely missing predecessors (e.g. 100..101).
    // A45 §1.6: only the portion beyond the loss watermark is new - a frame already
    // counted by Expire() is not counted a second time.
    bool gapCounted = false;
    uint32_t gapLo = 0;
    uint32_t gapHi = 0;
    if (m_hasComplete && FrameNewer(frameIndex, m_lastComplete)) {
        const uint32_t gap = frameIndex - m_lastComplete;
        if (gap > 1) {
            uint32_t lo = m_lastComplete + 1;
            const uint32_t hi = frameIndex - 1;
            if (m_hasCountedFrame && !FrameNewer(lo, m_lastCountedFrame)) lo = m_lastCountedFrame + 1;
            if (FrameNewer(hi, lo) || hi == lo) {
                m_stats.framesLost += hi - lo + 1;
                m_lastCountedFrame = hi;
                m_hasCountedFrame = true;
                m_lostSinceExpire = true;
                m_hasPendingLoss.store(true, std::memory_order_release);
                gapCounted = true;
                gapLo = lo;
                gapHi = hi;
            }
        }
    }
    // Everything older than this frame is now useless; count unfinished ones as lost.
    // Partial frames already covered by [gapLo, gapHi] above only contribute fragmentsLost.
    // Collect and sort in ascending frame order before calling MarkLost so unordered_map
    // iteration never advances m_lastCountedFrame past an older uncounted frame.
    struct StalePending {
        uint32_t index;
        uint16_t fragmentCount;
        uint16_t received;
    };
    std::vector<StalePending> stale;
    for (auto p = m_pending.begin(); p != m_pending.end();) {
        if (!FrameNewer(p->first, frameIndex) && p->first != frameIndex) {
            const bool inGap = gapCounted &&
                               (FrameNewer(p->first, gapLo) || p->first == gapLo) &&
                               (FrameNewer(gapHi, p->first) || p->first == gapHi);
            if (inGap) {
                const uint16_t fc = p->second.fragmentCount;
                const uint16_t rec = p->second.received;
                m_stats.fragmentsLost += (fc >= rec) ? uint32_t(fc - rec) : 0u;
            } else {
                stale.push_back({p->first, p->second.fragmentCount, p->second.received});
            }
            p = m_pending.erase(p);
        } else {
            ++p;
        }
    }
    if (stale.size() > 1) {
        std::sort(stale.begin(), stale.end(),
                  [](const StalePending& a, const StalePending& b) { return a.index < b.index; });
    }
    for (const auto& s : stale) MarkLost(s.index, s.fragmentCount, s.received);
    m_pending.erase(frameIndex);
    m_lastComplete = frameIndex;
    m_hasComplete = true;
    m_stats.framesComplete++;

    // A45 §1.1: unlock/relock THROUGH the caller's unique_lock. A null handler
    // (std::bad_function_call) or a throwing one used to skip the manual
    // m_mutex.lock(), leaving the outer unique_lock to double-unlock on destruction.
    auto handler = m_handler;
    lock.unlock();
    struct RelockGuard {
        std::unique_lock<std::mutex>& l;
        ~RelockGuard() {
            if (!l.owns_lock()) l.lock();
        }
    } relock{lock};
    if (handler) handler(std::move(out));
}

void VideoReassembler::MarkLost(uint32_t frameIndex, uint16_t fragmentCount, uint16_t received) {
    if (m_hasCountedFrame && !FrameNewer(frameIndex, m_lastCountedFrame)) return;  // counted once already
    m_stats.framesLost++;
    m_stats.fragmentsLost += (fragmentCount >= received) ? uint32_t(fragmentCount - received) : 0u;
    m_lastCountedFrame = frameIndex;
    m_hasCountedFrame = true;
    m_lostSinceExpire = true;
    m_hasPendingLoss.store(true, std::memory_order_release);
}

void VideoReassembler::EnsurePendingCapacity(uint32_t frameIndex) {
    if (m_pending.find(frameIndex) != m_pending.end()) return;  // existing frame, nothing to evict
    if (m_pending.size() < kMaxPendingFrames) return;
    // Evict the oldest pending frame (earliest first fragment) to bound memory.
    auto oldest = m_pending.end();
    int64_t bestNs = std::numeric_limits<int64_t>::max();
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
        if (it->second.firstNs < bestNs) {
            bestNs = it->second.firstNs;
            oldest = it;
        }
    }
    if (oldest == m_pending.end()) return;
    MarkLost(oldest->first, oldest->second.fragmentCount, oldest->second.received);
    m_pending.erase(oldest);
}

bool VideoReassembler::Expire(int64_t nowNs, int64_t timeoutNs) {
    std::lock_guard lock(m_mutex);
    struct ExpiredPending {
        uint32_t index;
        uint16_t fragmentCount;
        uint16_t received;
    };
    std::vector<ExpiredPending> expired;
    for (auto p = m_pending.begin(); p != m_pending.end();) {
        if (nowNs - p->second.firstNs > timeoutNs) {
            expired.push_back({p->first, p->second.fragmentCount, p->second.received});
            p = m_pending.erase(p);
        } else {
            ++p;
        }
    }
    if (expired.size() > 1) {
        std::sort(expired.begin(), expired.end(),
                  [](const ExpiredPending& a, const ExpiredPending& b) { return a.index < b.index; });
    }
    for (const auto& e : expired) MarkLost(e.index, e.fragmentCount, e.received);
    const bool lost = m_lostSinceExpire;
    m_lostSinceExpire = false;
    m_hasPendingLoss.store(false, std::memory_order_release);
    return lost;
}

}  // namespace rc
