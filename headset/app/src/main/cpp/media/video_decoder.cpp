#include "video_decoder.h"
#include "decoder_watchdog_resume.h"

#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <media/NdkMediaFormat.h>

#include <cstring>
#include <string>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "rc/platform.h"
#include "../platform/jni_bridge.h"
#ifdef __ANDROID__
#include "android_api_compat.h"
#endif

namespace rv {

namespace {

PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pGetNativeClientBuffer = nullptr;
PFNEGLCREATEIMAGEKHRPROC pCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTargetTexture = nullptr;

void LoadEglProcs() {
    if (pCreateImage) return;
    pGetNativeClientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    pCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    pDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    pImageTargetTexture =
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
}

const char* Mime(rc::VideoCodec c) {
    switch (c) {
        case rc::VideoCodec::H264: return "video/avc";
        case rc::VideoCodec::HEVC: return "video/hevc";
        case rc::VideoCodec::AV1: return "video/av01";
    }
    return "video/hevc";
}

std::string Prop(const char* key);  // defined further down; same unnamed namespace, same TU

const char* QtiLowLatencyDecoderName(rc::VideoCodec c) {
    char sdkProp[PROP_VALUE_MAX] = {};
    __system_property_get("ro.build.version.sdk", sdkProp);
    char abiProp[PROP_VALUE_MAX] = {};
    __system_property_get("ro.product.cpu.abilist", abiProp);
    // ROUND32 H5 (review C-13): three sources, oldest wins - see android_api_compat.h. The old
    // single-source test (atoi of an absent ro.build.version.sdk is 0) read "unknown" as "modern"
    // and offered c2.qti.* names to an Android 8.1 device, where create-by-name always fails.
    // __ANDROID_API__ makes the pico-legacy flavor (android-27) decide this at compile time.
    if (rc::android_compat::LegacyMediaStackLikely(sdkProp, abiProp, __ANDROID_API__, 29))
        return nullptr;  // Android 8.1/9 (e.g. Neo 2) uses OMX, not Codec2
    // ROUND32 H5: and a table row that documents an OMX-generation part denies the c2 names outright,
    // whatever the properties say - the property gate above only catches "old", not "known old part
    // whose ROM reports a modern API". Only Quest 1 and Neo 2 carry the flag today.
    if (DecodeProfileFor(RecognizeVrDevice(Prop("ro.product.model"), Prop("ro.product.device"),
                                          Prop("ro.product.name"))).legacyOmx)
        return nullptr;
    switch (c) {
        case rc::VideoCodec::H264: return "c2.qti.avc.decoder.low_latency";
        case rc::VideoCodec::HEVC: return "c2.qti.hevc.decoder.low_latency";
        case rc::VideoCodec::AV1: return "c2.qti.av1.decoder.low_latency";
    }
    return nullptr;
}

// Splits an Annex-B stream into NAL units (start code included).
std::vector<std::pair<size_t, size_t>> SplitNals(const std::vector<uint8_t>& d) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < d.size(); i++) {
        if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && d[i + 3] == 1))) {
            starts.push_back(i);
            i += 2;
        }
    }
    std::vector<std::pair<size_t, size_t>> nals;
    for (size_t k = 0; k < starts.size(); k++)
        nals.push_back({starts[k], (k + 1 < starts.size() ? starts[k + 1] : d.size()) - starts[k]});
    return nals;
}

int NalType(const std::vector<uint8_t>& d, size_t start, rc::VideoCodec codec) {
    size_t p = start;
    while (p < d.size() && d[p] == 0) p++;
    p++;  // the 0x01
    if (p >= d.size()) return -1;
    return codec == rc::VideoCodec::H264 ? (d[p] & 0x1F) : ((d[p] >> 1) & 0x3F);
}

}  // namespace

namespace {

std::string Prop(const char* key) {
    char buf[PROP_VALUE_MAX] = {};
    __system_property_get(key, buf);
    return buf;
}

// A decoder component exists for this mime and it is not a software one. Only used as a second
// opinion when the MediaCodecList probe (Java) is unavailable.
bool HasHardwareDecoderComponent(const char* mime) {
    AMediaCodec* c = AMediaCodec_createDecoderByType(mime);
    if (!c) return false;
    char* name = nullptr;
    const media_status_t st = rc::android_compat::MediaCodecGetName(c, &name);
    const bool software = (st != AMEDIA_OK) || !name || !*name || IsSoftwareDecoderName(name);
    if (st == AMEDIA_OK && name) rc::android_compat::MediaCodecReleaseName(c, name);
    AMediaCodec_delete(c);
    if (st != AMEDIA_OK) RC_LOGW("AMediaCodec_getName for %s failed (%d); treating it as software", mime, int(st));
    return !software;
}

}  // namespace

VideoDecoder::~VideoDecoder() { Shutdown(); }

