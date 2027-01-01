// AMD AMF encoder (runtime amfrt64.dll ships with the Radeon driver).
#include <atomic>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>

#include "amf/include/components/VideoEncoderAV1.h"
#include "amf/include/components/VideoEncoderHEVC.h"
#include "amf/include/components/VideoEncoderVCE.h"
#include "amf/include/core/Factory.h"
#include "encoder.h"
#include "rc/fovea_qp.h"
#include "rc/platform.h"

namespace rcs {

namespace {

struct AmfLib {
    HMODULE module = nullptr;
    amf::AMFFactory* factory = nullptr;

    static AmfLib& Get() {
        static AmfLib lib = [] {
            AmfLib l;
            l.module = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!l.module) return l;
            auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(l.module, AMF_INIT_FUNCTION_NAME));
            if (!init || init(AMF_FULL_VERSION, &l.factory) != AMF_OK) l.factory = nullptr;
            return l;
        }();
        return lib;
    }
};

const wchar_t* ComponentId(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return AMFVideoEncoderVCE_AVC;
        case rc::VideoCodec::HEVC: return AMFVideoEncoder_HEVC;
        case rc::VideoCodec::AV1: return AMFVideoEncoder_AV1;
    }
    return AMFVideoEncoder_HEVC;
}

const wchar_t* RoiPropertyName(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return AMF_VIDEO_ENCODER_ROI_DATA;
        case rc::VideoCodec::HEVC: return AMF_VIDEO_ENCODER_HEVC_ROI_DATA;
        case rc::VideoCodec::AV1: return AMF_VIDEO_ENCODER_AV1_ROI_DATA;
    }
    return AMF_VIDEO_ENCODER_HEVC_ROI_DATA;
}

// Process-level circuit breaker per codec so an older Radeon driver that rejects ROI
// during SubmitInput does not trigger an encoder-reset loop if AmfEncoder is rebuilt.
std::atomic<bool>& RoiDisabledForCodec(rc::VideoCodec codec) {
    static std::atomic<bool> disabled[3]{{false}, {false}, {false}};
    switch (codec) {
        case rc::VideoCodec::H264: return disabled[0];
        case rc::VideoCodec::HEVC: return disabled[1];
        case rc::VideoCodec::AV1: return disabled[2];
    }
    return disabled[1];
}

