// Hardware video decoding into a GL_TEXTURE_EXTERNAL_OES texture, without copies:
//   Android: MediaCodec -> AImageReader -> AHardwareBuffer -> EGLImage (video_decoder.cpp)
//   Linux (Steam Frame): V4L2 stateful decoder -> dmabuf -> EGLImage (video_decoder_v4l2.cpp)
// What both share is in video_decoder_common.cpp.
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef __ANDROID__
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../gfx/gl.h"
#include "decoder_chain_logic.h"
#include "decoder_watchdog.h"
#include "device_caps_logic.h"
#include "rc/protocol.h"

namespace rv {

// What the headset can decode, told to the PC so it picks a codec and size that work.
struct DecoderCaps {
    bool h264 = true, hevc = true, hevc10 = false, av1 = false, av110 = false;
    int maxWidth = 4096, maxHeight = 4096;
    // ROUND18 L3 / ROUND32 H3: the safe frame-rate ceiling at (or near) maxWidth x maxHeight.
    // 0 = never established (don't report a guess). The PC turns a nonzero value into two encoding
    // choices - single-slice HEVC/AV1 (stream_config.h:167) and the Auto fovea-periphery solve
    // (foveator.h:39) - so this is a capability claim, not a statistic. media/device_caps_logic.h
    // holds the per-model numbers with their sources and confidence.
    int maxFpsAtMaxRes = 0;
    // Which model the table matched, for the log and the settings page ("generic" if unnamed).
    const char* deviceClass = "generic";
    // Phase 2 Track A: optional Hello extensions (safe defaults keep video_decoder_v4l2.cpp compiling).
    int androidSdk = 0;
    const char* decoderStack = "unknown";
};

// A connection's hello has to reflect what the headset can decode *now*: an OS update, a revoked
// permission or a new decoder component changes it while this process is alive, which is exactly
// the bug in the old `static const DecoderCaps` (it shipped the first probe forever). The floor
// keeps a connect-retry loop from probing on every pass instead.
inline constexpr int64_t kCapsRefreshMinNs = 5'000'000'000LL;

struct DecodedFrameInfo {
    uint32_t frameIndex = 0;
    std::vector<uint8_t> metadata;   // VrFrameMetadata / DesktopFrameMetadata
    int64_t receivedNs = 0;          // all fragments arrived
    int64_t decodedNs = 0;           // decoder output
    int waiting = 0;                 // pictures decoded after this one, still waiting when it was taken
};

bool IsValidDecodedCrop(uint32_t width, uint32_t height, int32_t left, int32_t top, int32_t right,
                        int32_t bottom);

struct HandOverDecision {
    size_t evictCount = 0;
    bool resetInReader = false;
    bool handOverFront = false;
};

// Pure decision mirror of VideoDecoder::HandOver(): excess already-decoded output
// buffers (> staleDropThreshold) are evicted before checking whether AImageReader
// still holds a pending frame, keeping MediaCodec's output pool bounded.
inline HandOverDecision DecideHandOver(size_t heldSize, uint32_t staleDropThreshold,
                                       int64_t inReaderSinceNs, int64_t nowNs,
                                       int64_t readerTimeoutNs = 100'000'000LL) {
    HandOverDecision out{};
    if (heldSize == 0) return out;
    const uint32_t threshold = staleDropThreshold ? staleDropThreshold : 2u;
    if (heldSize > threshold) out.evictCount = heldSize - threshold;
    int64_t effectiveInReader = inReaderSinceNs;
    if (effectiveInReader && nowNs - effectiveInReader > readerTimeoutNs) {
        effectiveInReader = 0;
        out.resetInReader = true;
    }
    if (!effectiveInReader) out.handOverFront = true;
    return out;
}

class VideoDecoder {
   public:
    ~VideoDecoder();
    static DecoderCaps Capabilities();
    // Capabilities() probed at most every `minRefreshNs` (see kCapsRefreshMinNs). Call this on the
    // hello path; the log/settings paths that run per frame use it too so a re-probe stays bounded.
    static DecoderCaps CachedCapabilities(int64_t minRefreshNs = kCapsRefreshMinNs);
    static void SetCompatPlain(bool b) { s_compatPlain = b; }