// ROUND32 H3 rework: which device this is comes from media/device_caps_logic.h (a pure, testable
// table matched over ro.product.model / .device / .name, most specific first), and that table only
// ever *removes* capability claims and sizes - the Java MediaCodecList probe stays the authority on
// what components exist. Every number the table adds on top carries a confidence level there.
DecoderCaps VideoDecoder::Capabilities() {
    DecoderCaps caps;  // h264/hevc on, 10-bit and AV1 off, 4096x4096, "generic"

    const VrDevice kind = RecognizeVrDevice(Prop("ro.product.model"), Prop("ro.product.device"),
                                           Prop("ro.product.name"));
    const DeviceDecodeProfile prof = DecodeProfileFor(kind);
    caps.deviceClass = prof.name;

    auto jniCaps = Platform::VideoDecoderCaps();
    if (jniCaps.valid) {
        caps.h264 = jniCaps.h264;
        caps.hevc = jniCaps.hevc;
        caps.hevc10 = jniCaps.hevc10;
        caps.av1 = jniCaps.av1;
        caps.av110 = jniCaps.av110;
        caps.maxWidth = jniCaps.maxWidth;
        caps.maxHeight = jniCaps.maxHeight;
        RC_LOGI("Decoder dynamic caps (from MediaCodecList): hevc10=%d av1=%d av110=%d max=%dx%d", caps.hevc10,
                caps.av1, caps.av110, caps.maxWidth, caps.maxHeight);
    } else {
        // The probe was unavailable. The old code guessed generously here (10-bit on, 8192 wide on),
        // which is precisely the claim that gets a stream configured the hardware then refuses to
        // decode. Guess the safe way round instead: the table's documented floor, plus a live
        // component check for AV1 (which the probe would have reported).
        caps.hevc10 = false;
        caps.av1 = caps.av110 = false;
        caps.maxWidth = prof.fallbackWidth;
        caps.maxHeight = prof.fallbackHeight;
        if (!prof.denyAv1 && HasHardwareDecoderComponent("video/av01")) caps.av1 = caps.av110 = true;
        RC_LOGW("MediaCodecList probe unavailable; %s caps reported conservatively: hevc10=0 av1=%d max=%dx%d",
                prof.name, int(caps.av1), caps.maxWidth, caps.maxHeight);
    }

    // What the SoC demonstrably cannot do wins over whatever a vendor XML advertises: a listed AV1
    // block on an XR2 Gen 1 / XR1 part is an alias for a software decoder, and 10-bit HEVC on the
    // OMX generation smears instead of decoding. Denying is also the conservative direction for the
    // PC: it falls back to 8-bit HEVC/H.264, which every one of these machines decodes.
    const bool hadHevc10 = caps.hevc10;
    const bool hadAv1 = caps.av1;
    const bool hadAv110 = caps.av110;
    const bool hadEmptySize = (caps.maxWidth <= 0 || caps.maxHeight <= 0);
    ApplyDeviceDecodeVeto(prof, caps.h264, caps.hevc, caps.hevc10, caps.av1, caps.av110, caps.maxWidth,
                          caps.maxHeight);
    if (prof.denyHevc10 && hadHevc10) {
        RC_LOGI("%s: 10-bit HEVC denied by the device table (probe said yes)", prof.name);
    }
    if (prof.denyAv1 && (hadAv1 || hadAv110)) {
        RC_LOGI("%s: AV1 denied by the device table (probe said av1=%d av110=%d)", prof.name, int(hadAv1),
                int(hadAv110));
    }
    if (hadEmptySize) {
        RC_LOGW("%s: probe reported an empty decode size; using %dx%d", prof.name, caps.maxWidth, caps.maxHeight);
    }

    // maxFpsAtMaxRes is a capability *claim*, not a statistic: nonzero makes the PC encode
    // single-slice (stream_config.h:167) and lets the Auto fovea solver tighten the periphery when
    // the hint is under the requested rate (foveator.h:39). It is therefore only set where a decode
    // wall was established (measured on our own PICO 4, or read off a vendor media_codecs.xml);
    // everywhere else it stays 0 = "no wall found", which keeps multi-slice and the default density.
    // The one exception is the Unknown row of the table, which deliberately claims 60 because an
    // unnamed part may be a legacy-OMX machine - see the comment on that row.
    // A hint above the panel rate would be a table error, so it is clamped rather than trusted.
    caps.maxFpsAtMaxRes = ClampFpsHint(prof.fpsHintAtMaxRes, prof.panelMaxFps);

    const std::string sdkProp = Prop("ro.build.version.sdk");
    const std::string abiProp = Prop("ro.product.cpu.abilist");
    caps.androidSdk = rc::android_compat::ParseApiLevel(sdkProp.c_str());
    const bool legacyStack =
        prof.legacyOmx ||
        rc::android_compat::LegacyMediaStackLikely(sdkProp.c_str(), abiProp.c_str(), __ANDROID_API__, 29);
    caps.decoderStack = InferAndroidDecoderStack(caps.androidSdk, legacyStack);

    RC_LOGI("Decoder caps [%s, source confidence %d%s]: h264=%d hevc=%d hevc10=%d av1=%d av110=%d, %dx%d, "
            "%d fps at max res",
            prof.name, prof.confidence, prof.legacyOmx ? ", legacy OMX" : "", int(caps.h264), int(caps.hevc),
            int(caps.hevc10), int(caps.av1), int(caps.av110), caps.maxWidth, caps.maxHeight, caps.maxFpsAtMaxRes);
    return caps;
}

// What both decoders share (CachedCapabilities, Fail, Submit, ...) is in video_decoder_common.cpp:
// the Linux/Steam Frame build compiles that file and its own Capabilities(), so the cache lives there.


bool VideoDecoder::Init(rc::VideoCodec codec, int width, int height, float fps) {
    Shutdown();
    LoadEglProcs();
    m_codec = codec;
    m_width = width;
    m_height = height;
    m_failed = false;
    m_fps = fps > 1 ? fps : 120;  // fallback when panel refresh rate is unknown
    m_reader = nullptr;
    m_readerMaxImages = 4;
    media_status_t st = AMEDIA_ERROR_UNKNOWN;
    for (const int count : {10, 8, 6, 4}) {
        st = AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_PRIVATE,
                                       AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, count, &m_reader);
        if (st == AMEDIA_OK && m_reader) {
            m_readerMaxImages = count;
            break;
        }
        m_reader = nullptr;
    }
    if (st != AMEDIA_OK || !m_reader) {
        RC_LOGE("Decoder %s %dx%d: AImageReader_newWithUsage failed (%d, reader=%p)", Mime(codec), width, height,
                int(st), static_cast<void*>(m_reader));
        m_reader = nullptr;
        m_failed = true;
        return false;
    }
    const media_status_t windowStatus = AImageReader_getWindow(m_reader, &m_window);
    if (windowStatus != AMEDIA_OK || !m_window) {
        RC_LOGE("Decoder %s %dx%d: AImageReader_getWindow failed (%d, window=%p)", Mime(codec), width, height,
                int(windowStatus), static_cast<void*>(m_window));
        AImageReader_delete(m_reader);
        m_reader = nullptr;
        m_window = nullptr;
        m_failed = true;
        return false;
    }
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (!texture) {
        RC_LOGE("Decoder %s %dx%d: glGenTextures failed", Mime(codec), width, height);
        AImageReader_delete(m_reader);
        m_reader = nullptr;
        m_window = nullptr;
        m_failed = true;
        return false;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const float crop[4] = {0, 0, 0, 0};
    PublishTextureGeometry(texture, 0, 0, crop);
    m_running = true;
    m_inputThread = std::thread([this] { InputLoop(); });
    return true;
}

void VideoDecoder::Shutdown() {
    m_running = false;
    m_cv.notify_all();
    if (m_inputThread.joinable()) m_inputThread.join();
    if (m_outputThread.joinable()) m_outputThread.join();
    if (m_codecHandle) {
        AMediaCodec_stop(m_codecHandle);
        AMediaCodec_delete(m_codecHandle);
        m_codecHandle = nullptr;
    }
    m_configured = false;
    m_consecutiveInputStalls = 0;
    {
        std::lock_guard lock(m_mutex);
        m_queue.clear();
        m_infos.clear();
        m_chain.Reset();
    }
    m_needKeyframe = false;
    m_decoded = 0;
    m_skipped = 0;
    m_staleDropped.store(0, std::memory_order_relaxed);
    m_catchUpDropped.store(0, std::memory_order_relaxed);
    m_lastQueued = 0;
    {
        std::lock_guard lock(m_statsMutex);
        m_inputTimes.clear();
        m_decodeMsSum = 0;
        m_decodeMsMax = 0;
        m_decodeCount = 0;
        m_pendingSinceNs.store(0, std::memory_order_relaxed);
        m_configuredNs.store(0, std::memory_order_relaxed);
        m_fedNs.store(0, std::memory_order_relaxed);
        m_firstFedNs.store(0, std::memory_order_relaxed);
        m_progressNs.store(0, std::memory_order_relaxed);
        m_firstPictureNs.store(0, std::memory_order_relaxed);
        m_polled.store(0, std::memory_order_relaxed);
        m_readable.store(0, std::memory_order_relaxed);
        m_lastReadableNs.store(0, std::memory_order_relaxed);
        m_firstPollNs.store(0, std::memory_order_relaxed);
        m_unreadableSinceNs.store(0, std::memory_order_relaxed);
    }
    const bool hasGlContext = (eglGetCurrentContext() != EGL_NO_CONTEXT);
    if (hasGlContext && (m_image || !m_retired.empty())) glFinish();
    ReleaseImage(m_image, m_eglImage);
    m_image = nullptr;
    m_eglImage = EGL_NO_IMAGE_KHR;
    for (auto& r : m_retired) ReleaseImage(r.image, r.egl, r.fence);
    m_retired.clear();
    m_held.clear();  // the decoder's own buffers, gone with it
    m_behindSinceNs = m_inReaderSinceNs = 0;
    if (m_reader) {
        AImageReader_delete(m_reader);
        m_reader = nullptr;
        m_window = nullptr;
    }
    auto geometry = Geometry();
    ResetTextureGeometry();
    if (hasGlContext && geometry.texture) glDeleteTextures(1, &geometry.texture);
}

