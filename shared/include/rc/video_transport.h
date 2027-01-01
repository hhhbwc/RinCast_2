// Splits encoded video frames into datagrams (with optional XOR parity FEC)
// and reassembles them on the other side.
//
// A "frame payload" is [uint16 metadataSize][metadata bytes][bitstream]. The
// metadata is VrFrameMetadata for the VR stream and DesktopFrameMetadata for
// monitor streams.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "rc/connection.h"
#include "rc/protocol.h"

namespace rc {

// Single shared per-frame fragment ceiling enforced by both VideoPacketizer::SendFrame
// and VideoReassembler::HandleFragment/HandleParity. Kept at 2048 (rather than raising
// to 0xFFFF) to preserve wire compatibility with deployed protocol v3 receivers and
// keep A45 per-pending-frame fragment table allocations bounded.
inline constexpr uint16_t kMaxFragmentsPerFrame = 2048;
static_assert(kMaxFragmentsPerFrame < 0xFFFF);

// T-59: single source of truth for FEC grouping, parity count, and frame wire-byte
// billing shared by VideoPacketizer::SendFrame, rcs::FrameWireBytes, and offline tests.
inline uint8_t VideoFecGroupSize(int fecPercent) {
    return fecPercent > 0 ? uint8_t(std::clamp(100 / fecPercent, 2, 64)) : uint8_t(0);
}

inline size_t VideoParityFragmentCount(size_t count, size_t group) {
    if (group < 2 || count < 2) return 0;
    return count / group + (count % group > 1 ? size_t(1) : size_t(0));
}

inline size_t VideoFrameWireBytesFromCounts(size_t fragPayload, size_t totalPayload, size_t count, size_t nParity) {
    if (fragPayload == 0 || totalPayload == 0 || count == 0) return 0;
    return totalPayload + count * sizeof(VideoFragmentHeader) +
           nParity * (sizeof(VideoParityHeader) + fragPayload);
}

// P0-2: the ceiling on `totalPayload + fragPayload - 1` would wrap for totalPayload near
// SIZE_MAX and yield count == 0 (bypassing the fragment-limit check downstream). Divide
// instead of adding: quotient plus a remainder term can never overflow.
inline size_t VideoFragmentCountFor(size_t fragPayload, size_t totalPayload) {
    if (fragPayload == 0) return size_t(~0);
    return totalPayload / fragPayload + (totalPayload % fragPayload != 0 ? size_t(1) : size_t(0));
}

inline size_t VideoFrameWireBytes(size_t fragPayload, size_t totalPayload, int fecPercent) {
    if (fragPayload == 0 || totalPayload == 0) return 0;
    // Round 15 P2: `perParity` below is sizeof(VideoParityHeader) + fragPayload, which wraps
    // to 0 once fragPayload > SIZE_MAX - 16, and the `nParity > (SIZE_MAX - dataWire) /
    // perParity` guard performs that division unconditionally - even when nParity == 0
    // (count == 1), so the wrap is a SIGFPE and not a harmless zero.
    //
    // Reachability: no current caller can pass such a fragPayload. Every call site derives it
    // from Connection::MaxPayload(), which is bounded by kMaxDatagram (see
    // pc/streamer/src/stream/video_sender.h:61 and VideoPacketizer::SendFrame, which also
    // rejects maxPayload <= max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader)) up
    // front); the remaining callers are test constants. So the guard is defence in depth, not
    // a live-bug fix - but this function's contract is already "return 0 to reject", and the
    // alternative (proving the bound at every future call site) is not enforceable here.
    //
    // No wire impact: VideoFrameWireBytes is a pure size/billing computation. It is not a wire
    // type, is not memcpy'd into a datagram, and takes no part in protocol v3 serialisation.
    if (fragPayload > size_t(~0) - sizeof(VideoParityHeader)) return 0;
    const size_t count = VideoFragmentCountFor(fragPayload, totalPayload);
    if (count == 0 || count > size_t(~0) / sizeof(VideoParityHeader)) return 0;
    const size_t group = VideoFecGroupSize(fecPercent);
    const size_t nParity = VideoParityFragmentCount(count, group);
    // A count that large cannot be a real frame; the per-splitter max-fragment gate is
    // kMaxFragmentsPerFrame and reports the rejection at the send site.
    if (count > kMaxFragmentsPerFrame || nParity > kMaxFragmentsPerFrame) return 0;
    const size_t perData = sizeof(VideoFragmentHeader);
    if (count > (size_t(~0) - totalPayload) / perData) return 0;
    const size_t dataWire = totalPayload + count * perData;
    const size_t perParity = sizeof(VideoParityHeader) + fragPayload;
    if (nParity > (size_t(~0) - dataWire) / perParity) return 0;
    return dataWire + nParity * perParity;
}

class VideoPacketizer {
   public:
    explicit VideoPacketizer(Connection* connection);
    ~VideoPacketizer();

