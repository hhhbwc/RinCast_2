#include "color_convert.h"

#include <atomic>
#include <cstring>
#include <utility>

#include "../gpu.h"
#include "rc/platform.h"

namespace rcs {

namespace {

ID3D11Device* RawDevicePtr(ID3D11Device* p) { return p; }
ID3D11Device* RawDevicePtr(const ComPtr<ID3D11Device>& p) { return p.Get(); }

class D3D11ContextLock {
   public:
    explicit D3D11ContextLock(ID3D11DeviceContext* ctx) {
        if (!ctx) return;
        if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&m_mt))) && m_mt && m_mt->GetMultithreadProtected()) {
            m_mt->Enter();
            m_locked = true;
        }
    }
    ~D3D11ContextLock() {
        if (m_locked && m_mt) m_mt->Leave();
    }
    D3D11ContextLock(const D3D11ContextLock&) = delete;
    D3D11ContextLock& operator=(const D3D11ContextLock&) = delete;

   private:
    ComPtr<ID3D11Multithread> m_mt;
    bool m_locked = false;
};

// {4A8B1C72-2F9E-4C1A-9E35-7B6D0C5F2A11}
const GUID kColorConvertSrvCacheGuid = {
    0x4a8b1c72, 0x2f9e, 0x4c1a, {0x9e, 0x35, 0x7b, 0x6d, 0x0c, 0x5f, 0x2a, 0x11}};

// Lifetime-bound to ColorConverter::m_yuv via SetPrivateDataInterface so cached input SRVs
// cover the 3-texture VR swapchain without per-frame CreateShaderResourceView thrash and
// release automatically on Init() resize, device-lost, or ~ColorConverter().
struct SrvCache final : public IUnknown {
    static constexpr size_t kCapacity = 3;
    struct Entry {
        ID3D11Texture2D* key = nullptr;
        ComPtr<ID3D11ShaderResourceView> srv;
        bool isHdrFloat = false;
    };
    Entry entries[kCapacity]{};
    size_t nextEvict = 0;
    std::atomic<ULONG> refs{1};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete this;
        return n;
    }
};

}  // namespace

// BT.709 limited range. Chroma is sampled at the centre of each 2x2 block
// (bilinear tap at the shared corner averages the four source pixels).
static const char* kShader = R"(
cbuffer Params : register(b0) {
    float2 invSize;
    float ditherAmp;
    float isStereo;
    float4 rangeParams;  // yScale, yOffset, uvScale, uvOffset
    float4 extraParams;  // x = hdrFloatToSdr, y = chromaLeftAligned, zw = temporal dither offset
};
Texture2D src : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;
}
static const float3 kY = float3(0.2126, 0.7152, 0.0722);
static const float3 kU = float3(-0.1145721, -0.3854279, 0.5);
static const float3 kV = float3(0.5, -0.4541529, -0.0458471);

float Ign(float2 pos) {
    return frac(52.9829189 * frac(dot(pos, float2(0.06711056, 0.00583715))));
}

float3 ToSdrSrgb(float3 c) {
    c = (isnan(c) || c <= 0.0) ? 0.0 : min(c, 65504.0);
    // Max-component peak compression: scale all channels by the same ratio above the knee so
    // hue and saturation ratios survive, while [0, 0.8] stays bit-for-bit unchanged.
    const float kKnee = 0.8;
    const float kHeadroom = 1.0 - kKnee;
    float peak = max(c.r, max(c.g, c.b));
    if (peak > kKnee) {
        float d = peak - kKnee;
        float target = kKnee + (kHeadroom * d) / (kHeadroom + d);
        c *= target / peak;
    }
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055;
    return saturate(lerp(lo, hi, step(0.0031308, c)));
}

float3 SampleSdrRgb(float2 uv) {
    float3 raw = src.Sample(samp, uv).rgb;
    if (extraParams.x > 0.5) return ToSdrSrgb(raw);
    return isnan(raw) ? 0.0 : saturate(raw);
}

