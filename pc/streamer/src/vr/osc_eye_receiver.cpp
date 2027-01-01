#include "vr/osc_eye_receiver.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rc/platform.h"
#include "rc/socket.h"

#ifdef _MSC_VER
#pragma comment(lib, "iphlpapi.lib")
#endif

namespace rcs {

namespace {

constexpr int kMaxBundleDepth = 4;
constexpr int kMaxBundleElements = 128;
constexpr size_t kMaxAddressLogLen = 256;
constexpr ULONG kMaxAdapterBufBytes = 16u * 1024u * 1024u;
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
constexpr float kBlinkHoldThreshold = 0.85f;

// PaperTracker gaze export v1: argument-free OSC messages sent to 127.0.0.1:<port>
constexpr uint8_t kSubscribeMsg[36] = {
    '/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
    '/', 'v', '1', '/', 's', 'u', 'b', 's', 'c', 'r', 'i', 'b', 'e', '\0', ',', '\0', '\0', '\0'};
constexpr uint8_t kUnsubscribeMsg[40] = {
    '/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
    '/', 'v', '1', '/', 'u', 'n', 's', 'u', 'b', 's', 'c', 'r', 'i', 'b', 'e', '\0', '\0', '\0',
    ',', '\0', '\0', '\0'};

uint32_t ReadBe32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

uint64_t ReadBe64(const uint8_t* p) {
    const uint64_t hi = ReadBe32(p);
    const uint64_t lo = ReadBe32(p + 4);
    return (hi << 32) | lo;
}

float ReadBeFloat(const uint8_t* p) {
    const uint32_t bits = ReadBe32(p);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

double ReadBeDouble(const uint8_t* p) {
    const uint64_t bits = ReadBe64(p);
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

bool ReadOscStringView(const uint8_t* data, size_t len, size_t& offset, std::string_view& out) {
    if (!data || offset >= len) return false;
    const size_t start = offset;
    size_t nul = start;
    while (nul < len && data[nul] != '\0') ++nul;
    if (nul >= len) return false;
    out = std::string_view(reinterpret_cast<const char*>(data + start), nul - start);
    const size_t withNul = (nul - start) + 1;
    const size_t padded = (withNul + 3u) & ~size_t(3u);
    if (padded < withNul || padded > len - start) return false;
    offset = start + padded;
    return true;
}

std::string SanitizeForLog(std::string_view s) {
    std::string out;
    const size_t n = std::min(s.size(), kMaxAddressLogLen);
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out.push_back((c >= 0x20u && c < 0x7Fu) ? static_cast<char>(c) : '?');
    }
    return out;
}

bool IsLoopbackIpv4(uint32_t hostOrderIp) { return (hostOrderIp & 0xFF000000u) == 0x7F000000u; }

float SanitizeOffset(float v) { return std::isfinite(v) ? std::clamp(v, -20.0f, 20.0f) : 0.0f; }
float SanitizeGain(float v) { return std::isfinite(v) ? std::clamp(v, 0.2f, 3.0f) : 1.0f; }

bool PitchYawToVec(float pitchDeg, float yawDeg, bool invertX, bool invertY,
                   float offsetX, float offsetY, float gainX, float gainY, float out[3]) {
    if (!std::isfinite(pitchDeg) || !std::isfinite(yawDeg)) return false;
    offsetX = SanitizeOffset(offsetX);
    offsetY = SanitizeOffset(offsetY);
    gainX = SanitizeGain(gainX);
    gainY = SanitizeGain(gainY);
    const float adjYaw = (yawDeg + offsetX) * gainX;
    // pitchDeg is +down (y = -sin(pr)), whereas offsetY is +up across CalibrateGazeVec / TangentAnglesToVec.
    const float adjPitch = (pitchDeg - offsetY) * gainY;
    if (!std::isfinite(adjYaw) || !std::isfinite(adjPitch)) return false;
    float yDeg = std::clamp(adjYaw, -55.0f, 55.0f);
    float pDeg = std::clamp(adjPitch, -45.0f, 45.0f);
    if (invertX) yDeg = -yDeg;
    if (invertY) pDeg = -pDeg;
    const float yr = yDeg * kDegToRad;
    const float pr = pDeg * kDegToRad;
    const float x = std::cos(pr) * std::sin(yr);
    const float y = -std::sin(pr);
    const float z = -std::cos(pr) * std::cos(yr);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || z >= -0.2f) return false;
    out[0] = x;
    out[1] = y;
    out[2] = z;
    return true;
}

bool NormalizeGazeVec(float x, float y, float z, bool invertX, bool invertY, float out[3]) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    // Scale-first normalization avoids squared-norm overflow on large finite OSC components.
    const float maxAbs = std::max({std::fabs(x), std::fabs(y), std::fabs(z)});
    if (!(maxAbs > 1e-4f)) return false;
    x /= maxAbs;
    y /= maxAbs;
    z /= maxAbs;
    const float len = std::sqrt(x * x + y * y + z * z);
    if (!(len > 0.0f) || !std::isfinite(len)) return false;
    x /= len;
    y /= len;
    z /= len;
    if (z > 0.2f) z = -std::fabs(z);
    if (invertX) x = -x;
    if (invertY) y = -y;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || z >= -0.2f) return false;
    out[0] = x;
    out[1] = y;
    out[2] = z;
    return true;
}

bool CalibrateGazeVec(float x, float y, float z, bool invertX, bool invertY,
                      float offsetX, float offsetY, float gainX, float gainY, float out[3]) {
    offsetX = SanitizeOffset(offsetX);
    offsetY = SanitizeOffset(offsetY);
    gainX = SanitizeGain(gainX);
    gainY = SanitizeGain(gainY);
    if (offsetX == 0.0f && offsetY == 0.0f && gainX == 1.0f && gainY == 1.0f) {
        return NormalizeGazeVec(x, y, z, invertX, invertY, out);
    }
    float base[3] = {};
    if (!NormalizeGazeVec(x, y, z, false, false, base)) return false;
    const float yawDeg = std::atan2(base[0], -base[2]) * kRadToDeg;
    const float pitchDeg = std::asin(std::clamp(base[1], -1.0f, 1.0f)) * kRadToDeg;
    float adjYaw = std::clamp((yawDeg + offsetX) * gainX, -55.0f, 55.0f);
    float adjPitch = std::clamp((pitchDeg + offsetY) * gainY, -45.0f, 45.0f);
    if (invertX) adjYaw = -adjYaw;
    if (invertY) adjPitch = -adjPitch;
    const float yr = adjYaw * kDegToRad;
    const float pr = adjPitch * kDegToRad;
    const float cx = std::cos(pr) * std::sin(yr);
    const float cy = std::sin(pr);
    const float cz = -std::cos(pr) * std::cos(yr);
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cz) || cz >= -0.2f) return false;
    out[0] = cx;
    out[1] = cy;
    out[2] = cz;
    return true;
}

// PaperTracker gaze export v1: tangent-plane angles (tan(yaw), tan(pitch), -1), yaw right, pitch up.
bool TangentAnglesToVec(float yawDeg, float pitchDeg, bool invertX, bool invertY,
                        float offsetX, float offsetY, float gainX, float gainY, float out[3]) {
    if (!std::isfinite(yawDeg) || !std::isfinite(pitchDeg) || std::fabs(yawDeg) >= 89.0f ||
        std::fabs(pitchDeg) >= 89.0f) {
        return false;
    }
    offsetX = SanitizeOffset(offsetX);
    offsetY = SanitizeOffset(offsetY);
    gainX = SanitizeGain(gainX);
    gainY = SanitizeGain(gainY);
    const float adjYaw = (yawDeg + offsetX) * gainX;
    const float adjPitch = (pitchDeg + offsetY) * gainY;
    if (!std::isfinite(adjYaw) || !std::isfinite(adjPitch)) return false;
    const float yd = std::clamp(invertX ? -adjYaw : adjYaw, -55.0f, 55.0f) * kDegToRad;
    const float pd = std::clamp(invertY ? -adjPitch : adjPitch, -45.0f, 45.0f) * kDegToRad;
    return NormalizeGazeVec(std::tan(yd), std::tan(pd), -1.0f, false, false, out);
}

