// What both decoders share (MediaCodec on Android, V4L2 on Linux): the chain of frames handed
// to the hardware, the statistics and the log.
#include "video_decoder.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "decoder_watchdog_resume.h"
#include "rc/platform.h"

namespace rv {

bool IsValidDecodedCrop(uint32_t width, uint32_t height, int32_t left, int32_t top, int32_t right,
                        int32_t bottom) {
    return width > 0 && height > 0 && left >= 0 && top >= 0 && right > left && bottom > top &&
           uint32_t(right) <= width && uint32_t(bottom) <= height;
}

void VideoDecoder::PublishTextureGeometry(GLuint texture, int width, int height, const float crop[4]) {
    std::lock_guard lock(m_geometryMutex);
    m_texture = texture;
    m_textureWidth = width;
    m_textureHeight = height;
    std::memcpy(m_crop, crop, sizeof(m_crop));
}

void VideoDecoder::ResetTextureGeometry() {
    const float crop[4] = {0, 0, 0, 0};
    PublishTextureGeometry(0, 0, 0, crop);
}

// ROUND32 H3: Capabilities() probed at most every `minRefreshNs`. The cache exists so a reconnect or
// an OS update re-probes (the old `static const DecoderCaps` in App::HelloJson shipped the first
// probe for the lifetime of the process) while the per-frame callers (the decode-wall callout on the
// streaming page) stay cheap. Defined here, not in the Android file, because the Linux build has its
// own Capabilities() and shares these callers.
DecoderCaps VideoDecoder::CachedCapabilities(int64_t minRefreshNs) {
    static std::mutex mutex;
    static DecoderCaps cached;
    static int64_t probedNs = 0;
    const int64_t now = rc::NowNs();
    std::lock_guard lock(mutex);
    if (probedNs && now - probedNs < std::max<int64_t>(0, minRefreshNs)) return cached;
    cached = Capabilities();
    probedNs = now;
    return cached;
}

const char* VideoDecoder::CodecName(rc::VideoCodec c) {
    switch (c) {
        case rc::VideoCodec::H264: return "H.264";
        case rc::VideoCodec::HEVC: return "HEVC";
        case rc::VideoCodec::AV1: return "AV1";
    }
    return "HEVC";
}

// What can go wrong on every frame is logged at most once every 5 seconds per decoder and
// reason, with how often it happened since, so a missing picture shows up in the log without
// flooding it.
void VideoDecoder::Warn(const char* what, const char* detail) {
    const char* reason = what ? what : "";
    std::lock_guard lock(m_warnMutex);
    auto& [last, count] = m_warnSeen[reason];
    count++;
    const int64_t now = rc::NowNs();
    if (last && now - last < 5'000'000'000LL) return;
    if (detail && *detail)
        RC_LOGW("Decoder %s %dx%d: %s (%u times) %s", CodecName(m_codec), m_width, m_height, reason, count, detail);
    else
        RC_LOGW("Decoder %s %dx%d: %s (%u times)", CodecName(m_codec), m_width, m_height, reason, count);
    last = now;
    count = 0;
}

void VideoDecoder::Fail(const char* what, const char* detail) {
    Warn(what, detail);
    m_failed = true;
    m_running = false;
    m_cv.notify_all();
}

void VideoDecoder::Submit(uint32_t frameIndex, bool keyframe, bool recovery, std::vector<uint8_t>&& bitstream,
                          std::vector<uint8_t>&& metadata, int64_t receivedNs) {
    std::lock_guard lock(m_mutex);
    if (m_chain.hadKeyframe && !keyframe && int32_t(frameIndex - m_chain.lastFrameIndex) <= 0) return;  // stale duplicate / reordered
    if (bitstream.empty()) {
        Warn("empty bitstream rejected before queueing",
             rc::StrFormat("frame=%u keyframe=%d", frameIndex, int(keyframe)).c_str());
        m_queue.clear();
        m_chain.OnQueueEviction();
        m_needKeyframe = true;
        return;
    }
    const bool wasSeen = m_chain.seenKeyframe;
    const auto decision = m_chain.OnSubmit(frameIndex, keyframe, recovery);
    if (decision == DecoderChainState::SubmitDecision::RejectStale) return;
    if (recovery && m_chain.hadKeyframe && !m_chain.needFullIdr && !wasSeen &&
        decision == DecoderChainState::SubmitDecision::Accept) {
        RC_LOGI("Resuming at recovery frame %u", frameIndex);
    } else if (wasSeen && decision == DecoderChainState::SubmitDecision::NeedKeyframe) {
        RC_LOGI("Frame %u missing (got %u), waiting for a frame to resume from", m_chain.lastFrameIndex + 1,
                frameIndex);
    }
    if (decision == DecoderChainState::SubmitDecision::NeedKeyframe) {
        Warn("frame skipped while waiting for a keyframe");
        m_needKeyframe = true;
        return;
    }
    // Never build a backlog: if the decoder falls behind, drop what is queued (a full IDR
    // starts a new chain; kVideoRecovery against cleared frames is blocked by OnQueueEviction).
    if (m_queue.size() > 6) {
        m_queue.clear();
        if (!keyframe) {
            m_chain.OnQueueEviction();
            m_needKeyframe = true;
            return;
        }
    }
    // Both VR and desktop frame metadata are at least this large. The decoder does not own the
    // stream id, so report the generic protocol floor rather than guessing a stream role.
    if (metadata.size() < sizeof(rc::DesktopFrameMetadata)) {
        Warn("metadata truncated", rc::StrFormat("stage=submit frame=%u metadata=%zu minimum=%zu bitstream=%zu",
                                                 frameIndex, metadata.size(), sizeof(rc::DesktopFrameMetadata),
                                                 bitstream.size())
                                     .c_str());
    }
    if (keyframe && !m_queue.empty() && int32_t(m_queue.back().frameIndex - frameIndex) >= 0) {
        m_queue.clear();
    }
    if (keyframe && !m_infos.empty() &&
        int32_t(uint32_t(m_infos.rbegin()->first) - frameIndex) >= 0) {
        m_infos.clear();
    }
    DecodedFrameInfo info;
    info.frameIndex = frameIndex;
    info.metadata = std::move(metadata);
    info.receivedNs = receivedNs;
    m_infos[int64_t(frameIndex)] = std::move(info);
    while (m_infos.size() > 64) m_infos.erase(m_infos.begin());
    m_queue.push_back({frameIndex, keyframe, std::move(bitstream), receivedNs});
    m_cv.notify_one();
}

uint32_t VideoDecoder::LastGoodFrame() {
    std::lock_guard lock(m_mutex);
    return m_chain.LastGoodFrame();
}

double VideoDecoder::AverageDecodeMs() {
    std::lock_guard lock(m_statsMutex);
    const double avg = m_decodeCount ? m_decodeMsSum / m_decodeCount : -1.0;
    m_decodeMsSum = 0;
    m_decodeCount = 0;
    return avg;
}

double VideoDecoder::AverageExclusiveDecodeMs() {
    std::lock_guard lock(m_statsMutex);
    const double avg = m_exclDecodeCount ? m_exclDecodeMsSum / m_exclDecodeCount : -1.0;
    m_exclDecodeMsSum = 0;
    m_exclDecodeCount = 0;
    return avg;
}

void VideoDecoder::SetWatchdogSuspended(bool suspended) {
    const bool was = m_watchdogSuspended.exchange(suspended, std::memory_order_acq_rel);
    if (was && !suspended) m_watchdogResumedNs.store(rc::NowNs(), std::memory_order_release);
}

void VideoDecoder::CheckDecoderStall(int64_t nowNs) {
    DecoderStallState s;
    s.nowNs = nowNs;
    s.configuredNs = m_configuredNs.load(std::memory_order_relaxed);
    s.fedNs = m_fedNs.load(std::memory_order_relaxed);
    s.queuedSinceNs = m_pendingSinceNs.load(std::memory_order_relaxed);
    s.lastProgressNs = m_progressNs.load(std::memory_order_relaxed);
    s.pictures = m_decoded.load(std::memory_order_relaxed);
    // Acquire pairs with the release stores in Latch(): a poll/readable count that is visible also
    // makes the matching firstPollNs / lastReadableNs / cleared unreadable anchor visible.
    s.polled = m_polled.load(std::memory_order_acquire);
    s.readable = m_readable.load(std::memory_order_acquire);
    s.firstPictureNs = m_firstPictureNs.load(std::memory_order_relaxed);
    s.lastReadableNs = m_lastReadableNs.load(std::memory_order_relaxed);
    s.firstFedNs = m_firstFedNs.load(std::memory_order_relaxed);
    s.firstPollNs = m_firstPollNs.load(std::memory_order_relaxed);
    s.unreadableSinceNs = m_unreadableSinceNs.load(std::memory_order_acquire);
    const DecoderStallVerdict v = DecideDecoderStallWithResume(
        s, m_watchdogSuspended.load(std::memory_order_acquire),
        m_watchdogResumedNs.load(std::memory_order_acquire));
    if (v.stall == DecoderStall::None) return;
    Fail(DecoderStallReason(v.stall),
         rc::StrFormat("stall=%d elapsedMs=%lld codec=%s %dx%d queuedFrame=%u pictures=%u polled=%u readable=%u "
                       "pendingMs=%lld",
                       int(v.stall), static_cast<long long>(rc::NsToMs(v.elapsedNs)), CodecName(m_codec), m_width,
                       m_height, m_lastQueued.load(), s.pictures, s.polled, s.readable,
                       static_cast<long long>(s.queuedSinceNs > 0 ? rc::NsToMs(nowNs - s.queuedSinceNs) : 0))
             .c_str());
}

}  // namespace rv

