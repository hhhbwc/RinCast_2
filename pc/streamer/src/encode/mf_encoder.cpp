// Media Foundation hardware encoder MFT. Covers Intel Quick Sync and acts as
// a generic fallback for any GPU whose vendor ships H.264/HEVC/AV1 MFTs.
#include <strmif.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <atomic>
#include <deque>
#include <iterator>
#include <mutex>

#include "encoder.h"
#include "rc/platform.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")

#ifndef MFVideoFormat_AV1
// {31305641-0000-0010-8000-00AA00389B71}
static const GUID MFVideoFormat_AV1_RC = {0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
#define RC_MF_AV1 MFVideoFormat_AV1_RC
#else
#define RC_MF_AV1 MFVideoFormat_AV1
#endif

namespace rcs {

namespace {

std::atomic<bool> g_mfStarted{false};
std::mutex g_mfStartMutex;

void EnsureMfStarted() {
    if (g_mfStarted.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_mfStartMutex);
    if (g_mfStarted.load(std::memory_order_acquire)) return;
    // MFStartup only counts as started when it succeeds; a failure leaves the flag clear so
    // the next call retries instead of the old one-shot static locking the backend out.
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        g_mfStarted.store(true, std::memory_order_release);
    }
}

// Per-thread MTA COM apartment for the encoder/probe thread. CoInitializeEx is apartment-
// and thread-scoped: if the calling thread already lives in a different apartment, COM
// returns RPC_E_CHANGED_MODE and we must neither CoUninitialize nor switch it - the existing
// apartment stays authoritative. S_OK/S_FALSE both pair with CoUninitialize; the changed-mode
// failure does not.
struct MtaComInit {
    bool own = false;
    MtaComInit() { own = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
    ~MtaComInit() { if (own) CoUninitialize(); }
    MtaComInit(const MtaComInit&) = delete;
    MtaComInit& operator=(const MtaComInit&) = delete;
};

GUID Subtype(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return MFVideoFormat_H264;
        case rc::VideoCodec::HEVC: return MFVideoFormat_HEVC;
        case rc::VideoCodec::AV1: return RC_MF_AV1;
    }
    return MFVideoFormat_HEVC;
}

LUID DeviceLuid(ID3D11Device* device) {
    DXGI_ADAPTER_DESC desc{};
    if (!device) return desc.AdapterLuid;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
        adapter->GetDesc(&desc);
    return desc.AdapterLuid;
}

void ShutdownMft(IMFTransform* mft) {
    if (!mft) return;
    ComPtr<IMFShutdown> shutdown;
    if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&shutdown))) && shutdown) {
        shutdown->Shutdown();
    }
}

bool MftSupportsInputSubtype(IMFTransform* mft, rc::VideoCodec codec, const GUID& subtype) {
    if (!mft) return false;
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
        attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }
    auto checkAvailable = [&]() -> bool {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            const HRESULT hr = mft->GetInputAvailableType(0, i, &type);
            if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !type) break;
            GUID sub{};
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == subtype) {
                return true;
            }
        }
        return false;
    };
    bool supported = checkAvailable();
    if (!supported) {
        // Video encoder MFTs often require SetOutputType before GetInputAvailableType
        // succeeds (MF_E_TRANSFORM_TYPE_NOT_SET) or exposes 10-bit P010 input.
        ComPtr<IMFMediaType> outType;
        if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, Subtype(codec));
            outType->SetUINT32(MF_MT_AVG_BITRATE, 20'000'000u);
            MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, 1920u, 1080u);
            MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, 60u, 1u);
            MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
            outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (codec == rc::VideoCodec::HEVC && subtype == MFVideoFormat_P010) {
                outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_10);
            }
            if (SUCCEEDED(mft->SetOutputType(0, outType.Get(), 0))) {
                supported = checkAvailable();
            }
        }
    }
    ShutdownMft(mft);
    return supported;
}

