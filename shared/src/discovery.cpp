#include "rc/discovery.h"

#include <algorithm>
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
    return Build(DiscoveryType::Probe, j.dump(-1, ' ', false, json::error_handler_t::replace));
}

std::vector<uint8_t> BuildAnnounce(const DiscoveryAnnounce& a) {
    json j{{"serverId", a.serverId},   {"name", a.name},
           {"version", a.version},     {"os", a.os},
           {"gpu", a.gpu},             {"port", a.streamPort},
           {"accountLinked", a.accountLinked},  // ROUND20 T1 (B1): the account name no longer leaves the PC
           {"busy", a.busy},           {"nonce", a.nonce}};
    // replace, not strict: a hostname/GPU name with stray non-UTF-8 bytes must not make dump()
    // throw and take the whole process down.
    return Build(DiscoveryType::Announce, j.dump(-1, ' ', false, json::error_handler_t::replace));
}

// Truncates a LAN discovery string field to <= maxLen bytes on a valid UTF-8 codepoint boundary.
// Prevents unauthenticated broadcast datagrams from injecting oversized strings or invalid UTF-8
// byte sequences that would cause nlohmann::json::dump() to throw type_error.316.
// Called by ParseProbe() and ParseAnnounce() in discovery.cpp.
static void ClampDiscoveryField(std::string& s, size_t maxLen) {
    // Display fields go to the log and the UI: drop ASCII control characters (newlines, ESC,
    // NUL) so a LAN packet cannot forge log lines or inject terminal escapes.
    s.erase(std::remove_if(s.begin(), s.end(),
                           [](unsigned char c) { return c < 0x20 || c == 0x7F; }),
            s.end());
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
    const size_t len = size - sizeof(DiscoveryHeader);
    const char* p = reinterpret_cast<const char*>(data) + sizeof(DiscoveryHeader);
    // Discovery bodies are flat objects. Bound the size and check the nesting depth before
    // handing a LAN datagram to nlohmann::json::parse(): its recursive descent lets a single
    // packet full of '[' overflow the stack on any unauthenticated host.
    static constexpr size_t kMaxBody = 4096;
    if (len > kMaxBody) return false;
    int depth = 0;
    bool inStr = false, esc = false;
    for (size_t i = 0; i < len; ++i) {
        const char c = p[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') inStr = true;
        else if (c == '{' || c == '[') {
            if (++depth > 2) return false;
        } else if (c == '}' || c == ']') {
            if (--depth < 0) return false;
        }
    }
    try {
        out = json::parse(p, p + len);
        return out.is_object();
    } catch (...) {
        return false;
    }
}

// Reads an optional unsigned integer member with strict type and range checks. Returns false
// when the member exists but is not an integer or is out of range (json::value() would
// silently wrap a 64-bit integer or truncate a double instead).
static bool JsonUintField(const json& j, const char* key, uint64_t minValue, uint64_t maxValue,
                          uint64_t fallback, uint64_t& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        out = fallback;
        return true;
    }
    if (!it->is_number_integer()) return false;  // rejects strings, booleans, null, floats
    if (it->is_number_unsigned()) {
        const uint64_t v = it->get<uint64_t>();
        if (v < minValue || v > maxValue) return false;
        out = v;
        return true;
    }
    const int64_t v = it->get<int64_t>();
    if (v < 0 || uint64_t(v) < minValue || uint64_t(v) > maxValue) return false;
    out = uint64_t(v);
    return true;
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
    } catch (...) {
        return false;
    }
    uint64_t number = 0;
    if (!JsonUintField(j, "nonce", 0, 0xFFFFFFFFull, 0, number)) return false;
    parsed.nonce = uint32_t(number);
    if (parsed.deviceId.empty() || parsed.deviceId.size() > 128) return false;
    for (unsigned char c : parsed.deviceId) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    ClampDiscoveryField(parsed.deviceName, 128);
    out = std::move(parsed);
    return true;
}

bool ParseAnnounce(const uint8_t* data, size_t size, DiscoveryAnnounce& out) {
    if (ParseDiscoveryType(data, size) != uint8_t(DiscoveryType::Announce)) return false;
    json j;
    if (!Body(data, size, j)) return false;
    DiscoveryAnnounce parsed;
    uint64_t number = 0;
    try {
        parsed.serverId = j.value("serverId", std::string{});
        parsed.name = j.value("name", std::string{});
        parsed.version = j.value("version", std::string{});
        parsed.os = j.value("os", std::string{});
        parsed.gpu = j.value("gpu", std::string{});
        // Read the port as an integer in range: an out-of-range value must reject the
        // announce rather than wrap into a valid-looking port.
        if (!JsonUintField(j, "port", 1, 65535, kStreamPort, number)) return false;
        parsed.streamPort = uint16_t(number);
        parsed.accountLinked = j.value("accountLinked", false);
        parsed.accountName = j.value("accountName", std::string{});
        parsed.busy = j.value("busy", false);
        if (!JsonUintField(j, "nonce", 0, 0xFFFFFFFFull, 0, number)) return false;
        parsed.nonce = uint32_t(number);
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