    // fps: the stream's frame rate, which the decoder books its share of the hardware for.
    bool Init(rc::VideoCodec codec, int width, int height, float fps);
    void Shutdown();

    // Network thread. Frames before the first keyframe are dropped. `recovery`: the PC
    // built this frame only from frames we decoded (kVideoRecovery), so it can end a
    // wait after a loss just like a keyframe.
    void Submit(uint32_t frameIndex, bool keyframe, bool recovery, std::vector<uint8_t>&& bitstream,
                std::vector<uint8_t>&& metadata, int64_t receivedNs);
    // Newest frame of the unbroken chain handed to the decoder (reported to the PC).
    uint32_t LastGoodFrame();

    // GL thread: latches the newest decoded image into the external texture.
    // Returns true when a new frame was latched; `info` describes it.
    bool Latch(DecodedFrameInfo& info);
    struct TextureGeometry {
        GLuint texture;
        int width;
        int height;
        float crop[4];
    };
    TextureGeometry Geometry() const {
        std::lock_guard lock(m_geometryMutex);
        return {m_texture, m_textureWidth, m_textureHeight, {m_crop[0], m_crop[1], m_crop[2], m_crop[3]}};
    }
    GLuint Texture() const {
        std::lock_guard lock(m_geometryMutex);
        return m_texture;
    }
#ifdef __ANDROID__
    bool HasFrame() const { return m_image != nullptr; }
#else
    bool HasFrame() const { std::lock_guard lock(m_pictureMutex); return m_shown >= 0; }
#endif
    int Width() const { return m_width; }
    int Height() const { return m_height; }
    int TextureWidth() const {
        std::lock_guard lock(m_geometryMutex);
        return m_textureWidth;
    }
    int TextureHeight() const {
        std::lock_guard lock(m_geometryMutex);
        return m_textureHeight;
    }
    float Fps() const { return m_fps; }
    rc::VideoCodec Codec() const { return m_codec; }

    // Statistics (thread-safe).
    double AverageDecodeMs();
    // Exclusive decode duration (ms) for frames queued with ahead == 0 (no internal pipeline backlog).
    double AverageExclusiveDecodeMs();
    // Lowest MediaCodec configuration tier to attempt on Init (0..2); remembers failed vendor tiers.
    void SetMinTier(int tier) { m_minTier = std::clamp(tier, 0, 2); }
    int SelectedTier() const { return m_selectedTier.load(std::memory_order_relaxed); }
    // The slowest decode since the last call.
    double TakeMaxDecodeMs() {
        std::lock_guard lock(m_statsMutex);
        return std::exchange(m_decodeMsMax, 0.0);
    }
    // ROUND20 L17 rework R3: per-frame decode cost sink for the diagnostics quantiles.
    // Set before Init (the output thread reads it without a lock); null = no sink.
    void SetDecodeSampleSink(std::function<void(double)> sink) { m_decodeSampleSink = std::move(sink); }
    bool NeedsKeyframe() { return m_needKeyframe.exchange(false); }
    bool Failed() const { return m_failed; }
    // For explaining a missing picture: did the decoder start, and has it produced anything.
    bool Started() const { return m_configured; }
    uint32_t DecodedFrames() const { return m_decoded; }
    // Decoded pictures never shown: skipped to catch up, or more waiting than a display can take.
    uint32_t SkippedFrames() const { return m_skipped; }
    uint32_t StaleDroppedFrames() const { return m_staleDropped.load(std::memory_order_relaxed); }
    uint32_t CatchUpDroppedFrames() const { return m_catchUpDropped.load(std::memory_order_relaxed); }
    // ROUND18 L5: how many decoded pictures may wait before the oldest are dropped.
    // Default 2 keeps today's behaviour; set large (e.g. 64) to effectively disable.
    void SetStaleDropThreshold(uint32_t n) { m_staleDropThreshold.store(n ? n : 2, std::memory_order_relaxed); }
    // Suspend the stall watchdog while Desktop mode / Android onPause stops feeding VR frames.
    void SetWatchdogSuspended(bool suspended);
    uint32_t StaleDropThreshold() const { return m_staleDropThreshold.load(std::memory_order_relaxed); }
    // Until then (rc::NowNs), Latch skips no waiting picture to catch up: whoever calls has
    // another way to let them run out, or a reason to keep one waiting.
    void HoldCatchUp(int64_t untilNs) { m_catchUpHeldUntilNs = untilNs; }