    VideoPacketizer(const VideoPacketizer&) = delete;
    VideoPacketizer& operator=(const VideoPacketizer&) = delete;

    // fecPercent: 0 disables FEC; otherwise one parity packet per
    // round(100 / fecPercent) data fragments (clamped to [2, 64]).
    // A45: atomic store - SendFrame takes a single relaxed snapshot before doing
    // 100 / fecPct, so a concurrent SetFecPercent(0) can never turn the divide
    // into a SIGFPE (and the old plain int was a C++ data race).
    void SetFecPercent(int fecPercent) { m_fecPercent.store(fecPercent, std::memory_order_relaxed); }
    // How a frame with several FEC groups is put on the wire. On (the default): datagrams are
    // dealt across the groups, so datagrams adjacent on the wire never share one; see
    // SendFrame. Off: data fragments in index order, each group's parity right behind it.
    void SetFecInterleave(bool on) { m_fecInterleave.store(on, std::memory_order_relaxed); }
    // Two roles. Legacy clock (frame budget 0): spreads the datagrams at this rate
    // instead of sending them in one burst, which shallow queues (Wi-Fi, the internet)
    // drop. Token-bucket burst mode (frame budget > 0): the AVERAGE ceiling the mode
    // keeps - each frame bills its wire bytes at this rate, and the next frame may not
    // start before the billing elapses. Blocks the caller. 0 = no pacing.
    void SetPacingKbps(uint32_t kbps) { m_pacingKbps.store(kbps, std::memory_order_relaxed); }
    // Frame-granularity token bucket (A10), nanoseconds. When armed (> 0), small frames
    // (<= 64 datagrams) leave back-to-back while larger frames are micro-spread across a
    // bounded fraction of their wire time; the pacing budget is kept BETWEEN frames: the
    // next frame's first datagram may not leave before this frame's start + its wire bytes
    // at the pacing rate. The value is the burst window the frame's own send is judged against (see BudgetOverruns). 0 = off (the legacy
    // continuous clock: fragments spread at the pacing rate). The remote path and the
    // desktop stream never arm it.
    void SetPacingFrameBudgetNs(int64_t budgetNs) { m_frameBudgetNs.store(budgetNs, std::memory_order_relaxed); }
    // Frames whose burst window exceeded their budget + ~1 ms of timer error: the
    // socket or the path backed the burst up (the token-bucket wait itself doesn't count).
    uint32_t BudgetOverruns() const { return m_budgetOverruns.load(std::memory_order_relaxed); }

    // A79 phase M (stale-flush attribution, reading only): the send-side pacing backlog,
    // max(m_nextSendNs - now, 0). m_nextSendNs is a plain send-thread-only int64_t (the
    // discipline note below), so reading it from the stats thread would be a data race;
    // SendFrame stores each burst anchor; ResetPacingDebtNs and leaving burst mode
    // publish the reset clock as well. The getter decays that snapshot against NowNs().
    // 0 = the billing has elapsed, no burst-mode frame anchored the clock yet, or the
    // stream runs the legacy clock (which the card leaves unsnapshotted). No new
    // synchronisation: a relaxed load of a single-writer snapshot.
    int64_t SendBacklogNs() const;

