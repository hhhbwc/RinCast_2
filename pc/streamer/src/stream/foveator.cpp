#include "foveator.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

#include "../gpu.h"
#include "rc/platform.h"

namespace rcs {

namespace {

// For each pixel of the squeezed frame, the place in the full one it shows: along each axis of
// an eye, [0, a) and [a + F, 1] are at density s, [a, a + F) at full density (rc::VrFoveationMetadata).
// Squeezed parts average the pixels they cover instead of picking one, or fine detail would shimmer.
const char* kShader = R"(
Texture2D src : register(t0);
SamplerState samp : register(s0);
cbuffer Params : register(b0) {
    float4 start;    // left eye x, y, right eye x, y
    float4 layout;   // F, density x, density y, hdrFloatToSdr
    float4 texel;    // 1 / full frame width, 1 / height
};
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;
}
// Full-picture position (0..1) of a squeezed position e, along one axis of an eye.
float Unsqueeze(float e, float a, float s) {
    float F = layout.x;
    float p = e * (F + (1 - F) * s);
    if (p < a * s) return p / s;
    if (p < a * s + F) return a + (p - a * s);
    return a + F + (p - a * s - F) / s;
}
float2 EyeUv(float2 p, float eye) {
    return float2(clamp(p.x, eye * 0.5 + 0.5 * texel.x, eye * 0.5 + 0.5 - 0.5 * texel.x), p.y);
}
float3 ToSdrSrgb(float3 c) {
    c = (isnan(c) || c <= 0.0) ? 0.0 : min(c, 65504.0);
    // Preserve SDR [0, 0.8] linearly and roll off HDR highlights (> 0.8) smoothly to 1.0
    // with C1 continuity instead of crushing SDR white (1.0) to 0.5 linear.
    const float kKnee = 0.8;
    const float kHeadroom = 1.0 - kKnee;
    float3 d = max(c - kKnee, 0.0);
    float3 shoulder = kKnee + (kHeadroom * d) / (kHeadroom + d);
    c = lerp(c, shoulder, step(kKnee, c));
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055;
    return saturate(lerp(lo, hi, step(0.0031308, c)));
}
float4 ps(V i) : SV_Target {
    float eye = i.uv.x < 0.5 ? 0 : 1;
    float2 a = eye < 0.5 ? start.xy : start.zw;
    float ux = Unsqueeze(i.uv.x * 2 - eye, a.x, layout.y);
    float uy = Unsqueeze(i.uv.y, a.y, layout.z);
    float2 uv = EyeUv(float2((ux + eye) * 0.5, uy), eye);
    // Taps a quarter of the covered stretch either side of the centre.
    float2 o = float2(ux < a.x || ux >= a.x + layout.x ? 0.25 * texel.x / layout.y : 0,
                      uy < a.y || uy >= a.y + layout.x ? 0.25 * texel.y / layout.z : 0);
    float4 res;
    if (o.x == 0 && o.y == 0) res = src.Sample(samp, uv);
    else if (o.x == 0) res = 0.5 * (src.Sample(samp, EyeUv(uv + float2(0, -o.y), eye)) +
                                    src.Sample(samp, EyeUv(uv + float2(0, o.y), eye)));
    else if (o.y == 0) res = 0.5 * (src.Sample(samp, EyeUv(uv + float2(-o.x, 0), eye)) +
                                    src.Sample(samp, EyeUv(uv + float2(o.x, 0), eye)));
    else res = 0.25 * (src.Sample(samp, EyeUv(uv + float2(-o.x, -o.y), eye)) +
                       src.Sample(samp, EyeUv(uv + float2(o.x, -o.y), eye)) +
                       src.Sample(samp, EyeUv(uv + float2(-o.x, o.y), eye)) +
                       src.Sample(samp, EyeUv(uv + float2(o.x, o.y), eye)));
    if (layout.w > 0.5) res.rgb = ToSdrSrgb(res.rgb);
    return res;
}
)";