// Finds a hardware encoder MFT for the codec on the device's adapter.
// Pass 1 requires an exact MFT_ENUM_ADAPTER_LUID match; pass 2 falls back to MFTs
// that do not expose an adapter LUID. For 10-bit, retries without an input-type filter
// because some Intel QSV/Arc and AMD MFTs omit P010 from registry metadata.
struct MfSelectionInfo {
    std::string friendlyName;
    bool luidMatched = false;
    bool inputFiltered = true;
    LUID adapterLuid{};
};

ComPtr<IMFTransform> FindEncoder(ID3D11Device* device, rc::VideoCodec codec, bool tenBit,
                                 bool requireExactInputType = false, MfSelectionInfo* sel = nullptr) {
    MtaComInit com;
    EnsureMfStarted();
    const LUID want = DeviceLuid(device);
    const bool haveWant = (want.LowPart != 0 || want.HighPart != 0);
    if (sel) {
        *sel = {};
        sel->adapterLuid = want;
    }
    MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, Subtype(codec)};

    auto search = [&](const MFT_REGISTER_TYPE_INFO* inType) -> ComPtr<IMFTransform> {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, inType,
                             &out, &activates, &count))) {
            return nullptr;
        }
        ComPtr<IMFTransform> result;
        for (int pass = 0; pass < 2 && !result; ++pass) {
            for (UINT32 i = 0; i < count && !result; i++) {
                UINT64 luid = 0;
                const bool hasLuid = SUCCEEDED(activates[i]->GetUINT64(MFT_ENUM_ADAPTER_LUID, &luid));
                if (pass == 0) {
                    if (!haveWant || !hasLuid) continue;
                    LUID l{};
                    l.LowPart = DWORD(luid & 0xFFFFFFFFu);
                    l.HighPart = LONG(luid >> 32);
                    if (l.LowPart != want.LowPart || l.HighPart != want.HighPart) continue;
                } else {
                    if (haveWant && hasLuid) continue;
                }
                if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&result))) && result && sel) {
                    LPWSTR wname = nullptr;
                    UINT32 wlen = 0;
                    if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &wname, &wlen)) && wname) {
                        sel->friendlyName = Narrow(wname);
                        CoTaskMemFree(wname);
                    }
                    sel->luidMatched = (pass == 0);
                    sel->inputFiltered = (inType != nullptr);
                }
            }
        }
        for (UINT32 i = 0; i < count; i++) activates[i]->Release();
        CoTaskMemFree(activates);
        return result;
    };

    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12};
    ComPtr<IMFTransform> mft = search(&in);
    if (!mft && tenBit && !requireExactInputType) {
        mft = search(nullptr);
    }
    return mft;
}