void UpdateNormFromGaze(const rc::GazePayload& g, float& outNormX, float& outNormY) {
    float sx = 0.0f, sy = 0.0f;
    int n = 0;
    if (g.flags & rc::kGazeLeftValid) {
        sx += g.gaze[0][0];
        sy += g.gaze[0][1];
        ++n;
    }
    if (g.flags & rc::kGazeRightValid) {
        sx += g.gaze[1][0];
        sy += g.gaze[1][1];
        ++n;
    }
    if (n > 0) {
        const float avgX = sx / float(n);
        const float avgY = sy / float(n);
        if (std::isfinite(avgX) && std::isfinite(avgY)) {
            outNormX = std::clamp(avgX / 0.70710678f, -1.0f, 1.0f);
            outNormY = std::clamp(avgY / 0.57357644f, -1.0f, 1.0f);
        }
    }
}

bool HandleOscMessage(const uint8_t* data, size_t len, bool invertX, bool invertY,
                      OscEyeParserState& state, rc::GazePayload& outGaze,
                      std::string& outLastAddress, float& outNormX, float& outNormY,
                      bool& outUpdatedGaze,
                      float offsetX, float offsetY, float gainX, float gainY) {
    size_t offset = 0;
    std::string_view address;
    if (!ReadOscStringView(data, len, offset, address)) return false;
    if (address.empty() || address[0] != '/') return false;

    std::string_view typeTag;
    if (!ReadOscStringView(data, len, offset, typeTag)) return false;
    if (typeTag.empty() || typeTag[0] != ',') return false;
    const size_t argsStart = offset;

    float args[10] = {};
    int argCount = 0;
    for (size_t i = 1; i < typeTag.size(); ++i) {
        const char tag = typeTag[i];
        if (tag == 'f') {
            if (len - offset < 4) return false;
            if (argCount < 10) args[argCount++] = ReadBeFloat(data + offset);
            offset += 4;
        } else if (tag == 'd') {
            if (len - offset < 8) return false;
            const double dv = ReadBeDouble(data + offset);
            if (argCount < 10) {
                if (std::isfinite(dv) && std::fabs(dv) <= double(std::numeric_limits<float>::max())) {
                    args[argCount++] = static_cast<float>(dv);
                } else {
                    args[argCount++] = std::numeric_limits<float>::quiet_NaN();
                }
            }
            offset += 8;
        } else if (tag == 'i') {
            if (len - offset < 4) return false;
            const int32_t iv = static_cast<int32_t>(ReadBe32(data + offset));
            if (argCount < 10) args[argCount++] = static_cast<float>(iv);
            offset += 4;
        } else if (tag == 'T') {
            if (argCount < 10) args[argCount++] = 1.0f;
        } else if (tag == 'F') {
            if (argCount < 10) args[argCount++] = 0.0f;
        } else {
            // Unsupported type tag: safely ignore this message.
            return false;
        }
    }

    const size_t addrLen = std::min(address.size(), kMaxAddressLogLen);
    outLastAddress.assign(address.data(), addrLen);
    // Full-confidence (ptFlags==7) marking is PaperTracker-native; reset per message so a VRCFT-
    // format gaze packet can never inherit a stale PT full-valid flag.
    state.lastGazeFullValid = false;

    const bool eyesBlinking = state.eyesClosed > kBlinkHoldThreshold ||
                              (state.closedLeft > kBlinkHoldThreshold && state.closedRight > kBlinkHoldThreshold);

    auto emitGaze = [&](const rc::GazePayload& g) -> bool {
        state.isRepeatedGaze = false;
        if (eyesBlinking && state.hasValidGaze) {
            outGaze = state.lastValidGaze;
            UpdateNormFromGaze(outGaze, outNormX, outNormY);
            outUpdatedGaze = true;
            return true;
        }
        state.lastValidGaze = g;
        state.hasValidGaze = true;
        outGaze = g;
        UpdateNormFromGaze(g, outNormX, outNormY);
        outUpdatedGaze = true;
        return true;
    };

    // PaperTracker native gaze export v1: /papertracker/gaze/v1 ,iiiffffff (allow extra trailing args)
    if (address == "/papertracker/gaze/v1" && typeTag.rfind(",iiiffffff", 0) == 0 &&
        len - argsStart >= 8 && argCount >= 9) {
        const uint32_t sequence = ReadBe32(data + argsStart);
        // Zero is also used by exporters that do not provide frame numbering.
        if (sequence != 0) {
            if (state.hasPaperTrackerSequence && sequence == state.lastPaperTrackerSequence) {
                state.isRepeatedGaze = true;
                return true;
            }
            state.lastPaperTrackerSequence = sequence;
            state.hasPaperTrackerSequence = true;
            state.isRepeatedGaze = false;
        } else {
            state.hasPaperTrackerSequence = false;
            state.isRepeatedGaze = false;
        }
        const uint32_t ptFlags = ReadBe32(data + argsStart + 4);
        const bool leftValid = (ptFlags & 1u) != 0;
        const bool rightValid = (ptFlags & 2u) != 0;
        const bool fusedValid = (ptFlags & 4u) != 0;
        rc::GazePayload g{};
        if (leftValid && TangentAnglesToVec(args[3], args[4], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0])) {
            g.flags |= rc::kGazeLeftValid;
        } else if (fusedValid && TangentAnglesToVec(args[7], args[8], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0])) {
            g.flags |= rc::kGazeLeftValid;
        }
        if (rightValid && TangentAnglesToVec(args[5], args[6], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[1])) {
            g.flags |= rc::kGazeRightValid;
        } else if (fusedValid && TangentAnglesToVec(args[7], args[8], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[1])) {
            g.flags |= rc::kGazeRightValid;
        }
        if (g.flags == 0) {
            state.lastGazeFullValid = false;
            return true;  // tracker alive, no valid eye sample yet
        }
        // ptFlags == 7 means left+right+fused all valid: mark full-confidence so the scheduler /
        // arbiter apply the longer kFullValidTimeoutNs grace. g.flags != 0 guarantees at least one
        // valid eye sample parsed, so this never activates an empty/untracked source.
        state.lastGazeFullValid = (ptFlags == 7u);
        return emitGaze(g);
    }

    // Blink protection updates
    if (address == "/tracking/eye/EyesClosedAmount" && argCount >= 1) {
        if (std::isfinite(args[0])) state.eyesClosed = std::clamp(args[0], 0.0f, 1.0f);
        return true;
    }
    if (address == "/avatar/parameters/FT/v2/EyeClosedLeft" && argCount >= 1) {
        if (std::isfinite(args[0])) state.closedLeft = std::clamp(args[0], 0.0f, 1.0f);
        return true;
    }
    if (address == "/avatar/parameters/FT/v2/EyeClosedRight" && argCount >= 1) {
        if (std::isfinite(args[0])) state.closedRight = std::clamp(args[0], 0.0f, 1.0f);
        return true;
    }

    if (address == "/tracking/eye/LeftRightVec" && argCount >= 6) {
        rc::GazePayload g{};
        if (!CalibrateGazeVec(args[0], args[1], args[2], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0]))
            return false;
        if (!CalibrateGazeVec(args[3], args[4], args[5], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[1]))
            return false;
        g.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        return emitGaze(g);
    }

    if ((address == "/tracking/eye/CenterVec" || address == "/tracking/eye/CenterVecFull") && argCount >= 3) {
        rc::GazePayload g{};
        if (!CalibrateGazeVec(args[0], args[1], args[2], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0]))
            return false;
        std::memcpy(g.gaze[1], g.gaze[0], sizeof(g.gaze[0]));
        g.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        return emitGaze(g);
    }

    if (address == "/tracking/eye/LeftRightPitchYaw" && argCount >= 4) {
        rc::GazePayload g{};
        if (!PitchYawToVec(args[0], args[1], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0])) return false;
        if (!PitchYawToVec(args[2], args[3], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[1])) return false;
        g.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        return emitGaze(g);
    }

    if (address == "/tracking/eye/CenterPitchYaw" && argCount >= 2) {
        rc::GazePayload g{};
        if (!PitchYawToVec(args[0], args[1], invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0])) return false;
        std::memcpy(g.gaze[1], g.gaze[0], sizeof(g.gaze[0]));
        g.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        return emitGaze(g);
    }

    bool updatedParam = false;
    if (argCount >= 1 && std::isfinite(args[0])) {
        const float v = std::clamp(args[0], -1.0f, 1.0f);
        struct EyeParamBinding {
            std::string_view addr;
            float OscEyeParserState::* field;
            bool OscEyeParserState::* flag;
        };
        static constexpr EyeParamBinding kSingleEyeParams[] = {
            {"/avatar/parameters/FT/v2/EyeLeftX", &OscEyeParserState::leftX, &OscEyeParserState::hasLeft},
            {"/avatar/parameters/FT/v2/EyeLeftY", &OscEyeParserState::leftY, &OscEyeParserState::hasLeft},
            {"/avatar/parameters/FT/v2/EyeRightX", &OscEyeParserState::rightX, &OscEyeParserState::hasRight},
            {"/avatar/parameters/FT/v2/EyeRightY", &OscEyeParserState::rightY, &OscEyeParserState::hasRight},
        };
        for (const auto& b : kSingleEyeParams) {
            if (address == b.addr) {
                state.*(b.field) = v;
                state.*(b.flag) = true;
                updatedParam = true;
                break;
            }
        }
        if (!updatedParam && address == "/avatar/parameters/EyeX") {
            state.leftX = state.rightX = v;
            state.hasLeft = state.hasRight = true;
            updatedParam = true;
        } else if (!updatedParam && address == "/avatar/parameters/EyeY") {
            state.leftY = state.rightY = v;
            state.hasLeft = state.hasRight = true;
            updatedParam = true;
        }
    }

    if (updatedParam) {
        rc::GazePayload g{};
        const float lx = state.hasLeft ? state.leftX : state.rightX;
        const float ly = state.hasLeft ? state.leftY : state.rightY;
        const float rx = state.hasRight ? state.rightX : state.leftX;
        const float ry = state.hasRight ? state.rightY : state.leftY;
        // Normalized [-1, 1] (+Y up) -> VRChat pitch/yaw (+pitch down), so negate Y for pitch.
        if (!PitchYawToVec(-ly * 35.0f, lx * 45.0f, invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[0])) return false;
        if (!PitchYawToVec(-ry * 35.0f, rx * 45.0f, invertX, invertY, offsetX, offsetY, gainX, gainY, g.gaze[1])) return false;
        g.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
        return emitGaze(g);
    }

    return false;
}