class AmfEncoder final : public VideoEncoder {
   public:
    ~AmfEncoder() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ShutdownLocked();
    }

    const char* Name() const override { return "AMF"; }

    bool Init(ID3D11Device* device, const EncoderConfig& config) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ShutdownLocked();
        EncoderConfig sanitized = config;
        if (!device || !ValidateAndSanitizeEncoderConfig(sanitized)) {
            RC_LOGE("AMF: invalid device or dimensions (%ux%u)", config.width, config.height);
            return false;
        }
        m_config = sanitized;
        m_cappedVbr = m_config.cappedVbr;
        m_bitrateKbps.store(m_config.bitrateKbps, std::memory_order_release);
        m_ltr = false;
        m_lastSlot = -1;
        m_recoverFrom = -1;
        std::fill(std::begin(m_ltrKept), std::end(m_ltrKept), kLtrNone);
        auto& lib = AmfLib::Get();
        if (!lib.factory) return false;
        if (lib.factory->CreateContext(&m_context) != AMF_OK || !m_context) return false;
        if (m_context->InitDX11(device) != AMF_OK) {
            RC_LOGE("AMF: InitDX11 failed");
            ShutdownLocked();
            return false;
        }
        if (lib.factory->CreateComponent(m_context, ComponentId(m_config.codec), &m_encoder) != AMF_OK || !m_encoder) {
            RC_LOGE("AMF: codec %s not supported", CodecName(m_config.codec));
            ShutdownLocked();
            return false;
        }
        const AMFSize size = AMFConstructSize(int32_t(m_config.width), int32_t(m_config.height));
        const AmfRateParams amfRate = DeriveAmfParams(m_config);
        const AMFRate rate = AMFConstructRate(amfRate.frameRateNum, 1000);
        const int64_t vbv = amfRate.vbvBufferBytes;
        // Optional extras: an older driver without one still encodes, just without it.
        bool isModernRdna = false;
        {
            ComPtr<IDXGIDevice> dxgiDev;
            ComPtr<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC adesc{};
            if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
                SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&adesc))) {
                const wchar_t* n = adesc.Description;
                if (wcsstr(n, L"RX 6") || wcsstr(n, L"RX 7") || wcsstr(n, L"RX 8") || wcsstr(n, L"RX 9") ||
                    wcsstr(n, L"W6") || wcsstr(n, L"W7")) {
                    isModernRdna = true;
                }
            }
            if (!isModernRdna) {
                amf::AMFComponentPtr av1Probe;
                if (lib.factory->CreateComponent(m_context, ComponentId(rc::VideoCodec::AV1), &av1Probe) == AMF_OK &&
                    av1Probe) {
                    amf::AMFCapsPtr av1Caps;
                    if (av1Probe->GetCaps(&av1Caps) == AMF_OK && av1Caps &&
                        av1Caps->GetAccelerationType() != amf::AMF_ACCEL_NOT_SUPPORTED) {
                        isModernRdna = true;
                    }
                    av1Probe->Terminate();
                }
            }
        }
        const bool balancedPreset = m_config.desktop || isModernRdna;
        const int sliceCount =
            (!m_config.desktop && m_config.bitrateKbps >= 40000 && m_config.sliceCount > 1) ? m_config.sliceCount : 1;
        bool aq = m_config.adaptiveQuant, twoPass = m_config.twoPass;
        auto optional = [&](const wchar_t* name, auto value, bool& flag) {
            if (flag && m_encoder->SetProperty(name, value) != AMF_OK) {
                RC_LOGW("AMF: %ls not supported by this driver", name);
                flag = false;
            }
        };

        // Chroma siting note: the AMF encoder SDK exposes no chroma_sample_location /
        // chroma sample location VUI property for H264, HEVC or AV1 (verified against
        // VideoEncoderVCE.h / VideoEncoderHEVC.h / VideoEncoderAV1.h). The block-centre
        // (0.5, 0.5) sampling used by psUV therefore cannot be signaled from this
        // backend; NVENC and MF set the centre siting explicitly.
        // Pre-Init property setup is a callable block so a driver that rejects VBR can
        // Terminate() and re-apply EVERY property cleanly before its CBR retry (AMF resets
        // component properties on Terminate). Mirrors the NVENC capped-VBR fallback.
        auto applyEncoderProperties = [&]() {
            aq = m_config.adaptiveQuant;
            twoPass = m_config.twoPass;
            AmfRateParams propsRate = amfRate;
            if (!m_cappedVbr) propsRate.targetBps = propsRate.peakBps;
            const int64_t targetBps = propsRate.targetBps;
            const int64_t peakBps = propsRate.peakBps;
            switch (m_config.codec) {
                case rc::VideoCodec::H264:
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, size);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, rate);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                                           m_cappedVbr ? AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR
                                                       : AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, targetBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, peakBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv);
                    // CBR must not pad frames with filler data (wasted bandwidth); HRD keeps every frame
                    // within the VBV, so frame sizes (and so transfer times) stay bounded.
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_ENFORCE_HRD, true);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, int64_t(kQueryTimeoutMs));
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, 0);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, 0);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET,
                                           balancedPreset ? AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED
                                                          : AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
                    if (sliceCount > 1) m_encoder->SetProperty(AMF_VIDEO_ENCODER_SLICES_PER_FRAME, int64_t(sliceCount));
                    optional(AMF_VIDEO_ENCODER_ENABLE_VBAQ, true, aq);
                    optional(AMF_VIDEO_ENCODER_PREENCODE_ENABLE, int64_t(AMF_VIDEO_ENCODER_PREENCODE_ENABLED), twoPass);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC,
                                           AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE,
                                           AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
                    break;
                case rc::VideoCodec::HEVC:
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, size);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, rate);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                                           m_cappedVbr ? AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR
                                                       : AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, targetBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, peakBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, true);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, int64_t(kQueryTimeoutMs));
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, 0);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                                           balancedPreset ? AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED
                                                          : AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED);
                    if (sliceCount > 1) m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_SLICES_PER_FRAME, int64_t(sliceCount));
                    optional(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, true, aq);
                    optional(AMF_VIDEO_ENCODER_HEVC_PREENCODE_ENABLE, true, twoPass);
                    if (m_config.tenBit) {
                        m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE, AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10);
                        m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, AMF_COLOR_BIT_DEPTH_10);
                    }
                    // Loss recovery (InvalidateAfter): every frame is kept as a long-term
                    // reference, so a lost frame repairs from the newest intact one instead
                    // of an IDR. VR only: a desktop session has no feedback path that needs it.
                    m_ltr = !m_config.desktop &&
                            m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_LTR_FRAMES, int64_t(kLtrFrames)) == AMF_OK &&
                            m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LTR_MODE,
                                                   int64_t(AMF_VIDEO_ENCODER_HEVC_LTR_MODE_RESET_UNUSED)) == AMF_OK;
                    if (!m_ltr) RC_LOGW("AMF: HEVC LTR loss recovery not supported by this driver; falling back to IDR");
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                                           AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
                                           AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
                    break;
                case rc::VideoCodec::AV1:
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_USAGE, AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMESIZE, size);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMERATE, rate);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE,
                                           AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE_NO_RESTRICTIONS);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD,
                                           m_cappedVbr ? AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR
                                                       : AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, targetBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE, peakBps);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE, vbv);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_FILLER_DATA, false);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_ENFORCE_HRD, true);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT, int64_t(kQueryTimeoutMs));
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_GOP_SIZE, 0);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE,
                                           AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE_KEY_FRAME_ALIGNED);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_ENCODING_LATENCY_MODE,
                                           AMF_VIDEO_ENCODER_AV1_ENCODING_LATENCY_MODE_LOWEST_LATENCY);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET,
                                           balancedPreset ? AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_BALANCED
                                                          : AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED);
                    if (aq) {
                        optional(AMF_VIDEO_ENCODER_AV1_AQ_MODE, int64_t(AMF_VIDEO_ENCODER_AV1_AQ_MODE_CAQ), aq);
                    } else {
                        m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_AQ_MODE,
                                               int64_t(AMF_VIDEO_ENCODER_AV1_AQ_MODE_NONE));
                    }
                    optional(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_PREENCODE, true, twoPass);
                    if (m_config.tenBit) m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH, AMF_COLOR_BIT_DEPTH_10);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC,
                                           AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
                    m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PROFILE,
                                           AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
                    break;
            }
            // Capped VBR's other half is the QP floor so still pictures stop filling the
            // budget (same profile minQp policy as NVENC). AMF AV1 exposes no scalar MinQP
            // property in this SDK header, so the floor applies to H264 and HEVC only.
            if (m_cappedVbr) {
                const int rawMinQp = m_config.vbrMinQp < 0
                                         ? int(rc::ProfileParams(m_config.profile).minQp)
                                         : m_config.vbrMinQp;
                const int minQp = std::clamp(rawMinQp, 1, 51);
                bool minQpProp = true;
                if (m_config.codec == rc::VideoCodec::H264) {
                    optional(AMF_VIDEO_ENCODER_MIN_QP, int64_t(minQp), minQpProp);
                } else if (m_config.codec == rc::VideoCodec::HEVC) {
                    optional(AMF_VIDEO_ENCODER_HEVC_MIN_QP_I, int64_t(minQp), minQpProp);
                    optional(AMF_VIDEO_ENCODER_HEVC_MIN_QP_P, int64_t(minQp), minQpProp);
                }
            }
        };
        applyEncoderProperties();
        const amf::AMF_SURFACE_FORMAT fmt = m_config.tenBit ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
        AMF_RESULT res = m_encoder->Init(fmt, int32_t(m_config.width), int32_t(m_config.height));
        if (res != AMF_OK && m_cappedVbr) {
            // A driver that refuses VBR with this preset/codec still works in CBR; losing
            // the stream over a rate-control mode would be a poor trade.
            RC_LOGW("AMF: capped VBR init failed (%d); retrying with CBR", int(res));
            m_cappedVbr = false;
            m_encoder->Terminate();
            applyEncoderProperties();
            res = m_encoder->Init(fmt, int32_t(m_config.width), int32_t(m_config.height));
        }
        if (res != AMF_OK) {
            RC_LOGE("AMF: encoder init failed (%d)", int(res));
            ShutdownLocked();
            return false;
        }
        m_foveated = m_config.foveated && !m_config.desktop;
        m_roiSupported = m_foveated && !RoiDisabledForCodec(m_config.codec).load(std::memory_order_relaxed);
        m_roiActive = false;
        m_roiBlockSize = m_config.codec == rc::VideoCodec::H264 ? 16u : 64u;
        for (auto& s : m_roiPool) s = nullptr;
        m_roiSlot = kRoiPoolSize - 1;
        m_roiBw = m_roiBh = 0;
        m_dynFoveaValid = false;
        std::memset(m_fov, 0, sizeof(m_fov));
        const char* accelName = "unknown";
        amf::AMFCapsPtr encCaps;
        if (m_encoder->GetCaps(&encCaps) == AMF_OK && encCaps) {
            switch (encCaps->GetAccelerationType()) {
                case amf::AMF_ACCEL_NOT_SUPPORTED: accelName = "not_supported"; break;
                case amf::AMF_ACCEL_HARDWARE: accelName = "hardware"; break;
                case amf::AMF_ACCEL_GPU: accelName = "gpu"; break;
                case amf::AMF_ACCEL_SOFTWARE: accelName = "software"; break;
                default: accelName = "other"; break;
            }
        }
        RC_LOGI("AMF %s %ux%u @%.0f fps, %u kbps (%s)%s%s%s [accel=%s fmt=%s slices=%d]", CodecName(m_config.codec),
                m_config.width, m_config.height, m_config.fps, m_config.bitrateKbps,
                m_cappedVbr ? "capped VBR" : "CBR", aq ? ", AQ" : "",
                twoPass ? ", two-pass" : "", m_roiSupported ? ", ROI foveation" : "", accelName,
                m_config.tenBit ? "P010" : "NV12", sliceCount);
        return true;
    }

    bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastNeedMoreInput.store(false, std::memory_order_relaxed);
        if (!input || !m_encoder || !m_context) return false;
        ApplyPendingBitrateLocked();
        if (forceKeyframe) m_forceNextKeyframe = true;
        amf::AMFSurfacePtr surface;
        if (m_context->CreateSurfaceFromDX11Native(input, &surface, nullptr) != AMF_OK || !surface) return false;
        bool requestedKeyframe = m_frames == 0 || m_forceNextKeyframe;
        if (requestedKeyframe) ApplyKeyframeProperties(surface);
        bool attachedRoi = false;
        const wchar_t* roiProp = RoiPropertyName(m_config.codec);
        if (m_foveated && m_roiSupported && m_roiActive && m_roiPool[m_roiSlot]) {
            if (surface->SetProperty(roiProp, amf::AMFInterfacePtr(m_roiPool[m_roiSlot])) != AMF_OK) {
                RC_LOGW("AMF: %ls not supported by this driver; disabling ROI foveation", roiProp);
                DisableRoi(true);
            } else {
                attachedRoi = true;
            }
        }
        const uint64_t ts = m_frames;
        // LTR slot bookkeeping: round and round, but never into the slot this very frame
        // refers to. Every submitted frame is marked as a long-term reference; a recovery
        // frame additionally forces the reference to the newest intact slot.
        bool keyframe = requestedKeyframe;
        int ltrSlot = -1;
        auto applyLtr = [&](amf::AMFSurfacePtr& s) {
            if (!m_ltr || !s) return;
            if (!keyframe && m_recoverFrom >= 0)
                s->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD, int64_t(1) << m_recoverFrom);
            // Every frame: with some left unmarked, the encoder went on referring to lost ones.
            s->SetProperty(AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX, int64_t(ltrSlot));
        };
        if (m_ltr) {
            ltrSlot = (m_lastSlot + 1) % kLtrFrames;
            if (ltrSlot == m_recoverFrom) ltrSlot = (ltrSlot + 1) % kLtrFrames;
            applyLtr(surface);
        }
        AMF_RESULT res = m_encoder->SubmitInput(surface);
        if (attachedRoi && res != AMF_OK && res != AMF_NEED_MORE_INPUT && res != AMF_INPUT_FULL) {
            // Older Radeon drivers often accept SetProperty on the host surface and only fail
            // SubmitInput; trip the circuit breaker and retry this frame without ROI.
            RC_LOGW("AMF: SubmitInput failed with %ls (%d); disabling ROI foveation and retrying frame",
                    roiProp, int(res));
            DisableRoi(true);
            surface = nullptr;
            if (m_context->CreateSurfaceFromDX11Native(input, &surface, nullptr) != AMF_OK || !surface)
                return false;
            if (requestedKeyframe) ApplyKeyframeProperties(surface);
            applyLtr(surface);
            res = m_encoder->SubmitInput(surface);
        }
        if (res == AMF_INPUT_FULL) {
            // The input queue is full because the driver still holds outputs from earlier
            // frames. Drain them (they can no longer be delivered on the wire), make this
            // frame an IDR so the decoder resynchronises, and retry SubmitInput once.
            RC_LOGW("AMF: SubmitInput input queue full; draining pending output and retrying as IDR");
            DrainPendingOutputs();
            if (!requestedKeyframe) {
                requestedKeyframe = true;
                keyframe = true;
                ApplyKeyframeProperties(surface);
            }
            applyLtr(surface);
            res = m_encoder->SubmitInput(surface);
        }
        if (res != AMF_OK && res != AMF_NEED_MORE_INPUT) {
            RC_LOGW("AMF: SubmitInput failed (%d)", int(res));
            m_encoder->Flush();
            DrainAfterFlush();
            m_forceNextKeyframe = true;
            return false;
        }
        m_frames++;
        if (m_ltr) {
            // Only after a confirmed submit: a failed frame owns no long-term slot.
            if (keyframe) std::fill(std::begin(m_ltrKept), std::end(m_ltrKept), kLtrNone);
            m_ltrKept[ltrSlot] = ts;
            m_lastSlot = ltrSlot;
            m_recoverFrom = -1;
        }
        m_pendingTs.push_back(ts);
        if (res == AMF_NEED_MORE_INPUT) {
            // Startup-only priming (ts == 0): VrStream::RunEncoder maps the ~0ULL sentinel
            // to firstJobMeta (frame 0). Running priming mid-stream (e.g. after AMF_INPUT_FULL
            // drain) would stamp a live frame with stale startup pose/display timestamps and
            // allow m_pendingTs to grow beyond the startup priming depth (<= 3).
            if (ts == 0) {
                for (int prime = 0; prime < 2 && res == AMF_NEED_MORE_INPUT; prime++) {
                    amf::AMFSurfacePtr primeSurface;
                    if (m_context->CreateSurfaceFromDX11Native(input, &primeSurface, nullptr) != AMF_OK ||
                        !primeSurface) {
                        res = AMF_FAIL;
                        break;
                    }
                    res = m_encoder->SubmitInput(primeSurface);
                    if (res == AMF_OK || res == AMF_NEED_MORE_INPUT) {
                        m_pendingTs.push_back(~uint64_t(0));
                    }
                }
            } else if (m_pendingTs.size() < 3) {
                // Mid-stream pipeline refill (e.g. after a flush): let the next live frame
                // complete priming without tearing down the encoder or dropping a pending IDR.
                m_lastNeedMoreInput.store(true, std::memory_order_relaxed);
                return false;
            }
            if (res != AMF_OK) {
                RC_LOGW("AMF: priming after AMF_NEED_MORE_INPUT did not produce output (%d)", int(res));
                m_encoder->Flush();
                DrainAfterFlush();
                m_forceNextKeyframe = true;
                return false;
            }
        }
        // Ultra-low-latency usage produces output for each input without lookahead.
        // QueryOutput blocks for up to kQueryTimeoutMs on drivers that support it, which
        // returns the moment the frame is done; older drivers return AMF_REPEAT at once,
        // so poll those against a deadline (a fixed spin count can run out before a
        // large frame is finished).
        const int64_t startNs = rc::NowNs();
        const int64_t deadline = startNs + int64_t(kQueryTimeoutMs) * 1'000'000;
        while (rc::NowNs() < deadline) {
            amf::AMFDataPtr data;
            res = m_encoder->QueryOutput(&data);
            if (res == AMF_OK && data) {
                amf::AMFBufferPtr buffer(data);
                if (!buffer || !buffer->GetNative()) {
                    m_encoder->Flush();
                    DrainAfterFlush();
                    m_forceNextKeyframe = true;
                    return false;
                }
                const size_t bufSize = buffer->GetSize();
                if (bufSize == 0) {
                    // R11 A11-01: tell a real corrupt/empty output apart from a driver quirk
                    // (B-01 still awaits hardware A/B). Control flow is unchanged: fail closed.
                    RC_LOGW("AMF: %s returned a 0-byte output buffer (pendingTs=%zu ts=%llu); flushing and forcing IDR",
                            CodecName(m_config.codec), m_pendingTs.size(),
                            static_cast<unsigned long long>(ts));
                    m_encoder->Flush();
                    DrainAfterFlush();
                    m_forceNextKeyframe = true;
                    return false;
                }
                const auto* p = static_cast<const uint8_t*>(buffer->GetNative());
                out.data.assign(p, p + bufSize);
                if (!m_pendingTs.empty()) {
                    out.timestamp = m_pendingTs.front();
                    m_pendingTs.pop_front();
                } else {
                    out.timestamp = ts;
                }
                int64_t type = -1;
                switch (m_config.codec) {
                    case rc::VideoCodec::H264: {
                        const AMF_RESULT q = buffer->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &type);
                        out.keyframe = q == AMF_OK ? type == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR
                                                   : requestedKeyframe;
                        break;
                    }
                    case rc::VideoCodec::HEVC: {
                        const AMF_RESULT q = buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &type);
                        out.keyframe = q == AMF_OK ? type == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR
                                                   : requestedKeyframe;
                        break;
                    }
                    case rc::VideoCodec::AV1: {
                        const AMF_RESULT q = buffer->GetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE, &type);
                        out.keyframe = q == AMF_OK ? type == AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE_KEY
                                                   : requestedKeyframe;
                        break;
                    }
                }
                m_forceNextKeyframe = false;
                return true;
            }
            if (res != AMF_REPEAT && res != AMF_OK) {
                m_encoder->Flush();
                DrainAfterFlush();
                m_forceNextKeyframe = true;
                return false;
            }
            // Yield briefly for fast encodes (Sleep(1) can add a full millisecond per frame),
            // then back off to Sleep(1) so an older driver that returns AMF_REPEAT at once
            // does not spin a core for the rest of the timeout.
            if (rc::NowNs() - startNs < kFastYieldNs)
                SwitchToThread();
            else
                rc::SleepMs(1);
        }
        RC_LOGW("AMF: no output within %d ms; flushing encoder to prevent frame desync", kQueryTimeoutMs);
        m_encoder->Flush();
        DrainAfterFlush();
        m_forceNextKeyframe = true;
        return false;
    }

    void SetBitrate(uint32_t kbps) override {
        if (kbps == 0) return;
        const uint32_t clamped = std::min<uint32_t>(kbps, 4'000'000u);
        m_bitrateKbps.store(clamped, std::memory_order_release);
        m_pendingBitrateKbps.store(clamped, std::memory_order_release);
        std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
        if (lock.owns_lock()) {
            m_config.bitrateKbps = m_bitrateKbps.load(std::memory_order_acquire);
        }
    }

    void SetFoveation(const float fovTan[2][4]) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_foveated || !m_roiSupported || !fovTan ||
            (!m_dynFoveaValid && std::memcmp(fovTan, m_fov, sizeof(m_fov)) == 0))
            return;
        std::memcpy(m_fov, fovTan, sizeof(m_fov));
        m_dynFoveaValid = false;
        uint32_t bw = 0, bh = 0;
        if (!rc::BuildAmfStaticRoiMap(m_config.width, m_config.height, m_roiBlockSize, fovTan, m_roiValues, bw, bh)) {
            m_roiActive = false;
            return;
        }
        m_roiActive = UploadRoiSurface(bw, bh);
    }

    void SetDynamicFoveation(const float foveaStart[2][2], float foveaSize, float densityX, float densityY,
                             uint32_t bitrateKbps) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_foveated || !m_roiSupported || !foveaStart || m_config.width == 0 || m_config.height == 0) return;
        const int tier = bitrateKbps <= 100000 ? 2 : (bitrateKbps <= 160000 ? 1 : 0);
        if (m_dynFoveaValid && std::memcmp(foveaStart, m_dynFoveaStart, sizeof(m_dynFoveaStart)) == 0 &&
            m_dynFoveaSize == foveaSize && m_dynDensityX == densityX && m_dynDensityY == densityY &&
            m_dynBitrateTier == tier) {
            return;
        }
        m_dynFoveaValid = true;
        std::memcpy(m_dynFoveaStart, foveaStart, sizeof(m_dynFoveaStart));
        m_dynFoveaSize = foveaSize;
        m_dynDensityX = densityX;
        m_dynDensityY = densityY;
        m_dynBitrateTier = tier;

        uint32_t bw = 0, bh = 0;
        if (!rc::BuildAmfDynamicRoiMap(m_config.width, m_config.height, m_roiBlockSize, foveaStart, foveaSize,
                                       densityX, densityY, bitrateKbps, m_roiValues, bw, bh)) {
            m_roiActive = false;
            return;
        }
        m_roiActive = UploadRoiSurface(bw, bh);
    }

   private:
    static constexpr int kQueryTimeoutMs = 100;
    static constexpr int64_t kFlushDrainTimeoutNs = 200'000'000LL;
    static constexpr int64_t kFastYieldNs = 1'500'000LL;
    static constexpr size_t kRoiPoolSize = 3;

    // Discards whatever outputs the encoder already has ready without blocking; used when
    // SubmitInput reports a full input queue and those older outputs can no longer be
    // delivered in order.
    void DrainPendingOutputs() {
        if (!m_encoder) return;
        // With QUERY_TIMEOUT at 100 ms the final QueryOutput on the emptied queue waits the
        // full budget; drop it to 0 just for the drain and restore it afterwards.
        const wchar_t* timeoutProp = QueryTimeoutProperty();
        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(0));
        for (int i = 0; i < 8; i++) {
            amf::AMFDataPtr pending;
            if (m_encoder->QueryOutput(&pending) != AMF_OK || !pending) break;
        }
        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(kQueryTimeoutMs));
        m_pendingTs.clear();
    }

    const wchar_t* QueryTimeoutProperty() const {
        switch (m_config.codec) {
            case rc::VideoCodec::H264: return AMF_VIDEO_ENCODER_QUERY_TIMEOUT;
            case rc::VideoCodec::HEVC: return AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT;
            case rc::VideoCodec::AV1: return AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT;
        }
        return nullptr;
    }

    void DrainAfterFlush() {
        if (!m_encoder) return;
        // Drop QUERY_TIMEOUT to 0 for the flush drain so the final empty QueryOutput
        // does not stall for another full kQueryTimeoutMs (100 ms).
        const wchar_t* timeoutProp = QueryTimeoutProperty();
        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(0));
        const int64_t drainDeadline = rc::NowNs() + kFlushDrainTimeoutNs;
        while (rc::NowNs() < drainDeadline) {
            amf::AMFDataPtr stale;
            const AMF_RESULT dr = m_encoder->QueryOutput(&stale);
            if (dr == AMF_OK && stale) continue;
            // Flush() synchronously discards the queue, so an empty QueryOutput returns
            // AMF_REPEAT (or AMF_OK with no data) immediately. Sleeping until drainDeadline
            // here would hold m_mutex + d3dGate for the whole budget on every flush.
            break;
        }
        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(kQueryTimeoutMs));
        m_pendingTs.clear();
    }

    void ApplyPendingBitrateLocked() {
        const uint32_t kbps = m_pendingBitrateKbps.exchange(0, std::memory_order_acq_rel);
        if (kbps == 0 || !m_encoder) return;
        const uint32_t latest = m_bitrateKbps.load(std::memory_order_acquire);
        m_config.bitrateKbps = latest ? latest : kbps;
        const AmfRateParams amfRate = DeriveAmfParams(m_config);
        const int64_t bps = amfRate.targetBps;
        const int64_t peakBps = m_cappedVbr ? amfRate.peakBps : amfRate.targetBps;
        // The VBV follows the bitrate, or a lowered bitrate would still allow frames
        // sized for the old one.
        const int64_t vbv = amfRate.vbvBufferBytes;
        AMF_RESULT res = AMF_OK;
        switch (m_config.codec) {
            case rc::VideoCodec::H264:
                res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, bps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, peakBps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv);
                break;
            case rc::VideoCodec::HEVC:
                res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, bps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, peakBps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbv);
                break;
            case rc::VideoCodec::AV1:
                res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, bps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE, peakBps);
                if (res == AMF_OK) res = m_encoder->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE, vbv);
                break;
        }
        if (res != AMF_OK) RC_LOGW("AMF: bitrate property update failed (%d)", int(res));
    }

    void ShutdownLocked() {
        for (auto& s : m_roiPool) s = nullptr;
        m_roiActive = false;
        m_dynFoveaValid = false;
        m_frames = 0;
        m_pendingTs.clear();
        m_forceNextKeyframe = false;
        m_cappedVbr = true;
        m_pendingBitrateKbps.store(0, std::memory_order_relaxed);
        m_bitrateKbps.store(0, std::memory_order_relaxed);
        if (m_encoder) {
            m_encoder->Terminate();
            m_encoder = nullptr;
        }
        if (m_context) {
            m_context->Terminate();
            m_context = nullptr;
        }
    }

    void ApplyKeyframeProperties(const amf::AMFSurfacePtr& surface) const {
        switch (m_config.codec) {
            case rc::VideoCodec::H264:
                surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR);
                surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
                surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
                break;
            case rc::VideoCodec::HEVC:
                surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                     AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR);
                surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
                break;
            case rc::VideoCodec::AV1:
                surface->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE,
                                     AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY);
                surface->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, true);
                break;
        }
    }

    void DisableRoi(bool persistForCodec) {
        if (persistForCodec) RoiDisabledForCodec(m_config.codec).store(true, std::memory_order_relaxed);
        m_roiSupported = false;
        m_roiActive = false;
        for (auto& s : m_roiPool) s = nullptr;
    }

    bool UploadRoiSurface(uint32_t bw, uint32_t bh) {
        if (!m_context || bw == 0 || bh == 0) return false;
        if (bw > uint32_t(INT32_MAX) / sizeof(uint32_t) || bh > uint32_t(INT32_MAX)) return false;
        if (m_roiValues.size() < size_t(bw) * bh) return false;
        if (m_roiBw != bw || m_roiBh != bh) {
            for (auto& s : m_roiPool) s = nullptr;
            m_roiBw = bw;
            m_roiBh = bh;
        }
        const size_t nextSlot = (m_roiSlot + 1) % kRoiPoolSize;
        if (!m_roiPool[nextSlot]) {
            if (m_context->AllocSurface(amf::AMF_MEMORY_HOST, amf::AMF_SURFACE_GRAY32, int32_t(bw), int32_t(bh),
                                        &m_roiPool[nextSlot]) != AMF_OK ||
                !m_roiPool[nextSlot]) {
                RC_LOGW("AMF: failed to allocate %ux%u GRAY32 ROI surface; disabling ROI foveation", bw, bh);
                DisableRoi(false);
                return false;
            }
        }
        amf::AMFPlane* plane = m_roiPool[nextSlot]->GetPlaneAt(0);
        if (!plane || !plane->GetNative()) return false;
        const int32_t hPitch = plane->GetHPitch();
        const int32_t vPitch = plane->GetVPitch();
        const int32_t offX = plane->GetOffsetX();
        const int32_t offY = plane->GetOffsetY();
        if (hPitch <= 0 || vPitch <= 0 || offX < 0 || offY < 0 ||
            (int64_t(offX) + int64_t(bw)) * int64_t(sizeof(uint32_t)) > int64_t(hPitch) ||
            int64_t(offY) + int64_t(bh) > int64_t(vPitch))
            return false;
        auto* base = static_cast<uint8_t*>(plane->GetNative());
        for (uint32_t by = 0; by < bh; by++) {
            auto* row = reinterpret_cast<uint32_t*>(base + (size_t(offY) + by) * size_t(hPitch)) + offX;
            std::memcpy(row, &m_roiValues[size_t(by) * bw], size_t(bw) * sizeof(uint32_t));
        }
        m_roiSlot = nextSlot;
        return true;
    }

    std::mutex m_mutex;
    std::atomic<uint32_t> m_pendingBitrateKbps{0};
    std::atomic<uint32_t> m_bitrateKbps{0};
    amf::AMFContextPtr m_context;
    amf::AMFComponentPtr m_encoder;
    amf::AMFSurfacePtr m_roiPool[kRoiPoolSize];
    size_t m_roiSlot = kRoiPoolSize - 1;
    std::vector<uint32_t> m_roiValues;
    uint32_t m_roiBlockSize = 64;
    uint32_t m_roiBw = 0, m_roiBh = 0;
    bool m_cappedVbr = true;
    bool m_foveated = false;
    bool m_roiSupported = false;
    bool m_roiActive = false;
    float m_fov[2][4]{};
    bool m_dynFoveaValid = false;
    float m_dynFoveaStart[2][2]{};
    float m_dynFoveaSize = 0.0f;
    float m_dynDensityX = 0.0f;
    float m_dynDensityY = 0.0f;
    int m_dynBitrateTier = -1;
    uint64_t m_frames = 0;
    std::deque<uint64_t> m_pendingTs;
    // Loss recovery: the newest long-term slot at or before `timestamp` stays, the rest are
    // freed (RESET_UNUSED), and the next submitted frame references that slot instead of the
    // broken short-term reference chain. Returns false when LTR is unavailable (the caller
    // then falls back to an IDR), matching the NVENC backend's InvalidateAfter.
    bool InvalidateAfter(uint64_t timestamp) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_ltr || !m_encoder) return false;
        int best = -1;
        for (int i = 0; i < kLtrFrames; i++)
            if (m_ltrKept[i] != kLtrNone && m_ltrKept[i] <= timestamp &&
                (best < 0 || m_ltrKept[i] > m_ltrKept[best]))
                best = i;
        if (best < 0) return false;
        for (int i = 0; i < kLtrFrames; i++)
            if (i != best) m_ltrKept[i] = kLtrNone;
        m_recoverFrom = best;
        return true;
    }

    bool LastEncodeNeededMoreInput() const override {
        return m_lastNeedMoreInput.load(std::memory_order_relaxed);
    }

    bool m_forceNextKeyframe = false;
    // AMF HEVC long-term reference loss recovery (VR only; H264, AV1 and desktop keep the
    // IDR fallback through the InvalidateAfter default).
    static constexpr int kLtrFrames = 4;
    static constexpr uint64_t kLtrNone = ~0ULL;
    bool m_ltr = false;
    uint64_t m_ltrKept[kLtrFrames] = {kLtrNone, kLtrNone, kLtrNone, kLtrNone};
    int m_lastSlot = -1;
    int m_recoverFrom = -1;
    std::atomic<bool> m_lastNeedMoreInput{false};
};

