// NVIDIA NVENC (Video Codec SDK 13 API, loaded dynamically from the driver).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "encoder.h"
#include "encode_time_budget.h"
#include "nvenc/nvEncodeAPI.h"
#include "rc/fovea_qp.h"
#include "rc/fps_ladder.h"
#include "rc/platform.h"
#include "rc/stream_profile.h"

namespace rcs {

namespace {

using CreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
using MaxVersionFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);

bool CadenceFillExperiment() {
    static const bool enabled = [] {
        char text[16]{};
        const DWORD n = GetEnvironmentVariableA("RINCAST_CADENCE_FILL", text, sizeof(text));
        if (n == 0 || n >= sizeof(text)) return false;
        size_t i = 0;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '1') return false;
        ++i;
        while (text[i] == ' ' || text[i] == '\t') ++i;
        if (text[i] != '\0') return false;
        RC_LOGI("NVENC: cadence fill experiment enabled (RINCAST_CADENCE_FILL=1)");
        return true;
    }();
    return enabled;
}

const char* LastErrorString(const NV_ENCODE_API_FUNCTION_LIST& api, void* encoder) {
    // The driver owns the returned pointer and may reuse that storage. Copy it
    // before the next NVENC call or log line can observe a torn string.
    thread_local std::string copy;
    if (!api.nvEncGetLastErrorString || !encoder) return "unknown";
    const char* err = api.nvEncGetLastErrorString(encoder);
    if (!err || !err[0]) return "unknown";
    copy = err;
    return copy.c_str();
}

struct ScopedUnmap {
    const NV_ENCODE_API_FUNCTION_LIST& api;
    void* encoder;
    NV_ENC_INPUT_PTR resource;
    ~ScopedUnmap() {
        if (encoder && resource) api.nvEncUnmapInputResource(encoder, resource);
    }
};

struct ScopedUnlock {
    const NV_ENCODE_API_FUNCTION_LIST& api;
    void* encoder;
    NV_ENC_OUTPUT_PTR bitstream;
    ~ScopedUnlock() {
        if (encoder && bitstream) api.nvEncUnlockBitstream(encoder, bitstream);
    }
};

struct NvencLib {
    HMODULE module = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    bool ok = false;

    static NvencLib& Get() {
        static NvencLib lib = [] {
            NvencLib l;
            l.module = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!l.module) return l;
            auto cleanup = [&] {
                if (l.module) {
                    FreeLibrary(l.module);
                    l.module = nullptr;
                }
                l.api = {};
                l.ok = false;
            };
            auto maxVersion = reinterpret_cast<MaxVersionFn>(GetProcAddress(l.module, "NvEncodeAPIGetMaxSupportedVersion"));
            auto create = reinterpret_cast<CreateInstanceFn>(GetProcAddress(l.module, "NvEncodeAPICreateInstance"));
            if (!maxVersion || !create) {
                cleanup();
                return l;
            }
            uint32_t version = 0;
            if (maxVersion(&version) != NV_ENC_SUCCESS) {
                cleanup();
                return l;
            }
            const uint32_t required = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
            if (version < required) {
                RC_LOGW("NVENC driver API %u.%u is older than required %u.%u; update the NVIDIA driver", version >> 4,
                        version & 15, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
                cleanup();
                return l;
            }
            l.api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
            const bool created = create(&l.api) == NV_ENC_SUCCESS;
            l.ok = created && l.api.nvEncOpenEncodeSessionEx && l.api.nvEncGetEncodeGUIDCount &&
                   l.api.nvEncGetEncodeGUIDs && l.api.nvEncGetEncodeCaps && l.api.nvEncGetEncodePresetConfigEx &&
                   l.api.nvEncInitializeEncoder && l.api.nvEncCreateBitstreamBuffer &&
                   l.api.nvEncDestroyBitstreamBuffer && l.api.nvEncEncodePicture && l.api.nvEncLockBitstream &&
                   l.api.nvEncUnlockBitstream && l.api.nvEncRegisterResource && l.api.nvEncUnregisterResource &&
                   l.api.nvEncMapInputResource && l.api.nvEncUnmapInputResource && l.api.nvEncReconfigureEncoder &&
                   l.api.nvEncInvalidateRefFrames && l.api.nvEncDestroyEncoder;
            if (!l.ok) cleanup();
            return l;
        }();
        return lib;
    }
};

GUID CodecGuid(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return NV_ENC_CODEC_H264_GUID;
        case rc::VideoCodec::HEVC: return NV_ENC_CODEC_HEVC_GUID;
        case rc::VideoCodec::AV1: return NV_ENC_CODEC_AV1_GUID;
    }
    return NV_ENC_CODEC_HEVC_GUID;
}

constexpr uint32_t CodecQpScale(rc::VideoCodec codec) {
    return codec == rc::VideoCodec::AV1 ? 4u : 1u;
}

constexpr uint32_t CodecQpMaxLimit(rc::VideoCodec codec) {
    return codec == rc::VideoCodec::AV1 ? 255u : 51u;
}

constexpr uint32_t CodecDefaultMaxQp(rc::VideoCodec codec) {
    return codec == rc::VideoCodec::AV1 ? 184u : 44u;
}

uint32_t ScaleQpForCodec(uint32_t rawQp, rc::VideoCodec codec) {
    const uint32_t maxLimit = CodecQpMaxLimit(codec);
    const uint32_t scaled =
        (codec == rc::VideoCodec::AV1 && rawQp <= 51u) ? (rawQp * CodecQpScale(codec)) : rawQp;
    return std::clamp<uint32_t>(scaled, 1u, maxLimit);
}

int StaticFoveaMaxDelta(rc::VideoCodec codec, uint32_t bitrateKbps) {
    const int qpScale = int(CodecQpScale(codec));
    if (bitrateKbps <= 100000u) return 6 * qpScale;
    if (bitrateKbps <= 160000u) return 3 * qpScale;
    return 0;
}

void* OpenSession(ID3D11Device* device) {
    if (!device) return nullptr;
    auto& lib = NvencLib::Get();
    if (!lib.ok) return nullptr;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params{};
    params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    params.device = device;
    params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    params.apiVersion = NVENCAPI_VERSION;
    void* encoder = nullptr;
    if (lib.api.nvEncOpenEncodeSessionEx(&params, &encoder) != NV_ENC_SUCCESS) return nullptr;
    return encoder;
}

int GetCap(void* encoder, GUID codec, NV_ENC_CAPS cap) {
    if (!encoder) return 0;
    NV_ENC_CAPS_PARAM p{};
    p.version = NV_ENC_CAPS_PARAM_VER;
    p.capsToQuery = cap;
    int value = 0;
    if (NvencLib::Get().api.nvEncGetEncodeCaps(encoder, codec, &p, &value) != NV_ENC_SUCCESS) return 0;
    return value;
}

