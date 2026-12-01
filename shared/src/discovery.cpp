#include "rc/discovery.h"

#include <cstring>
#include <utility>

#include "nlohmann/json.hpp"

namespace rc {

using nlohmann::json;

static std::vector<uint8_t> Build(DiscoveryType type, const std::string& body) {
    DiscoveryHeader h{kDiscoveryMagic, kProtocolVersion, uint8_t(type), 0};
    std::vector<uint8_t> out(sizeof(h) + body.size());
    std::memcpy(out.data(), &h, sizeof(h));
    std::memcpy(out.data() + sizeof(h), body.data(), body.size());
    return out;
}

std::vector<uint8_t> BuildProbe(const DiscoveryProbe& probe) {
    json j{{"deviceId", probe.deviceId}, {"deviceName", probe.deviceName}, {"nonce", probe.nonce}};
    return Build(DiscoveryType::Probe, j.dump());
}

std::vector<uint8_t> BuildAnnounce(const DiscoveryAnnounce& a) {
    json j{{"serverId", a.serverId},   {"name", a.name},
           {"version", a.version},     {"os", a.os},
           {"gpu", a.gpu},             {"port", a.streamPort},
           {"accountLinked", a.accountLinked},  // ROUND20 T1 (B1): the account name no longer leaves the PC
           {"busy", a.busy},           {"nonce", a.nonce}};
    return Build(DiscoveryType::Announce, j.dump());
}

// Truncates a LAN discovery string field to <= maxLen bytes on a valid UTF-8 codepoint boundary.
// Prevents unauthenticated broadcast datagrams from injecting oversized strings or invalid UTF-8
// byte sequences that would cause nlohmann::json::dump() to throw type_error.316.
// Called by ParseProbe() and ParseAnnounce() in discovery.cpp.
static void ClampDiscoveryField(std::string& s, size_t maxLen) {
    if (s.size() <= maxLen) return;
    size_t len = maxLen;
    size_t pos = len;
    while (pos > 0 && (static_cast<unsigned char>(s[pos - 1]) & 0xC0) == 0x80) {
        --pos;
    }
    if (pos == 0) {
        len = 0;
    } else {
        const unsigned char lead = static_cast<unsigned char>(s[pos - 1]);
        size_t seqLen = 0;
        if ((lead & 0x80) == 0x00) seqLen = 1;
        else if ((lead & 0xE0) == 0xC0) seqLen = 2;
        else if ((lead & 0xF0) == 0xE0) seqLen = 3;
        else if ((lead & 0xF8) == 0xF0) seqLen = 4;
        if (seqLen == 0 || (pos - 1) + seqLen > len) {
            len = pos - 1;
        } else {
            len = (pos - 1) + seqLen;
        }
    }
    s.resize(len);
}

uint8_t ParseDiscoveryType(const uint8_t* data, size_t size) {
    if (!data || size < sizeof(DiscoveryHeader)) return 0;
    DiscoveryHeader h;
    std::memcpy(&h, data, sizeof(h));
    if (h.magic != kDiscoveryMagic || h.protocolVersion != kProtocolVersion) return 0;
    return h.type;
}

static bool Body(const uint8_t* data, size_t size, json& out) {
    if (!data || size < sizeof(DiscoveryHeader)) return false;
    try {
        out = json::parse(reinterpret_cast<const char*>(data) + sizeof(DiscoveryHeader),
                          reinterpret_cast<const char*>(data) + size);
        return out.is_object();
    } catch (...) {
        return false;
    }
}

bool ParseProbe(const uint8_t* data, size_t size, DiscoveryProbe& out) {
    if (ParseDiscoveryType(data, size) != uint8_t(DiscoveryType::Probe)) return false;
    json j;
    if (!Body(data, size, j)) return false;
    // A51: json::value() throws on a type mismatch, and this runs on a datagram anyone on
    // the LAN can send - {"deviceId":123} used to reach std::terminate and kill the process.
    // Parse into a local so a rejected packet also cannot leave half of `out` overwritten.
    DiscoveryProbe parsed;
    try {
        parsed.deviceId = j.value("deviceId", std::string{});
        parsed.deviceName = j.value("deviceName", std::string{});
        parsed.nonce = j.value("nonce", uint32_t{0});
    } catch (...) {
        return false;
    }
    ClampDiscoveryField(parsed.deviceId, 128);
    ClampDiscoveryField(parsed.deviceName, 128);
    out = std::move(parsed);
    return true;
}

bool ParseAnnounce(const uint8_t* data, size_t size, DiscoveryAnnounce& out) {
    if (ParseDiscoveryType(data, size) != uint8_t(DiscoveryType::Announce)) return false;
    json j;
    if (!Body(data, size, j)) return false;
    DiscoveryAnnounce parsed;
    try {
        parsed.serverId = j.value("serverId", std::string{});
        parsed.name = j.value("name", std::string{});
        parsed.version = j.value("version", std::string{});
        parsed.os = j.value("os", std::string{});
        parsed.gpu = j.value("gpu", std::string{});
        // Read the port as int: asking for uint16_t made an out-of-range value throw, and a
        // rejected announce just meant "PC not found" instead of "PC found with a bad port".
        const int port = j.value("port", int(kStreamPort));
        if (port <= 0 || port > 65535) return false;
        parsed.streamPort = uint16_t(port);
        parsed.accountLinked = j.value("accountLinked", false);
        parsed.accountName = j.value("accountName", std::string{});
        parsed.busy = j.value("busy", false);
        parsed.nonce = j.value("nonce", uint32_t{0});
    } catch (...) {
        return false;
    }
    if (parsed.serverId.empty() || parsed.serverId.size() > 128) return false;
    for (unsigned char c : parsed.serverId) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    ClampDiscoveryField(parsed.name, 128);
    ClampDiscoveryField(parsed.version, 64);
    ClampDiscoveryField(parsed.os, 128);
    ClampDiscoveryField(parsed.gpu, 256);
    ClampDiscoveryField(parsed.accountName, 128);
    out = std::move(parsed);
    return true;
}

}  // namespace rc