    // The wait the LAST burst-mode frame actually incurred at the frame boundary: the
    // previous frame's billing still outstanding when this frame arrived, measured once
    // per frame in SendFrame just before the token-bucket wait. Sticky, so every reader
    // sees the same number whatever phase it samples at. SendBacklogNs() cannot do that:
    // it decays against the caller's clock, so the same session read 8.5 ms (p50) from
    // inside Send(), where the value is just the frame's own wire time minus its burst
    // duration, and 0.0 ms (p50) from the 1 s diag tick - a restatement of frame size and
    // a mostly-zero reading, neither of which says whether the sender was saturated.
    // 0 = the bucket had drained before the frame arrived (the sender had headroom), the
    // debt was forgiven by ResetPacingDebtNs, or the stream does not run burst mode.
    int64_t LastBoundaryDebtNs() const { return m_lastBoundaryDebtNs.load(std::memory_order_relaxed); }

    // A26 (stale-frame flush, rc/stale_flush.h): re-baselines the pacing clock to
    // `nowNs`, wiping whatever the backlog billed (card §1.3: the debt is forgiven
    // so the next frame may start at once). Send-thread only - SendFrame owns this
    // clock on that thread, and the flush runs on the same thread between two
    // SendFrame calls, so no lock is needed (the same discipline as the setters
    // above). In the legacy modes the clock holds at most kPaceMaxDebtNs, so the
    // reset is a harmless re-baseline; in burst mode it is what turns the flush
    // into an instant recovery.
    // SendFrame publishes each burst anchor; debt resets and mode switches publish the
    // re-baselined clock too, so diagnostics cannot retain an already-forgiven backlog.
    void ResetPacingDebtNs(int64_t nowNs) {
        m_nextSendNs = nowNs;
        m_nextSendNsPublished.store(nowNs, std::memory_order_relaxed);
    }

    // Sends one frame. Returns number of datagrams sent. May return early (count <
    // expected) once RequestStop() was called. When outWireBytes is non-null, writes
    // the frame's billed wire bytes computed under the same FEC snapshot (0 on early reject).
    size_t SendFrame(uint8_t streamId, VideoCodec codec, uint8_t frameFlags, uint32_t frameIndex,
                     const void* metadata, uint16_t metadataSize, const uint8_t* bitstream, size_t bitstreamSize,
                     size_t* outWireBytes = nullptr);

    // Makes a SendFrame waiting in the pacer return at once (used by shutdown).
    void RequestStop();

    // Datagrams the socket refused (a full send buffer after SO_SNDTIMEO). They never
    // reach the path, so the headset counts them as loss while the sender's own stats and
    // the congestion guard see nothing - the one loss source neither can explain.
    uint32_t SendFailures() const { return m_sendFailures.load(std::memory_order_relaxed); }

    // True when the last SendFrame put at least one datagram on the wire and then
    // stopped before the frame was complete. That frame index must not be reused:
    // the headset may still be assembling the fragments that already arrived.
    bool LastSendWasPartial() const { return m_lastPartialSend; }

    // A45 test-only observability (read-only; no wire-format or behaviour change).
    // The transport-robustness fixes bound internal pacing/loss state; these getters
    // let the core tests assert those bounds deterministically instead of guessing
    // from wall-clock timing. SendFrame owns this clock on the send thread, so the
    // plain reads match the existing setters' single-writer discipline.
    int64_t NextSendNsForTest() const { return m_nextSendNs; }
    uint64_t LastBilledWireBytesForTest() const { return m_lastBilledWireBytes; }
    uint32_t ModeSwitchResetsForTest() const { return m_modeSwitchResets; }
    // Intra-frame micro-spread the last burst-mode frame used (0 = unspaced or not burst).
    // Wall-clock sampling of a 1.5-4.5 ms window is too noisy for a gate to rely on, so the
    // tests assert the value the scheduler actually computed.
    int64_t LastBurstSpreadNsForTest() const { return m_lastBurstSpreadNs; }

