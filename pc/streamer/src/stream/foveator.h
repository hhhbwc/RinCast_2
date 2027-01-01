// Foveated encoding: squeezes a VR frame (both eyes side by side) so that a square around where
// the eyes look keeps every pixel and the rest keeps half of them in each direction. The headset
// stretches it back (rc::VrFoveationMetadata describes the layout). About half the pixels to
// encode, send and decode, taken where the eye can't see detail anyway.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <d3d11_4.h>

#include "../util.h"
#include "rc/settings_bounds.h"

namespace rcs {

class Foveator {
   public:
    // The share of each eye (along both axes) that keeps every pixel: around where the eyes
    // look, or, on a headset that doesn't track them, fixed where the lens is sharpest. Larger
    // then: the eyes move within the fixed square, and pancake lenses are sharp far out.
    static constexpr float kFoveaSize = 0.45f;
    static constexpr float kFixedFoveaSize = 0.60f;
    // The squeezed eye size for a full one: the fovea, and the rest at periphery density.
    static uint32_t EncodedSize(uint32_t full, float fovea, float periphery = 0.50f) {
        const double f = std::isfinite(fovea) ? std::clamp(double(fovea), 0.05, 1.0) : double(kFoveaSize);
        const double p = std::isfinite(periphery) ? std::clamp(double(periphery), double(rc::bounds::kFoveaPeripheryMin), 1.0) : 0.50;
        const double size = double(full) * (f + (1.0 - f) * p);
        return std::max<uint32_t>(64, uint32_t(std::lround(size / 16.0)) * 16);
    }

    // Task 4.2: When periphery density is Auto (0), keep 0.50 if maxFpsAtMaxRes meets
    // requestedFps. When maxFpsAtMaxRes reveals a decode ceiling below requestedFps
    // (e.g., PICO 4 reporting 45 fps at 72/90 Hz), tighten only peripheral density down
    // toward kFoveaPeripheryMin so coded pixel rate targets 0.80 * maxFpsAtMaxRes while
    // keeping strict 1:1 fovea center density.
    static float AutoPeriphery(float fovea, float requestedFps, uint32_t maxFpsAtMaxRes) {
        constexpr float kDefaultPeriphery = 0.50f;
        if (!std::isfinite(fovea) || !std::isfinite(requestedFps) || maxFpsAtMaxRes == 0 || requestedFps <= 0.0f ||
            requestedFps <= float(maxFpsAtMaxRes) * 1.03f)
            return kDefaultPeriphery;
        const float safeFovea = std::clamp(fovea, 0.05f, 0.95f);
        const float areaRatio = std::clamp((0.80f * float(maxFpsAtMaxRes)) / requestedFps, 0.05f, 1.0f);
        const float targetScale = std::sqrt(areaRatio);
        const float oneMinusF = std::max(1e-3f, 1.0f - safeFovea);
        const float solved = (targetScale - safeFovea) / oneMinusF;
        return std::clamp(solved, rc::bounds::kFoveaPeripheryMin, kDefaultPeriphery);
    }

    // Resolution-aware Auto periphery solver (Phase 1): returns 1.0f (no squeeze) when the
    // rendered effective eye size R_eff = sqrt(eyeW * eyeH) already fits within E_cap(fps) =
    // align16(sqrt(safeEncodePxPerSec / (2 * fps))), eliminating 80%-tier double-shrink.
    // Falls back to legacy AutoPeriphery when safeEncodePxPerSec == 0.
    static float AutoPeripheryForResolution(uint32_t eyeW, uint32_t eyeH, float fovea, float requestedFps,
                                            uint64_t safeEncodePxPerSec, uint32_t maxFpsAtMaxRes = 0) {
        if (safeEncodePxPerSec == 0 || eyeW == 0 || eyeH == 0 || !std::isfinite(requestedFps) || requestedFps <= 0.0f)
            return AutoPeriphery(fovea, requestedFps, maxFpsAtMaxRes);
        const double rEff = std::sqrt(double(eyeW) * double(eyeH));
        const double rawCap = std::sqrt(double(safeEncodePxPerSec) / (2.0 * double(requestedFps)));
        const double eCap = std::max(64.0, std::floor(rawCap / 16.0) * 16.0);
        if (rEff <= eCap + 1e-3) return 1.0f;
        const float safeFovea = std::isfinite(fovea) ? std::clamp(fovea, 0.05f, 0.95f) : kFixedFoveaSize;
        const double ratio = eCap / rEff;
        const float oneMinusF = std::max(1e-3f, 1.0f - safeFovea);
        const float solved = float((ratio - double(safeFovea)) / double(oneMinusF));
        return std::clamp(solved, rc::bounds::kFoveaPeripheryMin, 1.0f);
    }

    Foveator() = default;
    ~Foveator();
    Foveator(const Foveator&) = delete;
    Foveator& operator=(const Foveator&) = delete;
    Foveator(Foveator&& other);
    Foveator& operator=(Foveator&& other);

    // eyeWidth x eyeHeight per eye in, encodedEyeWidth x encodedEyeHeight per eye out.
    bool Init(ID3D11Device* device, uint32_t eyeWidth, uint32_t eyeHeight, uint32_t encodedEyeWidth,
              uint32_t encodedEyeHeight, float fovea, bool tenBit = false);
    // foveaStart: per eye, where the full-density square starts (x, y from the top, 0..1).
    bool Squeeze(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, const float foveaStart[2][2]);
    ID3D11Texture2D* Output() const { return m_output.Get(); }

   private:
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11Texture2D> m_output;
    ComPtr<ID3D11RenderTargetView> m_rtv;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11Buffer> m_params;
    ID3D11Texture2D* m_lastInput = nullptr;
    ComPtr<ID3D11ShaderResourceView> m_inputSrv;
    bool m_inputIsHdrFloat = false;
    uint32_t m_eyeWidth = 0, m_eyeHeight = 0, m_encodedWidth = 0, m_encodedHeight = 0;
    float m_fovea = kFoveaSize;

    void ReleaseInputCache();
};

}  // namespace rcs