bool ParsePacketDepth(const uint8_t* data, size_t len, int depth, int& remainingElements,
                      bool invertX, bool invertY,
                      OscEyeParserState& state, rc::GazePayload& outGaze,
                      std::string& outLastAddress, float& outNormX, float& outNormY,
                      bool& outUpdatedGaze,
                      float offsetX, float offsetY, float gainX, float gainY) {
    if (!data || len == 0 || depth > kMaxBundleDepth || remainingElements <= 0) return false;
    --remainingElements;
    static constexpr char kBundleTag[8] = {'#', 'b', 'u', 'n', 'd', 'l', 'e', '\0'};
    if (len >= 16 && std::memcmp(data, kBundleTag, 8) == 0) {
        size_t offset = 16;  // skip "#bundle\0" + 8-byte timetag
        bool anyOk = false;
        while (len - offset >= 4 && remainingElements > 0) {
            const uint32_t elemSize = ReadBe32(data + offset);
            offset += 4;
            if (elemSize == 0 || elemSize > len - offset) break;
            if (ParsePacketDepth(data + offset, elemSize, depth + 1, remainingElements,
                                 invertX, invertY, state, outGaze, outLastAddress,
                                 outNormX, outNormY, outUpdatedGaze,
                                 offsetX, offsetY, gainX, gainY)) {
                anyOk = true;
            }
            offset += elemSize;
        }
        return anyOk;
    }
    return HandleOscMessage(data, len, invertX, invertY, state, outGaze, outLastAddress,
                            outNormX, outNormY, outUpdatedGaze, offsetX, offsetY, gainX, gainY);
}

std::unordered_set<uint32_t> CollectLocalIpv4Addresses() {
    std::unordered_set<uint32_t> addrs;
    addrs.insert(INADDR_LOOPBACK);
    ULONG bufLen = 16384;
    std::vector<uint8_t> buf(bufLen);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3; ++attempt) {
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &bufLen);
        if (ret != ERROR_BUFFER_OVERFLOW) break;
        if (bufLen == 0 || bufLen > kMaxAdapterBufBytes) return addrs;
        buf.resize(bufLen);
    }
    if (ret != NO_ERROR) return addrs;
    for (auto* adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); adapter; adapter = adapter->Next) {
        for (auto* uni = adapter->FirstUnicastAddress; uni; uni = uni->Next) {
            if (!uni->Address.lpSockaddr || uni->Address.iSockaddrLength < int(sizeof(sockaddr_in)) ||
                uni->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(uni->Address.lpSockaddr);
            addrs.insert(ntohl(sin->sin_addr.s_addr));
        }
    }
    return addrs;
}

// Per-source state owned exclusively by the single worker thread (never accessed from caller threads).
struct OscSourceRuntime {
    OscEyeSourceConfig cfg;
    sockaddr_in targetAddr{};  // 127.0.0.1:cfg.port (Subscribe subscribe/unsubscribe destination only)
    SOCKET sock = INVALID_SOCKET;
    bool bound = false;
    int bindError = 0;
    uint16_t localPort = 0;
    int bindBackoffStep = 0;      // index into OscSubscribeScheduler::kBackoffLadderNs (1.5s..2s)
    int64_t nextBindAttemptNs = 0;
    uint64_t bindAttempts = 0;
    uint64_t bindCount = 0;
    uint64_t rebindCount = 0;

    OscEyeParserState parserState;
    OscSubscribeScheduler scheduler;  // Subscribe only — never invoked on Listen sources
    bool sourceActive = false;
    bool lastGazeFullValid = false;  // last tracked gaze was a ptFlags==7 full-confidence sample
    bool needsUnsubscribe = false;

    uint64_t subscribeCount = 0;
    uint64_t unsubscribeCount = 0;
    uint64_t unrecognizedPackets = 0;
    int64_t lastPacketNs = 0;
    int64_t lastGazeNs = 0;

    int64_t rateWindowStartNs = 0;
    uint32_t ratePackets = 0;
    float rateHz = 0.0f;
    float lastNormX = 0.0f;
    float lastNormY = 0.0f;
    std::string lastAddress;

    int64_t lastRecvErrLogNs = 0;
    int64_t lastSendErrLogNs = 0;
    int64_t lastBindErrLogNs = 0;
    int64_t lastForeignLogNs = 0;
    int64_t lastActiveLogNs = 0;
    int64_t lastTimeoutLogNs = 0;
};

SOCKET CreateOscUdpSocket() {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD timeoutMs = 50;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    u_long nonBlocking = 1;  // non-blocking recvfrom drain under WSAPoll
    ioctlsocket(sock, FIONBIO, &nonBlocking);
    return sock;
}