class NvencEncoder final : public VideoEncoder {
   public:
    ~NvencEncoder() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        DestroyLocked();
    }

    const char* Name() const override { return "NVENC"; }
    // The rolling 5 s window the ENC 5s line already summarises - read, never reset here.
    // Invalid NVENC samples never enter this mean; no valid sample => -1 (unknown).
    float AverageQp() const override { return m_cachedAvgQp.load(std::memory_order_relaxed); }
    // Lock/wait duration of the most recent encoded frame (ms), stripping ReconfigureRate,
    // Register/Map, and memcpy overhead from PresetLatencyGate (-1 if none yet).
    double LastEncodeGpuWaitMs() const override { return m_lastGpuWaitMs; }

    bool Init(ID3D11Device* device, const EncoderConfig& config) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        DestroyLocked();
        EncoderConfig sanitized = config;
        if (!device || !ValidateAndSanitizeEncoderConfig(sanitized)) {
            RC_LOGE("NVENC: invalid device or dimensions (%ux%u)", config.width, config.height);
            return false;
        }
        m_config = sanitized;
        m_fillGate.Reset();
        m_device = device;
        auto& api = NvencLib::Get().api;
        m_encoder = OpenSession(device);
        if (!m_encoder) {
            RC_LOGE("NVENC: could not open session");
            DestroyLocked();
            return false;
        }
        const GUID codec = CodecGuid(m_config.codec);
        // Detect GPU architecture for automatic preset optimization
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        bool isModernRtx = false;
        if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&desc))) {
            const wchar_t* name = desc.Description;
            if (wcsstr(name, L"RTX") != nullptr) {
                isModernRtx = true;
            }
        }
        // Preset and tuning: built-in is the streaming choice.
        // Choose initial VR preset from pixel throughput, 10-bit overhead, and NVENC engine count
        // so high-res 90 Hz 10-bit streams on single-engine GPUs start in budget instead of
        // stuttering through a mid-session P3 -> P2 rebuild.
        const int engines = GetCap(m_encoder, codec, NV_ENC_CAPS_NUM_ENCODER_ENGINES);
        const uint64_t pixels = uint64_t(m_config.width) * m_config.height;
        const double nominalFps = m_config.fps > 0.0f ? double(m_config.fps) : 90.0;
        const double pixelsPerSec = double(pixels) * nominalFps;
        const bool highThroughput = pixelsPerSec >= 600e6;
        // Two or more NVENC engines encode one frame in strips together: roughly halves
        // the encode time of large VR frames.
        // Strips cut vertical intra/motion prediction, so avoid them in the 30-60 Mbps mid-bitrate
        // regime unless pixel throughput exceeds single-engine headroom.
        // Compute split before choosing the initial preset so dual-NVENC GPUs only get the
        // multi-engine throughput discount when split-frame encoding is actually enabled.
        const bool split = m_config.splitFrame && engines > 1 &&
                           m_config.codec != rc::VideoCodec::H264 &&
                           pixels >= 2560ull * 1440 &&
                           (m_config.bitrateKbps >= 60000 || (m_config.bitrateKbps >= 30000 && highThroughput));
        static const GUID* const kPresets[] = {
            nullptr,
            &NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID,
            &NV_ENC_PRESET_P4_GUID, &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID,
            &NV_ENC_PRESET_P7_GUID,
        };
        // Record whether the preset came from the user before the loop below overwrites
        // m_config.preset with the chosen level; the split fallback must honor an explicit
        // preset and only re-run the automatic choice against a single engine.
        const bool userPreset = m_config.preset > 0 && m_config.preset <= 7;
        const int autoPresetNum = ChooseInitialNvencPreset(m_config.desktop, isModernRtx, split ? engines : 1,
                                                           m_config.width, m_config.height, m_config.fps, m_config.tenBit);
        const GUID autoPreset = *kPresets[std::clamp(autoPresetNum, 1, 7)];
        GUID preset = userPreset ? *kPresets[m_config.preset] : autoPreset;
        for (int i = 1; i <= 7; ++i) {
            if (preset == *kPresets[i]) m_config.preset = i;
        }

        const NV_ENC_TUNING_INFO autoTuning =
            m_config.desktop ? NV_ENC_TUNING_INFO_LOW_LATENCY : NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        const NV_ENC_TUNING_INFO tuning =
            m_config.tuning == 1   ? NV_ENC_TUNING_INFO_LOW_LATENCY
            : m_config.tuning == 2 ? NV_ENC_TUNING_INFO_HIGH_QUALITY
                                   : autoTuning;

        NV_ENC_PRESET_CONFIG presetConfig{};
        presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
        presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;
        if (api.nvEncGetEncodePresetConfigEx(m_encoder, codec, preset, tuning, &presetConfig) != NV_ENC_SUCCESS) {
            RC_LOGE("NVENC: preset query failed (codec unsupported?)");
            DestroyLocked();
            return false;
        }
        const bool useSlices = m_config.sliceCount > 1 && !m_config.desktop && m_config.bitrateKbps >= 40000 && !split;
        // Loss recovery: keep a few older frames as references so a loss can be answered
        // by invalidating the lost ones instead of sending a keyframe (5-10x the size).
        // H.264 decoders on Android cope badly with the resulting frame-number gaps, and
        // multi-slice HEVC can tear on non-IDR reference invalidation (force IDR instead).
        // Split-frame dual-NVENC is also held off RPI until a real-device A/B validates the
        // combination (r33 T2.4, conservative): it degrades to the same keyframe recovery.
        m_canInvalidate = NvencCanUseRefInvalidation(
            m_config.codec, useSlices, split,
            GetCap(m_encoder, codec, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0);
        bool useTwoRefs = m_canInvalidate && (m_config.preset >= 3 || engines > 1) && kDpbFrames >= 2;
        const NV_ENC_BIT_DEPTH depth = m_config.tenBit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        uint32_t appliedMinQp = 0;

        // Rebuild m_encodeConfig from the preset baseline plus every override below. Shared by
        // the initial setup and the split fallback, where the automatic preset may move once
        // split-frame encoding is dropped and a fresh preset config must be queried again.
        auto applyPresetConfig = [&]() {
            m_encodeConfig = presetConfig.presetCfg;
            m_encodeConfig.version = NV_ENC_CONFIG_VER;
            m_encodeConfig.gopLength = NVENC_INFINITE_GOPLENGTH;
            m_encodeConfig.frameIntervalP = 1;
            auto& rc = m_encodeConfig.rcParams;
            // CBR spent the whole budget even on a still menu: rate control drove QP down
            // until the frame was big enough, and the needless bytes queued on the way to
            // the headset. VBR with maxBitRate == the ceiling lets a simple frame cost what
            // it costs and still lets a complex one use the full budget. See stream_profile.h.
            m_cappedVbr = m_config.cappedVbr;
            rc.rateControlMode = m_cappedVbr ? NV_ENC_PARAMS_RC_VBR : NV_ENC_PARAMS_RC_CBR;
            // Keep single-pass in VR: quarter-res two-pass adds ~1.5-2.5 ms encode latency that VR
            // needs for render headroom and Wi-Fi jitter, even with a second NVENC engine (the user's
            // explicit twoPass setting still opts in). Desktop streams already set twoPass = !cheapEncode,
            // so honoring m_config.twoPass directly ensures cheapEncode actually disables two-pass on RTX.
            rc.multiPass = m_config.twoPass ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION : NV_ENC_MULTI_PASS_DISABLED;
            ApplyBitrate(m_config.bitrateKbps);
            rc.zeroReorderDelay = 1;
            rc.enableAQ = m_config.adaptiveQuant ? 1 : 0;
            if (rc.enableAQ) {
                // Spatial AQ shifts bits INTO flat/dark low-variance areas to reduce banding,
                // so lowering strength 8 -> 6 when foveated delta-QP is active slightly reduces
                // spatial AQ push while delta-QP carries the gaze-aligned weighting. Temporal AQ
                // is desktop-only: in VR ULTRA_LOW_LATENCY it risks extra GPU time or a failed
                // first encoder init (costing a session re-open), so VR keeps spatial AQ alone.
                rc.aqStrength = m_config.foveated ? 6u : 8u;
                const bool canTemporalAq = m_config.desktop && GetCap(m_encoder, codec, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;
                rc.enableTemporalAQ = canTemporalAq ? 1 : 0;
            } else {
                rc.aqStrength = 0;
                rc.enableTemporalAQ = 0;
            }
            // The QP floor is the "spend less on a simple picture" half of capped VBR.
            // Rate control cannot lower QP past it, so a still menu stays small even
            // though averageBitRate still offers the whole ceiling to a complex frame.
            const uint32_t qpMaxLimit = CodecQpMaxLimit(m_config.codec);
            const int minQp = m_config.vbrMinQp < 0 ? int(rc::ProfileParams(m_config.profile).minQp) : m_config.vbrMinQp;
            appliedMinQp = 0;
            if (m_cappedVbr && minQp > 0) {
                rc.enableMinQP = 1;
                appliedMinQp = ScaleQpForCodec(uint32_t(minQp), m_config.codec);
                rc.minQP.qpInterP = rc.minQP.qpInterB = rc.minQP.qpIntra = appliedMinQp;
            }
            // Mild maxQP ceiling under capped VBR prevents sudden blocky collapse during fast head turns
            // while preserving normal VBV rate control headroom.
            if (m_cappedVbr) {
                const uint32_t maxQp = std::clamp<uint32_t>(
                    std::max<uint32_t>(CodecDefaultMaxQp(m_config.codec), appliedMinQp > 0 ? appliedMinQp : 1u),
                    1u, qpMaxLimit);
                rc.enableMaxQP = 1;
                rc.maxQP.qpInterP = rc.maxQP.qpInterB = rc.maxQP.qpIntra = maxQp;
            }
            m_blockSize = m_config.codec == rc::VideoCodec::H264 ? 16 : m_config.codec == rc::VideoCodec::HEVC ? 32 : 64;
            if (m_config.foveated) rc.qpMapMode = NV_ENC_QP_MAP_DELTA;

            switch (m_config.codec) {
                case rc::VideoCodec::H264: {
                    auto& h = m_encodeConfig.encodeCodecConfig.h264Config;
                    h.repeatSPSPPS = 1;
                    h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
                    h.sliceMode = useSlices ? 3 : 0;
                    h.sliceModeData = useSlices ? uint32_t(m_config.sliceCount) : 0;
                    h.h264VUIParameters.videoSignalTypePresentFlag = 1;
                    h.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
                    h.h264VUIParameters.videoFullRangeFlag = 0;
                    h.h264VUIParameters.colourDescriptionPresentFlag = 1;
                    h.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                    h.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
                    h.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
                    // psUV samples each 2x2 block at its centre (0.5, 0.5); signal
                    // chroma_sample_location_type = 1 (centre, ITU-T Annex E) instead of
                    // the default top-left type 0, which adds a half-pixel colour bias.
                    h.h264VUIParameters.chromaSampleLocationFlag = 1;
                    h.h264VUIParameters.chromaSampleLocationTop = 1;
                    h.h264VUIParameters.chromaSampleLocationBot = 1;
                    m_encodeConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
                    break;
                }
                case rc::VideoCodec::HEVC: {
                    auto& h = m_encodeConfig.encodeCodecConfig.hevcConfig;
                    h.repeatSPSPPS = 1;
                    h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
                    h.sliceMode = useSlices ? 3 : 0;
                    h.sliceModeData = useSlices ? uint32_t(m_config.sliceCount) : 0;
                    h.inputBitDepth = depth;
                    h.outputBitDepth = depth;
                    if (m_config.foveated) h.maxCUSize = NV_ENC_HEVC_CUSIZE_32x32;  // the QP map is per 32x32 CTB
                    if (m_canInvalidate) {
                        h.maxNumRefFramesInDPB = kDpbFrames;
                        h.numRefL0 = useTwoRefs ? NV_ENC_NUM_REF_FRAMES_2 : NV_ENC_NUM_REF_FRAMES_1;
                    }
                    h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
                    h.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
                    h.hevcVUIParameters.videoFullRangeFlag = 0;
                    h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
                    h.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                    h.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
                    h.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
                    // psUV samples each 2x2 block at its centre (0.5, 0.5); signal
                    // chroma_sample_location_type = 1 (centre, ITU-T Annex E) instead of
                    // the default top-left type 0, which adds a half-pixel colour bias.
                    h.hevcVUIParameters.chromaSampleLocationFlag = 1;
                    h.hevcVUIParameters.chromaSampleLocationTop = 1;
                    h.hevcVUIParameters.chromaSampleLocationBot = 1;
                    m_encodeConfig.profileGUID = m_config.tenBit ? NV_ENC_HEVC_PROFILE_MAIN10_GUID : NV_ENC_HEVC_PROFILE_MAIN_GUID;
                    break;
                }
                case rc::VideoCodec::AV1: {
                    auto& a = m_encodeConfig.encodeCodecConfig.av1Config;
                    a.repeatSeqHdr = 1;
                    a.idrPeriod = NVENC_INFINITE_GOPLENGTH;
                    a.inputBitDepth = depth;
                    a.outputBitDepth = depth;
                    a.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
                    a.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
                    a.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
                    a.colorRange = 0;
                    a.chromaFormatIDC = 1;
                    // AV1 has no centre-siting enum: 0=unknown, 1=collocated between two
                    // samples, 2=co-located with luma(0,0). 1 is the conventional 4:2:0
                    // siting closest to the block-centre (0.5,0.5) sampling used by psUV.
                    a.chromaSamplePosition = 1;
                    if (useSlices) {
                        a.numTileRows = 2;
                        a.numTileColumns = 1;
                    }
                    if (m_canInvalidate) {
                        a.maxNumRefFramesInDPB = kDpbFrames;
                        a.numFwdRefs = useTwoRefs ? NV_ENC_NUM_REF_FRAMES_2 : NV_ENC_NUM_REF_FRAMES_1;
                    }
                    m_encodeConfig.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
                    break;
                }
            }
        };
        applyPresetConfig();

        m_init = {};
        m_init.version = NV_ENC_INITIALIZE_PARAMS_VER;
        m_init.encodeGUID = codec;
        m_init.presetGUID = preset;
        m_init.tuningInfo = tuning;
        m_init.encodeWidth = m_init.darWidth = m_init.maxEncodeWidth = m_config.width;
        m_init.encodeHeight = m_init.darHeight = m_init.maxEncodeHeight = m_config.height;
        m_init.frameRateNum = RatePlan(0).rateNum;
        m_init.frameRateDen = 1000;
        // 启动时用标称分母；运行期由统一事务同步更新分母、码率及 VBV（D-030）。
        m_init.enablePTD = 1;
        m_init.enableEncodeAsync = 0;
        m_init.encodeConfig = &m_encodeConfig;
        m_init.splitEncodeMode = split ? NV_ENC_SPLIT_AUTO_FORCED_MODE : NV_ENC_SPLIT_AUTO_MODE;
        auto reopenSession = [&]() -> bool {
            api.nvEncDestroyEncoder(m_encoder);
            m_encoder = OpenSession(device);
            if (!m_encoder) {
                RC_LOGE("NVENC: could not reopen session during fallback");
                DestroyLocked();
                return false;
            }
            return true;
        };
        NVENCSTATUS st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        if (st != NV_ENC_SUCCESS && m_init.splitEncodeMode == NV_ENC_SPLIT_AUTO_FORCED_MODE) {
            RC_LOGW("NVENC: initialize with split=1 failed (%d): %s; retrying without split",
                    int(st), LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            // The automatic preset was picked with the split engine count in mind; once split
            // forced mode is unavailable, re-evaluate it against a single engine. An explicit
            // user preset is kept untouched. Only when the level actually moves do we re-query
            // the preset baseline against the reopened session and rebuild the encode config.
            if (!userPreset) {
                const int fallbackPresetNum = ChooseInitialNvencPreset(
                    m_config.desktop, isModernRtx, 1,
                    m_config.width, m_config.height, m_config.fps, m_config.tenBit);
                const GUID fallbackPreset = *kPresets[std::clamp(fallbackPresetNum, 1, 7)];
                if (fallbackPreset != preset) {
                    preset = fallbackPreset;
                    int fallbackLevel = 0;
                    for (int i = 1; i <= 7; ++i) {
                        if (preset == *kPresets[i]) fallbackLevel = i;
                    }
                    m_config.preset = fallbackLevel;
                    presetConfig = {};
                    presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
                    presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;
                    if (api.nvEncGetEncodePresetConfigEx(m_encoder, codec, preset, tuning, &presetConfig) !=
                        NV_ENC_SUCCESS) {
                        RC_LOGE("NVENC: preset re-query failed after split fallback (codec unsupported?)");
                        DestroyLocked();
                        return false;
                    }
                    useTwoRefs = m_canInvalidate && (m_config.preset >= 3 || engines > 1) && kDpbFrames >= 2;
                    applyPresetConfig();
                    m_init.presetGUID = preset;
                }
            }
            m_init.splitEncodeMode = NV_ENC_SPLIT_AUTO_MODE;
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS && m_encodeConfig.rcParams.qpMapMode == NV_ENC_QP_MAP_DELTA) {
            RC_LOGW("NVENC: initialize with foveated=1 failed (%d): %s; retrying without foveation",
                    int(st), LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            m_encodeConfig.rcParams.qpMapMode = NV_ENC_QP_MAP_DISABLED;
            if (m_config.codec == rc::VideoCodec::HEVC) {
                m_encodeConfig.encodeCodecConfig.hevcConfig.maxCUSize = NV_ENC_HEVC_CUSIZE_AUTOSELECT;
            }
            if (m_encodeConfig.rcParams.enableAQ) {
                m_encodeConfig.rcParams.aqStrength = 8u;
            }
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS && m_encodeConfig.rcParams.enableTemporalAQ) {
            RC_LOGW("NVENC: initialize with temporal AQ failed (%d): %s; retrying without temporal AQ",
                    int(st), LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            m_encodeConfig.rcParams.enableTemporalAQ = 0;
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        bool twoRefsFailed = false;
        if (st != NV_ENC_SUCCESS && useTwoRefs) {
            RC_LOGW("NVENC: initialize with 2 ref frames failed (%d): %s; retrying with 1 ref frame",
                    int(st), LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            twoRefsFailed = true;
            if (m_config.codec == rc::VideoCodec::HEVC) {
                m_encodeConfig.encodeCodecConfig.hevcConfig.numRefL0 = NV_ENC_NUM_REF_FRAMES_1;
            } else if (m_config.codec == rc::VideoCodec::AV1) {
                m_encodeConfig.encodeCodecConfig.av1Config.numFwdRefs = NV_ENC_NUM_REF_FRAMES_1;
            }
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS && useSlices) {
            RC_LOGW("NVENC: initialize with %d slices failed (%d): %s; retrying single-slice",
                    m_config.sliceCount, int(st), LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            // Dropping multi-slice removes the only RPI blocker: re-evaluate reference
            // invalidation and the ref-frame allocation against the active single-slice mode.
            m_canInvalidate = NvencCanUseRefInvalidation(
                m_config.codec, false, split,
                GetCap(m_encoder, codec, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0);
            const bool fallbackUseTwoRefs = !twoRefsFailed &&
                m_canInvalidate && (m_config.preset >= 3 || engines > 1) && kDpbFrames >= 2;
            switch (m_config.codec) {
                case rc::VideoCodec::H264:
                    m_encodeConfig.encodeCodecConfig.h264Config.sliceMode = 0;
                    m_encodeConfig.encodeCodecConfig.h264Config.sliceModeData = 0;
                    break;
                case rc::VideoCodec::HEVC:
                    m_encodeConfig.encodeCodecConfig.hevcConfig.sliceMode = 0;
                    m_encodeConfig.encodeCodecConfig.hevcConfig.sliceModeData = 0;
                    if (m_canInvalidate) {
                        m_encodeConfig.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB = kDpbFrames;
                        m_encodeConfig.encodeCodecConfig.hevcConfig.numRefL0 =
                            fallbackUseTwoRefs ? NV_ENC_NUM_REF_FRAMES_2 : NV_ENC_NUM_REF_FRAMES_1;
                    }
                    break;
                case rc::VideoCodec::AV1:
                    m_encodeConfig.encodeCodecConfig.av1Config.numTileRows = 0;
                    m_encodeConfig.encodeCodecConfig.av1Config.numTileColumns = 0;
                    if (m_canInvalidate) {
                        m_encodeConfig.encodeCodecConfig.av1Config.maxNumRefFramesInDPB = kDpbFrames;
                        m_encodeConfig.encodeCodecConfig.av1Config.numFwdRefs =
                            fallbackUseTwoRefs ? NV_ENC_NUM_REF_FRAMES_2 : NV_ENC_NUM_REF_FRAMES_1;
                    }
                    break;
            }
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS && m_encodeConfig.rcParams.multiPass != NV_ENC_MULTI_PASS_DISABLED) {
            RC_LOGW("NVENC: initialize with two passes failed (%d): %s; retrying with one", int(st),
                    LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            m_encodeConfig.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS && m_cappedVbr) {
            // A driver that refuses VBR with this preset/codec still works in CBR.
            // Losing the stream over a rate-control mode would be a poor trade.
            RC_LOGW("NVENC: VBR initialize failed (%d): %s; retrying with CBR", int(st),
                    LastErrorString(api, m_encoder));
            if (!reopenSession()) return false;
            m_cappedVbr = false;
            m_encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            m_encodeConfig.rcParams.enableMinQP = 0;
            m_encodeConfig.rcParams.enableMaxQP = 0;
            ApplyBitrate(m_config.bitrateKbps);
            st = api.nvEncInitializeEncoder(m_encoder, &m_init);
        }
        if (st != NV_ENC_SUCCESS) {
            RC_LOGE("NVENC: initialize failed (%d): %s", int(st), LastErrorString(api, m_encoder));
            DestroyLocked();
            return false;
        }
        m_initialized = true;
        m_baseEnableMinQP = m_encodeConfig.rcParams.enableMinQP;
        m_baseMinQP = m_encodeConfig.rcParams.minQP;
        m_baseEnableMaxQP = m_encodeConfig.rcParams.enableMaxQP;
        m_baseMaxQP = m_encodeConfig.rcParams.maxQP;
        m_idrQpBoost = 0;
        m_normalIdrStreak = 0;
        m_lastGpuWaitMs = -1.0;
        m_preQpDeltaMinUnsupported = false;
        m_split = m_init.splitEncodeMode == NV_ENC_SPLIT_AUTO_FORCED_MODE;
        m_foveated = m_encodeConfig.rcParams.qpMapMode == NV_ENC_QP_MAP_DELTA;
        NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
        bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        const NVENCSTATUS bbSt = api.nvEncCreateBitstreamBuffer(m_encoder, &bb);
        if (bbSt != NV_ENC_SUCCESS) {
            RC_LOGE("NVENC: create bitstream buffer failed (%d): %s", int(bbSt), LastErrorString(api, m_encoder));
            DestroyLocked();
            return false;
        }
        m_bitstream = bb.bitstreamBuffer;
        m_rateState.applied = RatePlan(0);
        const auto budget = m_rateState.applied.budget;
        const std::string qpText = !m_cappedVbr         ? std::string("n/a")
                                   : appliedMinQp > 0   ? std::to_string(appliedMinQp)
                                                        : std::string("off");
        const std::string presetName = m_config.preset >= 1 && m_config.preset <= 7
                                           ? (", preset P" + std::to_string(m_config.preset))
                                           : "";
        const int activeSlices =
            m_config.codec == rc::VideoCodec::H264 && m_encodeConfig.encodeCodecConfig.h264Config.sliceMode == 3
                ? int(m_encodeConfig.encodeCodecConfig.h264Config.sliceModeData)
            : m_config.codec == rc::VideoCodec::HEVC && m_encodeConfig.encodeCodecConfig.hevcConfig.sliceMode == 3
                ? int(m_encodeConfig.encodeCodecConfig.hevcConfig.sliceModeData)
            : m_config.codec == rc::VideoCodec::AV1 && m_encodeConfig.encodeCodecConfig.av1Config.numTileRows > 1
                ? int(m_encodeConfig.encodeCodecConfig.av1Config.numTileRows)
                : 1;
        const std::string slicesText = activeSlices > 1 ? (", " + std::to_string(activeSlices) + " slices") : "";
        RC_LOGI("NVENC %s %ux%u @%.0f fps, ceiling %u kbps (%s, avg %u kbps, QP floor %s)%s%s%s%s%s%s%s%s [RPI=%d slices=%d split=%d engines=%d]",
                CodecName(m_config.codec), m_config.width, m_config.height, m_config.fps, m_config.bitrateKbps,
                m_cappedVbr ? "capped VBR" : "CBR",
                m_cappedVbr ? budget.averageBitrate / 1000 : m_config.bitrateKbps, qpText.c_str(),
                presetName.c_str(),
                m_config.tenBit ? ", 10-bit" : "",
                m_split ? ", split across engines" : "", m_foveated ? ", foveated" : "",
                m_canInvalidate ? ", loss recovery" : "", m_encodeConfig.rcParams.enableAQ ? ", AQ" : "",
                m_encodeConfig.rcParams.multiPass != NV_ENC_MULTI_PASS_DISABLED ? ", two-pass" : "",
                slicesText.c_str(), int(m_canInvalidate), activeSlices, int(m_split), engines);
        return true;
    }

    static uint8_t MapNvencPicType(NV_ENC_PIC_TYPE type) {
        switch (type) {
            case NV_ENC_PIC_TYPE_IDR: return uint8_t(EncodePicType::IDR);
            case NV_ENC_PIC_TYPE_I: return uint8_t(EncodePicType::I);
            case NV_ENC_PIC_TYPE_P: return uint8_t(EncodePicType::P);
            case NV_ENC_PIC_TYPE_B: return uint8_t(EncodePicType::B);
            case NV_ENC_PIC_TYPE_BI: return uint8_t(EncodePicType::BI);
            case NV_ENC_PIC_TYPE_SKIPPED: return uint8_t(EncodePicType::Skip);
            default: return uint8_t(EncodePicType::Unknown);
        }
    }

    static uint32_t ElapsedUs(int64_t startNs, int64_t endNs) {
        if (endNs <= startNs) return 0u;
        const uint64_t us = uint64_t(endNs - startNs) / 1000u;
        return us > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max() : uint32_t(us);
    }

    bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out) override {
        std::lock_guard<std::mutex> lockGuard(m_mutex);
        const int64_t encodeEnterNs = rc::NowNs();
        out.data.clear();
        out.keyframe = false;
        out.mapUs = 0;
        out.submitUs = 0;
        out.lockUs = 0;
        out.otherUs = 0;
        out.inputBufferIndex = 0;
        out.outputBufferIndex = 0;
        out.picType = 0;
        if (!input || !m_encoder || !m_initialized || !m_bitstream) return false;
        TrackFrameInterval();
        auto& api = NvencLib::Get().api;
        const int64_t mapStartNs = rc::NowNs();
        uint8_t inputSlot = 0;
        NV_ENC_REGISTERED_PTR reg = Register(input, &inputSlot);
        if (!reg) {
            if (forceKeyframe) m_forceNextIdr = true;
            return false;
        }

        bool ok = false;
        {
            NV_ENC_MAP_INPUT_RESOURCE map{};
            map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
            map.registeredResource = reg;
            const NVENCSTATUS mapSt = api.nvEncMapInputResource(m_encoder, &map);
            if (mapSt != NV_ENC_SUCCESS) {
                RC_LOGW("NVENC: map input resource failed (%d): %s", int(mapSt), LastErrorString(api, m_encoder));
                if (forceKeyframe) m_forceNextIdr = true;
                return false;
            }
            ScopedUnmap unmapGuard{api, m_encoder, map.mappedResource};
            const int64_t mapEndNs = rc::NowNs();
            out.mapUs = ElapsedUs(mapStartNs, mapEndNs);
            out.inputBufferIndex = inputSlot;

            NV_ENC_PIC_PARAMS pic{};
            pic.version = NV_ENC_PIC_PARAMS_VER;
            pic.inputWidth = m_config.width;
            pic.inputHeight = m_config.height;
            pic.inputPitch = 0;
            pic.inputBuffer = map.mappedResource;
            pic.bufferFmt = map.mappedBufferFmt;
            pic.outputBitstream = m_bitstream;
            pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
            const uint64_t ts = m_frameCount;
            pic.inputTimeStamp = ts;
            const bool idr = forceKeyframe || m_forceNextIdr || !m_hasEncodedFrame;
            if (idr) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            if (m_foveated && !m_qpMap.empty()) {
                const uint32_t bw = (m_config.width + m_blockSize - 1) / m_blockSize;
                const uint32_t bh = (m_config.height + m_blockSize - 1) / m_blockSize;
                if (m_qpMap.size() == size_t(bw) * bh) {
                    pic.qpDeltaMap = m_qpMap.data();
                    pic.qpDeltaMapSize = uint32_t(m_qpMap.size());
                }
            }
            bool usePreQpMin = false;
            // ENC-1: on decoders with a measured maxFrameKb ceiling, keep minQP post-delta
            // so negative fovea center deltas cannot push frameAvgQP below qpFloorMin.
            if (pic.qpDeltaMap && m_encodeConfig.rcParams.enableMinQP && m_dynFoveaValid &&
                m_dynCenterDelta < 0 && !m_preQpDeltaMinUnsupported && !idr && m_config.maxFrameKb == 0) {
                pic.encodePicFlags |= NV_ENC_PIC_FLAG_PREQPDELTAMINQP;
                usePreQpMin = true;
            }
            const int64_t submitStart = rc::NowNs();
            NVENCSTATUS st = api.nvEncEncodePicture(m_encoder, &pic);
            if (st == NV_ENC_ERR_INVALID_PARAM && usePreQpMin) {
                // Sticky fallback if an older driver rejects PREQPDELTAMINQP: retry once cleanly
                // without resetting the session or advancing m_frameCount.
                pic.encodePicFlags &= ~NV_ENC_PIC_FLAG_PREQPDELTAMINQP;
                st = api.nvEncEncodePicture(m_encoder, &pic);
                if (st == NV_ENC_SUCCESS) {
                    m_preQpDeltaMinUnsupported = true;
                    RC_LOGW("NVENC: driver rejected NV_ENC_PIC_FLAG_PREQPDELTAMINQP; sticky fallback enabled");
                }
            }
            const int64_t submitEnd = rc::NowNs();
            out.submitUs = ElapsedUs(submitStart, submitEnd);
            ok = st == NV_ENC_SUCCESS;
            if (ok) {
                // Only advance m_frameCount once NVENC accepts the frame into its DPB,
                // keeping InvalidateAfter timestamp ranges contiguous.
                m_frameCount++;
                NV_ENC_LOCK_BITSTREAM lock{};
                lock.version = NV_ENC_LOCK_BITSTREAM_VER;
                lock.outputBitstream = m_bitstream;
                lock.doNotWait = 0;
                const NVENCSTATUS lockSt = api.nvEncLockBitstream(m_encoder, &lock);
                if (lockSt == NV_ENC_SUCCESS) {
                    ScopedUnlock unlockGuard{api, m_encoder, m_bitstream};
                    const int64_t lockEnd = rc::NowNs();
                    const auto* p = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
                    if (!p || lock.bitstreamSizeInBytes == 0) {
                        RC_LOGW("NVENC: locked bitstream is empty (size=%u)", lock.bitstreamSizeInBytes);
                        // The picture is already in the DPB but its bytes never left: the
                        // decoder has a hole, so the next submitted frame must be an IDR.
                        m_forceNextIdr = true;
                        ok = false;
                    } else {
                        m_statSubmitNs += submitEnd - submitStart;
                        m_statGpuWaitNs += lockEnd - submitEnd;
                        m_lastGpuWaitMs = double(lockEnd - submitEnd) / 1e6;
                        out.lockUs = ElapsedUs(submitEnd, lockEnd);
                        out.outputBufferIndex = 0;
                        out.picType = MapNvencPicType(lock.pictureType);
                        out.data.assign(p, p + lock.bitstreamSizeInBytes);
                        const bool isIntra =
                            lock.pictureType == NV_ENC_PIC_TYPE_IDR || lock.pictureType == NV_ENC_PIC_TYPE_I;
                        out.keyframe = (m_config.codec == rc::VideoCodec::AV1)
                                           ? isIntra
                                           : (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
                        out.timestamp = ts;
                        m_hasEncodedFrame = true;
                        m_forceNextIdr = false;
                        // An intra frame (also what NVENC produces when an invalidation left
                        // nothing to reference) resets what older frames can be recovered from.
                        if (isIntra) m_lastIntraTs = ts;
                        {
                            const int64_t now = rc::NowNs();
                            if (!m_statStartNs) m_statStartNs = now;
                            m_statFrames++;
                            m_qpStats.Add(lock.frameAvgQP, rc::MaxValidQp(int(m_config.codec)));
                            if (const float curQpMean = m_qpStats.Mean(); curQpMean >= 0.0f)
                                m_cachedAvgQp.store(curQpMean, std::memory_order_relaxed);
                            m_statBytes += lock.bitstreamSizeInBytes;
                            if (m_statFrames == 1 || lock.bitstreamSizeInBytes < m_statBytesMin)
                                m_statBytesMin = lock.bitstreamSizeInBytes;
                            if (m_statFrames == 1 || lock.bitstreamSizeInBytes > m_statBytesMax)
                                m_statBytesMax = lock.bitstreamSizeInBytes;
                            const int64_t elapsed = now - m_statStartNs;
                            if (elapsed >= 5 * 1000 * 1000 * 1000LL) {
                                const double secs = double(elapsed) / 1e9;
                                // qp is the mean of VALID samples only (-1.0 = no valid sample),
                                // so a garbage NVENC field can no longer drag it into the billions.
                                // The trailing fields are additive: log parsers key on the leading
                                // fixed-width part; diagnostics get the raw rejected value and the
                                // min..max spread (a steady mean can hide quality pumping).
                                // stream= tells the two encoder instances apart (VR and desktop can
                                // both print this prefix); it reuses the existing config.desktop flag.
                                RC_LOGI("ENC 5s: %.0f fps, qp %.1f, %.1f KB/frame, %.1f Mbps (ceiling %u), submit %.1f ms, gpu wait %.1f ms, qpValid %u/%u, qpFirstBad %u, qpRange %u-%u, kbRange %.1f-%.1f, stream %s",
                                        m_statFrames / secs, m_qpStats.Mean(),
                                        double(m_statBytes) / m_statFrames / 1024.0,
                                        double(m_statBytes) * 8.0 / secs / 1e6, m_config.bitrateKbps / 1000,
                                        double(m_statSubmitNs) / m_statFrames / 1e6,
                                        double(m_statGpuWaitNs) / m_statFrames / 1e6,
                                        m_qpStats.valid, m_qpStats.valid + m_qpStats.rejected,
                                        m_qpStats.firstBadRaw, m_qpStats.min, m_qpStats.max,
                                        double(m_statBytesMin) / 1024.0, double(m_statBytesMax) / 1024.0,
                                        m_config.desktop ? "desktop" : "vr");
                                // Preserve the finished 5 s window's mean across Reset() (encoder.h contract);
                                // only a window with zero valid samples publishes -1.0f.
                                m_cachedAvgQp.store(m_qpStats.Mean(), std::memory_order_relaxed);
                                m_statStartNs = now;
                                m_statFrames = 0;
                                m_qpStats.Reset();
                                m_statBytes = 0;
                                m_statBytesMin = 0;
                                m_statBytesMax = 0;
                                m_statSubmitNs = 0;
                                m_statGpuWaitNs = 0;
                            }
                        }
                    }
                } else {
                    RC_LOGW("NVENC: lock bitstream failed (%d): %s", int(lockSt), LastErrorString(api, m_encoder));
                    if (m_device) {
                        const HRESULT reason = m_device->GetDeviceRemovedReason();
                        if (FAILED(reason)) {
                            RC_LOGE("NVENC: D3D11 device removed during lock (0x%08X)", unsigned(reason));
                        }
                    }
                    // This frame was accepted by the DPB but never delivered; force the
                    // next accepted frame to be an IDR instead of an inter frame the
                    // decoder cannot reconstruct.
                    m_forceNextIdr = true;
                    ok = false;
                }
            } else {
                RC_LOGW("NVENC: encode failed (%d)", int(st));
                if (m_device) {
                    const HRESULT reason = m_device->GetDeviceRemovedReason();
                    if (FAILED(reason)) {
                        RC_LOGE("NVENC: D3D11 device removed during encode (0x%08X)", unsigned(reason));
                    }
                }
                m_forceNextIdr = true;
            }
        }
        if (ok && out.keyframe) {
            const uint32_t qpScale = CodecQpScale(m_config.codec);
            const uint32_t boostStep = 6u * qpScale;
            const uint32_t maxBoost = 18u * qpScale;
            if (out.data.size() > 2'600'000u) {
                m_normalIdrStreak = 0;
                ApplyIdrQpBoost(std::min<uint32_t>(m_idrQpBoost + boostStep, maxBoost));
            } else if (m_idrQpBoost > 0 && out.data.size() <= 2'400'000u) {
                ++m_normalIdrStreak;
                if (m_normalIdrStreak >= 2u) {
                    m_normalIdrStreak = 0;
                    ApplyIdrQpBoost(m_idrQpBoost > boostStep ? m_idrQpBoost - boostStep : 0u);
                }
            } else {
                m_normalIdrStreak = 0;
            }
        }
        if (ok) {
            const uint32_t totalUs = ElapsedUs(encodeEnterNs, rc::NowNs());
            const uint64_t accountedUs = uint64_t(out.mapUs) + uint64_t(out.submitUs) + uint64_t(out.lockUs);
            out.otherUs = totalUs > accountedUs ? uint32_t(totalUs - accountedUs) : 0u;
        }
        return ok;
    }

    void OnOversizeKeyframe() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint32_t qpScale = CodecQpScale(m_config.codec);
        const uint32_t boostStep = 6u * qpScale;
        const uint32_t maxBoost = 18u * qpScale;
        m_normalIdrStreak = 0;
        ApplyIdrQpBoost(std::min<uint32_t>(m_idrQpBoost + boostStep, maxBoost));
    }

    void SetBitrate(uint32_t kbps) override {
        // 与下一帧的新鲜 fps 观测合并，避免同一帧先改码率、再改 fps 的两次 API 调用。
        if (kbps == 0) return;
        m_requestedKbps.store(kbps, std::memory_order_relaxed);
    }

    bool LowerPreset() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_encoder || !m_initialized) return false;
        const int previous = m_config.preset;
        const int next = NextLowerPreset(previous);
        if (next < 1 || next > 7 || next == previous) return false;
        // nvEncReconfigureEncoder with a non-NULL encodeConfig keeps the running session's
        // custom configuration whatever the new presetGUID says, so an in-place "lower"
        // never speeds the preset up. Refuse honestly and let the caller rebuild the
        // encoder once at `next`.
        RC_LOGW("NVENC: preset P%d -> P%d needs a fresh encoder session; refusing in-place reconfigure",
                previous, next);
        return false;
    }

    bool SetProfile(rc::StreamProfile profile) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_encoder || !m_initialized || !m_cappedVbr || !m_baseEnableMinQP) return false;
        if (!m_requestedKbps.load(std::memory_order_relaxed)) return false;
        const auto q = rc::ProfileParams(profile);
        const int64_t now = rc::NowNs();
        const auto plan = RatePlan(profile, now);
        auto candidateConfig = m_encodeConfig;
        const uint32_t qp = ScaleQpForCodec(q.minQp, m_config.codec);
        const uint32_t qpMaxLimit = CodecQpMaxLimit(m_config.codec);
        candidateConfig.rcParams.minQP.qpInterP = qp;
        candidateConfig.rcParams.minQP.qpInterB = qp;
        candidateConfig.rcParams.minQP.qpIntra = std::min<uint32_t>(qp + m_idrQpBoost, qpMaxLimit);
        if (candidateConfig.rcParams.enableMaxQP) {
            candidateConfig.rcParams.maxQP.qpInterP =
                std::max<uint32_t>(m_baseMaxQP.qpInterP, candidateConfig.rcParams.minQP.qpInterP);
            candidateConfig.rcParams.maxQP.qpInterB =
                std::max<uint32_t>(m_baseMaxQP.qpInterB, candidateConfig.rcParams.minQP.qpInterB);
            candidateConfig.rcParams.maxQP.qpIntra =
                std::max<uint32_t>(m_baseMaxQP.qpIntra, candidateConfig.rcParams.minQP.qpIntra);
        }
        ApplyBudget(candidateConfig, plan);
        candidateConfig.rcParams.vbvInitialDelay =
            rc::ClampVbvInitialDelay(candidateConfig.rcParams.vbvInitialDelay, plan.budget.vbvBufferSize);
        auto candidateInit = m_init;
        candidateInit.frameRateNum = plan.rateNum;
        candidateInit.frameRateDen = 1000;
        candidateInit.encodeConfig = &candidateConfig;
        auto& api = NvencLib::Get().api;
        const bool ok = rc::ApplyEncoderRateTransaction(m_rateState, plan, now, [&] {
            NV_ENC_RECONFIGURE_PARAMS re{};
            re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
            re.reInitEncodeParams = candidateInit;
            return api.nvEncReconfigureEncoder(m_encoder, &re) == NV_ENC_SUCCESS;
        });
        if (!ok) {
            RC_LOGW("NVENC: QP-floor reconfigure to %u refused (%s); keeping profile %d and its old VBV",
                    qp, LastErrorString(api, m_encoder), int(m_config.profile));
            return false;
        }
        m_config.profile = profile;
        m_config.bitrateKbps = plan.requestedKbps;
        m_baseEnableMinQP = 1;
        m_baseMinQP.qpInterP = qp;
        m_baseMinQP.qpInterB = qp;
        m_baseMinQP.qpIntra = qp;
        m_encodeConfig = candidateConfig;
        m_init = candidateInit;
        m_init.encodeConfig = &m_encodeConfig;
        RC_LOGI("NVENC: QP floor retuned to %u in place (no session reset), profile %d, VBV %.2f Mbit",
                qp, int(profile), double(plan.budget.vbvBufferSize) / 1e6);
        return true;
    }

    bool SetRateGate(bool open) override {
        m_rateGateOpen.store(open, std::memory_order_relaxed);
        return true;
    }

    bool SetQpFloor(uint32_t qpFloor) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_encoder || !m_initialized || !m_cappedVbr || !m_baseEnableMinQP) return false;
        if (!m_requestedKbps.load(std::memory_order_relaxed)) return false;
        const uint32_t defaultQp = rc::ProfileParams(m_config.profile).minQp;
        const uint32_t want = qpFloor ? std::clamp<uint32_t>(qpFloor, 1u, 24u) : defaultQp;
        const int64_t now = rc::NowNs();
        const auto plan = RatePlan(m_config.profile, now);
        auto candidateConfig = m_encodeConfig;
        const uint32_t qp = ScaleQpForCodec(want, m_config.codec);
        const uint32_t qpMaxLimit = CodecQpMaxLimit(m_config.codec);
        candidateConfig.rcParams.minQP.qpInterP = qp;
        candidateConfig.rcParams.minQP.qpInterB = qp;
        candidateConfig.rcParams.minQP.qpIntra = std::min<uint32_t>(qp + m_idrQpBoost, qpMaxLimit);
        if (candidateConfig.rcParams.enableMaxQP) {
            candidateConfig.rcParams.maxQP.qpInterP =
                std::max<uint32_t>(m_baseMaxQP.qpInterP, candidateConfig.rcParams.minQP.qpInterP);
            candidateConfig.rcParams.maxQP.qpInterB =
                std::max<uint32_t>(m_baseMaxQP.qpInterB, candidateConfig.rcParams.minQP.qpInterB);
            candidateConfig.rcParams.maxQP.qpIntra =
                std::max<uint32_t>(m_baseMaxQP.qpIntra, candidateConfig.rcParams.minQP.qpIntra);
        }
        ApplyBudget(candidateConfig, plan);
        candidateConfig.rcParams.vbvInitialDelay =
            rc::ClampVbvInitialDelay(candidateConfig.rcParams.vbvInitialDelay, plan.budget.vbvBufferSize);
        auto candidateInit = m_init;
        candidateInit.frameRateNum = plan.rateNum;
        candidateInit.frameRateDen = 1000;
        candidateInit.encodeConfig = &candidateConfig;
        auto& api = NvencLib::Get().api;
        const bool ok = rc::ApplyEncoderRateTransaction(m_rateState, plan, now, [&] {
            NV_ENC_RECONFIGURE_PARAMS re{};
            re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
            re.reInitEncodeParams = candidateInit;
            return api.nvEncReconfigureEncoder(m_encoder, &re) == NV_ENC_SUCCESS;
        });
        if (!ok) {
            RC_LOGW("NVENC: dynamic QP-floor reconfigure to %u refused (%s); keeping the old floor",
                    want, LastErrorString(api, m_encoder));
            return false;
        }
        m_config.bitrateKbps = plan.requestedKbps;
        m_baseEnableMinQP = 1;
        m_baseMinQP.qpInterP = qp;
        m_baseMinQP.qpInterB = qp;
        m_baseMinQP.qpIntra = qp;
        m_encodeConfig = candidateConfig;
        m_init = candidateInit;
        m_init.encodeConfig = &m_encodeConfig;
        RC_LOGI("NVENC: dynamic QP floor retuned to %u in place (no session reset), profile %d, VBV %.2f Mbit",
                want, int(m_config.profile), double(plan.budget.vbvBufferSize) / 1e6);
        return true;
    }

    bool InvalidateAfter(uint64_t timestamp) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_encoder || !m_initialized || !m_canInvalidate || m_frameCount == 0) return false;
        // The good frame must still be in the DPB, and not from before the last intra frame.
        // timestamp == m_frameCount - 1 is the newest encoded frame: there is no frame after
        // it to invalidate, so the empty loop below must not be reported as a success.
        if (timestamp < m_lastIntraTs || timestamp >= m_frameCount - 1 ||
            m_frameCount - 1 - timestamp >= kDpbFrames)
            return false;
        auto& api = NvencLib::Get().api;
        for (uint64_t t = timestamp + 1; t < m_frameCount; t++)
            if (api.nvEncInvalidateRefFrames(m_encoder, t) != NV_ENC_SUCCESS) return false;
        return true;
    }

    void SetFoveation(const float fovTan[2][4]) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_foveated || !fovTan || m_config.width == 0 || m_config.height == 0) return;
        const uint32_t requested = m_requestedKbps.load(std::memory_order_relaxed);
        const uint32_t effectiveKbps = requested ? requested : m_config.bitrateKbps;
        const int maxDelta = StaticFoveaMaxDelta(m_config.codec, effectiveKbps);
        if (!m_dynFoveaValid && m_fovValid && m_fovMaxDelta == maxDelta &&
            std::memcmp(fovTan, m_fov, sizeof(m_fov)) == 0) {
            return;
        }
        std::memcpy(m_fov, fovTan, sizeof(m_fov));
        m_fovValid = true;
        m_dynFoveaValid = false;
        RebuildStaticFoveationLocked(maxDelta);
    }

    void SetDynamicFoveation(const float foveaStart[2][2], float foveaSize,
                             float densityX, float densityY, uint32_t bitrateKbps) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_foveated || !foveaStart || m_config.width == 0 || m_config.height == 0) return;
        // Bitrate-adaptive delta-QP via shared helper (rc/fovea_qp.h): <=100 Mbps -2/+5,
        // 100..160 Mbps -1/+3, >160 Mbps center-only -1/0 (no peripheral positive bias).
        int centerDelta = 0, edgeDelta = 0;
        rc::NvencFoveaQpDeltas(bitrateKbps, m_config.codec == rc::VideoCodec::AV1, centerDelta, edgeDelta);
        if (m_dynFoveaValid && std::memcmp(foveaStart, m_dynFoveaStart, sizeof(m_dynFoveaStart)) == 0 &&
            m_dynFoveaSize == foveaSize && m_dynDensityX == densityX && m_dynDensityY == densityY &&
            m_dynCenterDelta == centerDelta && m_dynEdgeDelta == edgeDelta) {
            return;
        }
        m_dynFoveaValid = true;
        std::memcpy(m_dynFoveaStart, foveaStart, sizeof(m_dynFoveaStart));
        m_dynFoveaSize = foveaSize;
        m_dynDensityX = densityX;
        m_dynDensityY = densityY;
        m_dynCenterDelta = centerDelta;
        m_dynEdgeDelta = edgeDelta;

        if (centerDelta == 0 && edgeDelta == 0) {
            m_qpMap.clear();
            return;
        }
        uint32_t bw = 0, bh = 0;
        rc::BuildNvencDynamicQpMap(m_config.width, m_config.height, m_blockSize,
                                   m_config.codec == rc::VideoCodec::AV1, foveaStart, foveaSize,
                                   densityX, densityY, bitrateKbps, m_qpMap, bw, bh);
    }

   private:
    static constexpr uint32_t kDpbFrames = 8;
    // The old CBR behaviour, kept for --cbr A/B runs and as a driver fallback:
    // average == maximum, and 1.5 frames of VBV.
    static constexpr uint32_t kLegacyVbvFramesPercent = 150;
    static constexpr size_t kMaxRegisteredResources = 16;

    void RebuildStaticFoveationLocked(int maxDelta) {
        m_fovMaxDelta = maxDelta;
        if (maxDelta <= 0) {
            m_qpMap.clear();
            return;
        }
        // QP offset per block from the angle to the eye's optical axis: full quality
        // within ~25 degrees (the sharp part of the lens), ramping to +maxDelta (about
        // half the bits; AV1 counts in finer quantizer steps) at 50 degrees and beyond.
        // Rate control keeps the frame size, so the bits saved at the edges sharpen the
        // centre instead.
        const uint32_t bw = (m_config.width + m_blockSize - 1) / m_blockSize;
        const uint32_t bh = (m_config.height + m_blockSize - 1) / m_blockSize;
        const float eyeW = m_config.width / 2.f;
        m_qpMap.assign(size_t(bw) * bh, 0);
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                const float x = (bx + 0.5f) * m_blockSize, y = (by + 0.5f) * m_blockSize;
                const int eye = x < eyeW ? 0 : 1;
                const float* f = m_fov[eye];
                const float u = std::clamp((x - eye * eyeW) / eyeW, 0.f, 1.f);
                const float v = std::clamp(y / float(m_config.height), 0.f, 1.f);
                const float tx = -f[0] + u * (f[0] + f[1]);
                const float ty = f[2] - v * (f[2] + f[3]);
                const float deg = std::atan(std::sqrt(tx * tx + ty * ty)) * 57.2958f;
                m_qpMap[size_t(by) * bw + bx] = int8_t(rc::FoveaQpDelta(deg, maxDelta));
            }
        }
    }

    rc::EncoderRatePlan RatePlan(int64_t now) const { return RatePlan(m_config.profile, now); }

    rc::EncoderRatePlan RatePlan(rc::StreamProfile profile, int64_t now) const {
        const auto q = rc::ProfileParams(profile);
        const uint32_t avgPct = m_config.vbrAveragePercent ? m_config.vbrAveragePercent : q.vbrAveragePercent;
        const bool startup = !m_streamStartNs || now - m_streamStartNs < rc::kRateStartupNs;
        const bool cadenceFill = CadenceFillExperiment() && m_cappedVbr &&
                                 profile == rc::StreamProfile::Quality && !m_config.desktop &&
                                 !startup && m_config.fps > 0;
        // L17 fill branch gate: pressure only (fast EMA below 85% of nominal, VR, not
        // startup); the gate owns the 5 s hold, 30 s cooldown and the only-down latch.
        // The pure planner still does the rung math; VBV and scaled stay frozen D-034.
        const double realFps = m_rateTracker.RealFps(m_config.fps);
        const bool pressure = !cadenceFill && m_config.fillMode && !m_config.desktop && !startup &&
                              m_config.fps > 0 && realFps < double(m_config.fps) * 0.85;
        const bool fillOn = m_fillGate.Update(pressure, now);
        const uint32_t requestedKbps = m_requestedKbps.load(std::memory_order_relaxed);
        const auto plan = rc::PlanEncoderRate(requestedKbps, m_config.fps, m_config.desktop, startup, m_rateTracker,
                                              m_rateState.applied.rateNum, m_cappedVbr ? avgPct : 100,
                                              m_cappedVbr ? q.vbvFramesPercent : kLegacyVbvFramesPercent,
                                              fillOn && !cadenceFill, cadenceFill, m_config.maxFrameKb);
        if (!m_rateGateOpen.load(std::memory_order_relaxed)) return plan;
        // AUTO loop B (rc/stream_governor.h): the session opened the rate gate after 5 s
        // of calm signals; the fill rung may now go down to kFpsLadder[0] and VBV is
        // sized on that rung so the per-frame budget stays inside the bucket.
        return rc::PlanEncoderRateGated(requestedKbps, m_config.fps, m_config.desktop, startup, m_rateTracker,
                                         m_rateState.applied.rateNum, m_cappedVbr ? avgPct : 100,
                                         m_cappedVbr ? q.vbvFramesPercent : kLegacyVbvFramesPercent,
                                         fillOn && !cadenceFill, cadenceFill, m_config.maxFrameKb);
    }

    static void ApplyBudget(NV_ENC_CONFIG& config, const rc::EncoderRatePlan& plan) {
        auto& params = config.rcParams;
        params.averageBitRate = plan.budget.averageBitrate;
        params.maxBitRate = plan.budget.maxBitrate;
        params.vbvBufferSize = plan.budget.vbvBufferSize;
    }

    // 仅初始化使用；运行期必须经过完整候选事务，不能提前修改已提交快照。
    void ApplyBitrate(uint32_t kbps) {
        m_requestedKbps.store(kbps, std::memory_order_relaxed);
        const auto plan = RatePlan(0);
        ApplyBudget(m_encodeConfig, plan);
        m_encodeConfig.rcParams.vbvInitialDelay = plan.budget.vbvBufferSize;
    }

    void ReconfigureRate(int64_t now) {
        if (!m_requestedKbps.load(std::memory_order_relaxed)) return;  // 还没有有效请求，不下发 0 码率
        const auto plan = RatePlan(now);
        if (!m_rateState.ShouldAttempt(plan, now)) return;
        auto candidateConfig = m_encodeConfig;
        auto candidateInit = m_init;
        ApplyBudget(candidateConfig, plan);
        // 降码率或升档都会缩小 VBV；旧的 initial delay 若大于新桶，驱动拒收整次重配置，
        // 请求就会永远重试失败、码率再也降不下来。夹到桶内，仍不重新灌满。
        candidateConfig.rcParams.vbvInitialDelay =
            rc::ClampVbvInitialDelay(candidateConfig.rcParams.vbvInitialDelay, plan.budget.vbvBufferSize);
        candidateInit.frameRateNum = plan.rateNum;
        candidateInit.frameRateDen = 1000;
        candidateInit.encodeConfig = &candidateConfig;
        // nvEncReconfigureEncoder 是编码侧唯一没有耗时仪表的阻塞点：它落在 submitStart
        // 之前，ENC 5s 的 submit/gpu wait 都看不见它，而一次单发的慢调用可以被按帧统计的
        // enc p95 排名数学藏住。ApplyEncoderRateTransaction 恰好调用 lambda 一次，所以
        // 这里量的就是这一次 nvEncReconfigureEncoder 的墙钟耗时。
        double reconfigMs = 0.0;
        const bool ok = rc::ApplyEncoderRateTransaction(m_rateState, plan, now, [&] {
            NV_ENC_RECONFIGURE_PARAMS re{};
            re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
            re.reInitEncodeParams = candidateInit;
            // resetEncoder/forceIDR 为零；保留已提交的 vbvInitialDelay，不重新灌满桶。
            const int64_t reconfigStart = rc::NowNs();
            const bool done = NvencLib::Get().api.nvEncReconfigureEncoder(m_encoder, &re) == NV_ENC_SUCCESS;
            reconfigMs = double(rc::NowNs() - reconfigStart) / 1e6;
            return done;
        });
        if (!ok) {
            // 失败的重配置同样可能很慢，所以失败分支也带耗时（行末追加，前导字段不变）。
            RC_LOGW("NVENC: rate reconfigure failed; request retained for throttled retry, reconfig %.1f ms",
                    reconfigMs);
            return;
        }
        m_encodeConfig = candidateConfig;
        m_init = candidateInit;
        m_init.encodeConfig = &m_encodeConfig;
        m_config.bitrateKbps = plan.requestedKbps;
        if (m_foveated && m_fovValid && !m_dynFoveaValid) {
            const int nextMaxDelta = StaticFoveaMaxDelta(m_config.codec, m_config.bitrateKbps);
            if (nextMaxDelta != m_fovMaxDelta) {
                RebuildStaticFoveationLocked(nextMaxDelta);
            }
        }
        // 语义澄清（字段名是历史日志锚，不许改）：`X fps measured` 不是产出率，是
        // RateTracker::RealFps() = 1e9 / fastIntervalNs（fps_ladder.h），即 Encode 入口
        // 间隔的快速 EMA。偏低 ⇒ 存在约 1e9/X ns 的入口空隙（上游停顿），不能读成
        // 「只编出 X 帧」；产出率看同窗的 rc diag 1s enc/s 与 ENC 5s 行。
        const double capBits = (m_config.maxFrameKb > 0 && plan.rateNum > 0)
                                   ? double(m_config.maxFrameKb) * 8000.0 * (double(plan.rateNum) / 1000.0)
                                   : 0.0;
        const bool frameCapActive = capBits > 0.0 && capBits < double(plan.requestedKbps) * 1000.0 &&
                                    plan.budget.maxBitrate == uint32_t(capBits);
        if (frameCapActive) {
            RC_LOGI("NVENC: %.1f fps measured, encoder rate %.1f fps, max %u kbps, VBV %.2f Mbit, reconfig %.1f ms "
                    "(frame cap %u KB, ceiling %u kbps)",
                    m_rateTracker.RealFps(m_config.fps), double(plan.rateNum) / 1000.0,
                    plan.budget.maxBitrate / 1000, double(plan.budget.vbvBufferSize) / 1e6, reconfigMs,
                    m_config.maxFrameKb, plan.requestedKbps);
        } else {
            RC_LOGI("NVENC: %.1f fps measured, encoder rate %.1f fps, max %u kbps, VBV %.2f Mbit, reconfig %.1f ms",
                    m_rateTracker.RealFps(m_config.fps), double(plan.rateNum) / 1000.0,
                    plan.budget.maxBitrate / 1000, double(plan.budget.vbvBufferSize) / 1e6, reconfigMs);
        }
    }

    void TrackFrameInterval() {
        const int64_t now = rc::NowNs();
        if (!m_streamStartNs) m_streamStartNs = now;
        if (!m_config.desktop && m_lastEncodeNs && now > m_lastEncodeNs) {
            m_rateTracker.Observe(double(now - m_lastEncodeNs));
        }
        m_lastEncodeNs = now;
        // 即使外层 appliedKbps 已去重，失败的请求仍能在编码线程重试；桌面不参与 fps 观测。
        if (m_encoder && m_initialized) ReconfigureRate(now);
    }

    // The caller guarantees that an encoder outlives only the input textures it was
    // created for: rebuilding the textures rebuilds the encoder (VrStream::RunEncoder).
    // Holding a ComPtr in m_registered also prevents ABA while an entry is cached.
    NV_ENC_REGISTERED_PTR Register(ID3D11Texture2D* tex, uint8_t* outSlotIndex = nullptr) {
        if (auto it = m_registered.find(tex); it != m_registered.end()) {
            it->second.lastUsedSeq = ++m_regUseSeq;
            if (outSlotIndex) *outSlotIndex = it->second.slotIndex;
            return it->second.ptr;
        }
        ComPtr<ID3D11Device> texDevice;
        tex->GetDevice(&texDevice);
        if (texDevice.Get() != m_device.Get()) {
            RC_LOGE("NVENC: register resource failed (texture belongs to a different D3D11 device)");
            return nullptr;
        }
        D3D11_TEXTURE2D_DESC desc;
        tex->GetDesc(&desc);
        if (desc.Width < m_config.width || desc.Height < m_config.height) {
            RC_LOGE("NVENC: register resource failed (texture %ux%u smaller than encode %ux%u)",
                    desc.Width, desc.Height, m_config.width, m_config.height);
            return nullptr;
        }
        uint8_t slotIndex = 0;
        if (m_registered.size() >= kMaxRegisteredResources) {
            auto victim = m_registered.begin();
            for (auto it = m_registered.begin(); it != m_registered.end(); ++it) {
                if (it->second.lastUsedSeq < victim->second.lastUsedSeq) victim = it;
            }
            slotIndex = victim->second.slotIndex;
            if (m_encoder) NvencLib::Get().api.nvEncUnregisterResource(m_encoder, victim->second.ptr);
            m_registered.erase(victim);
        } else {
            slotIndex = m_nextRegSlot++;
        }
        NV_ENC_REGISTER_RESOURCE r{};
        r.version = NV_ENC_REGISTER_RESOURCE_VER;
        r.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        r.resourceToRegister = tex;
        r.width = desc.Width;
        r.height = desc.Height;
        r.pitch = 0;
        r.bufferUsage = NV_ENC_INPUT_IMAGE;
        switch (desc.Format) {
            case DXGI_FORMAT_NV12: r.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12; break;
            case DXGI_FORMAT_P010: r.bufferFormat = NV_ENC_BUFFER_FORMAT_YUV420_10BIT; break;
            case DXGI_FORMAT_R10G10B10A2_UNORM: r.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR10; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: r.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: r.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB; break;
            default:
                RC_LOGE("NVENC: register resource failed (unsupported DXGI format %u)", unsigned(desc.Format));
                return nullptr;
        }
        if (NvencLib::Get().api.nvEncRegisterResource(m_encoder, &r) != NV_ENC_SUCCESS) {
            RC_LOGE("NVENC: register resource failed");
            return nullptr;
        }
        m_registered[tex] = {tex, r.registeredResource, ++m_regUseSeq, slotIndex};
        if (outSlotIndex) *outSlotIndex = slotIndex;
        return r.registeredResource;
    }

    void UnregisterAll() {
        if (m_encoder) {
            auto& api = NvencLib::Get().api;
            for (auto& [tex, entry] : m_registered) api.nvEncUnregisterResource(m_encoder, entry.ptr);
        }
        m_registered.clear();
        m_regUseSeq = 0;
        m_nextRegSlot = 0;
    }

    void DestroyLocked() {
        if (m_encoder) {
            auto& api = NvencLib::Get().api;
            if (m_initialized) {
                // Flush only when initialization succeeded; otherwise EOS on an uninitialized session is invalid.
                NV_ENC_PIC_PARAMS eos{};
                eos.version = NV_ENC_PIC_PARAMS_VER;
                eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
                api.nvEncEncodePicture(m_encoder, &eos);
                m_initialized = false;
            }
            UnregisterAll();
            if (m_bitstream) {
                api.nvEncDestroyBitstreamBuffer(m_encoder, m_bitstream);
                m_bitstream = nullptr;
            }
            api.nvEncDestroyEncoder(m_encoder);
            m_encoder = nullptr;
        } else {
            m_registered.clear();
            m_regUseSeq = 0;
            m_nextRegSlot = 0;
        }
        m_device.Reset();
        m_initialized = false;
        m_encodeConfig = {};
        m_init = {};
        m_frameCount = 0;
        m_hasEncodedFrame = false;
        m_forceNextIdr = false;
        m_lastIntraTs = 0;
        m_idrQpBoost = 0;
        m_normalIdrStreak = 0;
        m_lastGpuWaitMs = -1.0;
        m_preQpDeltaMinUnsupported = false;
        m_baseEnableMinQP = 0;
        m_baseMinQP = {};
        m_baseEnableMaxQP = 0;
        m_baseMaxQP = {};
        m_lastEncodeNs = 0;
        m_streamStartNs = 0;
        m_requestedKbps.store(0, std::memory_order_relaxed);
        m_rateTracker = {};
        m_rateState = {};
        m_fillGate.Reset();
        m_statStartNs = 0;
        m_statFrames = 0;
        m_qpStats.Reset();
        m_cachedAvgQp.store(-1.0f, std::memory_order_relaxed);
        m_statBytes = 0;
        m_statBytesMin = 0;
        m_statBytesMax = 0;
        m_statSubmitNs = 0;
        m_statGpuWaitNs = 0;
        m_canInvalidate = false;
        m_split = false;
        m_foveated = false;
        m_fovValid = false;
        m_fovMaxDelta = 0;
        m_dynFoveaValid = false;
        std::memset(m_fov, 0, sizeof(m_fov));
        std::memset(m_dynFoveaStart, 0, sizeof(m_dynFoveaStart));
        m_dynFoveaSize = 0.0f;
        m_dynDensityX = 0.0f;
        m_dynDensityY = 0.0f;
        m_dynCenterDelta = 0;
        m_dynEdgeDelta = 0;
        m_qpMap.clear();
    }

    void ApplyIdrQpBoost(uint32_t nextBoost) {
        const uint32_t qpScale = CodecQpScale(m_config.codec);
        const uint32_t qpMaxLimit = CodecQpMaxLimit(m_config.codec);
        nextBoost = std::min<uint32_t>(nextBoost, 18u * qpScale);
        if (!m_encoder || !m_initialized || nextBoost == m_idrQpBoost) return;
        auto candidateConfig = m_encodeConfig;
        if (nextBoost > 0) {
            const uint32_t baseIntra = m_baseEnableMinQP ? m_baseMinQP.qpIntra : (22u * qpScale);
            candidateConfig.rcParams.enableMinQP = 1;
            if (!m_baseEnableMinQP) {
                const uint32_t interFloor = m_config.maxFrameKb > 0 ? ScaleQpForCodec(8u, m_config.codec) : 1u;
                candidateConfig.rcParams.minQP.qpInterP = interFloor;
                candidateConfig.rcParams.minQP.qpInterB = interFloor;
            } else {
                candidateConfig.rcParams.minQP = m_baseMinQP;
            }
            candidateConfig.rcParams.minQP.qpIntra = std::min<uint32_t>(baseIntra + nextBoost, qpMaxLimit);
            if (candidateConfig.rcParams.enableMaxQP) {
                candidateConfig.rcParams.maxQP.qpIntra =
                    std::max<uint32_t>(m_baseMaxQP.qpIntra, candidateConfig.rcParams.minQP.qpIntra);
            }
        } else {
            candidateConfig.rcParams.enableMinQP = m_baseEnableMinQP;
            candidateConfig.rcParams.minQP = m_baseMinQP;
            if (m_baseEnableMaxQP) {
                candidateConfig.rcParams.enableMaxQP = m_baseEnableMaxQP;
                candidateConfig.rcParams.maxQP = m_baseMaxQP;
                candidateConfig.rcParams.maxQP.qpInterP =
                    std::max<uint32_t>(m_baseMaxQP.qpInterP, candidateConfig.rcParams.minQP.qpInterP);
                candidateConfig.rcParams.maxQP.qpInterB =
                    std::max<uint32_t>(m_baseMaxQP.qpInterB, candidateConfig.rcParams.minQP.qpInterB);
                candidateConfig.rcParams.maxQP.qpIntra =
                    std::max<uint32_t>(m_baseMaxQP.qpIntra, candidateConfig.rcParams.minQP.qpIntra);
            }
        }
        auto candidateInit = m_init;
        candidateInit.encodeConfig = &candidateConfig;
        NV_ENC_RECONFIGURE_PARAMS re{};
        re.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        re.reInitEncodeParams = candidateInit;
        auto& api = NvencLib::Get().api;
        const int64_t reconfigStart = rc::NowNs();
        const NVENCSTATUS st = api.nvEncReconfigureEncoder(m_encoder, &re);
        const double reconfigMs = double(rc::NowNs() - reconfigStart) / 1e6;
        if (st == NV_ENC_SUCCESS) {
            m_idrQpBoost = nextBoost;
            m_encodeConfig = candidateConfig;
            m_init = candidateInit;
            m_init.encodeConfig = &m_encodeConfig;
            RC_LOGW("NVENC: IDR QP boost %s (boost=%u, minQP.qpIntra=%u, enableMinQP=%u, reconfigMs=%.2f)",
                    nextBoost > 0 ? "raised" : "restored", m_idrQpBoost,
                    m_encodeConfig.rcParams.minQP.qpIntra, m_encodeConfig.rcParams.enableMinQP, reconfigMs);
        } else {
            RC_LOGW("NVENC: IDR QP boost reconfigure failed (%d, reconfigMs=%.2f): %s", int(st), reconfigMs,
                    LastErrorString(api, m_encoder));
        }
    }

    mutable std::mutex m_mutex;
    ComPtr<ID3D11Device> m_device;
    void* m_encoder = nullptr;
    bool m_initialized = false;
    NV_ENC_OUTPUT_PTR m_bitstream = nullptr;
    NV_ENC_CONFIG m_encodeConfig{};
    NV_ENC_INITIALIZE_PARAMS m_init{};
    struct RegisteredResource {
        ComPtr<ID3D11Texture2D> texture;
        NV_ENC_REGISTERED_PTR ptr = nullptr;
        uint64_t lastUsedSeq = 0;
        uint8_t slotIndex = 0;
    };
    std::map<ID3D11Texture2D*, RegisteredResource> m_registered;
    uint64_t m_regUseSeq = 0;
    uint8_t m_nextRegSlot = 0;
    uint64_t m_frameCount = 0;
    bool m_hasEncodedFrame = false;
    // Set when a submitted frame never reached the wire (lock failure, empty bitstream,
    // failed encode submit): the next accepted frame is forced to IDR so the decoder can
    // restart cleanly instead of receiving an inter frame with a missing reference.
    bool m_forceNextIdr = false;
    // 请求码率与平均 QP 可被控制/监控线程无锁读取；其余状态受 m_mutex 保护。
    int64_t m_lastEncodeNs = 0;
    int64_t m_streamStartNs = 0;
    std::atomic<uint32_t> m_requestedKbps{0};
    std::atomic<bool> m_rateGateOpen{false};  // AUTO loop B: fill ladder may go below FillFloorRung while the path is calm
    rc::EncoderRateTracker m_rateTracker;
    rc::EncoderRateState m_rateState;
    // L17 fill-mode hysteresis, encode thread only: 5 s sustained pressure before the
    // rung may follow down, 30 s cooldown, latched on - a manual toggle climbs back.
    mutable rc::FillModeGate m_fillGate;
    uint64_t m_lastIntraTs = 0;

    // Encoder-side truth, summarised every 5 s from the lock path below: the QP the
    // rate control actually ran and the bytes that actually came out, so "why didn't
    // it spend the ceiling" stops being a guess.
    int64_t m_statStartNs = 0;
    uint32_t m_statFrames = 0;
    rc::QpStats m_qpStats;
    std::atomic<float> m_cachedAvgQp{-1.0f};
    uint64_t m_statBytes = 0;
    // Per-frame byte spread in the same 5 s window: a steady mean with a wide
    // min..max is the signature of frame-to-frame quality pumping.
    uint32_t m_statBytesMin = 0, m_statBytesMax = 0;
    // Where the encode time actually goes: nvEncEncodePicture (the submit) versus
    // nvEncLockBitstream (waiting for the GPU to finish). The gap is the diagnosis
    // for "the engine is at 13% but the frame took 10 ms".
    int64_t m_statSubmitNs = 0;
    int64_t m_statGpuWaitNs = 0;
    double m_lastGpuWaitMs = -1.0;
    bool m_preQpDeltaMinUnsupported = false;
    bool m_canInvalidate = false;
    bool m_split = false;
    bool m_foveated = false;
    uint32_t m_idrQpBoost = 0;
    uint32_t m_normalIdrStreak = 0;
    uint32_t m_baseEnableMinQP = 0;
    NV_ENC_QP m_baseMinQP{};
    uint32_t m_baseEnableMaxQP = 0;
    NV_ENC_QP m_baseMaxQP{};
    bool m_cappedVbr = true;  // false after a driver refused VBR, or with --cbr
    uint32_t m_blockSize = 32;
    bool m_fovValid = false;
    int m_fovMaxDelta = 0;
    float m_fov[2][4] = {};
    bool m_dynFoveaValid = false;
    float m_dynFoveaStart[2][2] = {};
    float m_dynFoveaSize = 0.0f;
    float m_dynDensityX = 0.0f;
    float m_dynDensityY = 0.0f;
    int m_dynCenterDelta = 0;
    int m_dynEdgeDelta = 0;
    std::vector<int8_t> m_qpMap;
};

}  // namespace