bool VideoDecoder::Configure(const std::vector<uint8_t>& keyframe) {
    if (!m_window) {
        RC_LOGE("Decoder %s %dx%d: missing output window", Mime(m_codec), m_width, m_height);
        m_failed = true;
        return false;
    }

    // Tier 0: full low-latency + QCOM vendor low-latency extensions
    // Tier 1: standard low-latency + 1x operating rate + MAX_INPUT_SIZE (keeps high-res IDR intact)
    // Tier 2: universal safe baseline + MAX_INPUT_SIZE
    std::string selectedComp;
    std::string selectedKeys;
    int selectedTier = -1;
    std::string selectedLabel = "unknown";
    auto tryConfigure = [&](int tier, int peel) -> bool {
        if (m_codecHandle) {
            AMediaCodec_stop(m_codecHandle);
            AMediaCodec_delete(m_codecHandle);
            m_codecHandle = nullptr;
        }
        if (tier == 0 && !s_compatPlain) {
            if (const char* qtiLowLat = QtiLowLatencyDecoderName(m_codec)) {
                m_codecHandle = AMediaCodec_createCodecByName(qtiLowLat);
            }
        }
        if (!m_codecHandle) {
            m_codecHandle = AMediaCodec_createDecoderByType(Mime(m_codec));
        }
        if (!m_codecHandle) {
            RC_LOGE("No decoder for %s", Mime(m_codec));
            return false;
        }
        char* component = nullptr;
        const media_status_t componentStatus = rc::android_compat::MediaCodecGetName(m_codecHandle, &component);
        std::string compName = (componentStatus == AMEDIA_OK && component) ? component : "";
        if (component) rc::android_compat::MediaCodecReleaseName(m_codecHandle, component);

        std::string compLower = compName;
        std::transform(compLower.begin(), compLower.end(), compLower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        char boardProp[PROP_VALUE_MAX] = {};
        __system_property_get("ro.board.platform", boardProp);
        std::string boardLower = boardProp;
        std::transform(boardLower.begin(), boardLower.end(), boardLower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        char sdkProp[PROP_VALUE_MAX] = {};
        __system_property_get("ro.build.version.sdk", sdkProp);
        char abiListProp[PROP_VALUE_MAX] = {};
        __system_property_get("ro.product.cpu.abilist", abiListProp);
        const bool boardQualcomm = (boardLower.rfind("sdm", 0) == 0 || boardLower.rfind("sda", 0) == 0 ||
                                    boardLower.rfind("msm", 0) == 0 || boardLower == "kona" ||
                                    boardLower == "lahaina" || boardLower == "taro" ||
                                    boardLower == "kalama" || boardLower == "pineapple" ||
                                    boardLower.find("qcom") != std::string::npos);
        const bool isQualcomm = (compLower.find("qti") != std::string::npos || compLower.find("qcom") != std::string::npos ||
                                 (compName.empty() && boardQualcomm));
        const bool isMediatek = (compLower.find("mtk") != std::string::npos || compLower.find("mediatek") != std::string::npos ||
                                 boardLower.rfind("mt", 0) == 0);
        const bool isRockchip = (compLower.find("rk.") != std::string::npos || compLower.find("rockchip") != std::string::npos ||
                                 boardLower.rfind("rk", 0) == 0);
        const bool isExynos = (compLower.find("exynos") != std::string::npos || compLower.find("sec.") != std::string::npos ||
                               boardLower.rfind("exynos", 0) == 0 || boardLower.rfind("s5e", 0) == 0);
        // On API < 28 (e.g. Neo 2 Android 8.1), AMediaCodec_getName is unavailable and returns empty;
        // Android 8.1/9 devices use legacy OMX codecs rather than Codec2.
        // ROUND32 H5 (review C-13): that level now comes from the same three sources as the QTI name
        // gate (ro.build.version.sdk, ro.product.cpu.abilist, and the flavor's own __ANDROID_API__),
        // oldest wins - an empty property no longer reads as "modern" on this path either.
        const bool legacyMediaStack =
                rc::android_compat::LegacyMediaStackLikely(sdkProp, abiListProp, __ANDROID_API__, 29);
        const bool isLegacyOmx = (compLower.rfind("omx.", 0) == 0) || (compName.empty() && legacyMediaStack);
        const bool isSoftware = IsSoftwareDecoderName(compName.c_str());
        const std::string attemptLabel =
            tier == 0 ? ("optimized-peel-" + std::to_string(peel)) : (tier == 1 ? "std-low-latency" : "safe-fallback");

        RC_LOGI("Decoder component: %s (tier=%d, attempt: %s, board: %s, qcom:%d mtk:%d rk:%d omx:%d sw:%d)",
                compName.c_str(), tier, attemptLabel.c_str(), boardLower.c_str(),
                isQualcomm, isMediatek, isRockchip, isLegacyOmx, isSoftware);
        {
            std::lock_guard lock(m_mutex);
            m_chain.requireFullIdrOnGap = isLegacyOmx;
        }

        AMediaFormat* fmt = AMediaFormat_new();
        if (!fmt) {
            RC_LOGE("Decoder %s %dx%d: AMediaFormat_new failed", Mime(m_codec), m_width, m_height);
            AMediaCodec_delete(m_codecHandle);
            m_codecHandle = nullptr;
            return false;
        }
        AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, Mime(m_codec));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, m_width);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, m_height);
        // Fallback colorimetry for streams without VUI (e.g. AMF/MF): BT.709 limited SDR.
        // Bitstream VUI overrides these defaults when present.
        AMediaFormat_setInt32(fmt, "color-standard", 1);  // COLOR_STANDARD_BT709
        AMediaFormat_setInt32(fmt, "color-range", 2);     // COLOR_RANGE_LIMITED
        AMediaFormat_setInt32(fmt, "color-transfer", 3);  // COLOR_TRANSFER_SDR_VIDEO

        const int64_t rawInputSize = static_cast<int64_t>(m_width) * m_height / 2;
        // Protocol allows up to 2048 * 1352 (~2.77 MB) per frame; keep the floor above it (4 MB)
        // so lower-res/foveated decoders do not drop valid IDRs as oversized input buffers.
        const int32_t clampedInputSize =
            static_cast<int32_t>(std::clamp<int64_t>(rawInputSize, 4 * 1024 * 1024, 16 * 1024 * 1024));
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, clampedInputSize);
        std::string keysApplied = "max-input-size=" + std::to_string(clampedInputSize);
        auto addKey = [&](const std::string& kv) {
            if (!keysApplied.empty()) keysApplied += ",";
            keysApplied += kv;
        };

        if (tier < 2) {
            AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH, m_width);
            AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, m_height);
            AMediaFormat_setInt32(fmt, rc::android_compat::MediaFormatKeyPriority(), 0);
            AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, int32_t(m_fps + 0.5f));
            addKey("priority=0");
            if (!isLegacyOmx && !isRockchip && !isSoftware) {
                AMediaFormat_setInt32(fmt, "low-latency", 1);
                const float opRateMul = (tier == 0 && !isMediatek && !isExynos) ? 2.0f : 1.0f;
                const int32_t opRate = (tier == 0 && isQualcomm)
                    ? std::max<int32_t>(240, int32_t(m_fps * opRateMul + 0.5f))
                    : int32_t(m_fps * opRateMul + 0.5f);
                AMediaFormat_setInt32(fmt, rc::android_compat::MediaFormatKeyOperatingRate(), opRate);
                addKey("low-latency=1");
                addKey("operating-rate=" + std::to_string(opRate));
            } else if (isLegacyOmx && isQualcomm) {
                const int32_t opRate = (tier == 0)
                    ? std::max<int32_t>(240, int32_t(m_fps * 2.0f + 0.5f))
                    : int32_t(m_fps + 0.5f);
                AMediaFormat_setInt32(fmt, rc::android_compat::MediaFormatKeyOperatingRate(), opRate);
                addKey("operating-rate=" + std::to_string(opRate));
            }

            if (tier == 0 && isQualcomm && !isLegacyOmx && !s_compatPlain) {
                // vendor.qti-ext-dec-* are Codec2/QTI extension keys; Legacy OMX Qualcomm
                // decoders do not recognize them and may fail init; they use the operating-rate branch above.
                // NOTE (r33 audit, per Moonlight MediaCodecHelper.java):
                // vendor.rtc-ext-dec-low-latency.enable is an Exynos H.264 extension key, NOT a
                // Qualcomm XR2 key - it must not be set on this branch; add a dedicated Exynos branch
                // only if Exynos support is introduced later.
                // Moonlight tryNumber-style peel: peel 0 keeps every QTI vendor key; peel 1 drops the
                // instant-decode / info-misr keys; peel 2 keeps only the picture-order key; peel 3
                // sends no vendor key at all (standard low-latency / operating-rate / priority only).
                if (peel <= 2) {
                    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);
                    addKey("qti-picture-order=1");
                }
                if (peel <= 1) {
                    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);
                    addKey("qti-vendor-ll=1");
                }
                if (peel == 0) {
                    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-info-misr.disable", 1);
                    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-instant-decode.enable", 1);
                    addKey("qti-info-misr=0,qti-instant-decode=1");
                }
                // Do NOT enable error-correction.conceal: on frame/slice error it renders smeared
                // blocks and poisons DPB instead of letting clean IDR recovery happen.
            }
        }

        // Parameter sets as codec-specific data (they are also repeated inline).
        if (m_codec != rc::VideoCodec::AV1) {
            std::vector<uint8_t> csd0, csd1;
            for (auto [off, len] : SplitNals(keyframe)) {
                const int t = NalType(keyframe, off, m_codec);
                if (m_codec == rc::VideoCodec::H264) {
                    if (t == 7) csd0.insert(csd0.end(), keyframe.begin() + off, keyframe.begin() + off + len);
                    if (t == 8) csd1.insert(csd1.end(), keyframe.begin() + off, keyframe.begin() + off + len);
                } else if (t == 32 || t == 33 || t == 34) {
                    csd0.insert(csd0.end(), keyframe.begin() + off, keyframe.begin() + off + len);
                }
            }
            if (!csd0.empty()) AMediaFormat_setBuffer(fmt, "csd-0", csd0.data(), csd0.size());
            if (!csd1.empty()) AMediaFormat_setBuffer(fmt, "csd-1", csd1.data(), csd1.size());
        }
        media_status_t st = AMediaCodec_configure(m_codecHandle, fmt, m_window, nullptr, 0);
        AMediaFormat_delete(fmt);
        const media_status_t started = (st == AMEDIA_OK) ? AMediaCodec_start(m_codecHandle) : st;
        if (st != AMEDIA_OK || started != AMEDIA_OK) {
            RC_LOGW("Decoder %s %dx%d: %s failed (component=%s, tier=%d/%s, st=%d, started=%d, keys=[%s])",
                    Mime(m_codec), m_width, m_height, st != AMEDIA_OK ? "configure" : "start",
                    compName.empty() ? "unknown" : compName.c_str(), tier, attemptLabel.c_str(), int(st), int(started),
                    keysApplied.c_str());
            AMediaCodec_delete(m_codecHandle);
            m_codecHandle = nullptr;
            return false;
        }
        selectedComp = compName.empty() ? "unknown" : compName;
        selectedKeys = keysApplied;
        selectedTier = tier;
        selectedLabel = attemptLabel;
        return true;
    };

    bool ok = false;
    const int startTier = std::clamp(m_minTier, 0, 2);
    for (int tier = startTier; tier <= 2 && !ok; ++tier) {
        // Moonlight tryNumber-style peel: Tier 0 first tries the full vendor key set, then strips the
        // vendor keys one group at a time instead of dropping the whole component to Tier 1 when one
        // key is refused. Peel 0..3 apply to Tier 0; tiers 1/2 keep a single attempt each.
        const int peelCount = (tier == 0) ? 4 : 1;
        for (int peel = 0; peel < peelCount && !ok; ++peel) {
            if (peel > 0) {
                RC_LOGW("Decoder %s %dx%d: Tier %d peel %d failed, trying next attempt", Mime(m_codec), m_width,
                        m_height, tier, peel);
            }
            ok = tryConfigure(tier, peel);
        }
        if (!ok && tier < 2) {
            RC_LOGW("Decoder %s %dx%d: Tier %d failed, falling back to Tier %d", Mime(m_codec), m_width, m_height,
                    tier, tier + 1);
        }
    }
    if (!ok) {
        RC_LOGE("Decoder %s %dx%d: configuration tiers (%d..2) failed", Mime(m_codec), m_width, m_height, startTier);
        m_failed = true;
        return false;
    }
    m_selectedTier.store(selectedTier, std::memory_order_relaxed);
    m_consecutiveInputStalls = 0;
    m_pendingSinceNs.store(0, std::memory_order_relaxed);
    // ROUND32 H1: the watchdog deadlines run from this configure, and its counters describe this
    // component instance only - a rebuild must not inherit "already produced pictures".
    m_configuredNs.store(rc::NowNs(), std::memory_order_relaxed);
    m_fedNs.store(0, std::memory_order_relaxed);
    m_firstFedNs.store(0, std::memory_order_relaxed);
    m_progressNs.store(0, std::memory_order_relaxed);
    m_firstPictureNs.store(0, std::memory_order_relaxed);
    m_polled.store(0, std::memory_order_relaxed);
    m_readable.store(0, std::memory_order_relaxed);
    m_lastReadableNs.store(0, std::memory_order_relaxed);
    m_firstPollNs.store(0, std::memory_order_relaxed);
    m_unreadableSinceNs.store(0, std::memory_order_relaxed);
    m_configured = true;
    m_failed = false;  // a later keyframe got it going after all
    m_outputThread = std::thread([this] { OutputLoop(); });
    RC_LOGI("Decoder %s %dx%d started (component=%s, tier=%d/%s, keys=[%s], readerImages=%d)", Mime(m_codec), m_width,
            m_height, selectedComp.c_str(), selectedTier, selectedLabel.c_str(), selectedKeys.c_str(), m_readerMaxImages);
    return true;
}

