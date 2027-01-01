#include "gpu.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include "rc/platform.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace rcs {

GpuInfo DescribeAdapter(IDXGIAdapter* adapter) {
    GpuInfo info;
    DXGI_ADAPTER_DESC desc{};
    if (adapter && SUCCEEDED(adapter->GetDesc(&desc))) {
        info.luid = desc.AdapterLuid;
        info.vendorId = desc.VendorId;
        info.name = Narrow(desc.Description);
        info.dedicatedVram = desc.DedicatedVideoMemory;
    }
    return info;
}

namespace {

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

void LogAdapterInventoryOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
            RC_LOGW("GPU inventory: CreateDXGIFactory1 failed");
            return;
        }
        UINT count = 0;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = factory->EnumAdapters1(i, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr) || !adapter) {
                RC_LOGW("GPU inventory: EnumAdapters1(%u) failed (%s); stopping enumeration", i,
                        HResultString(hr).c_str());
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                const bool sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                const unsigned long long vramMb =
                    static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull);
                RC_LOGI("GPU[%u]: '%s' vendor=0x%04X luid=%08lx:%08lx vram=%lluMB software=%d", i,
                        Narrow(desc.Description).c_str(), unsigned(desc.VendorId),
                        static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                        static_cast<unsigned long>(desc.AdapterLuid.LowPart), vramMb, int(sw));
                ++count;
            }
        }
        if (count == 0) RC_LOGW("GPU inventory: no DXGI adapters enumerated");
    });
}

}  // namespace

ComPtr<IDXGIAdapter1> PreferredAdapter() {
    LogAdapterInventoryOnce();
    auto isSoftware = [](IDXGIAdapter1* a) {
        DXGI_ADAPTER_DESC1 desc{};
        return !a || FAILED(a->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    };
    ComPtr<IDXGIFactory6> factory6;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory6))) && factory6) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT hr = factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                    IID_PPV_ARGS(&candidate));
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr) || !candidate) {
                RC_LOGW("GPU: EnumAdapterByGpuPreference(%u) failed (%s); stopping enumeration", i,
                        HResultString(hr).c_str());
                break;
            }
            if (!isSoftware(candidate.Get())) return candidate;
        }
    }
    ComPtr<IDXGIFactory1> factory1;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory1))) && factory1) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT hr = factory1->EnumAdapters1(i, &candidate);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr) || !candidate) {
                RC_LOGW("GPU: EnumAdapters1(%u) failed (%s); stopping enumeration", i,
                        HResultString(hr).c_str());
                break;
            }
            if (!isSoftware(candidate.Get())) return candidate;
        }
        ComPtr<IDXGIAdapter1> fallback;
        if (SUCCEEDED(factory1->EnumAdapters1(0, &fallback))) return fallback;
    }
    return nullptr;
}

ComPtr<IDXGIAdapter1> AdapterByLuid(LUID luid) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && factory) {
        if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
            adapter.Reset();
        }
    }
    return adapter;
}