   private:
    bool Configure(const std::vector<uint8_t>& keyframe);
    void InputLoop();
    void OutputLoop();
    void Fail(const char* what, const char* detail = nullptr);
    static const char* CodecName(rc::VideoCodec c);

    rc::VideoCodec m_codec = rc::VideoCodec::HEVC;
    int m_width = 0, m_height = 0;
    int m_textureWidth = 0, m_textureHeight = 0;
    float m_fps = 120;  // safe high-refresh default when panel rate is unknown
#ifdef __ANDROID__
    struct RetiredImage {
        AImage* image = nullptr;
        EGLImageKHR egl = EGL_NO_IMAGE_KHR;
        GLsync fence = nullptr;
    };
    void ReleaseImage(AImage* image, EGLImageKHR egl, GLsync fence = nullptr);
    AMediaCodec* m_codecHandle = nullptr;
    AImageReader* m_reader = nullptr;
    ANativeWindow* m_window = nullptr;
    int m_readerMaxImages = 8;
    int m_consecutiveInputStalls = 0;
#else
    // V4L2: OUTPUT buffers carry the bitstream in, CAPTURE buffers the pictures out. Each picture
    // buffer is exported as a dmabuf and imported into EGL once (per-frame imports crash the
    // Frame's kernel), then handed between driver, ready and shown.
    struct Plane {
        void* data = nullptr;
        size_t length = 0;
    };
    struct Picture {
        int fd = -1;  // dmabuf
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        uint32_t frameIndex = 0;
        uint64_t generation = 0;  // capture batch this buffer belongs to
    };
    bool SetUpCapture();
    void QueuePicture(int index);
    // EGLImageKHR can only be destroyed on a thread with a current EGL context (the GL
    // thread).  Retired images from a rebuilt/failed capture batch are queued here under
    // m_pictureMutex and destroyed by Latch()/Shutdown(), never by the output thread.
    void DestroyRetiredImagesLocked();
    std::vector<EGLImageKHR> m_retiredImages;
    uint64_t m_batchGeneration = 0;  // monotonic; guards against fd-reuse ABA on rebuild
    int m_device = -1;
    std::vector<Plane> m_bitstream;  // OUTPUT buffers, mmap'd
    std::vector<bool> m_bitstreamFree;
    std::vector<Picture> m_pictures;  // CAPTURE buffers
    uint32_t m_captureFormat = 0, m_captureWidth = 0, m_captureHeight = 0, m_captureStride = 0;
    uint32_t m_captureUvOffset = 0;
    // Crop for the CURRENT capture batch, published to GL only from Latch() after the
    // EGLImage is bound (guarded by m_pictureMutex).  Geometry and picture stay in sync.
    float m_pendingCrop[4] = {0, 0, 1, 1};
    std::atomic<bool> m_captureReady{false};
    mutable std::mutex m_pictureMutex;
    std::deque<int> m_ready;  // decoded, not latched yet (newest last)
    int m_shown = -1;         // bound to the texture now
    int m_retiredPicture = -1;  // shown the frame before: the GPU may still read it
#endif
    std::atomic<bool> m_configured{false};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_needKeyframe{false};
    // ROUND32 H1: the "configured, fed, still nothing on screen" watchdog. media/decoder_watchdog.h
    // owns the deadlines and the decision; these are the counters it reads, reset whenever the
    // decoder is (re)configured so a rebuild starts from a clean slate.
    std::atomic<int64_t> m_configuredNs{0};   // Configure() returned true
    std::atomic<int64_t> m_fedNs{0};          // last queueInputBuffer that carried bitstream
    std::atomic<int64_t> m_firstFedNs{0};     // first queueInputBuffer that carried bitstream (set-once)
    std::atomic<int64_t> m_pendingSinceNs{0}; // earliest un-decoded input timestamp
    std::atomic<int64_t> m_progressNs{0};     // last output buffer that carried a picture (size != 0)
    std::atomic<int64_t> m_firstPictureNs{0}; // first output buffer that carried a picture (set-once)
    std::atomic<uint32_t> m_polled{0};        // Latch() calls: the consumer is asking
    std::atomic<uint32_t> m_readable{0};      // Latch() calls that got an image out of the reader
    std::atomic<int64_t> m_lastReadableNs{0}; // last Latch() call that got an image out of the reader
    std::atomic<int64_t> m_firstPollNs{0};    // first Latch() call after configure (set-once)
    std::atomic<int64_t> m_unreadableSinceNs{0};  // first picture out after the last readable one; cleared by a successful Latch()
    std::atomic<bool> m_watchdogSuspended{false};
    std::atomic<int64_t> m_watchdogResumedNs{0};
    void CheckDecoderStall(int64_t nowNs);    // Fail() on a verdict; free of charge while healthy
    std::atomic<uint32_t> m_decoded{0};
    std::atomic<uint32_t> m_skipped{0};
    std::atomic<uint32_t> m_staleDropped{0};
    std::atomic<uint32_t> m_catchUpDropped{0};
    std::atomic<uint32_t> m_staleDropThreshold{2};  // ROUND18 L5; 2 = today's behaviour
    std::atomic<int64_t> m_catchUpHeldUntilNs{0};
    void Warn(const char* what, const char* detail = nullptr);  // at most every 5 s per reason
    std::mutex m_warnMutex;
    std::map<std::string, std::pair<int64_t, uint32_t>> m_warnSeen;  // reason -> {last logged, count since}