bool BindAndQueryLocalPort(SOCKET sock, const sockaddr_in& local, uint16_t& outLocalPort, int& outErr,
                           uint64_t& bindAttempts) {
    outLocalPort = 0;
    outErr = 0;
    ++bindAttempts;  // count actual bind() syscall attempts only
    if (bind(sock, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
        outErr = WSAGetLastError();
        return false;
    }
    sockaddr_in bound{};
    int boundLen = sizeof(bound);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0 &&
        boundLen >= int(sizeof(sockaddr_in))) {
        outLocalPort = ntohs(bound.sin_port);
    }
    return true;
}

// Subscribe local socket: ephemeral port on INADDR_ANY (matches PaperTracker reply path on loopback
// or local adapter IPs). Never used for Listen sources.
bool OpenSubscribeEphemeralSocket(SOCKET& outSock, uint16_t& outLocalPort, int& outErr,
                                  uint64_t& bindAttempts) {
    outSock = INVALID_SOCKET;
    outLocalPort = 0;
    outErr = 0;
    SOCKET sock = CreateOscUdpSocket();
    if (sock == INVALID_SOCKET) {
        outErr = WSAGetLastError();
        return false;
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(0);
    if (!BindAndQueryLocalPort(sock, local, outLocalPort, outErr, bindAttempts)) {
        closesocket(sock);
        return false;
    }
    outSock = sock;
    return true;
}

// Listen local socket: fixed cfg.port on cfg.bindAddress. NEVER binds port 0 (ephemeral).
bool OpenListenFixedSocket(const OscEyeSourceConfig& cfg, SOCKET& outSock,
                           uint16_t& outLocalPort, int& outErr, uint64_t& bindAttempts) {
    outSock = INVALID_SOCKET;
    outLocalPort = 0;
    outErr = 0;
    if (cfg.port == 0) {
        outErr = WSAEINVAL;  // Listen requires a non-zero fixed port; refuse ephemeral port 0
        return false;
    }
    SOCKET sock = CreateOscUdpSocket();
    if (sock == INVALID_SOCKET) {
        outErr = WSAGetLastError();
        return false;
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    // IPv6 literals (e.g. "::1") are not supported: recognize them explicitly so the
    // rejection logs a clear reason instead of reading as a generic invalid address.
    in6_addr ignoredV6{};
    if (inet_pton(AF_INET6, cfg.bindAddress.c_str(), &ignoredV6) == 1) {
        closesocket(sock);
        outErr = WSAEINVAL;
        RC_LOGW("OSC eye receiver: IPv6 Listen address %s is not supported; disabling source",
                SanitizeForLog(cfg.bindAddress).c_str());
        return false;
    }
    if (inet_pton(AF_INET, cfg.bindAddress.c_str(), &local.sin_addr) != 1) {
        closesocket(sock);
        outErr = WSAEINVAL;
        return false;
    }
    local.sin_port = htons(cfg.port);
    if (!BindAndQueryLocalPort(sock, local, outLocalPort, outErr, bindAttempts)) {
        closesocket(sock);
        return false;
    }
    outSock = sock;
    return true;
}

// Single internal subscribe sender. Double hard isolation: refuses Listen mode (and caller gates
// sessionActive). Counters increment ONLY here after actual sendto of kSubscribeMsg.
bool SendSubscribePacket(OscSourceRuntime& rt, int64_t nowNs) {
    if (rt.cfg.mode != OscTransportMode::Subscribe) return false;  // Listen never subscribes
    if (rt.sock == INVALID_SOCKET || rt.cfg.port == 0) return false;
    const int sent = sendto(rt.sock, reinterpret_cast<const char*>(kSubscribeMsg),
                            static_cast<int>(sizeof(kSubscribeMsg)), 0,
                            reinterpret_cast<const sockaddr*>(&rt.targetAddr), sizeof(rt.targetAddr));
    rt.scheduler.OnSubscribeSent(nowNs);  // schedule next attempt even on send failure (no spin)
    if (sent == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        if (rt.lastSendErrLogNs == 0 || (nowNs - rt.lastSendErrLogNs) >= 5'000'000'000LL) {
            rt.lastSendErrLogNs = nowNs;
            RC_LOGW("OSC eye receiver [%s]: subscribe sendto(127.0.0.1:%u) failed (WSA %d)",
                    rt.cfg.id.c_str(), unsigned(rt.cfg.port), err);
        }
        return false;
    }
    ++rt.subscribeCount;
    rt.needsUnsubscribe = true;
    return true;
}

// Single internal unsubscribe sender. Double hard isolation: refuses Listen mode always.
// Counters increment ONLY here after actual sendto of kUnsubscribeMsg.
bool SendUnsubscribePacket(OscSourceRuntime& rt) {
    if (rt.cfg.mode != OscTransportMode::Subscribe) return false;  // Listen never unsubscribes
    if (rt.sock == INVALID_SOCKET || rt.cfg.port == 0) return false;
    const int sent = sendto(rt.sock, reinterpret_cast<const char*>(kUnsubscribeMsg),
                            static_cast<int>(sizeof(kUnsubscribeMsg)), 0,
                            reinterpret_cast<const sockaddr*>(&rt.targetAddr), sizeof(rt.targetAddr));
    if (sent == SOCKET_ERROR) return false;
    ++rt.unsubscribeCount;
    rt.needsUnsubscribe = false;
    return true;
}

void ScheduleBindRetry(OscSourceRuntime& rt, int err, int64_t nowNs) {
    rt.bound = false;
    rt.localPort = 0;
    rt.bindError = err;  // e.g. WSAEADDRINUSE (10048) recorded verbatim from WSAGetLastError()
    rt.bindBackoffStep = std::min(rt.bindBackoffStep, OscSubscribeScheduler::kBackoffLadderLastStep);
    rt.nextBindAttemptNs = nowNs + OscSubscribeScheduler::kBackoffLadderNs[rt.bindBackoffStep];
    rt.bindBackoffStep = std::min(rt.bindBackoffStep + 1, OscSubscribeScheduler::kBackoffLadderLastStep);
    rt.sourceActive = false;
}

void NoteBindSuccess(OscSourceRuntime& rt, SOCKET sock, uint16_t localPort, bool countRebind) {
    if (rt.bindCount > 0 && countRebind) ++rt.rebindCount;
    ++rt.bindCount;
    rt.sock = sock;
    rt.bound = true;
    rt.localPort = localPort;
    rt.bindError = 0;
    rt.bindBackoffStep = 0;
    rt.nextBindAttemptNs = 0;
    rt.parserState = {};
    rt.sourceActive = false;
    if (rt.cfg.mode == OscTransportMode::Subscribe) {
        rt.scheduler = {};  // fresh Subscribe scheduler -> immediate subscribe once bound
        rt.needsUnsubscribe = false;
    }
}

}  // namespace

OscEyeReceiver::~OscEyeReceiver() { Stop(); }

void OscEyeReceiver::SetCallback(GazeCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_callback = std::move(cb);
}

void OscEyeReceiver::Configure(bool enabled, uint16_t port, bool invertX, bool invertY,
                               float offsetX, float offsetY, float gainX, float gainY) {
    OscEyeSourceConfig src;
    src.id = "primary";
    src.mode = OscTransportMode::Subscribe;
    src.port = port;
    src.priority = 0;
    src.enabled = enabled;
    src.bindAddress = "127.0.0.1";
    ConfigureSources({src}, invertX, invertY, offsetX, offsetY, gainX, gainY);
}

void OscEyeReceiver::UpdateCalibration(bool invertX, bool invertY, float offsetX, float offsetY,
                                       float gainX, float gainY) {
    Calibration next{};
    next.invertX = invertX;
    next.invertY = invertY;
    next.offsetX = SanitizeOffset(offsetX);
    next.offsetY = SanitizeOffset(offsetY);
    next.gainX = SanitizeGain(gainX);
    next.gainY = SanitizeGain(gainY);
    std::lock_guard calLock(m_calWriteMutex);
    const uint32_t seq = m_calSeq.load(std::memory_order_relaxed);
    m_calSeq.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    m_cal = next;
    m_calSeq.store(seq + 2u, std::memory_order_release);
}

OscEyeReceiver::Calibration OscEyeReceiver::ReadCalibration() const {
    Calibration out{};
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint32_t s1 = m_calSeq.load(std::memory_order_acquire);
        if (s1 & 1u) continue;
        out = m_cal;
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = m_calSeq.load(std::memory_order_acquire);
        if (s1 == s2) return out;
    }
    // Bounded fallback prevents writer starvation; m_calWriteMutex is a leaf lock.
    std::lock_guard calLock(m_calWriteMutex);
    return m_cal;
}