bool NvencProbe(ID3D11Device* device, EncoderCaps& caps) {
    if (!device) return false;
    void* enc = OpenSession(device);
    if (!enc) return false;
    auto& api = NvencLib::Get().api;
    uint32_t count = 0;
    if (api.nvEncGetEncodeGUIDCount(enc, &count) != NV_ENC_SUCCESS || count == 0) {
        api.nvEncDestroyEncoder(enc);
        return false;
    }
    std::vector<GUID> guids(count);
    if (api.nvEncGetEncodeGUIDs(enc, guids.data(), count, &count) != NV_ENC_SUCCESS) {
        api.nvEncDestroyEncoder(enc);
        return false;
    }
    guids.resize(count);
    GUID hevcGuid{};
    GUID av1Guid{};
    for (const auto& g : guids) {
        if (g == NV_ENC_CODEC_H264_GUID) caps.h264 = true;
        if (g == NV_ENC_CODEC_HEVC_GUID) {
            caps.hevc = true;
            hevcGuid = g;
            caps.hevc10 = GetCap(enc, g, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
            const int mw = GetCap(enc, g, NV_ENC_CAPS_WIDTH_MAX);
            const int mh = GetCap(enc, g, NV_ENC_CAPS_HEIGHT_MAX);
            if (mw > 0) caps.maxWidth = uint32_t(mw);
            if (mh > 0) caps.maxHeight = uint32_t(mh);
        }
        if (g == NV_ENC_CODEC_AV1_GUID) {
            caps.av1 = true;
            av1Guid = g;
            caps.av110 = GetCap(enc, g, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
        }
    }
    // P1-1: probe reference-picture invalidation per codec GUID. The NVENC RPI capability is
    // codec-GUID scoped: the HEVC and AV1 encoder GUIDs report it independently, so an
    // AV1-only GPU or a HEVC+AV1 card must not inherit the other codec's answer.
    if (caps.hevc) caps.hevcRpi = GetCap(enc, hevcGuid, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0;
    if (caps.av1) caps.av1Rpi = GetCap(enc, av1Guid, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0;
    api.nvEncDestroyEncoder(enc);
    const bool supported = caps.h264 || caps.hevc || caps.av1;
    if (supported) caps.backend = "nvenc";
    return supported;
}

std::unique_ptr<VideoEncoder> CreateNvencEncoder() { return std::make_unique<NvencEncoder>(); }

}  // namespace rcs