    struct Pending {
        uint32_t frameIndex;
        bool keyframe;
        std::vector<uint8_t> data;
        int64_t receivedNs;
    };
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Pending> m_queue;
    std::map<int64_t, DecodedFrameInfo> m_infos;  // by pts (us) == frameIndex
    std::thread m_inputThread;
    std::thread m_outputThread;
    DecoderChainState m_chain;
    std::atomic<uint32_t> m_lastQueued{0};  // last frame actually given to MediaCodec

    // GL side
    GLuint m_texture = 0;
    float m_crop[4] = {0, 0, 1, 1};
    mutable std::mutex m_geometryMutex;
    void PublishTextureGeometry(GLuint texture, int width, int height, const float crop[4]);
    void ResetTextureGeometry();
#ifdef __ANDROID__
    AImage* m_image = nullptr;
    EGLImageKHR m_eglImage = EGL_NO_IMAGE_KHR;
    std::deque<RetiredImage> m_retired;
    // Decoded pictures still in the decoder, oldest first (see HandOver).
    void HandOver();
    std::mutex m_heldMutex;
    std::deque<size_t> m_held;
    int64_t m_behindSinceNs = 0;    // a newer picture was waiting at every display since
    int64_t m_inReaderSinceNs = 0;  // handed to the reader, not taken yet
#endif

    std::mutex m_statsMutex;
    double m_decodeMsSum = 0, m_decodeMsMax = 0;
    int m_decodeCount = 0;
    double m_exclDecodeMsSum = 0;
    int m_exclDecodeCount = 0;
    std::atomic<int> m_selectedTier{-1};
    int m_minTier = 0;
    std::function<void(double)> m_decodeSampleSink;  // R3: set before Init, read by the output thread
    struct InputTiming {
        int64_t queuedNs = 0;
        uint32_t ahead = 0;
    };
    std::map<int64_t, InputTiming> m_inputTimes;  // pts -> queued time & queue depth ahead
    inline static bool s_compatPlain = false;
};

}  // namespace rv