ComPtr<ID3D11Device> CreateDevice(IDXGIAdapter* adapter, ComPtr<ID3D11DeviceContext>* context) {
    if (context) context->Reset();
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    const D3D_DRIVER_TYPE driverType = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    auto tryCreate = [&](UINT createFlags) -> HRESULT {
        device.Reset();
        ctx.Reset();
        HRESULT hr = D3D11CreateDevice(adapter, driverType, nullptr, createFlags, levels, 2, D3D11_SDK_VERSION,
                                       &device, nullptr, &ctx);
        if (hr == E_INVALIDARG) {
            device.Reset();
            ctx.Reset();
            hr = D3D11CreateDevice(adapter, driverType, nullptr, createFlags, &levels[1], 1, D3D11_SDK_VERSION,
                                   &device, nullptr, &ctx);
        }
        return hr;
    };

    HRESULT hr = tryCreate(flags);
    if (FAILED(hr)) {
        // Virtual/IDD or basic display adapters may not expose DX11 video support; retry without it.
        const GpuInfo info = DescribeAdapter(adapter);
        RC_LOGW("D3D11CreateDevice(VIDEO_SUPPORT) failed on '%s' (%s); retrying without VIDEO_SUPPORT",
                info.name.empty() ? "default" : info.name.c_str(), HResultString(hr).c_str());
        const UINT fallbackFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = tryCreate(fallbackFlags);
    }
    if (FAILED(hr) || !device || !ctx) {
        const GpuInfo info = DescribeAdapter(adapter);
        RC_LOGE("D3D11CreateDevice failed on '%s' (luid=%08lx:%08lx): %s",
                info.name.empty() ? "default" : info.name.c_str(),
                static_cast<unsigned long>(info.luid.HighPart), static_cast<unsigned long>(info.luid.LowPart),
                HResultString(hr).c_str());
        return nullptr;
    }
    // Encoders and capture run on other threads.
    ComPtr<ID3D11Multithread> mt;
    if ((SUCCEEDED(device.As(&mt)) || SUCCEEDED(ctx.As(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }
    if (context) *context = ctx;
    return device;
}

ComPtr<ID3DBlob> CompileShader(const char* source, const char* entry, const char* target) {
    if (!source || !entry || !target) return nullptr;
    ComPtr<ID3DBlob> blob, errors;
    const HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    if (FAILED(hr)) {
        std::string errMsg;
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0) {
            errMsg.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        } else {
            errMsg = HResultString(hr);
        }
        RC_LOGE("Shader compile failed (%s): %s", entry, errMsg.c_str());
        return nullptr;
    }
    return blob;
}

static const char* kQuadShader = R"(
cbuffer C : register(b0) { float4 dstRect; float4 uvRect; float4 rot; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2(id & 1, id >> 1);           // 0..1 quad corners (triangle strip)
    V o;
    o.pos = float4(dstRect.x + c.x * dstRect.z, dstRect.y - c.y * dstRect.w, 0, 1);
    float2 uv = c - 0.5;                           // rotate around center
    uv = float2(uv.x * rot.x - uv.y * rot.y, uv.x * rot.y + uv.y * rot.x) + 0.5;
    o.uv = uvRect.xy + uv * uvRect.zw;
    return o;
}
float4 ps(V i) : SV_Target { return tex.Sample(samp, i.uv); }

// Shared HDR -> SDR roll-off, kept identical to encode/color_convert.cpp
// ToSdrSrgb and capture/pq10_tonemap.h HdrNormalizeTonemapToSrgb. The plain
// Reinhard 1/(1+rgb) collapsed a 1.0 SDR white to a 0.5 linear gray; this
// knee 0.8 / 0.2 shoulder leaves values below 0.8 untouched and rolls off
// only the highlights. `rgb` must already be normalized to the SDR white level.
float3 ApplySdrShoulder(float3 rgb) {
    rgb = max(rgb, 0.0);
    rgb = min(rgb, 65504.0);
    float3 d = max(rgb - 0.8, 0.0);
    float3 shoulder = 0.8 + (0.2 * d) / (0.2 + d);
    rgb = lerp(rgb, shoulder, step(0.8, rgb));
    return rgb;
}

float4 psHdr(V i) : SV_Target {
    float4 c = tex.Sample(samp, i.uv);
    // R16G16B16A16_FLOAT (scRGB FP16): normalize linear scRGB by the Windows HDR
    // SDR white level (rot.z = 1 / sdrWhiteLevel, where 1.0 = 80 nits), apply the
    // shared knee 0.8 shoulder roll-off, then encode with the sRGB OETF.
    float3 rgb = (isnan(c.rgb) || c.rgb <= 0.0) ? 0.0 : min(c.rgb, 65504.0);
    rgb = min(rgb * rot.z, 65504.0);
    rgb = ApplySdrShoulder(rgb);
    float3 lo = rgb * 12.92;
    float3 hi = 1.055 * pow(max(rgb, 1e-6), 1.0 / 2.4) - 0.055;
    rgb = lerp(lo, hi, step(0.0031308, rgb));
    float a = isnan(c.a) ? 0.0 : saturate(c.a);
    return float4(saturate(rgb), a);
}
float4 psPq(V i) : SV_Target {
    float4 c = tex.Sample(samp, i.uv);
    // ST.2084 (PQ) BT.2020 -> linear nits -> BT.709 -> normalize by Windows HDR SDR
    // white level (rot.z = 1 / sdrWhiteLevel, where 1.0 = 80 nits) -> shared knee 0.8
    // shoulder roll-off -> sRGB OETF. Keep in sync with capture/pq10_tonemap.h.
    float3 sig = (isnan(c.rgb) || c.rgb <= 0.0) ? 0.0 : saturate(c.rgb);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 p = (sig > 0.0) ? pow(max(sig, 1e-6), 1.0 / m2) : 0.0;
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    float3 nits = (num > 0.0) ? pow(max(num / den, 1e-6), 1.0 / m1) * 10000.0 : 0.0;
    float3 rgb = float3(
         1.6604910 * nits.r - 0.5876411 * nits.g - 0.0728499 * nits.b,
        -0.1245505 * nits.r + 1.1328999 * nits.g - 0.0083494 * nits.b,
        -0.0181508 * nits.r - 0.1005789 * nits.g + 1.1187297 * nits.b);
    rgb = (isnan(rgb) || isinf(rgb) || rgb <= 0.0) ? 0.0 : min(rgb * (rot.z / 80.0), 65504.0);
    rgb = ApplySdrShoulder(rgb);
    float3 lo = rgb * 12.92;
    float3 hi = 1.055 * pow(max(rgb, 1e-6), 1.0 / 2.4) - 0.055;
    rgb = lerp(lo, hi, step(0.0031308, rgb));
    float a = isnan(c.a) ? 0.0 : saturate(c.a);
    return float4(saturate(rgb), a);
}
)";

bool QuadRenderer::Init(ID3D11Device* device) {
    auto resetAll = [this]() {
        m_vs.Reset();
        m_ps.Reset();
        m_psHdr.Reset();
        m_psPq.Reset();
        m_cb.Reset();
        m_linear.Reset();
        m_blendAlpha.Reset();
        m_blendInvert.Reset();
        m_raster.Reset();
    };
    resetAll();
    if (!device) return false;
    const HRESULT removedReason = device->GetDeviceRemovedReason();
    if (FAILED(removedReason)) {
        RC_LOGE("QuadRenderer init aborted: D3D11 device lost (%s)", HResultString(removedReason).c_str());
        return false;
    }

    auto vs = CompileShader(kQuadShader, "vs", "vs_5_0");
    auto ps = CompileShader(kQuadShader, "ps", "ps_5_0");
    auto psHdr = CompileShader(kQuadShader, "psHdr", "ps_5_0");
    auto psPq = CompileShader(kQuadShader, "psPq", "ps_5_0");
    if (!vs || !ps || !psHdr || !psPq) return false;

    HRESULT hr = device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateVertexShader failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    hr = device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_ps);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreatePixelShader(ps) failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    hr = device->CreatePixelShader(psHdr->GetBufferPointer(), psHdr->GetBufferSize(), nullptr, &m_psHdr);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreatePixelShader(psHdr) failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    hr = device->CreatePixelShader(psPq->GetBufferPointer(), psPq->GetBufferSize(), nullptr, &m_psPq);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreatePixelShader(psPq) failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Constants);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&cb, nullptr, &m_cb);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateBuffer failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device->CreateSamplerState(&sd, &m_linear);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateSamplerState failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device->CreateBlendState(&bd, &m_blendAlpha);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateBlendState(Alpha) failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }
    // out = src * (1 - dst) + dst * (1 - src): src = 1 inverts, src = 0 keeps.
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                               D3D11_COLOR_WRITE_ENABLE_BLUE;
    hr = device->CreateBlendState(&bd, &m_blendInvert);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateBlendState(Invert) failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = FALSE;
    rd.DepthClipEnable = TRUE;
    hr = device->CreateRasterizerState(&rd, &m_raster);
    if (FAILED(hr)) {
        RC_LOGE("QuadRenderer CreateRasterizerState failed: %s", HResultString(hr).c_str());
        resetAll();
        return false;
    }

    if (!m_vs || !m_ps || !m_psHdr || !m_psPq || !m_cb || !m_linear || !m_blendAlpha || !m_blendInvert || !m_raster) {
        resetAll();
        return false;
    }
    return true;
}