void VideoDecoder::InputLoop() {
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort
    int consecutiveInputBufferErrors = 0;
    while (m_running) {
        Pending p;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(20), [&] { return !m_running || !m_queue.empty(); });
            if (!m_running) break;
            if (m_queue.empty()) continue;
            p = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (!m_running) break;
        if (!m_configured) {
            if (!p.keyframe) continue;
            if (!Configure(p.data)) {
                std::lock_guard lock(m_mutex);
                m_queue.clear();
                m_chain.OnQueueEviction();
                m_needKeyframe = true;
                continue;
            }
        }
        ssize_t index = -1;
        for (int attempt = 0; attempt < 50 && m_running && index < 0; attempt++) {
            index = AMediaCodec_dequeueInputBuffer(m_codecHandle, 2000);
            if (index < 0 && index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) break;
        }
        if (!m_running) break;
        if (index < 0 && index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            Fail("dequeueInputBuffer returned an error",
                 rc::StrFormat("status=%lld frame=%u data=%zu", static_cast<long long>(index), p.frameIndex,
                               p.data.size())
                     .c_str());
            break;
        }
        if (index < 0) {
            m_consecutiveInputStalls++;
            Warn("no free input buffer for 100 ms, the decoder is falling behind",
                 rc::StrFormat("status=%lld frame=%u data=%zu attempts=50 timeoutMs=100 stalls=%d",
                               static_cast<long long>(index), p.frameIndex, p.data.size(), m_consecutiveInputStalls)
                     .c_str());
            if (m_consecutiveInputStalls >= 15) {
                Fail("decoder stalled (consecutive input timeouts)",
                     rc::StrFormat("stalls=%d frame=%u", m_consecutiveInputStalls, p.frameIndex).c_str());
                break;
            }
            // This frame never reaches the decoder, so force a full IDR before resuming.
            // Do not arm fedNs/firstFedNs here: the watchdog treats a never-fed decoder as
            // innocent, and 15 consecutive input timeouts already Fail() a stuck input path.
            std::lock_guard lock(m_mutex);
            m_queue.clear();
            m_chain.OnQueueEviction();
            m_needKeyframe = true;
            continue;
        }
        size_t capacity = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(m_codecHandle, size_t(index), &capacity);
        const size_t n = std::min(capacity, p.data.size());
        if (!buf || capacity == 0 || p.data.size() > capacity) {
            consecutiveInputBufferErrors++;
            Warn(!buf || capacity == 0 ? "queue-in empty input buffer" : "queue-in bitstream exceeds input buffer",
                 rc::StrFormat("frame=%u index=%zu buffer=%p capacity=%zu data=%zu copied=%zu", p.frameIndex,
                               size_t(index), static_cast<void*>(buf), capacity, p.data.size(), n)
                     .c_str());
            const media_status_t returnStatus =
                AMediaCodec_queueInputBuffer(m_codecHandle, size_t(index), 0, 0, uint64_t(p.frameIndex), 0);
            if (returnStatus != AMEDIA_OK) {
                Fail("queueInputBuffer empty-buffer return failed",
                     rc::StrFormat("status=%d frame=%u index=%zu", int(returnStatus), p.frameIndex, size_t(index)).c_str());
                break;
            }
            if (consecutiveInputBufferErrors >= 3) {
                Fail(!buf || capacity == 0 ? "decoder repeatedly returned empty input buffer"
                                           : "bitstream repeatedly exceeds decoder input buffer",
                     rc::StrFormat("errors=%d frame=%u capacity=%zu data=%zu", consecutiveInputBufferErrors,
                                   p.frameIndex, capacity, p.data.size())
                         .c_str());
                break;
            }
            std::lock_guard lock(m_mutex);
            m_queue.clear();
            m_chain.OnQueueEviction();
            m_needKeyframe = true;
            continue;
        }
        if (n > 0) std::memcpy(buf, p.data.data(), n);
        const media_status_t queueStatus =
            AMediaCodec_queueInputBuffer(m_codecHandle, size_t(index), 0, n, uint64_t(p.frameIndex), 0);
        if (queueStatus != AMEDIA_OK) {
            Fail("queueInputBuffer failed",
                 rc::StrFormat("status=%d frame=%u index=%zu offset=0 size=%zu capacity=%zu data=%zu pts=%u",
                               int(queueStatus), p.frameIndex, size_t(index), n, capacity, p.data.size(), p.frameIndex)
                     .c_str());
            break;
        }
        m_consecutiveInputStalls = 0;
        consecutiveInputBufferErrors = 0;
        const int64_t queuedNs = rc::NowNs();
        // ROUND32 H1: "the stream is live" for the watchdog - a decoder nobody fed recently is idle,
        // not broken, and must not be rebuilt on a timer.
        m_fedNs.store(queuedNs, std::memory_order_relaxed);
        int64_t firstFedExpected = 0;
        m_firstFedNs.compare_exchange_strong(firstFedExpected, queuedNs, std::memory_order_relaxed);
        const uint32_t prevQueued = m_lastQueued.load(std::memory_order_relaxed);
        const bool frameIndexRewound = (prevQueued != 0 && int32_t(p.frameIndex - prevQueued) <= 0);
        {
            std::lock_guard lock(m_statsMutex);
            if (frameIndexRewound) {
                m_inputTimes.clear();
                m_pendingSinceNs.store(0, std::memory_order_relaxed);
                // A rewound frame index starts a fresh generation: the decode-time averages must not
                // keep summing frames from the previous generation (a reconnect/rebuild would skew
                // them). Reset the sums and their counts together, mirroring the Shutdown reset.
                m_decodeMsSum = 0;
                m_decodeCount = 0;
                m_exclDecodeMsSum = 0;
                m_exclDecodeCount = 0;
            }
            const uint32_t ahead = uint32_t(m_inputTimes.size());
            m_inputTimes[int64_t(p.frameIndex)] = {queuedNs, ahead};
            while (m_inputTimes.size() > 64) m_inputTimes.erase(m_inputTimes.begin());
            int64_t expected = 0;
            m_pendingSinceNs.compare_exchange_strong(expected, queuedNs, std::memory_order_relaxed);
        }
        {
            std::lock_guard lock(m_mutex);
            m_chain.OnCodecQueued(p.frameIndex);
        }
        m_lastQueued = p.frameIndex;
    }
}

