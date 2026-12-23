#include "vr/osc_eye_receiver.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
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
#include <vector>

#include "rc/platform.h"
#include "rc/socket.h"

#pragma comment(lib, "iphlpapi.lib")

namespace rcs {

namespace {

constexpr int kMaxBundleDepth = 4;
constexpr int kMaxBundleElements = 128;
constexpr size_t kMaxAddressLogLen = 256;
constexpr ULONG kMaxAdapterBufBytes = 16u * 1024u * 1024u;
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
constexpr float kBlinkHoldThreshold = 0.85f;
constexpr int64_t kActiveTimeoutNs = OscSubscribeScheduler::kActiveTimeoutNs;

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
        if (g.flags == 0) return true;  // tracker alive, no valid eye sample yet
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

}  // namespace

OscEyeReceiver::~OscEyeReceiver() { Stop(); }

void OscEyeReceiver::SetCallback(GazeCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_callback = std::move(cb);
}

void OscEyeReceiver::Configure(bool enabled, uint16_t port, bool invertX, bool invertY,
                               float offsetX, float offsetY, float gainX, float gainY) {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    m_invertX.store(invertX, std::memory_order_relaxed);
    m_invertY.store(invertY, std::memory_order_relaxed);
    m_offsetX.store(SanitizeOffset(offsetX), std::memory_order_relaxed);
    m_offsetY.store(SanitizeOffset(offsetY), std::memory_order_relaxed);
    m_gainX.store(SanitizeGain(gainX), std::memory_order_relaxed);
    m_gainY.store(SanitizeGain(gainY), std::memory_order_relaxed);
    if (enabled == m_enabled && (!enabled || (port == m_port && m_workerAlive.load(std::memory_order_acquire)))) return;

    StopLocked();
    m_enabled = enabled;
    m_port = port;
    {
        std::lock_guard lock(m_statusMutex);
        m_status = {};
        m_status.enabled = enabled;
        m_status.port = port;
        m_lastValidNs = 0;
        m_lastPacketNs = 0;
    }
    if (!enabled) return;

    m_running.store(true, std::memory_order_release);
    m_workerAlive.store(true, std::memory_order_release);
    try {
        m_thread = std::thread([this, port] { WorkerLoop(port); });
    } catch (...) {
        m_workerAlive.store(false, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        m_enabled = false;
        std::lock_guard lock(m_statusMutex);
        m_status.enabled = false;
        m_status.listening = false;
        RC_LOGW("OSC eye receiver: failed to start worker thread");
    }
}

void OscEyeReceiver::Stop() {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    StopLocked();
}

void OscEyeReceiver::StopLocked() {
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable()) m_thread.join();
    m_enabled = false;
    std::lock_guard lock(m_statusMutex);
    m_status.enabled = false;
    m_status.listening = false;
    m_status.active = false;
    m_status.rateHz = 0.0f;
}

OscEyeStatus OscEyeReceiver::Status() const {
    std::lock_guard lock(m_statusMutex);
    OscEyeStatus s = m_status;
    const int64_t lastSeenNs = std::max(m_lastValidNs, m_lastPacketNs);
    if (s.active && (rc::NowNs() - lastSeenNs) > kActiveTimeoutNs) {
        s.active = false;
        s.rateHz = 0.0f;
    }
    return s;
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

void OscEyeReceiver::WorkerLoop(uint16_t port) {
    struct AliveGuard {
        std::atomic<bool>& flag;
        ~AliveGuard() { flag.store(false, std::memory_order_release); }
    } aliveGuard{m_workerAlive};

    rc::NetInit();
    auto openAndBind = [](SOCKET& outSock, uint16_t& outLocalPort, int& outErr) -> bool {
        outSock = INVALID_SOCKET;
        outLocalPort = 0;
        outErr = 0;
        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            outErr = WSAGetLastError();
            return false;
        }
        DWORD timeoutMs = 50;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        // Bind an ephemeral UDP port on all interfaces so replies arrive whether the tracker
        // sends from 127.0.0.1 or a local adapter address while subscribing to 127.0.0.1:port.
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = 0;
        if (bind(sock, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
            outErr = WSAGetLastError();
            closesocket(sock);
            return false;
        }
        sockaddr_in bound{};
        int boundLen = sizeof(bound);
        if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0 &&
            boundLen >= int(sizeof(sockaddr_in))) {
            outLocalPort = ntohs(bound.sin_port);
        }
        outSock = sock;
        return true;
    };

    SOCKET s = INVALID_SOCKET;
    uint16_t localPort = 0;
    int bindErr = 0;
    if (!openAndBind(s, localPort, bindErr)) {
        RC_LOGW("OSC eye receiver: socket()/bind() failed (WSA %d)", bindErr);
        std::lock_guard lock(m_statusMutex);
        m_status.listening = false;
        m_status.bindError = bindErr;
        return;
    }

    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    target.sin_port = htons(port);

    {
        std::lock_guard lock(m_statusMutex);
        m_status.listening = true;
        m_status.bindError = 0;
    }
    RC_LOGI("OSC eye receiver bound ephemeral port %u, subscribing to PaperTracker at 127.0.0.1:%u",
            unsigned(localPort), unsigned(port));

    OscEyeParserState parserState;
    OscSubscribeScheduler scheduler;
    uint8_t buf[4096];
    int64_t rateWindowStartNs = rc::NowNs();
    int64_t lastUnrecognizedLogNs = 0;
    int64_t lastForeignDropLogNs = 0;
    int64_t lastRecvErrorLogNs = 0;
    int64_t lastSendErrorLogNs = 0;
    int64_t lastConnResetLogNs = 0;
    int64_t lastRebindLogNs = 0;
    int64_t lastStatsLogNs = rateWindowStartNs;
    int64_t lastStateTransitionLogNs = 0;
    uint64_t subscribeSentCount = 0;
    uint64_t subscribeFailCount = 0;
    uint64_t connResetCount = 0;
    uint64_t foreignDropCount = 0;
    uint64_t rebindCount = 0;
    std::unordered_set<uint32_t> localIps = CollectLocalIpv4Addresses();
    int64_t lastLocalIpRefreshNs = rateWindowStartNs;
    uint32_t ratePackets = 0;
    float currentRateHz = 0.0f;
    std::string lastAddr;
    lastAddr.reserve(64);

    while (m_running.load(std::memory_order_acquire)) {
        const int64_t nowBefore = rc::NowNs();
        if (scheduler.OnTimeoutCheck(nowBefore)) {
            parserState = {};
            {
                std::lock_guard lock(m_statusMutex);
                m_status.active = false;
                m_status.rateHz = 0.0f;
            }
            if (lastStateTransitionLogNs == 0 || (nowBefore - lastStateTransitionLogNs) >= 5'000'000'000LL) {
                lastStateTransitionLogNs = nowBefore;
                RC_LOGW("OSC eye receiver inactive: no packets for >%lld ms, resubscribing to 127.0.0.1:%u",
                        static_cast<long long>(OscSubscribeScheduler::kActiveTimeoutNs / 1'000'000LL), unsigned(port));
            }
        }

        if (port != 0 && scheduler.ShouldRebindSocket(nowBefore)) {
            SOCKET newSock = INVALID_SOCKET;
            uint16_t newLocalPort = 0;
            int rebindErr = 0;
            if (!openAndBind(newSock, newLocalPort, rebindErr)) {
                scheduler.waitingSinceNs = nowBefore;  // keep existing socket alive, retry next cycle
                if ((nowBefore - lastRebindLogNs) >= 60'000'000'000LL) {
                    lastRebindLogNs = nowBefore;
                    RC_LOGW("OSC eye receiver: socket rebind failed (WSA %d), keeping port %u",
                            rebindErr, unsigned(localPort));
                }
            } else {
                sendto(s, reinterpret_cast<const char*>(kUnsubscribeMsg), sizeof(kUnsubscribeMsg), 0,
                       reinterpret_cast<const sockaddr*>(&target), sizeof(target));
                closesocket(s);
                s = newSock;
                localPort = newLocalPort;
                ++rebindCount;
                scheduler.OnSocketRebound(nowBefore);
                parserState = {};
                if (rebindCount == 1 || (nowBefore - lastRebindLogNs) >= 60'000'000'000LL) {
                    lastRebindLogNs = nowBefore;
                    RC_LOGI("OSC eye receiver: waiting on 127.0.0.1:%u, rotated ephemeral port to %u (rebind #%llu)",
                            unsigned(port), unsigned(localPort), static_cast<unsigned long long>(rebindCount));
                }
            }
        }

        if (port != 0 && scheduler.ShouldSubscribe(nowBefore)) {
            const int sent = sendto(s, reinterpret_cast<const char*>(kSubscribeMsg), sizeof(kSubscribeMsg), 0,
                                    reinterpret_cast<const sockaddr*>(&target), sizeof(target));
            scheduler.OnSubscribeSent(nowBefore);
            if (sent == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                ++subscribeFailCount;
                if (subscribeFailCount == 1 || (nowBefore - lastSendErrorLogNs) >= 5'000'000'000LL) {
                    lastSendErrorLogNs = nowBefore;
                    RC_LOGW("OSC eye receiver: subscribe sendto(127.0.0.1:%u) from port %u failed (WSA %d, total=%llu)",
                            unsigned(port), unsigned(localPort), err,
                            static_cast<unsigned long long>(subscribeFailCount));
                }
            } else {
                ++subscribeSentCount;
            }
        }

        sockaddr_in fromAddr{};
        int fromLen = sizeof(fromAddr);
        const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
        const int64_t nowNs = rc::NowNs();
        if (nowNs - rateWindowStartNs >= 1'000'000'000LL) {
            const double sec = double(nowNs - rateWindowStartNs) / 1e9;
            currentRateHz = sec > 0.0 ? float(double(ratePackets) / sec) : 0.0f;
            ratePackets = 0;
            rateWindowStartNs = nowNs;
            uint64_t unrecSnapshot = 0;
            std::string addrSnapshot;
            {
                std::lock_guard lock(m_statusMutex);
                m_status.rateHz = scheduler.active ? currentRateHz : 0.0f;
                unrecSnapshot = m_status.unrecognizedPackets;
                addrSnapshot = m_status.lastAddress;
            }
            if (scheduler.active && (nowNs - lastStatsLogNs) >= 60'000'000'000LL) {
                lastStatsLogNs = nowNs;
                const std::string safeAddr = SanitizeForLog(addrSnapshot);
                RC_LOGI("OSC eye receiver stats: %.1f Hz, addr='%s', unrecognized=%llu, foreignDrops=%llu",
                        currentRateHz, safeAddr.c_str(), static_cast<unsigned long long>(unrecSnapshot),
                        static_cast<unsigned long long>(foreignDropCount));
            }
        }
        if (n == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) continue;
            if (err == WSAECONNRESET) {
                ++connResetCount;
                const bool wasActive = scheduler.OnConnReset(nowNs);
                parserState = {};
                {
                    std::lock_guard lock(m_statusMutex);
                    m_status.active = false;
                    m_status.rateHz = 0.0f;
                }
                // Peer port is closed (ICMP unreachable); ephemeral port rotation cannot help here.
                scheduler.waitingSinceNs = nowNs;
                if (wasActive || connResetCount == 1) {
                    lastConnResetLogNs = nowNs;
                    RC_LOGW("OSC eye receiver: 127.0.0.1:%u returned WSAECONNRESET (%s, count=%llu)",
                            unsigned(port),
                            wasActive ? "active stream interrupted, resubscribing" : "waiting for PaperTracker",
                            static_cast<unsigned long long>(connResetCount));
                } else if ((nowNs - lastConnResetLogNs) >= 60'000'000'000LL) {
                    lastConnResetLogNs = nowNs;
                    RC_LOGI("OSC eye receiver: still waiting for PaperTracker on 127.0.0.1:%u (WSAECONNRESET count=%llu)",
                            unsigned(port), static_cast<unsigned long long>(connResetCount));
                }
                continue;
            }
            if (nowNs - lastRecvErrorLogNs >= 5'000'000'000LL) {
                lastRecvErrorLogNs = nowNs;
                RC_LOGW("OSC eye receiver: recvfrom() failed (%d)", err);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (n <= 0) continue;
        if (fromLen < int(sizeof(sockaddr_in)) || fromAddr.sin_family != AF_INET) continue;
        const uint32_t fromIp = ntohl(fromAddr.sin_addr.s_addr);
        if (!IsLoopbackIpv4(fromIp) && localIps.find(fromIp) == localIps.end()) {
            if (nowNs - lastLocalIpRefreshNs >= 30'000'000'000LL) {
                localIps = CollectLocalIpv4Addresses();
                lastLocalIpRefreshNs = nowNs;
            }
            if (localIps.find(fromIp) == localIps.end()) {
                ++foreignDropCount;
                if (nowNs - lastForeignDropLogNs >= 5'000'000'000LL) {
                    lastForeignDropLogNs = nowNs;
                    char ipBuf[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &fromAddr.sin_addr, ipBuf, sizeof(ipBuf));
                    RC_LOGW("OSC eye receiver: ignoring non-local packet from %s:%u (total=%llu)",
                            ipBuf[0] ? ipBuf : "?", unsigned(ntohs(fromAddr.sin_port)),
                            static_cast<unsigned long long>(foreignDropCount));
                }
                continue;
            }
        }

        rc::GazePayload gaze{};
        lastAddr.clear();
        float normX = 0.0f, normY = 0.0f;
        bool updatedGaze = false;
        const bool ok = ParsePacket(buf, size_t(n),
                                    m_invertX.load(std::memory_order_relaxed),
                                    m_invertY.load(std::memory_order_relaxed),
                                    parserState, gaze, lastAddr, normX, normY, updatedGaze,
                                    m_offsetX.load(std::memory_order_relaxed),
                                    m_offsetY.load(std::memory_order_relaxed),
                                    m_gainX.load(std::memory_order_relaxed),
                                    m_gainY.load(std::memory_order_relaxed));
        if (ok) {
            if (scheduler.OnPacketReceived(nowNs)) {
                lastStatsLogNs = nowNs;
                if (lastStateTransitionLogNs == 0 || (nowNs - lastStateTransitionLogNs) >= 5'000'000'000LL) {
                    lastStateTransitionLogNs = nowNs;
                    char ipBuf[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &fromAddr.sin_addr, ipBuf, sizeof(ipBuf));
                    const std::string safeAddr = SanitizeForLog(lastAddr);
                    RC_LOGI("OSC eye receiver active: receiving '%s' from %s:%u (local port %u, subscribes=%llu)",
                            safeAddr.c_str(), ipBuf[0] ? ipBuf : "?", unsigned(ntohs(fromAddr.sin_port)),
                            unsigned(localPort), static_cast<unsigned long long>(subscribeSentCount));
                }
            }
        }
        if (ok && updatedGaze) {
            ++ratePackets;
            GazeCallback cb;
            {
                std::lock_guard lock(m_cbMutex);
                cb = m_callback;
            }
            if (cb) cb(gaze);
            std::lock_guard lock(m_statusMutex);
            m_status.active = true;
            m_status.lastNormX = normX;
            m_status.lastNormY = normY;
            if (!lastAddr.empty() && m_status.lastAddress != lastAddr) m_status.lastAddress = lastAddr;
            m_lastValidNs = nowNs;
            m_lastPacketNs = nowNs;
        } else if (ok && parserState.isRepeatedGaze && parserState.hasValidGaze) {
            // Valid repeated PaperTracker gaze sequence (stationary fixation):
            // safely invoke callback OUTSIDE status lock and keep heartbeat alive
            ++ratePackets;
            GazeCallback cb;
            {
                std::lock_guard cbLock(m_cbMutex);
                cb = m_callback;
            }
            if (cb) cb(parserState.lastValidGaze);
            std::lock_guard lock(m_statusMutex);
            m_status.active = true;
            if (!lastAddr.empty() && m_status.lastAddress != lastAddr) m_status.lastAddress = lastAddr;
            m_lastValidNs = nowNs;
            m_lastPacketNs = nowNs;
        } else if (ok) {
            // Other valid OSC packets (e.g. eye openness, avatar parameters, or ptFlags == 0):
            // record active and address, refreshing packet heartbeat without overriding gaze timestamp.
            std::lock_guard lock(m_statusMutex);
            m_status.active = true;
            if (!lastAddr.empty() && m_status.lastAddress != lastAddr) m_status.lastAddress = lastAddr;
            m_lastPacketNs = nowNs;
        } else if (!ok) {
            uint64_t totalUnrec = 0;
            {
                std::lock_guard lock(m_statusMutex);
                ++m_status.unrecognizedPackets;
                totalUnrec = m_status.unrecognizedPackets;
                if (!lastAddr.empty()) m_status.lastAddress = lastAddr;
            }
            if (nowNs - lastUnrecognizedLogNs >= 5'000'000'000LL) {
                lastUnrecognizedLogNs = nowNs;
                const std::string safeAddr = SanitizeForLog(lastAddr);
                RC_LOGW("OSC eye receiver: unrecognized packet (len=%d, addr='%s', total=%llu)", n,
                        safeAddr.c_str(), static_cast<unsigned long long>(totalUnrec));
            }
        }
    }

    // Unsubscribe cleanly from the sole owning thread right before closing the socket:
    // guarantees unsubscribe always follows the last subscribe and prevents WSAENOTSOCK.
    if (s != INVALID_SOCKET) {
        if (port != 0) {
            sendto(s, reinterpret_cast<const char*>(kUnsubscribeMsg), sizeof(kUnsubscribeMsg), 0,
                   reinterpret_cast<const sockaddr*>(&target), sizeof(target));
        }
        closesocket(s);
    }
    RC_LOGI("OSC eye receiver stopped");
}

}  // namespace rcs