class MfEncoder final : public VideoEncoder {
   public:
    ~MfEncoder() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ShutdownLocked();
    }

    const char* Name() const override { return "MediaFoundation"; }

    bool Init(ID3D11Device* device, const EncoderConfig& config) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        MtaComInit com;
        ShutdownLocked();
        EncoderConfig sanitized = config;
        if (!device || !ValidateAndSanitizeEncoderConfig(sanitized)) {
            RC_LOGE("MF: invalid device or dimensions (%ux%u)", config.width, config.height);
            return false;
        }
        m_config = sanitized;
        MfSelectionInfo sel{};
        m_transform = FindEncoder(device, m_config.codec, m_config.tenBit, false, &sel);
        if (!m_transform) {
            RC_LOGE("MF: no hardware %s encoder", CodecName(m_config.codec));
            return false;
        }
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(m_transform->GetAttributes(&attrs)) && attrs) {
            attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        m_transform.As(&m_events);
        m_transform.As(&m_codecApi);
        if (!m_events) {
            RC_LOGE("MF: the %s encoder gives no event generator (synchronous MFT)", CodecName(m_config.codec));
            ShutdownLocked();
            return false;
        }

        UINT token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &m_deviceManager))) {
            ShutdownLocked();
            return false;
        }
        if (FAILED(m_deviceManager->ResetDevice(device, token))) {
            RC_LOGE("MF: the DXGI device manager rejected the device");
            ShutdownLocked();
            return false;
        }
        if (FAILED(m_transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, ULONG_PTR(m_deviceManager.Get())))) {
            RC_LOGE("MF: encoder rejected D3D manager");
            ShutdownLocked();
            return false;
        }

        if (m_codecApi) {
            // The rate numbers come from the shared pure derivation (encoder.h):
            // same expressions the offline sweep checks.
            const MfEncoderParams rate = DeriveMfParams(m_config);
            SetCodecValue(CODECAPI_AVLowLatencyMode, VARIANT_TRUE, VT_BOOL);
            SetCodecValue(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, VT_UI4);
            SetCodecValue(CODECAPI_AVEncCommonMeanBitRate, rate.meanBitRate, VT_UI4);
            // Even frame sizes for low latency, like the other encoders. Not all encoders take it.
            SetCodecValue(CODECAPI_AVEncCommonBufferSize, rate.bufferSize, VT_UI4);
            SetCodecValue(CODECAPI_AVEncMPVDefaultBPictureCount, 0, VT_UI4);
            SetCodecValue(CODECAPI_AVEncMPVGOPSize, 0, VT_UI4);
            SetCodecValue(CODECAPI_AVEncCommonQualityVsSpeed, m_config.desktop ? 50 : 0, VT_UI4);
        }

        const MfEncoderParams rate = DeriveMfParams(m_config);
        auto makeOutType = [&](bool withColor, bool withProfile) -> ComPtr<IMFMediaType> {
            ComPtr<IMFMediaType> t;
            if (FAILED(MFCreateMediaType(&t)) || !t) return nullptr;
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, Subtype(m_config.codec));
            t->SetUINT32(MF_MT_AVG_BITRATE, rate.meanBitRate);
            MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, m_config.width, m_config.height);
            MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, rate.frameRateNum, 1000);
            MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (withColor) {
                t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                // Chroma siting: psUV samples each 2x2 block at its centre (0.5, 0.5);
                // MPEG-2 centre siting matches H.264/HEVC chroma_sample_location_type 1,
                // instead of the default top-left cosited type 0.
                t->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2);
            }
            if (withProfile) {
                if (m_config.codec == rc::VideoCodec::H264) t->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
                if (m_config.codec == rc::VideoCodec::HEVC) {
                    t->SetUINT32(MF_MT_MPEG2_PROFILE,
                                 m_config.tenBit ? eAVEncH265VProfile_Main_420_10 : eAVEncH265VProfile_Main_420_8);
                }
            }
            return t;
        };

        HRESULT hr = E_FAIL;
        ComPtr<IMFMediaType> outType = makeOutType(true, true);
        if (outType) hr = m_transform->SetOutputType(0, outType.Get(), 0);
        if (FAILED(hr)) {
            outType = makeOutType(false, true);
            if (outType) hr = m_transform->SetOutputType(0, outType.Get(), 0);
        }
        if (FAILED(hr) && !m_config.tenBit) {
            outType = makeOutType(false, false);
            if (outType) hr = m_transform->SetOutputType(0, outType.Get(), 0);
        }
        if (FAILED(hr)) {
            RC_LOGE("MF: SetOutputType failed %s", HResultString(hr).c_str());
            ShutdownLocked();
            return false;
        }
        auto makeInType = [&](bool withColor) -> ComPtr<IMFMediaType> {
            ComPtr<IMFMediaType> t;
            if (FAILED(MFCreateMediaType(&t)) || !t) return nullptr;
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            t->SetGUID(MF_MT_SUBTYPE, m_config.tenBit ? MFVideoFormat_P010 : MFVideoFormat_NV12);
            MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, m_config.width, m_config.height);
            MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, rate.frameRateNum, 1000);
            MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
            if (withColor) {
                t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                // Same centre (MPEG-2) chroma siting as the output type: the converter's
                // psUV also samples the 2x2 block at its centre (0.5, 0.5).
                t->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2);
            }
            return t;
        };
        hr = E_FAIL;
        ComPtr<IMFMediaType> inType = makeInType(true);
        if (inType) hr = m_transform->SetInputType(0, inType.Get(), 0);
        if (FAILED(hr)) {
            inType = makeInType(false);
            if (inType) hr = m_transform->SetInputType(0, inType.Get(), 0);
        }
        if (FAILED(hr)) {
            RC_LOGE("MF: SetInputType failed %s", HResultString(hr).c_str());
            ShutdownLocked();
            return false;
        }
        MFT_OUTPUT_STREAM_INFO info{};
        m_transform->GetOutputStreamInfo(0, &info);
        m_providesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        m_outputBufferSize = std::max<DWORD>({info.cbSize, m_config.width * m_config.height, 4u * 1024u * 1024u});

        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        m_frameDuration = int64_t(10'000'000.0 / double(m_config.fps));
        RC_LOGI("MediaFoundation %s %ux%u @%.0f fps, %u kbps (mft='%s', luidMatch=%d, luid=%08lx:%08lx, in=%s, out=%s)",
                CodecName(m_config.codec), m_config.width, m_config.height, m_config.fps, m_config.bitrateKbps,
                sel.friendlyName.empty() ? "unknown" : sel.friendlyName.c_str(), int(sel.luidMatched),
                static_cast<unsigned long>(sel.adapterLuid.HighPart),
                static_cast<unsigned long>(sel.adapterLuid.LowPart), m_config.tenBit ? "P010" : "NV12",
                CodecName(m_config.codec));
        return true;
    }

    bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!input || !m_transform || !m_events) return false;
        ApplyPendingBitrateLocked();
        if (forceKeyframe) m_forceNextKeyframe = true;

        auto makeSample = [&](int64_t sampleTime) -> ComPtr<IMFSample> {
            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), input, 0, FALSE, &buffer)) || !buffer)
                return nullptr;
            ComPtr<IMF2DBuffer> buf2d;
            DWORD contiguousLen = 0;
            if (SUCCEEDED(buffer.As(&buf2d)) && buf2d && SUCCEEDED(buf2d->GetContiguousLength(&contiguousLen))) {
                buffer->SetCurrentLength(contiguousLen);
            }
            ComPtr<IMFSample> s;
            if (FAILED(MFCreateSample(&s)) || !s) return nullptr;
            s->AddBuffer(buffer.Get());
            s->SetSampleTime(sampleTime);
            s->SetSampleDuration(m_frameDuration);
            return s;
        };

        const int64_t sampleTime = m_timestamp;
        ComPtr<IMFSample> sample = makeSample(sampleTime);
        if (!sample) return false;
        const uint64_t ts = m_frameCount;

        // Wait until the MFT asks for input (buffering any output meanwhile without dropping it).
        // Both waits are bounded well below a frame-time stall budget: a hung MFT used to
        // block the encode thread for up to two seconds before the caller reset the encoder.
        const int64_t inputDeadlineNs = rc::NowNs() + kInputDeadlineNs;
        while (m_needInput == 0) {
            const int64_t remMs = (inputDeadlineNs - rc::NowNs() + 999'999LL) / 1'000'000LL;
            if (remMs <= 0 || !PumpEvent(int(remMs))) {
                RecoverAfterStall();
                return false;
            }
        }
        const bool wantKeyframe = m_frameCount == 0 || m_forceNextKeyframe;
        if (wantKeyframe && m_codecApi) SetCodecValue(CODECAPI_AVEncVideoForceKeyFrame, 1, VT_UI4);
        if (FAILED(m_transform->ProcessInput(0, sample.Get(), 0))) {
            RecoverAfterStall();
            return false;
        }
        m_forceNextKeyframe = false;
        m_frameCount++;
        m_timestamp += m_frameDuration;
        m_needInput--;
        m_pendingInputs.push_back({sampleTime, ts, false, wantKeyframe});

        // Low-latency encoders emit one output per input; some Intel QSV/Arc and AMD MFTs
        // require 1-2 priming frames before emitting the first METransformHaveOutput.
        const int64_t outputDeadlineNs = rc::NowNs() + kOutputDeadlineNs;
        for (int i = 0; i < 200 && m_readyOutputs.empty(); i++) {
            const int64_t remMs = (outputDeadlineNs - rc::NowNs() + 999'999LL) / 1'000'000LL;
            if (remMs <= 0) {
                RecoverAfterStall();
                return false;
            }
            const bool canPrime = (!m_hasEmittedOutput && m_needInput > 0 && m_primingSubmitted < 2);
            const int waitBudgetMs = canPrime ? int(std::min<int64_t>(15, remMs)) : int(remMs);
            bool timedOut = false;
            if (!PumpEvent(waitBudgetMs, &timedOut)) {
                if (timedOut && canPrime) {
                    const int64_t primeTime = m_timestamp;
                    ComPtr<IMFSample> prime = makeSample(primeTime);
                    if (!prime || FAILED(m_transform->ProcessInput(0, prime.Get(), 0))) {
                        RecoverAfterStall();
                        return false;
                    }
                    m_timestamp += m_frameDuration;
                    m_needInput--;
                    m_primingSubmitted++;
                    m_pendingInputs.push_back({primeTime, ts == 0 ? ~uint64_t(0) : ts, true, false});
                    continue;
                }
                RecoverAfterStall();
                return false;
            }
        }
        if (m_readyOutputs.empty()) {
            RecoverAfterStall();
            return false;
        }
        out = std::move(m_readyOutputs.front());
        m_readyOutputs.pop_front();
        return true;
    }

    void SetBitrate(uint32_t kbps) override {
        if (kbps == 0) return;
        m_pendingBitrateKbps.store(std::min<uint32_t>(kbps, 4'000'000u), std::memory_order_relaxed);
    }

   private:
    // Steady-state waits for one frame; a healthy low-latency MFT answers in a few ms.
    static constexpr int64_t kInputDeadlineNs = 200'000'000LL;
    static constexpr int64_t kOutputDeadlineNs = 200'000'000LL;

    // A timed-out MFT still holds the samples it never returned: flush discards them,
    // START_OF_STREAM resumes the pipeline, and the next frame is forced to IDR so the
    // decoder can resynchronise. Priming is re-armed because the pipeline is cold again.
    void RecoverAfterStall() {
        if (!m_transform) return;
        m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        m_pendingInputs.clear();
        m_readyOutputs.clear();
        m_needInput = 0;
        m_hasEmittedOutput = false;
        m_primingSubmitted = 0;
        // Re-prime the frame-number sequence after a flush: keeping the old counter would let
        // the post-recovery priming frames reuse timestamps that collided with the pre-stall
        // sequence.
        m_timestamp = 0;
        m_frameCount = 0;
        m_forceNextKeyframe = true;
    }

    void ApplyPendingBitrateLocked() {
        const uint32_t kbps = m_pendingBitrateKbps.exchange(0, std::memory_order_relaxed);
        if (kbps == 0) return;
        m_config.bitrateKbps = kbps;
        if (m_codecApi) {
            const MfEncoderParams rate = DeriveMfParams(m_config);
            SetCodecValue(CODECAPI_AVEncCommonMeanBitRate, rate.meanBitRate, VT_UI4);
            SetCodecValue(CODECAPI_AVEncCommonBufferSize, rate.bufferSize, VT_UI4);
        }
    }

    void ShutdownLocked() {
        if (m_transform) {
            m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            m_transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
            ShutdownMft(m_transform.Get());
        }
        m_events.Reset();
        m_codecApi.Reset();
        m_transform.Reset();
        m_deviceManager.Reset();
        m_needInput = 0;
        m_primingSubmitted = 0;
        m_hasEmittedOutput = false;
        m_timestamp = 0;
        m_frameCount = 0;
        m_forceNextKeyframe = false;
        m_pendingBitrateKbps.store(0, std::memory_order_relaxed);
        m_pendingInputs.clear();
        m_readyOutputs.clear();
    }

    void SetCodecValue(const GUID& api, UINT32 value, VARTYPE type) {
        VARIANT v;
        VariantInit(&v);
        v.vt = type;
        if (type == VT_BOOL)
            v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
        else
            v.ulVal = value;
        m_codecApi->SetValue(&api, &v);
    }

    bool PumpEvent(int maxWaitMs, bool* timedOut = nullptr) {
        if (timedOut) *timedOut = false;
        ComPtr<IMFMediaEvent> event;
        // The stream thread must also notice a quit or a dead driver: an unbounded wait here
        // froze the encoder thread, and with it the Stop() join. Use wall-clock deadlines and
        // yield briefly for fast hardware encodes so Sleep(1) does not add 0.5-1.5 ms per frame.
        const int64_t startNs = rc::NowNs();
        const int64_t deadlineNs = startNs + int64_t(std::max(0, maxWaitMs)) * 1'000'000LL;
        constexpr int64_t kFastYieldNs = 1'500'000LL;
        for (;;) {
            const HRESULT hr = m_events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
            if (hr != MF_E_NO_EVENTS_AVAILABLE) {
                if (FAILED(hr)) return false;
                break;
            }
            const int64_t nowNs = rc::NowNs();
            if (nowNs >= deadlineNs) {
                if (timedOut) *timedOut = true;
                return false;
            }
            if (nowNs - startNs < kFastYieldNs)
                SwitchToThread();
            else
                rc::SleepMs(1);
        }
        MediaEventType type = MEUnknown;
        if (!event || FAILED(event->GetType(&type))) return false;
        HRESULT status = S_OK;
        if (FAILED(event->GetStatus(&status)) || FAILED(status) || type == MEError) return false;
        if (type == METransformNeedInput) {
            m_needInput++;
        } else if (type == METransformHaveOutput) {
            return DrainOutput();
        }
        return true;
    }

    bool DrainOutput() {
        for (int attempt = 0; attempt < 2; ++attempt) {
            MFT_OUTPUT_DATA_BUFFER output{};
            ComPtr<IMFSample> provided;
            if (!m_providesSamples) {
                ComPtr<IMFMediaBuffer> buf;
                if (FAILED(MFCreateMemoryBuffer(m_outputBufferSize, &buf)) || !buf) return false;
                if (FAILED(MFCreateSample(&provided)) || !provided) return false;
                provided->AddBuffer(buf.Get());
                output.pSample = provided.Get();
            }
            DWORD status = 0;
            HRESULT hr = m_transform->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) output.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (m_providesSamples && output.pSample) output.pSample->Release();
                ComPtr<IMFMediaType> type;
                if (FAILED(m_transform->GetOutputAvailableType(0, 0, &type)) ||
                    FAILED(m_transform->SetOutputType(0, type.Get(), 0))) {
                    return false;
                }
                MFT_OUTPUT_STREAM_INFO info{};
                m_transform->GetOutputStreamInfo(0, &info);
                m_providesSamples =
                    (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                m_outputBufferSize = std::max<DWORD>({info.cbSize, m_config.width * m_config.height, 4u * 1024u * 1024u});
                continue;
            }
            if (FAILED(hr)) {
                if (m_providesSamples && output.pSample) output.pSample->Release();
                return hr == MF_E_TRANSFORM_NEED_MORE_INPUT;
            }
            IMFSample* s = output.pSample;
            if (s) {
                LONGLONG outSampleTime = 0;
                const bool hasSampleTime = SUCCEEDED(s->GetSampleTime(&outSampleTime));
                SubmittedFrame meta{};
                bool matched = false;
                if (hasSampleTime) {
                    for (auto it = m_pendingInputs.begin(); it != m_pendingInputs.end(); ++it) {
                        if (it->sampleTime == outSampleTime) {
                            meta = *it;
                            m_pendingInputs.erase(m_pendingInputs.begin(), std::next(it));
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched && !m_pendingInputs.empty()) {
                    meta = m_pendingInputs.front();
                    m_pendingInputs.pop_front();
                    matched = true;
                }
                // Keep startup priming outputs in the stream so the MFT DPB reference chain
                // and pipeline depth stay intact without triggering frame-3 stalls.
                ComPtr<IMFMediaBuffer> contiguous;
                if (SUCCEEDED(s->ConvertToContiguousBuffer(&contiguous)) && contiguous) {
                    EncodedFrame frame;
                    BYTE* data = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(contiguous->Lock(&data, nullptr, &len))) {
                        if (data && len > 0) frame.data.assign(data, data + len);
                        contiguous->Unlock();
                    }
                    if (!frame.data.empty()) {
                        frame.timestamp = matched ? meta.frameTs : (m_frameCount > 0 ? m_frameCount - 1 : 0);
                        UINT32 clean = 0;
                        if (SUCCEEDED(s->GetUINT32(MFSampleExtension_CleanPoint, &clean)))
                            frame.keyframe = clean != 0;
                        else
                            frame.keyframe = matched && meta.wantKeyframe;
                        m_readyOutputs.push_back(std::move(frame));
                        m_hasEmittedOutput = true;
                    }
                }
            }
            if (m_providesSamples && s) s->Release();
            return true;
        }
        return false;
    }

    struct SubmittedFrame {
        int64_t sampleTime = 0;
        uint64_t frameTs = 0;
        bool isPriming = false;
        bool wantKeyframe = false;
    };

    std::mutex m_mutex;
    std::atomic<uint32_t> m_pendingBitrateKbps{0};
    ComPtr<IMFTransform> m_transform;
    ComPtr<IMFMediaEventGenerator> m_events;
    ComPtr<ICodecAPI> m_codecApi;
    ComPtr<IMFDXGIDeviceManager> m_deviceManager;
    bool m_providesSamples = true;
    DWORD m_outputBufferSize = 0;
    int m_needInput = 0;
    int m_primingSubmitted = 0;
    bool m_hasEmittedOutput = false;
    bool m_forceNextKeyframe = false;
    int64_t m_timestamp = 0;
    uint64_t m_frameCount = 0;
    int64_t m_frameDuration = 111111;
    std::deque<SubmittedFrame> m_pendingInputs;
    std::deque<EncodedFrame> m_readyOutputs;
};

}  // namespace