void QuadRenderer::Draw(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv,
                        UINT rtWidth, UINT rtHeight, float dstX, float dstY, float dstW, float dstH, Blend blend,
                        int uvRotation, float uvX, float uvY, float uvW, float uvH, HdrInput hdrInput,
                        float hdrSdrWhiteLevel) {
    if (!ctx || !srv || !rtv || rtWidth == 0 || rtHeight == 0 || !m_vs || !m_ps || !m_psHdr || !m_psPq || !m_cb ||
        !m_linear ||
        !m_blendAlpha || !m_blendInvert || !m_raster ||
        !std::isfinite(dstX) || !std::isfinite(dstY) || !std::isfinite(dstW) || !std::isfinite(dstH) ||
        !std::isfinite(uvX) || !std::isfinite(uvY) || !std::isfinite(uvW) || !std::isfinite(uvH)) {
        return;
    }
    ComPtr<ID3D11Device> cbDevice;
    m_cb->GetDevice(&cbDevice);
    ComPtr<ID3D11Device> ctxDevice;
    ctx->GetDevice(&ctxDevice);
    if (!cbDevice || cbDevice.Get() != ctxDevice.Get() || FAILED(cbDevice->GetDeviceRemovedReason())) {
        return;
    }

    D3D11ContextLock contextLock(ctx);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) return;
    auto* c = static_cast<Constants*>(mapped.pData);
    c->dstRect[0] = dstX / float(rtWidth) * 2.f - 1.f;
    c->dstRect[1] = 1.f - dstY / float(rtHeight) * 2.f;
    c->dstRect[2] = dstW / float(rtWidth) * 2.f;
    c->dstRect[3] = dstH / float(rtHeight) * 2.f;
    c->uvRect[0] = uvX;
    c->uvRect[1] = uvY;
    c->uvRect[2] = uvW;
    c->uvRect[3] = uvH;
    const int rotMod = ((uvRotation % 360) + 360) % 360;
    float cosA = 1.0f;
    float sinA = 0.0f;
    if (rotMod == 90) {
        cosA = 0.0f;
        sinA = 1.0f;
    } else if (rotMod == 180) {
        cosA = -1.0f;
        sinA = 0.0f;
    } else if (rotMod == 270) {
        cosA = 0.0f;
        sinA = -1.0f;
    } else if (rotMod != 0) {
        const float angle = float(rotMod) * 3.14159265f / 180.f;
        cosA = std::cos(angle);
        sinA = std::sin(angle);
    }
    const float whiteLevel = std::isfinite(hdrSdrWhiteLevel) ? std::clamp(hdrSdrWhiteLevel, 1.0f, 12.5f) : 1.0f;
    c->rotation[0] = cosA;
    c->rotation[1] = sinA;
    c->rotation[2] = 1.0f / whiteLevel;
    c->rotation[3] = 0;
    ctx->Unmap(m_cb.Get(), 0);

    D3D11_VIEWPORT vp{0, 0, float(rtWidth), float(rtHeight), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(m_raster.Get());
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    const float factor[4] = {0, 0, 0, 0};
    ID3D11BlendState* bs = blend == Blend::Alpha ? m_blendAlpha.Get() : blend == Blend::Invert ? m_blendInvert.Get() : nullptr;
    ctx->OMSetBlendState(bs, factor, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    ID3D11PixelShader* ps = m_ps.Get();
    if (hdrInput == HdrInput::ScRgbFp16) ps = m_psHdr.Get();
    else if (hdrInput == HdrInput::Pq10) ps = m_psPq.Get();
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, m_linear.GetAddressOf());
    ctx->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
}

}  // namespace rcs