void OscEyeReceiver::ConfigureSources(const std::vector<OscEyeSourceConfig>& sources, bool invertX,
                                      bool invertY, float offsetX, float offsetY,
                                      float gainX, float gainY) {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    UpdateCalibration(invertX, invertY, offsetX, offsetY, gainX, gainY);

    // Stop and join previous worker without holding m_statusMutex or m_cbMutex.
    StopLocked();

    // OSC-1: validate Listen bind addresses first so two identical invalid addresses both report
    // WSAEINVAL instead of WSAEADDRINUSE, then reject duplicate enabled bindings on the same port
    // (wildcard 0.0.0.0 conflicts with any address).
    std::vector<OscEyeSourceConfig> sanitized = sources;
    std::vector<int> initialBindErr(sanitized.size(), 0);
    std::vector<uint32_t> parsedBindAddr(sanitized.size(), 0);
    std::vector<bool> bindAddrValid(sanitized.size(), false);
    for (size_t i = 0; i < sanitized.size(); ++i) {
        auto& cur = sanitized[i];
        if (!cur.enabled || cur.mode != OscTransportMode::Listen || cur.port == 0) continue;
        in6_addr ignoredV6{};
        if (inet_pton(AF_INET6, cur.bindAddress.c_str(), &ignoredV6) == 1) {
            cur.enabled = false;
            initialBindErr[i] = WSAEINVAL;
            RC_LOGW("OSC eye receiver [%s]: IPv6 Listen address %s is not supported; disabling source",
                    cur.id.c_str(), SanitizeForLog(cur.bindAddress).c_str());
            continue;
        }
        in_addr addr{};
        if (inet_pton(AF_INET, cur.bindAddress.c_str(), &addr) != 1) {
            cur.enabled = false;
            initialBindErr[i] = WSAEINVAL;
            RC_LOGW("OSC eye receiver [%s]: invalid Listen bind address '%s'; disabling source",
                    cur.id.c_str(), SanitizeForLog(cur.bindAddress).c_str());
            continue;
        }
        parsedBindAddr[i] = addr.s_addr;
        bindAddrValid[i] = true;
    }
    for (size_t i = 0; i < sanitized.size(); ++i) {
        auto& cur = sanitized[i];
        if (!cur.enabled || cur.mode != OscTransportMode::Listen || cur.port == 0 || !bindAddrValid[i]) continue;
        for (size_t j = 0; j < i; ++j) {
            const auto& prev = sanitized[j];
            if (!prev.enabled || prev.mode != OscTransportMode::Listen || prev.port != cur.port || !bindAddrValid[j])
                continue;
            const bool conflict = (parsedBindAddr[j] == parsedBindAddr[i]) ||
                                  (parsedBindAddr[j] == htonl(INADDR_ANY)) ||
                                  (parsedBindAddr[i] == htonl(INADDR_ANY));
            if (conflict) {
                cur.enabled = false;
                initialBindErr[i] = WSAEADDRINUSE;
                RC_LOGW("OSC eye receiver [%s]: duplicate Listen port %u on %s; disabling duplicate source",
                        cur.id.c_str(), unsigned(cur.port), cur.bindAddress.c_str());
                break;
            }
        }
    }

    bool anyEnabled = false;
    for (const auto& s : sanitized) {
        if (s.enabled) anyEnabled = true;
    }
    m_enabled = anyEnabled;
    {
        std::lock_guard lock(m_statusMutex);
        m_status = {};
        m_status.enabled = anyEnabled;
        m_status.port = sanitized.empty() ? uint16_t(9945) : sanitized[0].port;
        m_sourceStatuses.assign(sanitized.size(), OscEyeSourceStatus{});
        for (size_t i = 0; i < sanitized.size(); ++i) {
            m_sourceStatuses[i].id = sanitized[i].id;
            m_sourceStatuses[i].mode = sanitized[i].mode;
            m_sourceStatuses[i].port = sanitized[i].port;
            m_sourceStatuses[i].priority = sanitized[i].priority;
            m_sourceStatuses[i].enabled = sanitized[i].enabled;
            m_sourceStatuses[i].bindError = initialBindErr[i];
        }
        m_lastSelectedGazeNs = 0;
    }
    if (!anyEnabled) {
        // All sources disabled or empty list: worker stays stopped, source diagnostics retained.
        return;
    }

    m_running.store(true, std::memory_order_release);
    m_workerAlive.store(true, std::memory_order_release);
    try {
        m_thread = std::thread([this, sanitized] { WorkerLoop(sanitized); });
    } catch (...) {
        m_workerAlive.store(false, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        m_enabled = false;
        std::lock_guard lock(m_statusMutex);
        m_status.enabled = false;
        m_status.listening = false;
        m_status.active = false;
        RC_LOGW("OSC eye receiver: failed to start worker thread");
    }
}

void OscEyeReceiver::Stop() {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    StopLocked();
}

void OscEyeReceiver::StopLocked() {
    // Requires m_lifecycleMutex. m_statusMutex and m_cbMutex are NOT held here across join().
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable()) {
        if (m_thread.get_id() == std::this_thread::get_id()) {
            m_thread.detach();  // defensive guard; normal callers never call Stop from worker
        } else {
            m_thread.join();
        }
    }
    m_enabled = false;
    std::lock_guard lock(m_statusMutex);
    m_status.enabled = false;
    m_status.listening = false;
    m_status.active = false;
    m_status.rateHz = 0.0f;
    m_lastSelectedGazeNs = 0;
    for (auto& st : m_sourceStatuses) {
        st.listening = false;
        st.active = false;
        st.selected = false;
        st.rateHz = 0.0f;
        st.localPort = 0;
    }
}

OscEyeStatus OscEyeReceiver::Status() const {
    std::lock_guard lock(m_statusMutex);
    OscEyeStatus s = m_status;
    if (s.active) {
        const int64_t now = rc::NowNs();
        if (!m_sessionActive.load(std::memory_order_acquire) || m_lastSelectedGazeNs <= 0 ||
            now < m_lastSelectedGazeNs ||
            (now - m_lastSelectedGazeNs) > OscSubscribeScheduler::kActiveTimeoutNs) {
            s.active = false;
            s.rateHz = 0.0f;
        }
    }
    return s;
}

std::vector<OscEyeSourceStatus> OscEyeReceiver::SourceStatuses() const {
    std::lock_guard lock(m_statusMutex);
    auto out = m_sourceStatuses;
    const bool sessionActive = m_sessionActive.load(std::memory_order_acquire);
    const int64_t now = rc::NowNs();
    for (auto& st : out) {
        if (!sessionActive || !st.active || st.lastGazeNs <= 0 || now < st.lastGazeNs ||
            (now - st.lastGazeNs) > OscSubscribeScheduler::kActiveTimeoutNs) {
            st.active = false;
            st.rateHz = 0.0f;
        }
        if (!st.active) st.selected = false;
    }
    return out;
}