struct Params {
    float start[4];
    float layout[4];
    float texel[4];
};

// {9F4E2A1B-6C3D-4E8F-A5B2-1D7C8E9F0A3B}
const GUID kFoveatorSrvCacheGuid = {
    0x9f4e2a1b, 0x6c3d, 0x4e8f, {0xa5, 0xb2, 0x1d, 0x7c, 0x8e, 0x9f, 0x0a, 0x3b}};

// Lifetime-bound to Foveator::m_output via SetPrivateDataInterface so cached input SRVs
// are released automatically on Init() resize and ~Foveator() without modifying foveator.h.
struct SrvCache final : public IUnknown {
    static constexpr size_t kCapacity = 8;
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

}  // namespace

// Foveator::EncodedSize moved inline into foveator.h (TASK-COMBO-SWEEP-2026-11-21):
// the pure config builders and the offline sweep need it without the D3D side.

void Foveator::ReleaseInputCache() {
    m_inputSrv.Reset();
    m_lastInput = nullptr;
    m_inputIsHdrFloat = false;
    if (!m_output) return;
    SrvCache* rawCache = nullptr;
    UINT cacheSize = sizeof(rawCache);
    if (SUCCEEDED(m_output->GetPrivateData(kFoveatorSrvCacheGuid, &cacheSize, &rawCache)) && rawCache) {
        ComPtr<SrvCache> cache;
        cache.Attach(rawCache);
        for (auto& entry : cache->entries) entry = {};
        cache->nextEvict = 0;
    }
    m_output->SetPrivateDataInterface(kFoveatorSrvCacheGuid, nullptr);
}

Foveator::~Foveator() { ReleaseInputCache(); }

Foveator::Foveator(Foveator&& other)
    : m_device(std::move(other.m_device)),
      m_output(std::move(other.m_output)),
      m_rtv(std::move(other.m_rtv)),
      m_vs(std::move(other.m_vs)),
      m_ps(std::move(other.m_ps)),
      m_sampler(std::move(other.m_sampler)),
      m_params(std::move(other.m_params)),
      m_lastInput(other.m_lastInput),
      m_inputSrv(std::move(other.m_inputSrv)),
      m_inputIsHdrFloat(other.m_inputIsHdrFloat),
      m_eyeWidth(other.m_eyeWidth),
      m_eyeHeight(other.m_eyeHeight),
      m_encodedWidth(other.m_encodedWidth),
      m_encodedHeight(other.m_encodedHeight),
      m_fovea(other.m_fovea) {
    other.m_lastInput = nullptr;
    other.m_inputIsHdrFloat = false;
    other.m_eyeWidth = other.m_eyeHeight = other.m_encodedWidth = other.m_encodedHeight = 0;
}

Foveator& Foveator::operator=(Foveator&& other) {
    if (this == &other) return *this;
    ReleaseInputCache();
    m_device = std::move(other.m_device);
    m_output = std::move(other.m_output);
    m_rtv = std::move(other.m_rtv);
    m_vs = std::move(other.m_vs);
    m_ps = std::move(other.m_ps);
    m_sampler = std::move(other.m_sampler);
    m_params = std::move(other.m_params);
    m_lastInput = other.m_lastInput;
    m_inputSrv = std::move(other.m_inputSrv);
    m_inputIsHdrFloat = other.m_inputIsHdrFloat;
    m_eyeWidth = other.m_eyeWidth;
    m_eyeHeight = other.m_eyeHeight;
    m_encodedWidth = other.m_encodedWidth;
    m_encodedHeight = other.m_encodedHeight;
    m_fovea = other.m_fovea;
    other.m_lastInput = nullptr;
    other.m_inputIsHdrFloat = false;
    other.m_eyeWidth = other.m_eyeHeight = other.m_encodedWidth = other.m_encodedHeight = 0;
    return *this;
}

