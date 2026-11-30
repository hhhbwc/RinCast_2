// A62: the QP offset a foveated frame gets at one angle off the optical axis.
// Pure so the tests can pin the two ends and the NaN rule; the caller feeds it the
// angle computed from a headset/game-reported fov, which is not validated upstream.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace rc {

// Full quality out to `innerDeg`, smoothstep ramp to `maxDelta` at `outerDeg` and
// beyond. A non-finite angle is not an angle: it used to slip through std::clamp
// (clamp(NaN) is NaN) into std::lround and poison every block of the eye's QP map.
// 0 means "no offset", i.e. the picture is encoded evenly - the safe degradation.
inline int FoveaQpDelta(float deg, int maxDelta, float innerDeg = 25.0f, float outerDeg = 50.0f) {
    if (!std::isfinite(deg)) return 0;
    const float span = outerDeg > innerDeg ? outerDeg - innerDeg : 1.0f;
    const float t = std::clamp((deg - innerDeg) / span, 0.0f, 1.0f);
    return int(std::lround(t * t * (3.0f - 2.0f * t) * float(maxDelta)));
}

// AMF ROI importance map (AMF_SURFACE_GRAY32, 0 = least important .. 10 = most important).
// Block size is 16x16 for H.264 and 64x64 for HEVC/AV1 per AMD AMF SDK headers.
inline bool BuildAmfStaticRoiMap(uint32_t width, uint32_t height, uint32_t blockSize,
                                 const float fovTan[2][4], std::vector<uint32_t>& out,
                                 uint32_t& outBw, uint32_t& outBh) {
    if (width == 0 || height == 0 || blockSize == 0) return false;
    outBw = (width + blockSize - 1) / blockSize;
    outBh = (height + blockSize - 1) / blockSize;
    out.assign(size_t(outBw) * outBh, 10u);
    const float eyeW = float(width) * 0.5f;
    for (uint32_t by = 0; by < outBh; by++) {
        const float y = (float(by) + 0.5f) * float(blockSize);
        const float v = std::clamp(y / float(height), 0.0f, 1.0f);
        for (uint32_t bx = 0; bx < outBw; bx++) {
            const float x = (float(bx) + 0.5f) * float(blockSize);
            const int eye = x < eyeW ? 0 : 1;
            const float* f = fovTan[eye];
            if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2]) || !std::isfinite(f[3])) {
                out[size_t(by) * outBw + bx] = 10u;
                continue;
            }
            const float u = std::clamp((x - float(eye) * eyeW) / eyeW, 0.0f, 1.0f);
            const float tx = -f[0] + u * (f[0] + f[1]);
            const float ty = f[2] - v * (f[2] + f[3]);
            const float deg = std::atan(std::sqrt(tx * tx + ty * ty)) * 57.2958f;
            const int drop = FoveaQpDelta(deg, 8);  // 0 at center .. 8 at >=50 deg
            out[size_t(by) * outBw + bx] = uint32_t(std::clamp(10 - drop, 0, 10));
        }
    }
    return true;
}

// Dual-track dynamic AMF ROI map on an already Foveator-squeezed stereo frame.
// Returns false when bitrateKbps > 160000 (disabled to avoid dark-gradient banding, matching NVENC).
inline bool BuildAmfDynamicRoiMap(uint32_t width, uint32_t height, uint32_t blockSize,
                                  const float foveaStart[2][2], float foveaSize,
                                  float densityX, float densityY, uint32_t bitrateKbps,
                                  std::vector<uint32_t>& out, uint32_t& outBw, uint32_t& outBh) {
    if (width == 0 || height == 0 || blockSize == 0 || bitrateKbps > 160000) return false;
    const uint32_t centerImp = bitrateKbps <= 100000 ? 10u : 8u;
    const uint32_t edgeImp = bitrateKbps <= 100000 ? 2u : 4u;
    outBw = (width + blockSize - 1) / blockSize;
    outBh = (height + blockSize - 1) / blockSize;
    out.assign(size_t(outBw) * outBh, centerImp);

    const float F = std::isfinite(foveaSize) ? std::clamp(foveaSize, 0.05f, 0.95f) : 0.40f;
    const float sx = std::isfinite(densityX) ? std::clamp(densityX, 1e-3f, 1.0f) : 0.50f;
    const float sy = std::isfinite(densityY) ? std::clamp(densityY, 1e-3f, 1.0f) : 0.50f;
    const float denomX = F + (1.0f - F) * sx;
    const float denomY = F + (1.0f - F) * sy;
    const float eyeW = float(width) * 0.5f;
    const float eyeH = float(height);
    const float skirt = std::max(0.04f, 2.5f * float(blockSize) / std::max(1.0f, eyeW));
    const float maxStart = std::max(0.0f, 1.0f - F);

    float eStart[2][2], eEnd[2][2];
    for (int eye = 0; eye < 2; eye++) {
        const float ax = std::isfinite(foveaStart[eye][0]) ? std::clamp(foveaStart[eye][0], 0.0f, maxStart) : maxStart * 0.5f;
        const float ay = std::isfinite(foveaStart[eye][1]) ? std::clamp(foveaStart[eye][1], 0.0f, maxStart) : maxStart * 0.5f;
        eStart[eye][0] = (ax * sx) / denomX;
        eEnd[eye][0] = (ax * sx + F) / denomX;
        eStart[eye][1] = (ay * sy) / denomY;
        eEnd[eye][1] = (ay * sy + F) / denomY;
    }
    for (uint32_t by = 0; by < outBh; by++) {
        const float ey = std::clamp(((float(by) + 0.5f) * float(blockSize)) / eyeH, 0.0f, 1.0f);
        for (uint32_t bx = 0; bx < outBw; bx++) {
            const float x = (float(bx) + 0.5f) * float(blockSize);
            const int eye = x < eyeW ? 0 : 1;
            const float ex = std::clamp((x - float(eye) * eyeW) / eyeW, 0.0f, 1.0f);
            const float dx = ex < eStart[eye][0] ? (eStart[eye][0] - ex)
                           : ex > eEnd[eye][0]   ? (ex - eEnd[eye][0])
                                                 : 0.0f;
            const float dy = ey < eStart[eye][1] ? (eStart[eye][1] - ey)
                           : ey > eEnd[eye][1]   ? (ey - eEnd[eye][1])
                                                 : 0.0f;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float t = std::clamp(dist / skirt, 0.0f, 1.0f);
            const float s = t * t * (3.0f - 2.0f * t);
            const float imp = float(centerImp) + s * (float(edgeImp) - float(centerImp));
            out[size_t(by) * outBw + bx] = uint32_t(std::clamp(int(std::lround(imp)), 0, 10));
        }
    }
    return true;
}

