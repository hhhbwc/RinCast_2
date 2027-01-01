// Asks the home router to forward a public UDP port to the stream port, so a
// headset on another network can reach this PC directly even when hole
// punching alone fails. Tries PCP (RFC 6887), NAT-PMP (RFC 6886) and UPnP IGD,
// renews the mapping before it expires and removes it on Stop().
//
// The mapping is only offered as a candidate when the router's external
// address is really public (not itself behind a carrier NAT).
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rc/socket.h"

namespace rcs {

// Extracts and trims the HTTP(S) LOCATION header URL from an SSDP discovery response.
// Prevents LF-only packets from swallowing subsequent header lines and rejects non-HTTP schemes.
// Called by PortMapper::MapUpnp() in port_mapper.cpp and unit-tested by rincast-streamer-tests.
inline std::string ExtractSsdpLocation(const std::string& reply) {
    std::string low = reply;
    for (char& c : low) c = char(tolower(static_cast<unsigned char>(c)));
    size_t at = low.find("\nlocation:");
    size_t b = 0;
    if (at != std::string::npos) {
        b = at + 10;
    } else if (low.rfind("location:", 0) == 0) {
        b = 9;
    } else {
        return {};
    }
    const size_t e = reply.find_first_of("\r\n", b);
    std::string loc = e == std::string::npos ? reply.substr(b) : reply.substr(b, e - b);
    while (!loc.empty() && (loc.front() == ' ' || loc.front() == '\t')) loc.erase(loc.begin());
    while (!loc.empty() && (loc.back() == ' ' || loc.back() == '\t')) loc.pop_back();
    std::string locLow = loc;
    for (char& c : locLow) c = char(tolower(static_cast<unsigned char>(c)));
    if (locLow.rfind("http" "://", 0) != 0 && locLow.rfind("https" "://", 0) != 0) return {};
    return loc;
}

inline std::string NormalizeUpnpPath(const std::string& path) {
    // RFC 3986 5.2.4 remove_dot_segments for an absolute path (always starts with '/').
    std::vector<std::string> segments;
    const bool trailingSlash = !path.empty() && path.back() == '/';
    size_t i = 0;
    while (i < path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        const std::string seg = path.substr(i, j - i);
        if (seg == "..") {
            if (!segments.empty()) segments.pop_back();
        } else if (!seg.empty() && seg != ".") {
            segments.push_back(seg);
        }
        i = j + 1;
    }
    std::string out;
    for (const auto& s : segments) {
        out += '/';
        out += s;
    }
    if (out.empty()) return "/";
    if (trailingSlash) out += '/';
    return out;
}

// Resolves a UPnP <controlURL> (absolute or relative) against the device description location URL.
// Prevents npos+3 wraparound when locationUrl lacks "://" and rejects control characters or bad schemes.
// Called by PortMapper::MapUpnp() in port_mapper.cpp and unit-tested by rincast-streamer-tests.
inline std::string ResolveUpnpControlUrl(const std::string& locationUrl, const std::string& rawControlUrl) {
    std::string control = rawControlUrl;
    while (!control.empty() && (control.front() == ' ' || control.front() == '\t' || control.front() == '\r' ||
                                control.front() == '\n'))
        control.erase(control.begin());
    while (!control.empty() && (control.back() == ' ' || control.back() == '\t' || control.back() == '\r' ||
                                control.back() == '\n'))
        control.pop_back();
    if (control.empty()) return {};
    for (unsigned char c : control) {
        if (c < 0x20 || c == 0x7F) return {};
    }
    std::string low = control;
    for (char& c : low) c = char(tolower(static_cast<unsigned char>(c)));
    if (low.rfind("http" "://", 0) == 0 || low.rfind("https" "://", 0) == 0) return control;
    if (control.find("://") != std::string::npos) return {};
    const size_t schemePos = locationUrl.find("://");
    if (schemePos == std::string::npos) return {};
    const size_t hostStart = schemePos + 3;
    if (hostStart >= locationUrl.size() || locationUrl[hostStart] == '/') return {};
    const size_t pathStart = locationUrl.find('/', hostStart);
    const size_t queryStart = locationUrl.find_first_of("?#", hostStart);
    const size_t pathEnd = queryStart == std::string::npos ? locationUrl.size() : queryStart;
    const size_t originEnd = std::min(pathStart, pathEnd);
    const std::string origin = originEnd == std::string::npos ? locationUrl : locationUrl.substr(0, originEnd);
    if (control.rfind("//", 0) == 0) return {};  // network-path reference is not a valid control URL here
    if (control.front() == '/') return origin + NormalizeUpnpPath(control);
    // RFC 3986 5.2.3: a relative reference replaces the last segment of the base path,
    // so http://gw/igd/rootDesc.xml + "ctl/IPConn" resolves under /igd/, not at the root.
    std::string baseDir = origin + "/";
    if (pathStart != std::string::npos && pathStart < pathEnd) {
        const size_t lastSlash = locationUrl.rfind('/', pathEnd - 1);
        if (lastSlash != std::string::npos && lastSlash >= hostStart)
            baseDir = locationUrl.substr(0, lastSlash + 1);
    }
    return origin + NormalizeUpnpPath(baseDir.substr(origin.size()) + control);
}

// Validates that a UPnP discovery/control URL uses http:// with a literal IPv4 host matching
// `expectedGatewayHostOrder` (no DNS, no HTTPS redirect tricks, no loopback/link-local SSRF).
inline bool IsUpnpGatewayHttpUrl(const std::string& url, uint32_t expectedGatewayHostOrder) {
    if (expectedGatewayHostOrder == 0) return false;
    std::string low = url;
    for (char& c : low) c = char(tolower(static_cast<unsigned char>(c)));
    if (low.rfind("http" "://", 0) != 0) return false;
    const size_t hostStart = 7;
    const size_t slash = url.find('/', hostStart);
    const std::string authority = slash == std::string::npos ? url.substr(hostStart) : url.substr(hostStart, slash - hostStart);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    std::string host = authority;
    if (const size_t colon = authority.rfind(':'); colon != std::string::npos) {
        host = authority.substr(0, colon);
        const std::string portStr = authority.substr(colon + 1);
        if (portStr.empty()) return false;
        int port = 0;
        for (char c : portStr) {
            if (c < '0' || c > '9') return false;
            port = port * 10 + (c - '0');
            if (port > 65535) return false;
        }
        if (port <= 0) return false;
    }
    rc::NetAddress parsed;
    return rc::NetAddress::ParseLiteral(host, 80, parsed) && !parsed.v6 && parsed.ip == expectedGatewayHostOrder;
}

class PortMapper {
   public:
    ~PortMapper() { Stop(); }
    void Start(uint16_t internalPort);
    void Stop();
    // Public endpoint forwarded to us, if a mapping is active.
    bool Mapped(rc::NetAddress& out) const;
    std::string Status() const;  // for logs / UI: "PCP 1.2.3.4:38711", "unavailable", ...

   private:
    void Run();
    bool MapPcp(uint32_t lifetime);
    bool MapNatPmp(uint32_t lifetime);
    bool MapUpnp(uint32_t lifetime);
    void Unmap();
    bool Discover();  // gateway + local address of the default route

    uint16_t m_internalPort = 0;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_cancelIo{false};  // set by Stop(): in-flight router I/O gives up
    mutable std::mutex m_mutex;
    std::mutex m_lifecycleMutex;  // serializes Start()/Stop()
    std::condition_variable m_cv;

    uint32_t m_gateway = 0;   // host order
    uint32_t m_localIp = 0;   // host order
    std::string m_method;     // "PCP" | "NAT-PMP" | "UPnP" | ""
    rc::NetAddress m_external;
    uint32_t m_grantedLifetime = 3600;  // seconds the router actually granted
    uint8_t m_pcpNonce[12] = {};
    std::string m_upnpControlUrl, m_upnpService;
    bool m_upnpPermanent = false;
    std::string m_status = "not started";
    std::string m_reason;  // why the last attempt failed (for the status text)
    std::string m_lastLogged;
};

}  // namespace rcs