bool MfProbe(ID3D11Device* device, EncoderCaps& caps) {
    auto hasEncoder = [&](rc::VideoCodec codec, bool tenBit, bool requireExact = false) {
        ComPtr<IMFTransform> mft = FindEncoder(device, codec, tenBit, requireExact);
        if (!mft) return false;
        ShutdownMft(mft.Get());
        return true;
    };
    auto probe10 = [&](rc::VideoCodec codec) {
        if (hasEncoder(codec, true, true)) return true;
        ComPtr<IMFTransform> mft = FindEncoder(device, codec, true, false);
        return MftSupportsInputSubtype(mft.Get(), codec, MFVideoFormat_P010);
    };
    caps.h264 = hasEncoder(rc::VideoCodec::H264, false);
    caps.hevc = hasEncoder(rc::VideoCodec::HEVC, false);
    caps.av1 = hasEncoder(rc::VideoCodec::AV1, false);
    caps.hevc10 = caps.hevc && probe10(rc::VideoCodec::HEVC);
    caps.av110 = caps.av1 && probe10(rc::VideoCodec::AV1);
    caps.maxWidth = 4096;
    caps.maxHeight = 4096;
    // The MF backend label is only written when an encoder was actually found; a probe that
    // found nothing leaves caps.backend empty instead of a misleading "mf" tag.
    if (!(caps.h264 || caps.hevc || caps.av1)) return false;
    caps.backend = "mf";
    return true;
}

std::unique_ptr<VideoEncoder> CreateMfEncoder() { return std::make_unique<MfEncoder>(); }

}  // namespace rcs