bool Foveator::Init(ID3D11Device* device, uint32_t eyeWidth, uint32_t eyeHeight, uint32_t encodedEyeWidth,
                    uint32_t encodedEyeHeight, float fovea, bool tenBit) {
    const bool sameDevice = (m_device.Get() == device);
    // Drop cached input views before the output texture that owns them goes away.
    ReleaseInputCache();
    m_device = device;
    m_output.Reset();
    m_rtv.Reset();
    if (!sameDevice) {
        m_vs.Reset();
        m_ps.Reset();
        m_sampler.Reset();
        m_params.Reset();
    }
    m_lastInput = nullptr;
    m_inputSrv.Reset();
    m_inputIsHdrFloat = false;
    if (!device || eyeWidth == 0 || eyeHeight == 0 || encodedEyeWidth == 0 || encodedEyeHeight == 0 ||
        !std::isfinite(fovea)) {
        m_eyeWidth = m_eyeHeight = m_encodedWidth = m_encodedHeight = 0;
        return false;
    }
    m_fovea = std::clamp(fovea, 0.0f, 1.0f);
    m_eyeWidth = eyeWidth;
    m_eyeHeight = eyeHeight;
    m_encodedWidth = encodedEyeWidth;
    m_encodedHeight = encodedEyeHeight;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = encodedEyeWidth * 2;
    td.Height = encodedEyeHeight;
    td.MipLevels = td.ArraySize = 1;
    td.Format = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device->CreateTexture2D(&td, nullptr, &m_output);
    if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(m_output.Get(), nullptr, &m_rtv);
    if (FAILED(hr)) {
        m_rtv.Reset();
        m_output.Reset();
        RC_LOGE("Foveated encoding: texture creation failed: %s", HResultString(hr).c_str());
        return false;
    }
    ComPtr<SrvCache> cache;
    cache.Attach(new SrvCache());
    m_output->SetPrivateDataInterface(kFoveatorSrvCacheGuid, cache.Get());
    auto fail = [&]() {
        ReleaseInputCache();
        m_rtv.Reset();
        m_output.Reset();
        m_eyeWidth = m_eyeHeight = m_encodedWidth = m_encodedHeight = 0;
        return false;
    };
    if (!m_vs || !m_ps) {
        auto vs = CompileShader(kShader, "vs", "vs_5_0");
        auto ps = CompileShader(kShader, "ps", "ps_5_0");
        if (!vs || !ps) return fail();
        device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs);
        device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_ps);
    }
    if (!m_sampler) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        device->CreateSamplerState(&sd, &m_sampler);
    }
    if (!m_params) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(Params);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&bd, nullptr, &m_params))) return fail();
    }
    if (!m_vs || !m_ps || !m_sampler || !m_params) return fail();
    return true;
}