void VideoDecoder::OutputLoop() {
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort
    int64_t lastOutputNs = 0;
    while (m_running) {
        AMediaCodecBufferInfo info;
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(m_codecHandle, &info, 10000);
        const int64_t now = rc::NowNs();
        if (index >= 0) {
            double frameDecodeMs = -1;
            {
                std::lock_guard lock(m_statsMutex);
                const int64_t decodedKey = int64_t(info.presentationTimeUs);
                auto it = m_inputTimes.find(decodedKey);
                if (it != m_inputTimes.end()) {
                    frameDecodeMs = rc::NsToMs(now - it->second.queuedNs);
                    m_decodeMsSum += frameDecodeMs;
                    m_decodeMsMax = std::max(m_decodeMsMax, frameDecodeMs);
                    m_decodeCount++;
                    if (it->second.ahead == 0) {
                        m_exclDecodeMsSum += frameDecodeMs;
                        m_exclDecodeCount++;
                    }
                    m_inputTimes.erase(m_inputTimes.begin(), std::next(it));
                } else if (info.size != 0 && !m_inputTimes.empty() && decodedKey <= m_inputTimes.rbegin()->first) {
                    m_inputTimes.erase(m_inputTimes.begin(), m_inputTimes.upper_bound(decodedKey));
                }
                m_pendingSinceNs.store(m_inputTimes.empty() ? 0 : m_inputTimes.begin()->second.queuedNs,
                                       std::memory_order_relaxed);
            }
            // R3: the per-frame cost feeds the diagnostics quantiles (outside the stats lock).
            if (frameDecodeMs >= 0 && m_decodeSampleSink) m_decodeSampleSink(frameDecodeMs);
            {
                std::lock_guard lock(m_mutex);
                auto it = m_infos.find(info.presentationTimeUs);
                if (it != m_infos.end()) it->second.decodedNs = now;
            }
            if (info.size != 0) {
                lastOutputNs = now;
                const int64_t prevProgress = m_progressNs.exchange(now, std::memory_order_relaxed);
                // First picture after the last readable one starts the NotReadable clock; a pause
                // in the codec's output (idle/paused stream) restarts it on the next picture. A
                // picture from before an idle gap says nothing about the hand-over after it. A
                // successful Latch() clears the clock again (store-release / acquire in the stall check).
                if (m_lastReadableNs.load(std::memory_order_acquire) > 0) {
                    const int64_t anchor = m_unreadableSinceNs.load(std::memory_order_relaxed);
                    const bool outputGap =
                        prevProgress == 0 || now < prevProgress || now - prevProgress > kDecoderOutputGapNs;
                    if (anchor == 0 || outputGap) {
                        m_unreadableSinceNs.store(now, std::memory_order_release);
                    }
                }
                std::lock_guard lock(m_heldMutex);
                m_held.push_back(size_t(index));
                // ROUND32 H1: only a buffer that carries a picture counts as an output. An empty or
                // end-of-stream buffer is not a picture, and counting one used to disarm the
                // "no first picture" watchdog - which is the state where the component was
                // configured and never decoded anything at all.
                if (!m_decoded.fetch_add(1, std::memory_order_relaxed)) {
                    m_firstPictureNs.store(now, std::memory_order_relaxed);
                    RC_LOGI("Decoder %s %dx%d: first frame decoded", Mime(m_codec), m_width, m_height);
                }
            } else {
                const media_status_t releaseStatus =
                    AMediaCodec_releaseOutputBuffer(m_codecHandle, size_t(index), false);
                if (releaseStatus != AMEDIA_OK) {
                    Fail("releaseOutputBuffer failed",
                         rc::StrFormat("status=%d index=%lld pts=%llu size=%d flags=%u render=0", int(releaseStatus),
                                       static_cast<long long>(index),
                                       static_cast<unsigned long long>(info.presentationTimeUs), int(info.size),
                                       uint32_t(info.flags))
                             .c_str());
                    break;
                }
            }
        } else if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* f = AMediaCodec_getOutputFormat(m_codecHandle);
            if (!f) {
                Warn("AMediaCodec_getOutputFormat returned null");
            } else {
                const char* formatText = AMediaFormat_toString(f);
                RC_LOGI("Decoder output format: %s", formatText ? formatText : "?");
                AMediaFormat_delete(f);
            }
        } else if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER && index != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            Fail("dequeueOutputBuffer returned an error",
                 rc::StrFormat("status=%lld queuedFrame=%u", static_cast<long long>(index), m_lastQueued.load()).c_str());
            break;
        }
        // ROUND32 H1: the stall verdict on every pass, not only on TRY_AGAIN_LATER. The old check sat
        // in that one branch, so a component that loops on OUTPUT_FORMAT_CHANGED /
        // OUTPUT_BUFFERS_CHANGED - or one that hands back empty buffers forever, which is what a
        // refused profile looks like - was never evaluated: the decoder sat configured, black, and
        // App::RecoverFailedDecoders() (which needs Failed()) never ran the downgrade chain.
        CheckDecoderStall(now);
        if (!m_running || Failed()) break;
        std::lock_guard lock(m_heldMutex);
        HandOver();
        if (Failed()) break;
    }
}