// Dual-track dynamic NVENC delta-QP map on an already Foveator-squeezed stereo frame.
// Mirrors BuildAmfDynamicRoiMap's finite-value guards and bitrate-adaptive ladder
// (<=100 Mbps: -2/+5, 100..160 Mbps: -1/+3, >160 Mbps: 0 to avoid dark-gradient banding;
// AV1 multiplies delta-QP by 4).
inline bool BuildNvencDynamicQpMap(uint32_t width, uint32_t height, uint32_t blockSize,
                                   bool isAv1, const float foveaStart[2][2], float foveaSize,
                                   float densityX, float densityY, uint32_t bitrateKbps,
                                   std::vector<int8_t>& out, uint32_t& outBw, uint32_t& outBh) {
    if (width == 0 || height == 0 || blockSize == 0) return false;
    outBw = (width + blockSize - 1) / blockSize;
    outBh = (height + blockSize - 1) / blockSize;
    out.assign(size_t(outBw) * outBh, 0);

    const int qpScale = isAv1 ? 4 : 1;
    int centerDelta = 0, edgeDelta = 0;
    if (bitrateKbps <= 100000) {
        centerDelta = -2 * qpScale;
        edgeDelta = 5 * qpScale;
    } else if (bitrateKbps <= 160000) {
        centerDelta = -1 * qpScale;
        edgeDelta = 3 * qpScale;
    }
    if (centerDelta == 0 && edgeDelta == 0) return true;

    const float F = std::isfinite(foveaSize) ? std::clamp(foveaSize, 0.05f, 0.95f) : 0.40f;
    const float sx = std::isfinite(densityX) ? std::clamp(densityX, 1e-3f, 1.0f) : 0.50f;
    const float sy = std::isfinite(densityY) ? std::clamp(densityY, 1e-3f, 1.0f) : 0.50f;
    const float denomX = F + (1.0f - F) * sx;
    const float denomY = F + (1.0f - F) * sy;
    const float eyeW = float(width) * 0.5f;
    const float eyeH = float(height);
    const float skirt = std::max(0.04f, 2.5f * float(blockSize) / std::max(1.0f, eyeW));
    const float maxStart = std::max(0.0f, 1.0f - F);

    float eStart[2][2], eEnd[2][2];
    for (int eye = 0; eye < 2; eye++) {
        const float ax = std::isfinite(foveaStart[eye][0]) ? std::clamp(foveaStart[eye][0], 0.0f, maxStart) : maxStart * 0.5f;
        const float ay = std::isfinite(foveaStart[eye][1]) ? std::clamp(foveaStart[eye][1], 0.0f, maxStart) : maxStart * 0.5f;
        eStart[eye][0] = (ax * sx) / denomX;
        eEnd[eye][0] = (ax * sx + F) / denomX;
        eStart[eye][1] = (ay * sy) / denomY;
        eEnd[eye][1] = (ay * sy + F) / denomY;
    }
    for (uint32_t by = 0; by < outBh; by++) {
        const float ey = std::clamp(((float(by) + 0.5f) * float(blockSize)) / eyeH, 0.0f, 1.0f);
        for (uint32_t bx = 0; bx < outBw; bx++) {
            const float x = (float(bx) + 0.5f) * float(blockSize);
            const int eye = x < eyeW ? 0 : 1;
            const float ex = std::clamp((x - float(eye) * eyeW) / eyeW, 0.0f, 1.0f);
            const float dx = ex < eStart[eye][0] ? (eStart[eye][0] - ex)
                           : ex > eEnd[eye][0]   ? (ex - eEnd[eye][0])
                                                 : 0.0f;
            const float dy = ey < eStart[eye][1] ? (eStart[eye][1] - ey)
                           : ey > eEnd[eye][1]   ? (ey - eEnd[eye][1])
                                                 : 0.0f;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float t = std::clamp(dist / skirt, 0.0f, 1.0f);
            const float s = t * t * (3.0f - 2.0f * t);
            const float qpf = float(centerDelta) + s * float(edgeDelta - centerDelta);
            out[size_t(by) * outBw + bx] = int8_t(std::clamp(int(std::lround(qpf)), -51, 51));
        }
    }
    return true;
}

}  // namespace rc