   private:
    // Waits until dueNs; false means a stop was requested: wrap up at once. precise=true
    // would place fragments at sub-ms intervals instead of the legacy 0.2 ms batch;
    // every current caller waits with precise=false (the frame budget mode no longer
    // shapes inside a frame).
    bool WaitDue(int64_t dueNs, bool precise);

    Connection* m_connection;
    std::atomic<int> m_fecPercent{5};
    std::atomic<uint32_t> m_pacingKbps{0};
    std::atomic<int64_t> m_frameBudgetNs{0};
    std::atomic<uint32_t> m_budgetOverruns{0};
    // Two clocks, one per mode. Legacy clock (frame budget 0): the earliest moment the
    // next PACKET may leave, accumulating across frames; idle over 50 ms resets it to
    // now (a hiccup would otherwise repay its debt as one burst). Token-bucket burst
    // mode: the earliest moment the next FRAME may START - the running frame's billing
    // at the average ceiling. Stored as void* to keep windows.h out of this header.
    int64_t m_nextSendNs = 0;
    // A79 phase M: relaxed snapshot of m_nextSendNs, stored at the burst-mode anchor
    // point in SendFrame (the only write point) so SendBacklogNs() can be read from
    // the stats/diag threads without a race and without any lock.
    std::atomic<int64_t> m_nextSendNsPublished{0};
    // Sticky per-frame boundary debt (see LastBoundaryDebtNs). Single writer: SendFrame,
    // on the send thread, at the same anchor point that publishes the clock above.
    std::atomic<int64_t> m_lastBoundaryDebtNs{0};
    // A45 §1.7: wire bytes billed into m_nextSendNs by the last burst-mode frame
    // (test observability) and the mode-switch bookkeeping that re-baselines the
    // clock when leaving burst mode, so a future-dated start cannot stall the next frame.
    uint64_t m_lastBilledWireBytes = 0;
    int64_t m_lastBurstSpreadNs = 0;
    uint32_t m_modeSwitchResets = 0;
    bool m_wasBurstMode = false;
    std::atomic<bool> m_stopRequested{false};
    // Timer and stop event for WaitDue. Stored as void* to keep windows.h out
    void* m_paceTimer = nullptr;
    void* m_stopEvent = nullptr;
    std::vector<uint8_t> m_frame;
    // One XOR accumulator per FEC group of the frame being sent (none while FEC is off).
    std::vector<std::vector<uint8_t>> m_groupParity;
    std::atomic<bool> m_fecInterleave{true};
    std::atomic<uint32_t> m_sendFailures{0};
    int64_t m_lastSendFailLogNs = 0;
    bool m_lastPartialSend = false;
};

struct ReceivedFrame {
    uint8_t streamId;
    VideoCodec codec;
    uint8_t flags;
    uint32_t frameIndex;
    std::vector<uint8_t> metadata;
    std::vector<uint8_t> bitstream;
    int64_t firstFragmentNs;
    int64_t completeNs;
};

struct ReassemblyStats {
    uint32_t fragmentsReceived = 0;
    uint32_t fragmentsRecovered = 0;
    uint32_t fragmentsLost = 0;
    uint32_t framesComplete = 0;
    uint32_t framesLost = 0;
    // A45 §1.5: packets rejected at the entry gate (oversize fragment count /
    // pending table full). A fixed-vector proof that the OOM guards actually fire.
    uint32_t packetsDropped = 0;
    uint64_t bytesReceived = 0;
    double spreadMsSum = 0;
};

class VideoReassembler {
   public:
    using FrameHandler = std::function<void(ReceivedFrame&& frame)>;

    explicit VideoReassembler(FrameHandler handler) : m_handler(std::move(handler)) {}

    void HandleFragment(const uint8_t* payload, size_t size);
    void HandleParity(const uint8_t* payload, size_t size);