bool OscEyeReceiver::ParsePacket(const uint8_t* data, size_t len, bool invertX, bool invertY,
                                 OscEyeParserState& state, rc::GazePayload& outGaze,
                                 std::string& outLastAddress, float& outNormX, float& outNormY,
                                 bool& outUpdatedGaze,
                                 float offsetX, float offsetY, float gainX, float gainY) {
    outUpdatedGaze = false;
    state.isRepeatedGaze = false;
    int remainingElements = kMaxBundleElements;
    return ParsePacketDepth(data, len, 0, remainingElements, invertX, invertY, state, outGaze,
                            outLastAddress, outNormX, outNormY, outUpdatedGaze,
                            offsetX, offsetY, gainX, gainY);
}

void OscEyeReceiver::WorkerLoop(std::vector<OscEyeSourceConfig> sources) {
    struct AliveGuard {
        std::atomic<bool>& flag;
        ~AliveGuard() { flag.store(false, std::memory_order_release); }
    } aliveGuard{m_workerAlive};

    rc::NetInit();
    const int64_t startNs = rc::NowNs();

    // Runtime states indexed 1:1 with sources (and arbiter slots). Disabled sources keep
    // diagnostics slots but never open sockets or run transport timers.
    std::vector<OscSourceRuntime> runtimes(sources.size());
    for (size_t i = 0; i < sources.size(); ++i) {
        runtimes[i].cfg = sources[i];
        runtimes[i].targetAddr.sin_family = AF_INET;
        runtimes[i].targetAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        runtimes[i].targetAddr.sin_port = htons(sources[i].port);
        runtimes[i].rateWindowStartNs = startNs;
    }

    OscGazeArbiter arbiter;
    arbiter.Configure(sources);

    std::unordered_set<uint32_t> localIps = CollectLocalIpv4Addresses();
    int64_t lastLocalIpRefreshNs = startNs;

    bool sessionActive = m_sessionActive.load(std::memory_order_acquire);
    bool prevSessionActive = sessionActive;
    int64_t lastInactiveLogNs = 0;

    auto publishStatus = [&](bool workerExiting) {
        std::vector<OscEyeSourceStatus> snapshot(sources.size());
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& rt = runtimes[i];
            auto& st = snapshot[i];
            st.id = rt.cfg.id;
            st.mode = rt.cfg.mode;
            st.port = rt.cfg.port;  // configured FIXED port (never replaced by local ephemeral port)
            st.priority = rt.cfg.priority;
            st.enabled = rt.cfg.enabled;
            st.listening = !workerExiting && rt.bound && rt.sock != INVALID_SOCKET;
            st.bindError = rt.bindError;
            st.localPort = st.listening ? rt.localPort : 0;
            st.bindAttempts = rt.bindAttempts;
            st.bindCount = rt.bindCount;
            st.rebindCount = rt.rebindCount;
            st.subscribeCount = rt.subscribeCount;
            st.unsubscribeCount = rt.unsubscribeCount;
            st.lastPacketNs = rt.lastPacketNs;
            st.lastGazeNs = rt.lastGazeNs;
            st.lastNormX = rt.lastNormX;
            st.lastNormY = rt.lastNormY;
            st.lastAddress = rt.lastAddress;
            st.unrecognizedPackets = rt.unrecognizedPackets;
            st.active = !workerExiting && sessionActive && arbiter.IsSourceActive(i);
            st.selected = !workerExiting && sessionActive && (arbiter.SelectedIndex() == int(i));
            st.rateHz = st.active ? rt.rateHz : 0.0f;
        }
        const int selectedIdx = (!workerExiting && sessionActive) ? arbiter.SelectedIndex() : -1;
        std::lock_guard lock(m_statusMutex);
        m_sourceStatuses = std::move(snapshot);
        m_status.listening = !m_sourceStatuses.empty() && m_sourceStatuses[0].listening;
        m_status.bindError = m_sourceStatuses.empty() ? 0 : m_sourceStatuses[0].bindError;
        if (!m_sourceStatuses.empty()) {
            const size_t statsIdx =
                (selectedIdx >= 0 && size_t(selectedIdx) < m_sourceStatuses.size()) ? size_t(selectedIdx) : size_t(0);
            const auto& ss = m_sourceStatuses[statsIdx];
            m_status.lastNormX = ss.lastNormX;
            m_status.lastNormY = ss.lastNormY;
            m_status.lastAddress = ss.lastAddress;
            uint64_t totalUnrec = 0;
            for (const auto& s : m_sourceStatuses) totalUnrec += s.unrecognizedPackets;
            m_status.unrecognizedPackets = totalUnrec;
            m_status.rateHz = ss.active ? ss.rateHz : 0.0f;
            m_status.active = (selectedIdx >= 0 && size_t(selectedIdx) < m_sourceStatuses.size() &&
                               m_sourceStatuses[size_t(selectedIdx)].active);
        } else {
            m_status.active = false;
            m_status.rateHz = 0.0f;
        }
        m_lastSelectedGazeNs = m_status.active ? runtimes[size_t(selectedIdx)].lastGazeNs : 0;
    };

    uint8_t buf[4096];
    std::vector<WSAPOLLFD> pollFds;
    std::vector<size_t> pollIndex;
    pollFds.reserve(sources.size());
    pollIndex.reserve(sources.size());

    while (m_running.load(std::memory_order_acquire)) {
        const int64_t nowBefore = rc::NowNs();
        sessionActive = m_sessionActive.load(std::memory_order_acquire);
        std::vector<rc::GazePayload> pendingCallbacks;

        // Session active/inactive edge: reset per-source parser/scheduler + arbiter state and emit
        // center untracked ONCE on transition from an active tracked winner.
        if (sessionActive != prevSessionActive) {
            if (!sessionActive) {
                rc::GazePayload center{};
                if (arbiter.Reset(center)) pendingCallbacks.push_back(center);
                for (auto& rt : runtimes) {
                    rt.parserState = {};
                    rt.sourceActive = false;
                    rt.lastGazeNs = 0;
                    rt.lastGazeFullValid = false;
                    rt.rateHz = 0.0f;
                    rt.ratePackets = 0;
                    rt.rateWindowStartNs = nowBefore;
                    if (rt.cfg.mode == OscTransportMode::Subscribe) {
                        rt.scheduler.ResetForSessionPause(nowBefore);
                        // P1-8: do NOT unsubscribe here — local socket stays bound on same localPort.
                        rt.needsUnsubscribe = false;
                    }
                }
                if (lastInactiveLogNs == 0 || (nowBefore - lastInactiveLogNs) >= 5'000'000'000LL) {
                    lastInactiveLogNs = nowBefore;
                    RC_LOGI("OSC eye receiver: session inactive; Subscribe polling and port rotation paused");
                }
            } else {
                rc::GazePayload ignored{};
                arbiter.Reset(ignored);
                for (auto& rt : runtimes) {
                    rt.parserState = {};
                    rt.sourceActive = false;
                    rt.lastGazeNs = 0;
                    rt.lastGazeFullValid = false;
                    rt.rateHz = 0.0f;
                    rt.ratePackets = 0;
                    rt.rateWindowStartNs = nowBefore;
                    if (rt.cfg.mode == OscTransportMode::Subscribe) {
                        rt.scheduler.ResetForSessionPause(nowBefore);  // nextSubscribeNs=0 -> immediate resume
                    }
                }
                RC_LOGI("OSC eye receiver: session active; resuming source subscriptions");
            }
            prevSessionActive = sessionActive;
        }

        // Per-source transport maintenance (bind retries, timeout, Subscribe rotation & subscribe).
        for (size_t i = 0; i < runtimes.size(); ++i) {
            auto& rt = runtimes[i];
            if (!rt.cfg.enabled) continue;

            bool boundThisIter = false;
            if (rt.sock == INVALID_SOCKET) {
                // Bind attempts/retries gated on sessionActive so !m_sessionActive causes ZERO rebinds.
                if (sessionActive && nowBefore >= rt.nextBindAttemptNs) {
                    SOCKET newSock = INVALID_SOCKET;
                    uint16_t newLocalPort = 0;
                    int err = 0;
                    bool ok = false;
                    if (rt.cfg.mode == OscTransportMode::Listen) {
                        ok = OpenListenFixedSocket(rt.cfg, newSock, newLocalPort, err, rt.bindAttempts);
                    } else {
                        ok = OpenSubscribeEphemeralSocket(newSock, newLocalPort, err, rt.bindAttempts);
                    }
                    if (ok) {
                        NoteBindSuccess(rt, newSock, newLocalPort, true);  // rebindCount only if previously bound
                        boundThisIter = true;
                        arbiter.ClearSourceGaze(i);
                        RC_LOGI("OSC eye receiver [%s]: bound %s local port %u (fixed target %u)",
                                rt.cfg.id.c_str(),
                                rt.cfg.mode == OscTransportMode::Listen ? "Listen fixed" : "Subscribe ephemeral",
                                unsigned(newLocalPort), unsigned(rt.cfg.port));
                    } else {
                        ScheduleBindRetry(rt, err, nowBefore);
                        if (rt.lastBindErrLogNs == 0 || (nowBefore - rt.lastBindErrLogNs) >= 10'000'000'000LL) {
                            rt.lastBindErrLogNs = nowBefore;
                            RC_LOGW("OSC eye receiver [%s]: bind failed (WSA %d); fixed port %u unchanged",
                                    rt.cfg.id.c_str(), err, unsigned(rt.cfg.port));
                        }
                    }
                }
            }

            const OscSourceTickActions actions =
                TickOscSourceTransport(rt.cfg.mode, sessionActive, rt.scheduler, nowBefore);

            if (actions.resetParserOnTimeout) {
                rt.parserState = {};
                rt.sourceActive = false;
                rt.lastGazeFullValid = false;
                rt.rateHz = 0.0f;
                arbiter.ClearSourceGaze(i);
                if (rt.lastTimeoutLogNs == 0 || (nowBefore - rt.lastTimeoutLogNs) >= 5'000'000'000LL) {
                    rt.lastTimeoutLogNs = nowBefore;
                    RC_LOGW("OSC eye receiver [%s]: inactive >%lld ms without gaze, backing off resubscribe",
                            rt.cfg.id.c_str(),
                            static_cast<long long>(OscSubscribeScheduler::kActiveTimeoutNs / 1'000'000LL));
                }
            }

            // Subscribe idle ephemeral port rotation (never for Listen, never while !sessionActive).
            if (actions.rotateSocket && rt.cfg.mode == OscTransportMode::Subscribe && sessionActive) {
                SOCKET newSock = INVALID_SOCKET;
                uint16_t newLocalPort = 0;
                int rebindErr = 0;
                if (!OpenSubscribeEphemeralSocket(newSock, newLocalPort, rebindErr, rt.bindAttempts)) {
                    rt.scheduler.waitingSinceNs = nowBefore;  // keep old socket, retry next idle window
                } else {
                    const uint16_t oldLocalPort = rt.localPort;
                    if (rt.needsUnsubscribe) SendUnsubscribePacket(rt);
                    closesocket(rt.sock);
                    rt.sock = newSock;
                    rt.localPort = newLocalPort;
                    ++rt.rebindCount;
                    rt.scheduler.OnSocketRebound(nowBefore);
                    rt.parserState = {};
                    rt.sourceActive = false;
                    arbiter.ClearSourceGaze(i);
                    RC_LOGI("OSC eye receiver [%s]: idle port rotation %u -> %u (rebind #%llu)",
                            rt.cfg.id.c_str(), unsigned(oldLocalPort), unsigned(newLocalPort),
                            static_cast<unsigned long long>(rt.rebindCount));
                }
            }

            const bool wantSubscribe =
                actions.sendSubscribe ||
                (boundThisIter && rt.cfg.mode == OscTransportMode::Subscribe &&
                 rt.scheduler.ShouldSubscribe(nowBefore));
            if (wantSubscribe && sessionActive && rt.cfg.mode == OscTransportMode::Subscribe) {
                SendSubscribePacket(rt, nowBefore);
            }
        }

        // Rebuild WSAPOLLFD array from current live sockets of enabled sources.
        pollFds.clear();
        pollIndex.clear();
        for (size_t i = 0; i < runtimes.size(); ++i) {
            if (!runtimes[i].cfg.enabled || runtimes[i].sock == INVALID_SOCKET) continue;
            WSAPOLLFD pfd{};
            pfd.fd = runtimes[i].sock;
            pfd.events = POLLRDNORM;
            pfd.revents = 0;
            pollFds.push_back(pfd);
            pollIndex.push_back(i);
        }

        int pollRc = 0;
        if (pollFds.empty()) {
            // Zero valid sockets (e.g. all Listen sockets hit WSAEADDRINUSE): never pass empty array/0 fds
            // to WSAPoll (WSAEINVAL busy spin). Short sleep; retry timers checked via rc::NowNs() each loop.
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        } else {
            pollRc = WSAPoll(pollFds.data(), static_cast<ULONG>(pollFds.size()), 50);
            if (pollRc == SOCKET_ERROR) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        }

        if (pollRc > 0) {
            for (size_t k = 0; k < pollFds.size(); ++k) {
                if (!(pollFds[k].revents & (POLLRDNORM | POLLERR | POLLHUP | POLLNVAL))) continue;
                const size_t idx = pollIndex[k];
                auto& rt = runtimes[idx];
                // Non-blocking socket: drain bursts without ever blocking worker thread.
                for (int drain = 0; drain < 32; ++drain) {
                    if (rt.sock == INVALID_SOCKET) break;
                    sockaddr_in fromAddr{};
                    int fromLen = sizeof(fromAddr);
                    const int n = recvfrom(rt.sock, reinterpret_cast<char*>(buf),
                                           static_cast<int>(sizeof(buf)), 0,
                                           reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
                    if (n == SOCKET_ERROR) {
                        const int err = WSAGetLastError();
                        if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT || err == WSAEINTR) break;
                        const int64_t errNow = rc::NowNs();
                        if (err == WSAEMSGSIZE) {
                            // Oversized UDP datagram (> 4096 bytes) is non-fatal: drop it and keep draining.
                            ++rt.unrecognizedPackets;
                            if (rt.lastRecvErrLogNs == 0 || (errNow - rt.lastRecvErrLogNs) >= 60'000'000'000LL) {
                                rt.lastRecvErrLogNs = errNow;
                                RC_LOGW("OSC eye receiver [%s]: dropping oversized UDP datagram (WSAEMSGSIZE)",
                                        rt.cfg.id.c_str());
                            }
                            continue;
                        }
                        if (err == WSAECONNRESET) {
                            if (rt.cfg.mode == OscTransportMode::Subscribe) {
                                rt.scheduler.OnConnReset(errNow);
                                rt.parserState = {};
                                rt.sourceActive = false;
                                rt.lastGazeFullValid = false;
                                rt.rateHz = 0.0f;
                                arbiter.ClearSourceGaze(idx);
                            }
                            // Listen: never rebind or touch scheduler on ICMP/socket errors.
                            if (rt.lastRecvErrLogNs == 0 || (errNow - rt.lastRecvErrLogNs) >= 60'000'000'000LL) {
                                rt.lastRecvErrLogNs = errNow;
                                RC_LOGW("OSC eye receiver [%s]: WSAECONNRESET on %s socket",
                                        rt.cfg.id.c_str(),
                                        rt.cfg.mode == OscTransportMode::Listen ? "Listen" : "Subscribe");
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            break;
                        }
                        if (errNow - rt.lastRecvErrLogNs >= 5'000'000'000LL) {
                            rt.lastRecvErrLogNs = errNow;
                            RC_LOGW("OSC eye receiver [%s]: recvfrom() failed (WSA %d); closing dead socket", rt.cfg.id.c_str(), err);
                        }
                        // OSC-1: close dead socket and schedule bind retry instead of spinning WSAPoll every 5 ms.
                        closesocket(rt.sock);
                        rt.sock = INVALID_SOCKET;
                        rt.bound = false;
                        rt.localPort = 0;
                        rt.sourceActive = false;
                        rt.lastGazeFullValid = false;
                        rt.rateHz = 0.0f;
                        arbiter.ClearSourceGaze(idx);
                        ScheduleBindRetry(rt, err, errNow);
                        break;
                    }
                    if (n <= 0) break;

                    const int64_t nowNs = rc::NowNs();
                    if (!sessionActive) {
                        // Drain socket while session inactive without parsing (keeps parser clean,
                        // emits zero callbacks, changes zero timers/ports).
                        continue;
                    }
                    if (fromLen < int(sizeof(sockaddr_in)) || fromAddr.sin_family != AF_INET) continue;
                    const uint32_t fromIp = ntohl(fromAddr.sin_addr.s_addr);
                    if (!IsLoopbackIpv4(fromIp) && localIps.find(fromIp) == localIps.end()) {
                        if (nowNs - lastLocalIpRefreshNs >= 30'000'000'000LL) {
                            localIps = CollectLocalIpv4Addresses();
                            lastLocalIpRefreshNs = nowNs;
                        }
                        if (localIps.find(fromIp) == localIps.end()) {
                            if (nowNs - rt.lastForeignLogNs >= 5'000'000'000LL) {
                                rt.lastForeignLogNs = nowNs;
                                RC_LOGW("OSC eye receiver [%s]: ignoring non-local OSC packet", rt.cfg.id.c_str());
                            }
                            continue;
                        }
                    }

                    rt.lastPacketNs = nowNs;
                    rc::GazePayload gaze{};
                    std::string lastAddr;
                    float normX = 0.0f, normY = 0.0f;
                    bool updatedGaze = false;
                    const Calibration cal = ReadCalibration();
                    const bool ok = ParsePacket(buf, size_t(n), cal.invertX, cal.invertY,
                                                rt.parserState, gaze, lastAddr, normX, normY, updatedGaze,
                                                cal.offsetX, cal.offsetY, cal.gainX, cal.gainY);
                    const bool isValidGaze = ok && updatedGaze;
                    if (ok) {
                        if (!lastAddr.empty()) rt.lastAddress = lastAddr;
                        if (isValidGaze) {
                            const bool fullValid = rt.parserState.lastGazeFullValid;
                            if (rt.cfg.mode == OscTransportMode::Subscribe) {
                                rt.scheduler.OnPacketReceived(nowNs, fullValid);
                            }
                            const bool becameActive = !rt.sourceActive;
                            rt.sourceActive = true;
                            rt.lastGazeNs = nowNs;
                            rt.lastGazeFullValid = fullValid;
                            rt.lastNormX = normX;
                            rt.lastNormY = normY;
                            ++rt.ratePackets;
                            arbiter.OnGaze(idx, gaze, nowNs, fullValid);
                            if (becameActive &&
                                (rt.lastActiveLogNs == 0 || (nowNs - rt.lastActiveLogNs) >= 5'000'000'000LL)) {
                                rt.lastActiveLogNs = nowNs;
                                RC_LOGI("OSC eye receiver [%s]: active gaze from '%s' (local port %u)",
                                        rt.cfg.id.c_str(), SanitizeForLog(lastAddr).c_str(), unsigned(rt.localPort));
                            }
                        } else if (rt.cfg.mode == OscTransportMode::Subscribe) {
                            // OSC-1: repeated identical gaze or non-gaze packets never keep a frozen tracker active.
                            rt.scheduler.OnEmptyPacketReceived(nowNs);
                        }
                    } else {
                        ++rt.unrecognizedPackets;
                        if (!lastAddr.empty()) rt.lastAddress = lastAddr;
                    }
                }
            }
        }

        // Re-read sessionActive after blocking poll so SetSessionActive(false) takes effect on the
        // very same iteration (no tracked callbacks or status.active published after pause).
        sessionActive = m_sessionActive.load(std::memory_order_acquire);
        const int64_t nowAfter = rc::NowNs();
        for (size_t i = 0; i < runtimes.size(); ++i) {
            auto& rt = runtimes[i];
            if (!rt.cfg.enabled) continue;
            if (nowAfter - rt.rateWindowStartNs >= 1'000'000'000LL) {
                const double sec = double(nowAfter - rt.rateWindowStartNs) / 1e9;
                rt.rateHz = (sec > 0.0 && rt.sourceActive) ? float(double(rt.ratePackets) / sec) : 0.0f;
                rt.ratePackets = 0;
                rt.rateWindowStartNs = nowAfter;
            }
            // Per-source parser timeout reset — isolates stale blink-hold per source. A ptFlags==7
            // full-confidence sample gets the longer kFullValidTimeoutNs grace; everything else the
            // base kActiveTimeoutNs.
            const int64_t sourceTimeout = rt.lastGazeFullValid
                ? OscSubscribeScheduler::kFullValidTimeoutNs
                : OscSubscribeScheduler::kActiveTimeoutNs;
            if (rt.sourceActive && (nowAfter - rt.lastGazeNs) > sourceTimeout) {
                rt.parserState = {};
                rt.sourceActive = false;
                rt.lastGazeFullValid = false;
                rt.rateHz = 0.0f;
            }
        }

        // Pure arbiter drives callback/selected decisions (production path, not just tests).
        rc::GazePayload arbOut{};
        if (sessionActive && arbiter.Poll(nowAfter, arbOut)) {
            pendingCallbacks.push_back(arbOut);
        }

        // Publish diagnostics under m_statusMutex in a short scope, then release BEFORE callbacks.
        publishStatus(false);

        for (const auto& g : pendingCallbacks) {
            // OSC-1 (r32): a "tracked" gaze is one carrying at least one valid eye flag; the
            // all-zero payload is the center-untracked fallback (GazePayload has no separate
            // tracked field). Only a real gaze is dropped once the session is no longer
            // active - the untracked center transition is still allowed through.
            const bool trackedGaze = g.flags != 0;
            if (trackedGaze && !m_sessionActive.load(std::memory_order_acquire)) continue;
            GazeCallback cb;
            {
                std::lock_guard cbLock(m_cbMutex);
                cb = m_callback;  // copy under lock; never hold m_cbMutex while invoking callback
            }
            if (cb) cb(g);
        }
    }

    // Sole owning thread closes all sockets on exit (no cross-thread closesocket during WSAPoll).
    for (auto& rt : runtimes) {
        if (rt.sock != INVALID_SOCKET) {
            // Unsubscribe cleanly on normal stop ONLY if session is still active and subscribed;
            // NEVER during SetSessionActive(false) window, and NEVER for Listen sources.
            if (rt.cfg.mode == OscTransportMode::Subscribe && rt.needsUnsubscribe &&
                m_sessionActive.load(std::memory_order_acquire)) {
                SendUnsubscribePacket(rt);
            }
            closesocket(rt.sock);
            rt.sock = INVALID_SOCKET;
            rt.bound = false;
            rt.localPort = 0;
        }
    }
    sessionActive = m_sessionActive.load(std::memory_order_acquire);
    publishStatus(true);
    RC_LOGI("OSC eye receiver stopped");
}

}  // namespace rcs
