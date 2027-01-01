// ROUND32 H1 (review C-1): the pure decision behind "the decoder is configured, fed, and still
// shows nothing". Kept out of the .cpp so the offline tests (tools/headset-tests) can drive every
// branch without MediaCodec: the deadlines and the verdict are arithmetic on counters.
//
// What this replaces: the stall check used to live only in the AMEDIACODEC_INFO_TRY_AGAIN_LATER
// branch of OutputLoop(), so a decoder that keeps returning OUTPUT_FORMAT_CHANGED (or
// OUTPUT_BUFFERS_CHANGED) - or one that emits buffers whose size is 0 forever - never got
// evaluated, and OutputLoop() ran beside a black screen indefinitely.
#pragma once

#include <algorithm>
#include <cstdint>

namespace rv {

// A configured decoder that has been fed and produced no picture at all. 3 s: long enough for a
// slow component to spin up (a cold AV1 instance on a Quest 3 was measured around 1 s for the
// first picture), short enough that the codec/10-bit/bitrate downgrade chain in
// App::RecoverFailedDecoders() still beats the user giving up on a black headset.
inline constexpr int64_t kDecoderFirstPictureNs = 3'000'000'000LL;
// Pictures were coming out and stopped while frames are still queued (the old hard-coded 2 s).
inline constexpr int64_t kDecoderNoProgressNs = 2'000'000'000LL;
// Pictures come out of MediaCodec but none can be taken out of the AImageReader while the GL
// thread is polling: the hand-over path is broken (a component that ignores render=true, a
// reader whose surface was taken away). Pictures dropped by the stale-depth eviction never reach
// the reader either and produce the same black screen, so no hand-over counter is required here.
// Same 3 s as the first picture: it is the same symptom.
inline constexpr int64_t kDecoderUnreadableNs = 3'000'000'000LL;

enum class DecoderStall : uint8_t {
    None = 0,
    NoFirstPicture,  // fed, configured, zero pictures out      -> the format/size/profile was refused
    NoProgress,      // pictures were flowing, they stopped     -> the component wedged
    NotReadable,     // pictures out, none ever reachable in the reader -> the hand-over is dead
};

struct DecoderStallState {
    int64_t nowNs = 0;
    int64_t configuredNs = 0;    // Configure() succeeded; 0 until then
    int64_t fedNs = 0;           // last queueInputBuffer that succeeded; 0 = never fed
    int64_t queuedSinceNs = 0;   // oldest queued picture still waiting for output; 0 = nothing in
    int64_t lastProgressNs = 0;  // last dequeueOutputBuffer that carried a picture (size != 0)
    uint32_t pictures = 0;       // outputs that carried a picture (size != 0)
    uint32_t polled = 0;         // Latch() calls (the consumer is asking)
    uint32_t readable = 0;       // Latch() calls that actually got an image
    int64_t firstPictureNs = 0;  // first output that carried a picture (size != 0); 0 = unset
    int64_t lastReadableNs = 0;  // last Latch() call that actually got an image; 0 = none/unset
    int64_t firstFedNs = 0;      // first queueInputBuffer that succeeded; 0 = fallback to fedNs
    int64_t firstPollNs = 0;     // first Latch() call (the consumer started asking); 0 = unset
    int64_t unreadableSinceNs = 0;  // first picture out of the codec after the last readable one; 0 = none
};

// A pause in the codec's output longer than this restarts the NotReadable clock on the next picture:
// pictures before an idle gap say nothing about a hand-over that broke after it.
inline constexpr int64_t kDecoderOutputGapNs = 3'000'000'000LL;

struct DecoderStallVerdict {
    DecoderStall stall = DecoderStall::None;
    int64_t elapsedNs = 0;  // how long the condition has held, for the log line
};

// English only: this string goes into Fail() and lands in the user-visible log dump.
inline const char* DecoderStallReason(DecoderStall s) {
    switch (s) {
        case DecoderStall::NoFirstPicture: return "decoder produced no picture after configure";
        case DecoderStall::NoProgress: return "decoder stalled (no output frames for 2s)";
        case DecoderStall::NotReadable: return "decoded pictures never reached the image reader";
        case DecoderStall::None: break;
    }
    return "";
}

inline DecoderStallVerdict DecideDecoderStall(const DecoderStallState& s) {
    if (s.configuredNs <= 0 || s.nowNs <= 0) return {};
    // Never fed at all: whoever owns the stream is slow or idle, the decoder is innocent. This is
    // also what keeps an idle connection (no frames for a while) from being rebuilt on a timer.
    if (s.fedNs <= 0) return {};

    if (s.pictures == 0) {
        // Timed from the later of configure and the first picture in, so a component that took a
        // while to spin up is not blamed for the setup time, and one that was fed at once is.
        const int64_t fedBase = s.firstFedNs > 0 ? s.firstFedNs : s.fedNs;
        const int64_t from = std::max(s.configuredNs, s.queuedSinceNs > 0 ? s.queuedSinceNs : fedBase);
        if (s.nowNs - from >= kDecoderFirstPictureNs) {
            return {DecoderStall::NoFirstPicture, s.nowNs - from};
        }
        return {};
    }
    // A picture is outstanding and the component stopped answering within its old 2 s window.
    if (s.queuedSinceNs > 0 && s.lastProgressNs > 0) {
        const int64_t from = std::max(s.queuedSinceNs, s.lastProgressNs);
        if (s.nowNs - from >= kDecoderNoProgressNs) return {DecoderStall::NoProgress, s.nowNs - from};
    }
    // Pictures come out of MediaCodec, the consumer asks for them, and the reader has never handed
    // one over (or stopped handing them over): the hand-over path is dead (a component ignoring
    // render=true, a surface taken away, or a stale-depth eviction that eats everything). Judged
    // only while somebody is polling, so a stream nobody draws is never killed for it, and only
    // while frames are still arriving, so a paused stream is not either.
    if (s.polled > 0 && s.nowNs >= s.fedNs && s.nowNs - s.fedNs <= kDecoderUnreadableNs) {
        if (s.readable == 0) {
            // Timed from the moment the consumer started asking as well, so the first Latch()
            // after a long non-polling stretch is not blamed for pictures that came out before it.
            if (s.firstPollNs > 0) {
                const int64_t from = std::max({s.configuredNs, s.firstPictureNs, s.firstPollNs});
                if (s.nowNs - from >= kDecoderUnreadableNs) {
                    return {DecoderStall::NotReadable, s.nowNs - from};
                }
            }
        } else if (s.lastReadableNs > 0 && s.unreadableSinceNs > 0 && s.lastProgressNs > 0 &&
                   s.nowNs >= s.lastProgressNs && s.nowNs - s.lastProgressNs <= kDecoderUnreadableNs) {
            // Timed from the first picture the codec produced after the last one the reader
            // accepted, and only while the codec is still producing pictures: anchoring on
            // lastReadableNs alone fired on the first frame after an idle gap (a static desktop or
            // a pause longer than 3 s) before the new frame had even been decoded. The
            // lastProgressNs guard keeps a stale anchor from firing in the gap before that first
            // new output arrives.
            const int64_t since = std::max({s.lastReadableNs, s.configuredNs, s.firstPictureNs, s.unreadableSinceNs});
            if (s.nowNs - since >= kDecoderUnreadableNs) {
                return {DecoderStall::NotReadable, s.nowNs - since};
            }
        }
    }
    return {};
}

}  // namespace rv
