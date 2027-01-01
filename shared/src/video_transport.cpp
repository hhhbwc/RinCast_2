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
    // P0-2: never form total + fragPayload - 1 (wraps for total near SIZE_MAX, yielding
    // count == 0 and skipping the fragment-limit check); also reject frameSize values that
    // do not fit the uint32_t on the wire before computing the count.
    if (total == 0 || total > std::numeric_limits<uint32_t>::max()) {
        RC_LOGE("Video frame too large (%zu bytes > max %u)", total, unsigned(kMaxFragmentsPerFrame));
        if (outWireBytes) *outWireBytes = 0;
        m_lastBilledWireBytes = 0;
        return 0;
    }
    const size_t count = VideoFragmentCountFor(fragPayload, total);
    if (count == 0 || count > kMaxFragmentsPerFrame) {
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

    if (group && (m_groupParity.size() != nParity || (nParity && m_groupParity[0].size() != fragPayload))) {
        m_groupParity.assign(nParity, std::vector<uint8_t>(fragPayload));
    }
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
            // P2-2: the frame never put a datagram on the wire; do not leave the frame's
            // billing in the observability counters.
            if (outWireBytes) *outWireBytes = 0;
            m_lastBilledWireBytes = 0;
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

    // Which data fragment the k-th data datagram of the frame carries. One FEC group per
    // parity packet (VideoParityFragmentCount). With several of them and interleaving on,
    // the frame is dealt row by row across the groups - the first member of every group,
    // then the second of every group, and so on - and the parity packets follow them all.
    // Wi-Fi loses datagrams in runs, and one XOR parity repairs exactly one missing member
    // of its group. Sent in index order, a run of two takes both from the same group and
    // nothing is repaired: measured 2027-01-01 on a PICO 4 over 70 min, 1190 fragments lost
    // in runs of 2..186, 53 frames lost, 7 fragments repaired. Dealt across the groups, a
    // run as long as the group count takes one member from each, and every one comes back.
    // The receiver places fragments by index, so the order is the sender's alone, and a
    // receiver of any version gets what it always got.
    const bool interleave = nParity >= 2 && m_fecInterleave.load(std::memory_order_relaxed);
    // The groups dealt across are nParity of them - full ones of `group` members and a last
    // one of 2..group-1 - and then, when count % group == 1, a single fragment behind them.
    // That one is no group (VideoParityFragmentCount grants it no parity) and goes last.
    const size_t cols = interleave ? nParity : 1;
    const size_t behind = interleave && count % group == 1 ? 1 : 0;
    const size_t lastCols =
        interleave ? std::min(count - (nParity - 1) * group - behind, size_t(group)) : size_t(group);
    const size_t dealt = count - behind;
    auto dataIndex = [&](size_t k) -> size_t {
        if (!interleave) return k;
        if (k >= dealt) return count - 1;
        if (k < lastCols * cols) return (k / cols) + (k % cols) * group;  // a row every group has a member in
        const size_t past = k - lastCols * cols;                           // a row the last group has no member for
        const size_t span = cols - 1;
        return lastCols + past / span + (past % span) * group;
    };
    // A frame cut short, by a stop or a refused datagram: unsent, as far as the caller knows.
    auto abortFrame = [&]() -> size_t {
        if (outWireBytes) *outWireBytes = 0;
        m_lastBilledWireBytes = 0;
        m_lastPartialSend = sent > 0;
        return 0;
    };
    // Group g's parity packet. It costs the same wire time as a data datagram and goes out
    // at the same pace. False: the frame was cut short.
    auto sendParity = [&](size_t g) -> bool {
        VideoParityHeader ph{};
        ph.streamId = streamId;
        ph.fecGroupSize = group;
        ph.groupIndex = uint16_t(g);
        ph.frameIndex = frameIndex;
        ph.fragmentCount = uint16_t(count);
        ph.lastFragmentSize = uint16_t(lastSize);
        ph.frameSize = uint32_t(total);
        if (paced && !burstTokens) {
            if (!WaitDue(m_nextSendNs, false)) {
                RC_LOGD("Video pacing: stopping mid-frame (%zu of %zu datagrams sent)", sent, count);
                return false;
            }
            const int64_t now = NowNs();
            if (m_nextSendNs < now - kPaceMaxDebtNs) m_nextSendNs = now - kPaceMaxDebtNs;
        } else if (burstSpreadNs > 0 && sent > 0 && (sent % 24) == 0 && totalDatagrams > 0) {
            const int64_t batchDueNs =
                frameStartNs +
                (burstSpreadNs * int64_t(std::min(sent, totalDatagrams))) / int64_t(totalDatagrams);
            if (!WaitDue(batchDueNs, true)) {
                return false;
            }
        }
        if (send(PacketType::VideoParity, &ph, sizeof(ph), m_groupParity[g].data(), fragPayload)) sent++;
        if (paced && !burstTokens) m_nextSendNs += int64_t(double(sizeof(ph) + fragPayload) * nsPerByte);
        return true;
    };

    for (size_t k = 0; k < count; k++) {
        const size_t i = dataIndex(k);
        const size_t offset = i * fragPayload;
        const size_t len = std::min(fragPayload, total - offset);
        h.fragmentIndex = uint16_t(i);
        if (paced && !burstTokens) {
            if (!WaitDue(m_nextSendNs, false)) {
                RC_LOGD("Video pacing: stopping mid-frame (%zu of %zu datagrams sent)", sent, count);
                return abortFrame();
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
                return abortFrame();
            }
        }
        if (!send(PacketType::Video, &h, sizeof(h), m_frame.data() + offset, len)) {
            // A refused data datagram means the headset cannot reassemble this frame.
            // Stop immediately so later fragments do not each wait out SO_SNDTIMEO, and
            // report the frame as unsent so VideoSender does not commit the index.
            abortFrame();
            // P2-2: burst mode billed the whole frame to m_nextSendNs before the first
            // fragment; if nothing left at all, give the debt back.
            if (sent == 0 && burstTokens) ResetPacingDebtNs(NowNs());
            return 0;
        }
        sent++;
        if (paced && !burstTokens) m_nextSendNs += int64_t(double(sizeof(h) + len) * nsPerByte);
        if (nParity) {
            // A lone fragment behind the groups (i / group == nParity) has no parity to feed.
            if (size_t g = i / group; g < nParity) {
                if (i % group == 0) {
                    std::memcpy(m_groupParity[g].data(), m_frame.data() + offset, len);
                    if (len < fragPayload) std::memset(m_groupParity[g].data() + len, 0, fragPayload - len);
                } else {
                    XorInto(m_groupParity[g].data(), m_frame.data() + offset, len);
                }
                // In index order a group's parity goes right behind its last member (and a
                // group of one has none). Dealt across the groups, they all end in the last
                // row, and their parity follows them all below.
                const bool lastOfGroup = ((i + 1) % group == 0) || (i + 1 == count);
                if (!interleave && lastOfGroup && (i + 1) % group != 1) {
                    if (!sendParity(g)) return abortFrame();
                }
            }
        }
    }
    if (interleave) {
        for (size_t g = 0; g < nParity; g++) {
            if (!sendParity(g)) return abortFrame();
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
    m_lastComplete.store(0, std::memory_order_release);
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
    if (!payload || size < sizeof(VideoFragmentHeader)) return;  // P2-3: null payload is a no-op
    VideoFragmentHeader h;
    std::memcpy(&h, payload, sizeof(h));
    const uint8_t* data = payload + sizeof(h);
    const size_t len = size - sizeof(h);
    if (h.fragmentCount == 0 || h.fragmentIndex >= h.fragmentCount) return;

    std::unique_lock lock(m_mutex);
    const uint32_t lastComplete = m_lastComplete.load(std::memory_order_acquire);
    if (m_hasComplete && !FrameNewer(h.frameIndex, lastComplete)) return;  // stale
    // A45 §1.5: a malformed fragmentCount must not resize() a per-frame vector table
    // into OOM territory; the pending table itself is bounded too.
    if (h.fragmentCount > kMaxFragmentsPerFrame) {
        m_stats.packetsDropped++;
        return;
    }
    // P2-1: reject out-of-range stream/codec, empty frame size, and spoofed frameSize/len
    // exceeding fragmentCount * kMaxVideoFragmentPayloadLan BEFORE contiguous allocation.
    if (h.streamId >= kMaxStreams || h.codec > uint8_t(VideoCodec::AV1) || h.frameSize == 0 ||
        uint64_t(h.frameSize) > uint64_t(h.fragmentCount) * uint64_t(kMaxVideoFragmentPayloadLan) ||
        len > kMaxVideoFragmentPayloadLan) {
        m_stats.packetsDropped++;
        return;
    }
    // P1-3: a fragment that can never be placed (its body does not fit the frame) must
    // not create an Assembly: creation would resize the frame buffer (up to ~2.7 MB) and
    // leave an empty shell that is later evicted as a false lost frame.
    const bool isLastFragment = (h.fragmentIndex + 1 == h.fragmentCount);
    if (h.fragmentCount != 1 && (len > h.frameSize || (!isLastFragment && len == 0))) {
        m_stats.packetsDropped++;
        return;
    }
    bool created = false;
    auto it = FindOrCreateAssembly(h.frameIndex, &created);
    auto& a = it->second;
    // P1-3: a rejected fragment on an assembly that this same fragment created must not
    // leave the (empty) entry behind; only a real contribution keeps it alive.
    struct AssemblyRollback {
        std::map<uint32_t, Assembly>& pending;
        std::map<uint32_t, Assembly>::iterator& it;
        bool armed;
        ~AssemblyRollback() {
            if (armed) pending.erase(it);
        }
    };
    AssemblyRollback rollback{m_pending, it, created};
    if (a.fragmentCount == 0) {
        a.streamId = h.streamId;
        a.fragmentCount = h.fragmentCount;
        a.fecGroupSize = h.fecGroupSize;
        a.frameSize = h.frameSize;
        a.buf.resize(h.frameSize);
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
    if (a.dataMetaKnown && (a.codec != VideoCodec(h.codec) || a.flags != h.frameFlags)) return;

    const bool isLast = (h.fragmentIndex + 1 == a.fragmentCount);
    // P0-3: once a tail-scratch placement conflict abandoned the tail, the bytes in
    // a.buf[tailOffset..frameSize) are zero. Any non-uniform path that would copy them
    // into fragments[last] (or the nonUniform assembly that later completes from them)
    // must be refused: the frame can never be trusted again.
    if (a.tailGeometryAbandoned) {
        m_stats.packetsDropped++;
        return;
    }
    if (a.nonUniform) {
        a.fragments[h.fragmentIndex].assign(data, data + len);
        a.bytesReceived += len;
    } else if (a.fragmentCount == 1) {
        if (len > a.frameSize) return;
        std::memcpy(a.buf.data(), data, len);
        a.bytesReceived += len;
        if (a.fragmentPayload == 0) a.fragmentPayload = len;
    } else if (!isLast) {
        if (len == 0) return;
        if (a.fragmentPayload != 0 && len != a.fragmentPayload) {
            // Rare non-uniform non-last fragments (e.g. synthetic scatter tests): promote
            // already-received uniform slots once without disturbing the wire fast path.
            a.nonUniform = true;
            a.fragments.resize(a.fragmentCount);
            for (uint16_t i = 0; i < a.fragmentCount; ++i) {
                if (!a.present[i]) continue;
                if (i + 1 == a.fragmentCount && !a.tailScratch.empty()) {
                    a.fragments[i] = std::move(a.tailScratch);
                } else {
                    const size_t iOff = size_t(i) * a.fragmentPayload;
                    const size_t iLen = (i + 1 == a.fragmentCount)
                                            ? (a.frameSize > iOff ? a.frameSize - iOff : 0)
                                            : a.fragmentPayload;
                    if (iOff + iLen <= a.buf.size()) {
                        a.fragments[i].assign(a.buf.data() + iOff, a.buf.data() + iOff + iLen);
                    }
                }
            }
            a.buf.clear();
            a.tailScratch.clear();
            a.fragments[h.fragmentIndex].assign(data, data + len);
            a.bytesReceived += len;
        } else {
            const size_t offset = size_t(h.fragmentIndex) * len;
            if (offset > a.frameSize || len > a.frameSize - offset) return;
            if (a.fragmentPayload == 0) {
                a.fragmentPayload = len;
                PlacePendingTail(a);
            }
            std::memcpy(a.buf.data() + offset, data, len);
            a.bytesReceived += len;
        }
    } else if (a.fragmentPayload != 0) {
        const size_t offset = size_t(h.fragmentIndex) * a.fragmentPayload;
        if (offset > a.frameSize || len > a.frameSize - offset) return;
        // P0-3: the tail arrived after fragmentPayload was known, and its len disagrees
        // with the geometry the frame advertised. A shorter tail would leave the end of
        // the buffer zero while still counting as received (a completed frame with a
        // zeroed tail); a longer one cannot fit. Drop the geometry for this frame.
        const size_t tailExpected = a.frameSize - offset;
        if (len != tailExpected) {
            a.tailGeometryAbandoned = true;
            m_stats.packetsDropped++;
            return;
        }
        std::memcpy(a.buf.data() + offset, data, len);
        a.bytesReceived += len;
    } else {
        if (len > a.frameSize) return;
        a.tailScratch.assign(data, data + len);
        a.bytesReceived += len;
    }
    if (!a.dataMetaKnown) {
        a.codec = VideoCodec(h.codec);
        a.flags = h.frameFlags;
        a.dataMetaKnown = true;
    }
    m_stats.fragmentsReceived++;
    m_stats.bytesReceived += size;
    a.present[h.fragmentIndex] = true;
    a.received++;
    rollback.armed = false;  // the fragment is in; the assembly now holds real state
    if (a.fecGroupSize) TryRecover(h.frameIndex, a, uint16_t(h.fragmentIndex / a.fecGroupSize));
    TryComplete(it, lock);
}

void VideoReassembler::HandleParity(const uint8_t* payload, size_t size) {
    if (!payload) return;                            // P2-3: null payload is a no-op
    if (size <= sizeof(VideoParityHeader)) return;  // A45 §1.4: need at least 1 parity byte
    VideoParityHeader h;
    std::memcpy(&h, payload, sizeof(h));
    // A45 §1.4: reject malformed parity at the gate. Otherwise fragmentCount=0 or a
    // groupIndex past the frame leaves a zombie pending entry until timeout, and an
    // arbitrary groupIndex grows a.parity without bound.
    if (h.fragmentCount == 0 || h.fecGroupSize < 2) return;
    if (size_t(h.groupIndex) * h.fecGroupSize >= h.fragmentCount) return;
    // P2-2: a single-member tail group carries no parity on the wire (SendFrame only
    // emits parity when groupMembers > 1). Reject it here so its short tail-length
    // body cannot shrink/pollute fragmentPayload or lastFragmentSize.
    const size_t groupFirst = size_t(h.groupIndex) * h.fecGroupSize;
    const size_t groupLast = std::min<size_t>(groupFirst + h.fecGroupSize, h.fragmentCount);
    if (groupLast <= groupFirst + 1) return;
    const size_t parityPayload = size - sizeof(h);
    if (h.fragmentCount > kMaxFragmentsPerFrame || h.streamId >= kMaxStreams || h.frameSize == 0 ||
        h.lastFragmentSize == 0 || h.lastFragmentSize > kMaxVideoFragmentPayloadLan ||
        parityPayload > kMaxVideoFragmentPayloadLan ||
        uint64_t(h.frameSize) > uint64_t(h.fragmentCount) * uint64_t(kMaxVideoFragmentPayloadLan) ||
        uint64_t(h.fragmentCount - 1) * uint64_t(parityPayload) + uint64_t(h.lastFragmentSize) != uint64_t(h.frameSize)) {
        std::lock_guard lock(m_mutex);
        m_stats.packetsDropped++;
        return;
    }

    std::unique_lock lock(m_mutex);
    const uint32_t lastComplete = m_lastComplete.load(std::memory_order_acquire);
    if (m_hasComplete && !FrameNewer(h.frameIndex, lastComplete)) return;
    auto it = FindOrCreateAssembly(h.frameIndex);
    auto& a = it->second;
    if (a.fragmentCount == 0) {
        a.streamId = h.streamId;
        a.fragmentCount = h.fragmentCount;
        a.fecGroupSize = h.fecGroupSize;
        a.frameSize = h.frameSize;
        a.lastFragmentSize = h.lastFragmentSize;
        a.buf.resize(h.frameSize);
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
    // P2-2: a parity packet must not enlarge fragmentPayload; a mismatched body length is rejected.
    if (a.fragmentPayload != 0 && parityPayload != a.fragmentPayload) return;
    if (a.fragmentPayload == 0) {
        a.fragmentPayload = parityPayload;
        PlacePendingTail(a);
    }
    if (a.parity.find(h.groupIndex) != a.parity.end()) return;
    a.parity[h.groupIndex].assign(payload + sizeof(h), payload + size);
    TryRecover(h.frameIndex, a, h.groupIndex);
    TryComplete(it, lock);
}

void VideoReassembler::TryRecover(uint32_t frameIndex, Assembly& a, uint16_t group) {
    if (a.nonUniform || a.tailGeometryAbandoned) return;
    auto it = a.parity.find(group);
    if (it == a.parity.end() || !a.fecGroupSize || a.fragmentPayload == 0) return;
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
    const size_t missOff = size_t(missing) * a.fragmentPayload;
    if (size_t(missing) + 1 == a.fragmentCount) {
        // A45 §1.4: guard the unsigned subtraction (a lying frameSize or an inflated
        // fragmentPayload used to wrap len to ~SIZE_MAX) and cross-check the tail
        // length against lastFragmentSize - sent in every parity header, unused until now.
        if (a.frameSize <= missOff) return;
        len = a.frameSize - missOff;
        if (a.lastFragmentSize != 0 && len != size_t(a.lastFragmentSize)) return;
    }
    if (missOff > a.buf.size() || len > a.buf.size() - missOff) return;
    // P2-2: a short parity buffer must not silently produce a truncated recovered fragment.
    if (it->second.size() < len) return;
    std::vector<uint8_t> rec = std::move(it->second);
    a.parity.erase(it);
    for (size_t i = first; i < last; i++) {
        if (int(i) == missing) continue;
        if (i + 1 == a.fragmentCount && !a.tailScratch.empty()) {
            const size_t n = std::min(a.tailScratch.size(), rec.size());
            XorInto(rec.data(), a.tailScratch.data(), n);
        } else {
            const size_t iOff = i * a.fragmentPayload;
            if (iOff > a.buf.size()) return;
            const size_t avail = a.buf.size() - iOff;
            const size_t iLen = (i + 1 == a.fragmentCount) ? avail : std::min(a.fragmentPayload, avail);
            const size_t n = std::min(iLen, rec.size());
            XorInto(rec.data(), a.buf.data() + iOff, n);
        }
    }
    std::memcpy(a.buf.data() + missOff, rec.data(), len);
    a.bytesReceived += len;
    a.present[missing] = true;
    a.received++;
    m_stats.fragmentsRecovered++;
    (void)frameIndex;
}

void VideoReassembler::TryComplete(std::map<uint32_t, Assembly>::iterator it, std::unique_lock<std::mutex>& lock) {
    if (it == m_pending.end()) return;
    const uint32_t frameIndex = it->first;
    auto& a = it->second;
    if (a.received != a.fragmentCount || a.fragmentCount == 0) return;
    // Codec/flags are only known from data fragments; a frame fully rebuilt from parity
    // alone (single fragment groups never have parity) can't happen, so this is safe.
    ReceivedFrame out;
    out.streamId = a.streamId;
    out.codec = a.codec;
    out.flags = a.flags;
    out.frameIndex = frameIndex;
    if (a.nonUniform) {
        size_t totalBytes = 0;
        for (const auto& f : a.fragments) totalBytes += f.size();
        if (a.geometryInvalid || a.tailGeometryAbandoned || totalBytes < 2 || totalBytes != a.frameSize) {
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
        out.metadata.resize(metaSize);
        out.bitstream.resize(totalBytes - 2u - metaSize);
        size_t skip = 2, metaOff = 0, bitOff = 0;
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
    } else {
        if (a.geometryInvalid || a.tailGeometryAbandoned || a.frameSize < 2 || a.bytesReceived != a.frameSize ||
            a.buf.size() != a.frameSize) {
            MarkLost(frameIndex, a.fragmentCount, a.received);
            m_pending.erase(it);
            return;
        }
        uint16_t metaSize = 0;
        std::memcpy(&metaSize, a.buf.data(), 2);
        if (2u + metaSize > a.frameSize) {
            MarkLost(frameIndex, a.fragmentCount, a.received);
            m_pending.erase(it);
            return;
        }
        out.metadata.assign(a.buf.data() + 2, a.buf.data() + 2 + metaSize);
        out.bitstream.assign(a.buf.data() + 2 + metaSize, a.buf.data() + a.frameSize);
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
    const uint32_t prevComplete = m_lastComplete.load(std::memory_order_acquire);
    if (m_hasComplete && FrameNewer(frameIndex, prevComplete)) {
        const uint32_t gap = frameIndex - prevComplete;
        if (gap > 1) {
            uint32_t lo = prevComplete + 1;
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
        // P0-1: `int32_t(a.index - b.index) < 0` is not a strict weak ordering once the
        // indices span the 32-bit half-space (std::sort UB). Every stale frame is behind
        // frameIndex, so sort by wrap-aware distance to the anchor: farthest = oldest first.
        std::sort(stale.begin(), stale.end(), [frameIndex](const StalePending& a, const StalePending& b) {
            return uint32_t(frameIndex - a.index) > uint32_t(frameIndex - b.index);
        });
    }
    for (const auto& s : stale) MarkLost(s.index, s.fragmentCount, s.received);
    m_pending.erase(it);
    m_lastComplete.store(frameIndex, std::memory_order_release);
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

std::map<uint32_t, VideoReassembler::Assembly>::iterator VideoReassembler::FindOrCreateAssembly(uint32_t frameIndex,
                                                                                                 bool* created) {
    if (created) *created = false;
    auto it = m_pending.lower_bound(frameIndex);
    if (it != m_pending.end() && it->first == frameIndex) return it;
    if (m_pending.size() >= kMaxPendingFrames) {
        // Evict the oldest pending frame (smallest frameIndex, wrap-aware via FrameNewer) to bound memory.
        auto oldest = m_pending.end();
        for (auto p = m_pending.begin(); p != m_pending.end(); ++p) {
            if (oldest == m_pending.end() || FrameNewer(oldest->first, p->first)) {
                oldest = p;
            }
        }
        if (oldest != m_pending.end()) {
            MarkLost(oldest->first, oldest->second.fragmentCount, oldest->second.received);
            m_pending.erase(oldest);
            it = m_pending.lower_bound(frameIndex);
        }
    }
    if (created) *created = true;
    return m_pending.emplace_hint(it, frameIndex, Assembly{});
}

void VideoReassembler::PlacePendingTail(Assembly& a) {
    if (a.tailScratch.empty() || a.fragmentPayload == 0) return;
    const size_t tailOffset = (size_t(a.fragmentCount) - 1) * a.fragmentPayload;
    if (tailOffset <= a.frameSize && a.tailScratch.size() <= a.frameSize - tailOffset) {
        std::memcpy(a.buf.data() + tailOffset, a.tailScratch.data(), a.tailScratch.size());
    } else {
        a.geometryInvalid = true;
        // P0-3: the tail will never be placed; remember it so no later non-uniform
        // promotion can copy the zeroed tail bytes, and the completion check refuses it.
        a.tailGeometryAbandoned = true;
    }
    a.tailScratch.clear();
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
        // P0-1: strict weak ordering via wrap-aware distance to a fixed anchor. The
        // anchor is the newest frame already counted (so every expired frame is at most
        // half-space behind it), else the complete watermark, else 0.
        const uint32_t anchor = m_hasCountedFrame
                                    ? m_lastCountedFrame
                                    : (m_hasComplete ? m_lastComplete.load(std::memory_order_relaxed) : 0u);
        std::sort(expired.begin(), expired.end(), [anchor](const ExpiredPending& a, const ExpiredPending& b) {
            return uint32_t(a.index - anchor) < uint32_t(b.index - anchor);
        });
    }
    for (const auto& e : expired) MarkLost(e.index, e.fragmentCount, e.received);
    const bool lost = m_lostSinceExpire;
    m_lostSinceExpire = false;
    m_hasPendingLoss.store(false, std::memory_order_release);
    return lost;
}

}  // namespace rc