// Decoded pictures go to the image reader one at a time, in order, each once the one before
// was taken. The reader keeps only the newest picture not yet taken: handed over as decoded,
// two finished between the same two displays (one a little late, the next on time) lost the
// late one, and the display before repeated its picture. A skip and a stutter together,
// several times a second on Wi-Fi. Now the newer one waits in the decoder for the next display.
// That keeps the stream a frame behind until a display comes without a new picture; Latch
// skips one to catch up when that lasts. Called with m_heldMutex held.
void VideoDecoder::HandOver() {
    if (m_held.empty()) return;
    // ROUND18 L5: the depth at which the oldest decoded pictures are dropped.
    // Configurable; default 2 = the behaviour before this field. Dropping from the
    // OUTPUT side (already-decoded pictures) cannot break the reference chain, so
    // it never smears the picture - the cost is only a skipped/held frame.
    // Evict excess held buffers even while AImageReader holds a pending frame so the
    // MediaCodec output pool stays bounded and never back-pressures InputLoop().
    while (m_held.size() > StaleDropThreshold()) {
        const size_t index = m_held.front();
        const media_status_t releaseStatus = AMediaCodec_releaseOutputBuffer(m_codecHandle, index, false);
        if (releaseStatus != AMEDIA_OK) {
            Fail("releaseOutputBuffer failed",
                 rc::StrFormat("status=%d index=%zu render=0 held=%zu staleDropThreshold=%u", int(releaseStatus), index,
                               m_held.size(), StaleDropThreshold())
                     .c_str());
            return;
        }
        m_held.pop_front();
        m_staleDropped.fetch_add(1, std::memory_order_relaxed);
        m_skipped++;
    }
    const int64_t now = rc::NowNs();
    // A picture handed over but never taken (the reader dropped it): don't wait for it forever.
    if (m_inReaderSinceNs && now - m_inReaderSinceNs > 100'000'000LL) m_inReaderSinceNs = 0;
    if (m_inReaderSinceNs) return;
    const size_t index = m_held.front();
    const media_status_t releaseStatus = AMediaCodec_releaseOutputBuffer(m_codecHandle, index, true);
    if (releaseStatus != AMEDIA_OK) {
        Fail("releaseOutputBuffer failed",
             rc::StrFormat("status=%d index=%zu render=1 held=%zu staleDropThreshold=%u", int(releaseStatus), index,
                           m_held.size(), StaleDropThreshold())
                 .c_str());
        return;
    }
    m_held.pop_front();
    m_inReaderSinceNs = now;
}