// TASK-A66: a creatable HEVC component does not imply Main10 - older VCE generations
// create it and only fail Init(P010 / MAIN_10). The capability manager reports the
// real max profile; when it cannot answer, keep the old "HEVC implies Main10" rule.
bool HevcMain10Supported(amf::AMFContext* ctx, amf::AMFFactory* factory) {
    amf::AMFComponentPtr component;
    if (factory->CreateComponent(ctx, AMFVideoEncoder_HEVC, &component) != AMF_OK || !component) return false;
    bool supported = true;
    amf::AMFCapsPtr caps;
    if (component->GetCaps(&caps) == AMF_OK && caps) {
        if (caps->GetAccelerationType() == amf::AMF_ACCEL_NOT_SUPPORTED) {
            supported = false;
        } else {
            int64_t profile = 0;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_PROFILE, &profile) == AMF_OK) {
                supported = profile >= AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10;
            }
        }
    }
    component->Terminate();
    return supported;
}

}  // namespace

bool AmfProbe(ID3D11Device* device, EncoderCaps& caps) {
    auto& lib = AmfLib::Get();
    if (!lib.factory) return false;
    amf::AMFContextPtr ctx;
    if (lib.factory->CreateContext(&ctx) != AMF_OK || !ctx) return false;
    if (ctx->InitDX11(device) != AMF_OK) {
        ctx->Terminate();
        return false;
    }
    caps.backend = "amf";
    auto test = [&](const wchar_t* id) {
        amf::AMFComponentPtr c;
        if (lib.factory->CreateComponent(ctx, id, &c) != AMF_OK || !c) return false;
        bool ok = true;
        amf::AMFCapsPtr compCaps;
        if (c->GetCaps(&compCaps) == AMF_OK && compCaps) {
            ok = compCaps->GetAccelerationType() != amf::AMF_ACCEL_NOT_SUPPORTED;
        }
        c->Terminate();
        return ok;
    };
    caps.h264 = test(AMFVideoEncoderVCE_AVC);
    caps.hevc = test(AMFVideoEncoder_HEVC);
    caps.av1 = test(AMFVideoEncoder_AV1);
    caps.hevc10 = caps.hevc && HevcMain10Supported(ctx, lib.factory);
    // AV1 Main already covers 10-bit and AMF has no separate bit-depth capability;
    // the codec's presence is the only signal there is.
    caps.av110 = caps.av1;
    caps.maxWidth = 7680;
    caps.maxHeight = 4320;
    ctx->Terminate();
    return caps.h264 || caps.hevc || caps.av1;
}

std::unique_ptr<VideoEncoder> CreateAmfEncoder() { return std::make_unique<AmfEncoder>(); }

}  // namespace rcs