bool Foveator::Squeeze(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, const float foveaStart[2][2]) {
    if (!ctx || !frame || !m_device || !m_rtv || !m_params || !m_vs || !m_ps || !m_sampler || !m_eyeWidth ||
        !m_eyeHeight || !m_encodedWidth || !m_encodedHeight) {
        return false;
    }
    const HRESULT removedReason = m_device->GetDeviceRemovedReason();
    if (FAILED(removedReason)) {
        ReleaseInputCache();
        RC_LOGE("Foveated encoding: D3D11 device lost (%s)", HResultString(removedReason).c_str());
        return false;
    }
    D3D11ContextLock contextLock(ctx);
    if (frame != m_lastInput || !m_inputSrv) {
        ComPtr<SrvCache> cache;
        if (m_output) {
            SrvCache* rawCache = nullptr;
            UINT cacheSize = sizeof(rawCache);
            if (SUCCEEDED(m_output->GetPrivateData(kFoveatorSrvCacheGuid, &cacheSize, &rawCache)) && rawCache) {
                cache.Attach(rawCache);
            }
        }
        bool cacheHit = false;
        if (cache) {
            for (const auto& entry : cache->entries) {
                if (entry.key == frame && entry.srv) {
                    m_inputSrv = entry.srv;
                    m_inputIsHdrFloat = entry.isHdrFloat;
                    m_lastInput = frame;
                    cacheHit = true;
                    break;
                }
            }
        }
        if (!cacheHit) {
            m_inputSrv.Reset();
            m_lastInput = nullptr;
            m_inputIsHdrFloat = false;
            D3D11_TEXTURE2D_DESC desc;
            frame->GetDesc(&desc);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            // Shared VR textures are typeless; read the raw (gamma-encoded) values, as the colour
            // converter does.
            sd.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS   ? DXGI_FORMAT_R8G8B8A8_UNORM
                        : desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                        : desc.Format == DXGI_FORMAT_B8G8R8X8_TYPELESS ? DXGI_FORMAT_B8G8R8X8_UNORM
                        : desc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS
                            ? DXGI_FORMAT_R10G10B10A2_UNORM
                        : desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS
                            ? DXGI_FORMAT_R16G16B16A16_FLOAT
                            : desc.Format;
            const HRESULT hr = m_device->CreateShaderResourceView(frame, &sd, &m_inputSrv);
            if (FAILED(hr)) {
                RC_LOGE("Foveated encoding: source view creation failed: %s", HResultString(hr).c_str());
                return false;
            }
            m_inputIsHdrFloat = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
            m_lastInput = frame;
            if (cache) {
                size_t slot = cache->nextEvict;
                for (size_t i = 0; i < SrvCache::kCapacity; ++i) {
                    if (!cache->entries[i].srv) {
                        slot = i;
                        break;
                    }
                }
                cache->entries[slot] = {frame, m_inputSrv, m_inputIsHdrFloat};
                cache->nextEvict = (slot + 1) % SrvCache::kCapacity;
            }
        }
    }
    const float F = m_fovea;
    const float maxStart = std::max(0.0f, 1.0f - F);
    Params p{};
    for (int eye = 0; eye < 2; eye++) {
        for (int axis = 0; axis < 2; axis++) {
            const float v = foveaStart ? foveaStart[eye][axis] : maxStart * 0.5f;
            p.start[eye * 2 + axis] = std::isfinite(v) ? std::clamp(v, 0.0f, maxStart) : maxStart * 0.5f;
        }
    }
    p.layout[0] = F;
    const float oneMinusF = std::max(1e-4f, 1.0f - F);
    p.layout[1] = std::clamp(m_eyeWidth ? (float(m_encodedWidth) / m_eyeWidth - F) / oneMinusF : 1.0f, 1e-3f, 1.0f);
    p.layout[2] = std::clamp(m_eyeHeight ? (float(m_encodedHeight) / m_eyeHeight - F) / oneMinusF : 1.0f, 1e-3f, 1.0f);
    p.layout[3] = m_inputIsHdrFloat ? 1.0f : 0.0f;
    p.texel[0] = m_eyeWidth ? 1.f / (m_eyeWidth * 2) : 0.f;
    p.texel[1] = m_eyeHeight ? 1.f / m_eyeHeight : 0.f;
    D3D11_MAPPED_SUBRESOURCE mapped;
    const HRESULT mapHr = ctx->Map(m_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(mapHr)) {
        RC_LOGE("Foveated encoding: parameter map failed: %s", HResultString(mapHr).c_str());
        return false;
    }
    std::memcpy(mapped.pData, &p, sizeof(p));
    ctx->Unmap(m_params.Get(), 0);

    ctx->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(m_ps.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, m_inputSrv.GetAddressOf());
    ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, m_params.GetAddressOf());
    ctx->RSSetState(nullptr);
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, float(m_encodedWidth * 2), float(m_encodedHeight), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->Draw(3, 0);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    return true;
}

}  // namespace rcs