void VideoDecoder::ReleaseImage(AImage* image, EGLImageKHR egl, GLsync fence) {
    if (fence && eglGetCurrentContext() != EGL_NO_CONTEXT) glDeleteSync(fence);
    if (egl != EGL_NO_IMAGE_KHR && pDestroyImage) {
        EGLDisplay display = eglGetCurrentDisplay();
        if (display == EGL_NO_DISPLAY) display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display != EGL_NO_DISPLAY)
            pDestroyImage(display, egl);
    }
    if (image) AImage_delete(image);
}

bool VideoDecoder::Latch(DecodedFrameInfo& out) {
    if (!m_reader) return false;
    auto drainRetired = [&](bool preAcquire) {
        while (!m_retired.empty()) {
            auto& front = m_retired.front();
            const size_t effectiveCount =
                preAcquire ? (m_retired.size() + (m_image ? 1u : 0u)) : m_retired.size();
            const bool needSlot = preAcquire && effectiveCount >= size_t(m_readerMaxImages);
            const int64_t waitNs =
                (preAcquire && !needSlot) ? 0LL : ImageRetireWaitNs(effectiveCount, m_readerMaxImages);
            bool fenceSignaled = false;
            if (front.fence) {
                const GLenum wait = glClientWaitSync(front.fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                                                     waitNs > 0 ? uint64_t(waitNs) : 0u);
                fenceSignaled = (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED);
            }
            const RetireAction action =
                (preAcquire && !needSlot)
                    ? (fenceSignaled ? RetireAction::ReleaseNow : RetireAction::WaitRetryLater)
                    : DecideImageRetireAction(effectiveCount, m_readerMaxImages, front.fence != nullptr, fenceSignaled);
            if (action == RetireAction::WaitRetryLater) break;
            if (action == RetireAction::FinishAndRelease) {
                static int64_t s_lastTimeoutWarnNs = 0;
                const int64_t nowNs = rc::NowNs();
                if (!s_lastTimeoutWarnNs || nowNs - s_lastTimeoutWarnNs >= 5'000'000'000LL) {
                    s_lastTimeoutWarnNs = nowNs;
                    RC_LOGW("VideoDecoder: glFinish before image reclaim at queue limit (retired=%zu, maxImages=%d)",
                            m_retired.size(), m_readerMaxImages);
                }
                // glFinish kept by default (r33 audit evaluation, conservative): this branch fires
                // only at the reader's queue limit, after the GLsync fence wait above already
                // signaled or timed out. Replacing the finish with another bounded client-wait would
                // still block the GL thread, and a two-slot drop-old retire needs its own buffer-pool
                // rework; finishing here conservatively prevents the decoder overwriting a CTU row
                // the shader is still sampling. Revisit in r34 if the fence path proves sufficient.
                glFinish();
            }
            ReleaseImage(front.image, front.egl, front.fence);
            m_retired.pop_front();
        }
    };
    drainRetired(true);
    // ROUND32 H1: the watchdog only judges "pictures never reached the reader" while somebody is
    // actually asking for frames, so count the polls here rather than assume a display loop.
    // Timestamp first, then publish the count: a reader that sees polled > 0 must also see
    // firstPollNs (paired with the acquire load in CheckDecoderStall).
    {
        int64_t noPollYet = 0;
        m_firstPollNs.compare_exchange_strong(noPollYet, rc::NowNs(), std::memory_order_relaxed);
    }
    m_polled.fetch_add(1, std::memory_order_release);
    AImage* image = nullptr;
    const media_status_t acquireStatus = AImageReader_acquireLatestImage(m_reader, &image);
    if (acquireStatus != AMEDIA_OK) {
        // No new picture is the normal result between decoder outputs, not a warning.
        const int acquireCode = int(acquireStatus);
        if (acquireCode != int(AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) &&
            acquireCode != int(AMEDIACODEC_INFO_TRY_AGAIN_LATER))
            Warn("acquireLatestImage failed",
                 rc::StrFormat("status=%d image=%p", int(acquireStatus), static_cast<void*>(image)).c_str());
        return false;
    }
    if (!image) return false;
    int waiting = 0;
    {
        // Room in the reader again: the next picture the decoder holds goes in (see HandOver).
        std::lock_guard lock(m_heldMutex);
        m_inReaderSinceNs = 0;
        // A newer picture already decoded while this one is shown: the stream runs a frame
        // behind. After 500 ms of that at every display, skip a picture to catch up: the next
        // display then shows one decoded after it (no repeat, as one is decoded before each).
        // Not while that is held off (HoldCatchUp).
        const int64_t now = rc::NowNs();
        waiting = int(m_held.size());
        if (m_held.empty()) {
            m_behindSinceNs = 0;
        } else if (!m_behindSinceNs) {
            m_behindSinceNs = now;
        } else if (now - m_behindSinceNs > 500'000'000LL && now >= m_catchUpHeldUntilNs) {
            const size_t dropped = CatchUpDropCount(m_held.size());
            for (size_t i = 0; i < dropped && !m_held.empty(); ++i) {
                const size_t index = m_held.front();
                const media_status_t releaseStatus =
                    AMediaCodec_releaseOutputBuffer(m_codecHandle, index, false);
                if (releaseStatus != AMEDIA_OK) {
                    Fail("releaseOutputBuffer failed",
                         rc::StrFormat("status=%d index=%zu render=0 dropped=%zu held=%zu",
                                       int(releaseStatus), index, dropped, m_held.size())
                             .c_str());
                    break;
                }
                m_held.pop_front();
                m_catchUpDropped.fetch_add(1, std::memory_order_relaxed);
                m_skipped++;
            }
            m_behindSinceNs = 0;
        }
        if (!Failed()) HandOver();
    }
    if (Failed()) {
        ReleaseImage(image, nullptr);
        return false;
    }
    AHardwareBuffer* hb = nullptr;
    const media_status_t bufferStatus = AImage_getHardwareBuffer(image, &hb);
    if (bufferStatus != AMEDIA_OK || !hb)
        Warn("a decoded picture has no hardware buffer to show",
             rc::StrFormat("status=%d eglError=0x%x buffer=%p image=%p", int(bufferStatus),
                           static_cast<unsigned>(eglGetError()), static_cast<void*>(hb), static_cast<void*>(image))
                 .c_str());
    if (!pCreateImage || !pGetNativeClientBuffer || !pImageTargetTexture)
        Warn("EGL import procedure unavailable",
             rc::StrFormat("eglError=0x%x createImage=%d nativeClientBuffer=%d imageTargetTexture=%d",
                           static_cast<unsigned>(eglGetError()), int(pCreateImage != nullptr),
                           int(pGetNativeClientBuffer != nullptr), int(pImageTargetTexture != nullptr))
                 .c_str());
    if (!hb || !pCreateImage || !pGetNativeClientBuffer || !pImageTargetTexture) {
        AImage_delete(image);
        return false;
    }
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(hb, &desc);
    if (!desc.width || !desc.height) {
        Warn("decoded image has an empty hardware buffer",
             rc::StrFormat("width=%u height=%u", desc.width, desc.height).c_str());
        AImage_delete(image);
        return false;
    }
    AImageCropRect crop{0, 0, int32_t(desc.width), int32_t(desc.height)};
    const media_status_t cropStatus = AImage_getCropRect(image, &crop);
    if (cropStatus != AMEDIA_OK ||
        !IsValidDecodedCrop(desc.width, desc.height, crop.left, crop.top, crop.right, crop.bottom)) {
        Warn("decoded image crop invalid",
             rc::StrFormat("status=%d width=%u height=%u crop=%d,%d-%d,%d", int(cropStatus), desc.width, desc.height,
                           crop.left, crop.top, crop.right, crop.bottom)
                 .c_str());
        crop = {0, 0, int32_t(desc.width), int32_t(desc.height)};
    }
    const float W = float(desc.width), H = float(desc.height);
    // Crop edges beside padding carry half-texel insets; publish them only after EGL import succeeds.
    const float x0 = (crop.left + (crop.left > 0 ? 0.5f : 0.f)) / W;
    const float y0 = (crop.top + (crop.top > 0 ? 0.5f : 0.f)) / H;
    const float x1 = (crop.right - (uint32_t(crop.right) < desc.width ? 0.5f : 0.f)) / W;
    const float y1 = (crop.bottom - (uint32_t(crop.bottom) < desc.height ? 0.5f : 0.f)) / H;
    const float nextCrop[4] = {x0, y0, x1 - x0, y1 - y0};
    const EGLDisplay display = eglGetCurrentDisplay();
    EGLClientBuffer clientBuffer = display != EGL_NO_DISPLAY ? pGetNativeClientBuffer(hb) : nullptr;
    if (!clientBuffer) {
        Warn("decoded picture had no EGL client buffer",
             rc::StrFormat("display=%d width=%d height=%d buffer=%p", int(display != EGL_NO_DISPLAY), m_width,
                           m_height, static_cast<void*>(hb))
                 .c_str());
        AImage_delete(image);
        return false;
    }
    const EGLint attribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR egl = pCreateImage(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, attribs);
    if (egl == EGL_NO_IMAGE_KHR) {
        Warn("couldn't turn a decoded picture into a texture",
             rc::StrFormat("eglError=0x%x width=%d height=%d buffer=%p", static_cast<unsigned>(eglGetError()),
                           m_width, m_height, static_cast<void*>(hb))
                 .c_str());
        AImage_delete(image);
        return false;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, Texture());
    pImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, egl);
    const auto geometry = Geometry();
    if (geometry.width != int(desc.width) || geometry.height != int(desc.height) ||
        std::memcmp(nextCrop, geometry.crop, sizeof(nextCrop)) != 0) {
        RC_LOGI("Decoder output %ux%u, visible %d,%d-%d,%d", desc.width, desc.height, crop.left, crop.top,
                crop.right, crop.bottom);
    }
    PublishTextureGeometry(Texture(), int(desc.width), int(desc.height), nextCrop);
    // Count a picture as readable only after the EGL import succeeded. An acquire that
    // later fails import must not disarm the NotReadable watchdog.
    // Order: timestamp, clear the unreadable anchor, then publish readable (release) so a stall
    // check that sees readable > 0 also sees the cleared anchor.
    m_lastReadableNs.store(rc::NowNs(), std::memory_order_relaxed);
    m_unreadableSinceNs.store(0, std::memory_order_release);
    m_readable.fetch_add(1, std::memory_order_release);

    // Keep previously bound images alive until the GPU has finished sampling them.
    // On Adreno / QCOM OMX (UBWC 10-bit), returning an AImage before GPU reads complete
    // lets the hardware decoder overwrite top CTU rows while the shader is still reading.
    if (m_image) {
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!fence) {
            static int64_t s_lastFenceWarnNs = 0;
            const int64_t nowNs = rc::NowNs();
            if (!s_lastFenceWarnNs || nowNs - s_lastFenceWarnNs >= 5'000'000'000LL) {
                s_lastFenceWarnNs = nowNs;
                RC_LOGW("VideoDecoder: glFenceSync returned 0; falling back to queue-depth retirement");
            }
        }
        m_retired.push_back({m_image, m_eglImage, fence});
    }
    if (m_retired.size() > 1) drainRetired(false);
    m_image = image;
    m_eglImage = egl;
    int64_t ts = 0;
    const media_status_t timestampStatus = AImage_getTimestamp(image, &ts);
    const int64_t pts = ts / 1000;
    if (timestampStatus != AMEDIA_OK)
        Warn("AImage_getTimestamp failed",
             rc::StrFormat("status=%d timestamp=%lld pts=%lld width=%u height=%u", int(timestampStatus),
                           static_cast<long long>(ts), static_cast<long long>(pts), desc.width, desc.height)
                 .c_str());
    std::lock_guard lock(m_mutex);
    auto it = m_infos.find(pts);
    if (it != m_infos.end()) {
        out = it->second;
        m_infos.erase(m_infos.begin(), std::next(it));
    } else {
        Warn("metadata missing for decoded frame",
             rc::StrFormat("pts=%lld timestamp=%lld queuedFrame=%u width=%u height=%u", static_cast<long long>(pts),
                           static_cast<long long>(ts), m_lastQueued.load(), desc.width, desc.height)
                 .c_str());
        out = {};
        out.frameIndex = uint32_t(pts);
    }
    out.waiting = waiting;
    return true;
}

}  // namespace rv