float psY(V i) : SV_Target {
    float2 uv = i.uv;
    if (isStereo > 0.5) {
        float eye = step(0.5, uv.x);
        uv.x = clamp(uv.x, eye * 0.5 + 0.5 * invSize.x, eye * 0.5 + 0.5 - 0.5 * invSize.x);
    }
    float3 rgb = SampleSdrRgb(uv);
    float y = dot(rgb, kY) * rangeParams.x + rangeParams.y;
    if (ditherAmp > 0.0) {
        float2 p = i.pos.xy + extraParams.zw;
        float n = (Ign(p) + Ign(p + float2(17.0, 31.0)) - 1.0) * 0.5;
        y += n * ditherAmp;
    }
    return clamp(y, rangeParams.y, rangeParams.y + rangeParams.x);
}
float2 psUV(V i) : SV_Target {
    float2 uv = i.uv;
    // AMF co-sited 4:2:0 chroma on AMD (0x1002): chroma sample j sits at luma x = 2j, not 2j+0.5,
    // so read half a luma texel left of the default co-sited-corner midpoint before eye clamping.
    if (extraParams.y > 0.5) uv.x -= 0.5 * invSize.x;
    if (isStereo > 0.5) {
        float eye = step(0.5, uv.x);
        uv.x = clamp(uv.x, eye * 0.5 + 0.5 * invSize.x, eye * 0.5 + 0.5 - 0.5 * invSize.x);
    }
    float3 rgb = SampleSdrRgb(uv);
    float2 chroma = float2(dot(rgb, kU), dot(rgb, kV)) * rangeParams.z + rangeParams.w;
    if (ditherAmp > 0.0) {
        float2 p = i.pos.xy + extraParams.zw;
        float nu = (Ign(p) + Ign(p + float2(17.0, 31.0)) - 1.0) * 0.5;
        float nv = (Ign(p + float2(13.0, 7.0)) + Ign(p + float2(29.0, 41.0)) - 1.0) * 0.5;
        chroma += float2(nu, nv) * ditherAmp;
    }
    float uvLo = rangeParams.w - 0.5 * rangeParams.z;
    float uvHi = rangeParams.w + 0.5 * rangeParams.z;
    return clamp(chroma, uvLo, uvHi);
}
)";

namespace {

// Shared across the 3 rotating VR ColorConverter instances so consecutive frames never repeat phase.
std::atomic<uint32_t> g_ditherPhase{0};

void DropSrvCache(ID3D11Texture2D* yuv, const GUID& guid) {
    if (!yuv) return;
    yuv->SetPrivateDataInterface(guid, nullptr);
}

}  // namespace

ColorConverter::~ColorConverter() {
    // The SRV cache lives on the YUV texture and holds views of the last inputs.
    // Releasing those views only from the texture destructor leaves the NVIDIA
    // driver threads that Convert started alive after the D3D device is gone.
    ResetInputCache();
    DropSrvCache(m_yuv.Get(), kColorConvertSrvCacheGuid);
}

ColorConverter& ColorConverter::operator=(ColorConverter&& other) {
    if (this == &other) return *this;
    // Device-lost recovery replaces the converter by assignment, which releases
    // the old YUV texture without running this object's destructor.
    ResetInputCache();
    DropSrvCache(m_yuv.Get(), kColorConvertSrvCacheGuid);
    m_device = std::move(other.m_device);
    m_yuv = std::move(other.m_yuv);
    m_rtvY = std::move(other.m_rtvY);
    m_rtvUV = std::move(other.m_rtvUV);
    m_vs = std::move(other.m_vs);
    m_psY = std::move(other.m_psY);
    m_psUV = std::move(other.m_psUV);
    m_sampler = std::move(other.m_sampler);
    m_raster = std::move(other.m_raster);
    m_params = std::move(other.m_params);
    m_paramsHdr = std::move(other.m_paramsHdr);
    m_lastInput = other.m_lastInput;
    m_inputSrv = std::move(other.m_inputSrv);
    m_inputIsHdrFloat = other.m_inputIsHdrFloat;
    m_width = other.m_width;
    m_height = other.m_height;
    m_tenBit = other.m_tenBit;
    m_isStereo = other.m_isStereo;
    m_chromaLeftAligned = other.m_chromaLeftAligned;
    other.m_lastInput = nullptr;
    other.m_inputIsHdrFloat = false;
    other.m_width = 0;
    other.m_height = 0;
    other.m_tenBit = false;
    other.m_isStereo = false;
    other.m_chromaLeftAligned = false;
    return *this;
}