    // Drops frames that have been pending for too long. Returns true if a frame
    // was lost since the last call (=> caller should request a keyframe).
    bool Expire(int64_t nowNs, int64_t timeoutNs);

    // Lock-free read-only indicator that a frame loss (gap, eviction, or malformed drop)
    // has occurred since the last Expire()/Reset() and has not yet been consumed.
    bool HasPendingLoss() const { return m_hasPendingLoss.load(std::memory_order_acquire); }

    // Returns and resets the accumulated statistics.
    ReassemblyStats TakeStats();
    uint32_t LastCompleteFrame() const { return m_lastComplete.load(std::memory_order_acquire); }
    void Reset();

   private:
    struct Assembly {
        uint8_t streamId = 0;
        VideoCodec codec = VideoCodec::HEVC;
        uint8_t flags = 0;
        // codec/flags are only populated by the first data fragment; a parity-first
        // assembly leaves this false until a data fragment arrives.
        bool dataMetaKnown = false;
        uint16_t fragmentCount = 0;
        uint8_t fecGroupSize = 0;
        uint32_t frameSize = 0;
        // A45 §1.4: VideoParityHeader.lastFragmentSize (sent by the packetizer but
        // previously ignored on receive) - used to reject tail-length underflow.
        uint16_t lastFragmentSize = 0;
        size_t fragmentPayload = 0;  // bytes per full fragment
        size_t bytesReceived = 0;
        bool geometryInvalid = false;
        // P0-3: when the tail's len conflicts with the computed tail offset, the pending
        // tail was cleared but present[last] stayed set and the buffer tail is zero. The
        // frame can never complete from these bytes, so TryComplete drops it explicitly.
        bool tailGeometryAbandoned = false;
        bool nonUniform = false;           // fallback only if non-last fragments differ in size
        std::vector<uint8_t> buf;          // single contiguous frame buffer allocated once per frame
        std::vector<uint8_t> tailScratch;  // holds last fragment if it arrives before fragmentPayload is known
        std::vector<std::vector<uint8_t>> fragments;  // unused on the uniform wire fast path
        std::vector<bool> present;
        std::map<uint16_t, std::vector<uint8_t>> parity;  // groupIndex -> xor data
        uint16_t received = 0;
        int64_t firstNs = 0;
    };

    void TryRecover(uint32_t frameIndex, Assembly& a, uint16_t group);
    // A45 §1.1: the caller's unique_lock is passed in so the handler call unlocks /
    // relocks THROUGH the lock object. A null or throwing handler can no longer skip
    // the relock and leave the outer unique_lock to double-unlock on destruction (UB).
    void TryComplete(std::map<uint32_t, Assembly>::iterator it, std::unique_lock<std::mutex>& lock);
    // A45 §1.6: a single loss watermark - every frameIndex is counted lost at most
    // once, whether it was dropped by Expire, evicted by TryComplete, or seen as a gap.
    void MarkLost(uint32_t frameIndex, uint16_t fragmentCount = 0, uint16_t received = 0);
    // Single lower_bound lookup + oldest-frame eviction when full (caller holds m_mutex).
    // `created` (optional) reports whether a new entry was emplaced, so a caller whose
    // fragment is then rejected can roll the empty entry back (P1-3).
    std::map<uint32_t, Assembly>::iterator FindOrCreateAssembly(uint32_t frameIndex, bool* created = nullptr);
    static void PlacePendingTail(Assembly& a);

    FrameHandler m_handler;
    std::map<uint32_t, Assembly> m_pending;
    std::atomic<uint32_t> m_lastComplete{0};
    bool m_hasComplete = false;
    uint32_t m_lastCountedFrame = 0;
    bool m_hasCountedFrame = false;
    bool m_lostSinceExpire = false;
    std::atomic<bool> m_hasPendingLoss{false};
    ReassemblyStats m_stats;
    std::mutex m_mutex;
};

}  // namespace rc