bool ColorConverter::Init(ID3D11Device* device, UINT width, UINT height, bool tenBit, bool isStereo,
                          bool chromaLeftAligned) {
    // Reset all resources up front and on any failure path so Init() is atomic
    // and never leaks partially-created GPU objects.
    auto resetAll = [this]() {
        ResetInputCache();
        DropSrvCache(m_yuv.Get(), kColorConvertSrvCacheGuid);
        m_device = nullptr;
        m_width = 0;
        m_height = 0;
        m_tenBit = false;
        m_isStereo = false;
        m_chromaLeftAligned = false;
        m_yuv.Reset();
        m_rtvY.Reset();
        m_rtvUV.Reset();
        m_vs.Reset();
        m_psY.Reset();
        m_psUV.Reset();
        m_sampler.Reset();
        m_raster.Reset();
        m_params.Reset();
        m_paramsHdr.Reset();
        m_inputSrv.Reset();
        m_lastInput = nullptr;
        m_inputIsHdrFloat = false;
    };
    resetAll();
    if (!device || width < 2 || height < 2 || (width & 1u) != 0 || (height & 1u) != 0 ||
        width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        return false;
    }
    const HRESULT removedReason = device->GetDeviceRemovedReason();
    if (FAILED(removedReason)) {
        RC_LOGE("Colour conversion init aborted: D3D11 device lost (%s)", HResultString(removedReason).c_str());
        return false;
    }

    m_device = device;
    m_width = width;
    m_height = height;
    m_tenBit = tenBit;
    m_isStereo = isStereo;
    m_chromaLeftAligned = chromaLeftAligned;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device->CreateTexture2D(&td, nullptr, &m_yuv);
    if (FAILED(hr)) {
        RC_LOGE("Create YUV texture failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    {
        ComPtr<SrvCache> cache;
        cache.Attach(new SrvCache());
        m_yuv->SetPrivateDataInterface(kColorConvertSrvCacheGuid, cache.Get());
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    hr = device->CreateRenderTargetView(m_yuv.Get(), &rd, &m_rtvY);
    if (FAILED(hr)) {
        RC_LOGE("Create Y RTV failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    rd.Format = tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    hr = device->CreateRenderTargetView(m_yuv.Get(), &rd, &m_rtvUV);
    if (FAILED(hr)) {
        RC_LOGE("Create UV RTV failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    auto vs = CompileShader(kShader, "vs", "vs_5_0");
    auto psY = CompileShader(kShader, "psY", "ps_5_0");
    auto psUV = CompileShader(kShader, "psUV", "ps_5_0");
    if (!vs || !psY || !psUV) {
        resetAll();
        return false;
    }
    // A47: device loss / OOM makes these Create* fail; ignoring the HRESULT let
    // Init() report success and Convert() bind null objects. Check all of them.
    hr = device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert VS failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    hr = device->CreatePixelShader(psY->GetBufferPointer(), psY->GetBufferSize(), nullptr, &m_psY);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert psY failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    hr = device->CreatePixelShader(psUV->GetBufferPointer(), psUV->GetBufferSize(), nullptr, &m_psUV);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert psUV failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = device->CreateSamplerState(&sd, &m_sampler);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert sampler failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    hr = device->CreateRasterizerState(&rs, &m_raster);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert rasterizer failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    // Exact ITU-R BT.709 limited-range quantization:
    // - NV12 (8-bit UNORM):  Y in [16, 235]/255,   UV in [16, 240]/255 (neutral 128/255)
    // - P010 (10-bit in top bits of 16-bit UNORM, code << 6):
    //   Y in [64, 940]*64/65535, UV in [64, 960]*64/65535 (exact neutral 512*64/65535 = 32768/65535,
    //   avoiding the +2 LSB magenta shift and +3 LSB highlight overshoot of 8-bit 128/255 scaling).
    const float paramsData[12] = {
        width ? 1.0f / float(width) : 0.0f,
        height ? 1.0f / float(height) : 0.0f,
        tenBit ? (32.0f / 65535.0f) : (1.0f / 255.0f),
        isStereo ? 1.0f : 0.0f,
        tenBit ? (56064.0f / 65535.0f) : (219.0f / 255.0f),
        tenBit ? (4096.0f / 65535.0f) : (16.0f / 255.0f),
        tenBit ? (57344.0f / 65535.0f) : (224.0f / 255.0f),
        tenBit ? (32768.0f / 65535.0f) : (128.0f / 255.0f),
        0.0f,
        0.0f,
        0.0f,
        0.0f,
    };
    float paramsHdrData[12];
    for (int i = 0; i < 12; ++i) paramsHdrData[i] = paramsData[i];
    paramsHdrData[8] = 1.0f;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(paramsData);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA initData{paramsData, 0, 0};
    hr = device->CreateBuffer(&bd, &initData, &m_params);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert constant buffer failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    D3D11_SUBRESOURCE_DATA initHdrData{paramsHdrData, 0, 0};
    hr = device->CreateBuffer(&bd, &initHdrData, &m_paramsHdr);
    if (FAILED(hr)) {
        RC_LOGE("Create color-convert HDR constant buffer failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    return true;
}

void ColorConverter::ResetInputCache() {
    m_inputSrv.Reset();
    m_lastInput = nullptr;
    m_inputIsHdrFloat = false;
    if (m_yuv) {
        SrvCache* rawCache = nullptr;
        UINT cacheSize = sizeof(rawCache);
        if (SUCCEEDED(m_yuv->GetPrivateData(kColorConvertSrvCacheGuid, &cacheSize, &rawCache)) && rawCache) {
            ComPtr<SrvCache> cache;
            cache.Attach(rawCache);
            for (auto& entry : cache->entries) entry = {};
            cache->nextEvict = 0;
        }
    }
}

bool ColorConverter::Convert(ID3D11DeviceContext* ctx, ID3D11Texture2D* rgb) {
    if (!ctx || !rgb || !m_device || !m_rtvY || !m_rtvUV || !m_vs || !m_psY || !m_psUV || !m_sampler || !m_raster ||
        !m_params || !m_paramsHdr || m_width < 2 || m_height < 2) {
        return false;
    }
    ComPtr<ID3D11Device> ctxDevice;
    ctx->GetDevice(&ctxDevice);
    if (!ctxDevice || ctxDevice.Get() != RawDevicePtr(m_device)) {
        RC_LOGE("Colour conversion: device context mismatch");
        return false;
    }
    const HRESULT removedReason = m_device->GetDeviceRemovedReason();
    if (FAILED(removedReason)) {
        ResetInputCache();
        DropSrvCache(m_yuv.Get(), kColorConvertSrvCacheGuid);
        RC_LOGE("Colour conversion: D3D11 device lost (%s)", HResultString(removedReason).c_str());
        return false;
    }

    D3D11ContextLock contextLock(ctx);

    // NOTE (A47): the upstream VR capture surface is a fixed 2-3 texture swapchain,
    // so a live texture is never freed/reallocated at the same address while it is
    // still the current input. A true ABA (new texture reusing an old address) would
    // still defeat this bare-pointer cache; if allocation ever becomes dynamic,
    // replace it with a map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> plus
    // an InvalidateInputCache() on texture rebuild. The failure-path inconsistency
    // below is fixed regardless.
    if (rgb != m_lastInput || !m_inputSrv) {
        ComPtr<SrvCache> cache;
        if (m_yuv) {
            SrvCache* rawCache = nullptr;
            UINT cacheSize = sizeof(rawCache);
            if (SUCCEEDED(m_yuv->GetPrivateData(kColorConvertSrvCacheGuid, &cacheSize, &rawCache)) && rawCache) {
                cache.Attach(rawCache);
            }
        }
        bool cacheHit = false;
        if (cache) {
            for (const auto& entry : cache->entries) {
                if (entry.key == rgb && entry.srv) {
                    m_inputSrv = entry.srv;
                    m_inputIsHdrFloat = entry.isHdrFloat;
                    m_lastInput = rgb;
                    cacheHit = true;
                    break;
                }
            }
        }
        if (!cacheHit) {
            // A47: Reset the cached pointer together with the SRV. Otherwise a failed
            // CreateShaderResourceView below leaves m_lastInput on the OLD texture; the
            // next call passing that same pointer skips this block and binds an empty
            // m_inputSrv -> silent all-black frames.
            m_inputSrv.Reset();
            m_lastInput = nullptr;
            m_inputIsHdrFloat = false;
            D3D11_TEXTURE2D_DESC desc{};
            rgb->GetDesc(&desc);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            // Shared VR textures are typeless; read the raw (gamma-encoded) values.
            // A47: 10-bit / HDR typeless sources must be given a concrete UNORM view
            // or CreateShaderResourceView returns E_INVALIDARG.
            sd.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS      ? DXGI_FORMAT_R8G8B8A8_UNORM
                        : desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS    ? DXGI_FORMAT_B8G8R8A8_UNORM
                        : desc.Format == DXGI_FORMAT_B8G8R8X8_TYPELESS    ? DXGI_FORMAT_B8G8R8X8_UNORM
                        : desc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM
                        : desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS
                            ? DXGI_FORMAT_R16G16B16A16_FLOAT
                            : desc.Format;
            const HRESULT hr = m_device->CreateShaderResourceView(rgb, &sd, &m_inputSrv);
            if (FAILED(hr) || !m_inputSrv) {
                m_inputSrv.Reset();
                RC_LOGE("Colour conversion: source view creation failed (format %u): %s", unsigned(desc.Format),
                        HResultString(hr).c_str());
                return false;
            }
            m_inputIsHdrFloat = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
            m_lastInput = rgb;
            if (cache) {
                size_t slot = cache->nextEvict;
                for (size_t i = 0; i < SrvCache::kCapacity; ++i) {
                    if (!cache->entries[i].srv) {
                        slot = i;
                        break;
                    }
                }
                cache->entries[slot] = {rgb, m_inputSrv, m_inputIsHdrFloat};
                cache->nextEvict = (slot + 1) % SrvCache::kCapacity;
            }
        }
    }
    // The input may still be bound as a render target (e.g. by the capture
    // compositor); D3D11 would silently drop the SRV binding in that case.
    ctx->OMSetRenderTargets(1, m_rtvY.GetAddressOf(), nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, m_inputSrv.GetAddressOf());
    ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    ID3D11Buffer* cb = m_inputIsHdrFloat ? m_paramsHdr.Get() : m_params.Get();
    const uint32_t phase = g_ditherPhase.fetch_add(1u, std::memory_order_relaxed) & 1023u;
    float dynParams[12] = {
        1.0f / float(m_width),
        1.0f / float(m_height),
        m_tenBit ? (32.0f / 65535.0f) : (1.0f / 255.0f),
        m_isStereo ? 1.0f : 0.0f,
        m_tenBit ? (56064.0f / 65535.0f) : (219.0f / 255.0f),
        m_tenBit ? (4096.0f / 65535.0f) : (16.0f / 255.0f),
        m_tenBit ? (57344.0f / 65535.0f) : (224.0f / 255.0f),
        m_tenBit ? (32768.0f / 65535.0f) : (128.0f / 255.0f),
        m_inputIsHdrFloat ? 1.0f : 0.0f,
        m_chromaLeftAligned ? 1.0f : 0.0f,
        float((phase * 37u) % 64u),
        float((phase * 17u) % 64u),
    };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT mapHr = ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(mapHr) || !mapped.pData) {
        RC_LOGE("Colour conversion: constant buffer map failed (%s)", HResultString(mapHr).c_str());
        return false;
    }
    std::memcpy(mapped.pData, dynParams, sizeof(dynParams));
    ctx->Unmap(cb, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->RSSetState(m_raster.Get());
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(nullptr, 0);

    D3D11_VIEWPORT vp{0, 0, float(m_width), float(m_height), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetShader(m_psY.Get(), nullptr, 0);
    ctx->Draw(3, 0);

    vp.Width = float(m_width / 2);
    vp.Height = float(m_height / 2);
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, m_rtvUV.GetAddressOf(), nullptr);
    ctx->PSSetShader(m_psUV.Get(), nullptr, 0);
    ctx->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    return true;
}

}  // namespace rcs

