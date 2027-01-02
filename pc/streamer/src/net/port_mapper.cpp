#include "port_mapper.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <poll.h>
#include <unistd.h>
#ifdef __APPLE__
#include <net/route.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#endif

#include <fstream>
#include <sstream>

// The few Winsock names the SSDP search uses.
using SOCKET = int;
constexpr int INVALID_SOCKET = -1;
using WSAPOLLFD = pollfd;
inline int WSAPoll(pollfd* fds, unsigned n, int timeoutMs) { return poll(fds, n, timeoutMs); }
inline int closesocket(int s) { return close(s); }
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "http.h"
#include "rc/crypto.h"
#include "rc/platform.h"

#ifdef _MSC_VER
#pragma comment(lib, "iphlpapi.lib")
#endif

namespace rcs {

namespace {

constexpr uint16_t kPcpPort = 5351;  // shared by PCP and NAT-PMP
constexpr uint32_t kLifetime = 3600;
constexpr size_t kMaxUpnpDescBytes = 512 * 1024;
constexpr size_t kMaxUpnpSoapBytes = 64 * 1024;

struct ScopedSocket {
    SOCKET s = INVALID_SOCKET;
    explicit ScopedSocket(SOCKET sock) : s(sock) {}
    ~ScopedSocket() {
        if (s != INVALID_SOCKET) closesocket(s);
    }
    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;
};

bool IsPublicV4(uint32_t ip) {
    const uint8_t a = uint8_t(ip >> 24);
    return ip != 0 && !rc::IsPrivateLan(ip) && !rc::IsCgnat(ip) && a != 127 && a != 0 && (ip >> 16) != 0xA9FE &&
           a < 224;
}

void Put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
void Put32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
uint16_t Get16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t Get32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void PutV4Mapped(uint8_t* p, uint32_t ip) {
    std::memset(p, 0, 10);
    p[10] = p[11] = 0xFF;
    Put32(p + 12, ip);
}

// One request/response round trip to the gateway with RFC-style retransmission.
// The cancel flag is polled between 100 ms receive slices so Stop() does not sit
// out the whole ladder; an aborted exchange reports -1 (treated as failure).
int Exchange(uint32_t gateway, const uint8_t* req, size_t reqSize, uint8_t* resp, size_t cap, uint8_t expectOp,
             const std::atomic<bool>& cancel, int maxAttempts = 4) {
    if (!req || reqSize == 0 || !resp || cap == 0) return 0;
    rc::UdpSocket s;
    if (!s.Open(0, true)) return 0;  // IPv4 socket
    const rc::NetAddress gw{gateway, kPcpPort};
    int timeout = 250;
    for (int attempt = 0; attempt < maxAttempts; attempt++, timeout *= 2) {
        if (cancel) return -1;
        s.SendTo(gw, req, reqSize);
        const int64_t deadline = rc::NowNs() + int64_t(timeout) * 1'000'000;
        while (true) {
            if (cancel) return -1;
            const int64_t now = rc::NowNs();
            if (now >= deadline) break;
            const int sliceMs = int(std::clamp<int64_t>((deadline - now) / 1'000'000, 1, 100));
            rc::NetAddress from;
            const int n = s.RecvFrom(resp, cap, from, sliceMs);
            if (n < 0) {
                // Guard against tight busy-spin on immediate ICMP port-unreachable errors.
                const int64_t remMs = (deadline - rc::NowNs()) / 1'000'000;
                if (remMs <= 0) break;
                rc::SleepMs(int(std::min<int64_t>(remMs, 50)));
                continue;
            }
            if (n == 0 || from.v6 || from.ip != gateway || from.port != kPcpPort) continue;
            // Check protocol version mismatch BEFORE opcode match: NAT-PMP (v0) UDP map
            // response opcode 129 (0x81) equals PCP (v2) MAP response opcode 0x81.
            if (resp[0] != req[0]) return -1;  // other protocol version: unsupported
            if (n >= 4 && resp[1] == expectOp) return n;
        }
    }
    return 0;
}

bool IsXmlSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool AsciiEqNoCase(const std::string& s, size_t pos, const char* lit, size_t litLen) {
    if (pos + litLen > s.size()) return false;
    for (size_t i = 0; i < litLen; ++i) {
        const unsigned char a = static_cast<unsigned char>(s[pos + i]);
        const unsigned char b = static_cast<unsigned char>(lit[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

std::string TrimAscii(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Case-insensitive, bounds-checked XML element finder within [from, limit).
// Skips self-closing tags and prefix-colliding names (e.g. <serviceList> when searching <service>).
bool FindXmlElement(const std::string& xml, const char* tagName, size_t from, size_t limit, size_t& contentStart,
                    size_t& contentEnd, size_t* afterClose = nullptr) {
    const size_t tagLen = std::strlen(tagName);
    const size_t bound = std::min(limit, xml.size());
    size_t pos = from;
    while (pos < bound) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string::npos || lt >= bound) return false;
        const size_t namePos = lt + 1;
        if (namePos + tagLen < bound && AsciiEqNoCase(xml, namePos, tagName, tagLen)) {
            const char nextCh = xml[namePos + tagLen];
            if (nextCh == '>' || IsXmlSpace(nextCh) || nextCh == '/') {
                const size_t gt = xml.find('>', namePos + tagLen);
                if (gt == std::string::npos || gt >= bound) return false;
                if (gt > lt && xml[gt - 1] == '/') {
                    pos = gt + 1;
                    continue;
                }
                const size_t cStart = gt + 1;
                size_t closeSearch = cStart;
                while (closeSearch < bound) {
                    const size_t clt = xml.find("</", closeSearch);
                    if (clt == std::string::npos || clt >= bound) return false;
                    const size_t cNamePos = clt + 2;
                    if (cNamePos + tagLen < bound && AsciiEqNoCase(xml, cNamePos, tagName, tagLen)) {
                        size_t k = cNamePos + tagLen;
                        while (k < bound && IsXmlSpace(xml[k])) ++k;
                        if (k < bound && xml[k] == '>') {
                            contentStart = cStart;
                            contentEnd = clt;
                            if (afterClose) *afterClose = k + 1;
                            return true;
                        }
                    }
                    closeSearch = clt + 2;
                }
                return false;
            }
        }
        pos = lt + 1;
    }
    return false;
}

std::string XmlElementText(const std::string& xml, const char* tagName, size_t from = 0,
                           size_t limit = std::string::npos) {
    size_t cStart = 0;
    size_t cEnd = 0;
    if (!FindXmlElement(xml, tagName, from, limit, cStart, cEnd)) return {};
    return TrimAscii(xml.substr(cStart, cEnd - cStart));
}

// Searches only within matching <service>...</service> blocks so an out-of-order <controlURL>
// before <serviceType> still works and never bleeds into a sibling service definition.
std::string FindUpnpControlUrl(const std::string& xml, const char* serviceType) {
    if (xml.size() > kMaxUpnpDescBytes) return {};
    size_t pos = 0;
    size_t blockStart = 0;
    size_t blockEnd = 0;
    size_t nextPos = 0;
    while (FindXmlElement(xml, "service", pos, xml.size(), blockStart, blockEnd, &nextPos)) {
        if (XmlElementText(xml, "serviceType", blockStart, blockEnd) == serviceType) {
            const std::string rawControl = XmlElementText(xml, "controlURL", blockStart, blockEnd);
            if (!rawControl.empty()) return rawControl;
        }
        if (nextPos <= pos) break;
        pos = nextPos;
    }
    return {};
}

}  // namespace

void PortMapper::Start(uint16_t internalPort) {
    if (internalPort == 0) return;
    // Serialize lifecycle changes so a concurrent Stop cannot leave a fresh thread joinable
    // while m_running is already false (its destructor would call std::terminate).
    std::lock_guard lifecycle(m_lifecycleMutex);
    if (m_running.exchange(true)) return;
    m_cancelIo = false;
    m_internalPort = internalPort;
    rc::RandomBytes(m_pcpNonce, sizeof(m_pcpNonce));
    try {
        m_thread = std::thread([this] { Run(); });
    } catch (...) {
        m_running = false;
    }
}

void PortMapper::Stop() {
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_mutex);
        if (m_running.exchange(false)) m_cancelIo = true;
    }
    m_cv.notify_all();
    if (m_thread.joinable()) m_thread.join();
}

bool PortMapper::Mapped(rc::NetAddress& out) const {
    std::lock_guard lock(m_mutex);
    if (m_method.empty() || !m_external.valid()) return false;
    out = m_external;
    return true;
}

std::string PortMapper::Status() const {
    std::lock_guard lock(m_mutex);
    return m_status;
}

bool PortMapper::Discover() {
#ifdef _WIN32
    MIB_IPFORWARDROW row{};
    IPAddr probe = 0;
    inet_pton(AF_INET, "1.1.1.1", &probe);
    if (GetBestRoute(probe, 0, &row) != NO_ERROR || row.dwForwardNextHop == 0) return false;
    const uint32_t gateway = ntohl(row.dwForwardNextHop);
    // Local address on the interface that carries the default route.
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buffer;
    IP_ADAPTER_ADDRESSES* adapters = nullptr;
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && ret == ERROR_BUFFER_OVERFLOW; ++attempt) {
        if (size == 0) return false;
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_DNS_SERVER, nullptr, adapters, &size);
    }
    if (ret != NO_ERROR || !adapters) return false;
    uint32_t local = 0;
    for (auto* a = adapters; a && !local; a = a->Next) {
        if (a->IfIndex != row.dwForwardIfIndex) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
            if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                local = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
                break;
            }
    }
#else
    // The default route's gateway and interface, then that interface's address.
    uint32_t gateway = 0, local = 0;
    std::string iface;
#ifdef __APPLE__
    // macOS has no /proc: the kernel's routing table through sysctl, gateway routes only.
    int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY};
    size_t size = 0;
    std::vector<char> table;
    if (sysctl(mib, 6, nullptr, &size, nullptr, 0) == 0 && size) {
        table.resize(size);
        if (sysctl(mib, 6, table.data(), &size, nullptr, 0) != 0) size = 0;
    }
    for (size_t offset = 0; offset + sizeof(rt_msghdr) <= size && !gateway;) {
        const auto* rtm = reinterpret_cast<const rt_msghdr*>(table.data() + offset);
        if (!rtm->rtm_msglen) break;
        offset += rtm->rtm_msglen;
        // The addresses follow the header, one per bit of rtm_addrs, each padded to 4 bytes.
        const sockaddr* addrs[RTAX_MAX] = {};
        const char* p = reinterpret_cast<const char*>(rtm + 1);
        for (int i = 0; i < RTAX_MAX; ++i) {
            if (!(rtm->rtm_addrs & (1 << i))) continue;
            const auto* sa = reinterpret_cast<const sockaddr*>(p);
            addrs[i] = sa;
            p += sa->sa_len ? (1 + ((sa->sa_len - 1) | 3)) : 4;
        }
        const sockaddr* dst = addrs[RTAX_DST];
        const sockaddr* gw = addrs[RTAX_GATEWAY];
        // The default route: 0.0.0.0 (written with no address bytes at all, sometimes).
        const bool isDefault = dst && dst->sa_family == AF_INET &&
                               (dst->sa_len < 8 || reinterpret_cast<const sockaddr_in*>(dst)->sin_addr.s_addr == 0);
        if (!isDefault || !gw || gw->sa_family != AF_INET) continue;
        gateway = ntohl(reinterpret_cast<const sockaddr_in*>(gw)->sin_addr.s_addr);
        char name[IF_NAMESIZE] = {};
        if (if_indextoname(rtm->rtm_index, name)) iface = name;
    }
#else
    std::ifstream routes("/proc/net/route");
    std::string line;
    std::getline(routes, line);  // header
    while (std::getline(routes, line)) {
        std::istringstream in(line);
        std::string name, dest, gw;
        in >> name >> dest >> gw;
        if (dest != "00000000") continue;
        gateway = ntohl(uint32_t(std::strtoul(gw.c_str(), nullptr, 16)));  // network byte order, in hex
        iface = name;
        break;
    }
#endif
    if (!gateway) return false;
    ifaddrs* addrs = nullptr;
    if (getifaddrs(&addrs) == 0) {
        for (ifaddrs* a = addrs; a && !local; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && iface == a->ifa_name)
                local = ntohl(reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr);
        freeifaddrs(addrs);
    }
#endif
    // Only a router on our LAN can map ports for us (not a VPN tunnel's next hop).
    if (!local || !rc::IsPrivateLan(local) || !rc::IsPrivateLan(gateway)) return false;
    if (gateway != m_gateway || local != m_localIp) {
        m_upnpControlUrl.clear();
        m_upnpService.clear();
        m_upnpPermanent = false;
    }
    std::lock_guard lock(m_mutex);
    m_gateway = gateway;
    m_localIp = local;
    return true;
}

// --- PCP (RFC 6887) -----------------------------------------------------------

bool PortMapper::MapPcp(uint32_t lifetime) {
    uint8_t req[60] = {};
    req[0] = 2;  // version
    req[1] = 1;  // MAP request
    Put32(req + 4, lifetime);
    PutV4Mapped(req + 8, m_localIp);
    std::memcpy(req + 24, m_pcpNonce, 12);
    req[36] = 17;  // UDP
    Put16(req + 40, m_internalPort);
    // RFC 6887 15.1: a delete request (lifetime 0) must carry a zero suggested external port.
    Put16(req + 42, lifetime ? m_internalPort : 0);
    PutV4Mapped(req + 44, 0);
    uint8_t resp[1100];
    const int n = Exchange(m_gateway, req, sizeof(req), resp, sizeof(resp), 0x81, m_cancelIo, lifetime == 0 ? 2 : 4);
    if (n < 60 || resp[3] != 0 || std::memcmp(resp + 24, m_pcpNonce, 12) != 0 || resp[36] != 17 ||
        Get16(resp + 40) != m_internalPort) {
        return false;
    }
    if (lifetime == 0) return true;
    // RFC 6887 11.2.1: the server may grant a shorter lifetime than we asked for.
    // Renewing on our own fixed 1800 s would let the mapping lapse silently.
    const uint32_t granted = Get32(resp + 4);
    if (granted == 0) return false;  // the server removed the mapping instead
    const uint16_t extPort = Get16(resp + 42);
    if (extPort == 0) return false;
    static constexpr uint8_t kV4MappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    if (std::memcmp(resp + 44, kV4MappedPrefix, 12) != 0) return false;
    const uint32_t extIp = Get32(resp + 56);
    if (extIp == 0) return false;
    rc::NetAddress ext{extIp, extPort};
    std::lock_guard lock(m_mutex);
    m_external = ext;
    m_method = "PCP";
    m_grantedLifetime = std::min(granted, lifetime);
    return true;
}

// --- NAT-PMP (RFC 6886) -------------------------------------------------------

bool PortMapper::MapNatPmp(uint32_t lifetime) {
    uint8_t resp[64];
    uint32_t externalIp = 0;
    if (lifetime) {
        const uint8_t addrReq[2] = {0, 0};
        const int n = Exchange(m_gateway, addrReq, sizeof(addrReq), resp, sizeof(resp), 128, m_cancelIo);
        if (n < 12 || Get16(resp + 2) != 0) return false;
        externalIp = Get32(resp + 8);
        if (externalIp == 0) return false;
    }
    uint8_t req[12] = {};
    req[1] = 1;  // map UDP
    Put16(req + 4, m_internalPort);
    Put16(req + 6, lifetime ? m_internalPort : 0);
    Put32(req + 8, lifetime);
    const int n = Exchange(m_gateway, req, sizeof(req), resp, sizeof(resp), 129, m_cancelIo, lifetime == 0 ? 2 : 4);
    if (n < 16 || Get16(resp + 2) != 0 || Get16(resp + 8) != m_internalPort) return false;
    if (lifetime == 0) return true;
    // RFC 6886 3.3: the mapping response carries the granted lifetime at bytes 12-15.
    const uint32_t granted = Get32(resp + 12);
    const uint16_t extPort = Get16(resp + 10);
    if (granted == 0 || extPort == 0) return false;
    std::lock_guard lock(m_mutex);
    m_external = rc::NetAddress{externalIp, extPort};
    m_method = "NAT-PMP";
    m_grantedLifetime = std::min(granted, lifetime);
    return true;
}

// --- UPnP IGD -------------------------------------------------------------------

bool PortMapper::MapUpnp(uint32_t lifetime) {
    // Deleting with no known control URL: nothing was ever mapped here, and Unmap must
    // not start a fresh SSDP discovery while the app is quitting.
    if (lifetime == 0 && m_upnpControlUrl.empty()) return true;
    auto forget = [this](const char* why) {
        m_upnpControlUrl.clear();
        m_upnpService.clear();
        m_upnpPermanent = false;
        m_reason = why;
    };
    if (m_upnpControlUrl.empty()) {
        std::vector<std::string> locations;
        {
            // SSDP search on the LAN interface.
            ScopedSocket sock(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
            if (sock.s == INVALID_SOCKET) return false;
            u_long nonBlocking = 1;
            if (ioctlsocket(sock.s, FIONBIO, &nonBlocking) != 0) return false;
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(m_localIp);
            if (bind(sock.s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) return false;
            in_addr ifaddr{};
            ifaddr.s_addr = htonl(m_localIp);
            setsockopt(sock.s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&ifaddr), sizeof(ifaddr));
            sockaddr_in ssdp{};
            ssdp.sin_family = AF_INET;
            ssdp.sin_port = htons(1900);
            inet_pton(AF_INET, "239.255.255.250", &ssdp.sin_addr);
            for (const char* st : {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                   "urn:schemas-upnp-org:device:InternetGatewayDevice:2"}) {
                const std::string msg = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n") +
                                        "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: " + st + "\r\n\r\n";
                sendto(sock.s, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&ssdp), sizeof(ssdp));
            }
            int64_t deadline = rc::NowNs() + 2'500'000'000LL;
            char buf[2048];
            while (!m_cancelIo) {
                const int64_t now = rc::NowNs();
                if (now >= deadline) break;
                const int64_t remainMs = (deadline - now) / 1'000'000LL;
                const int pollMs = int(std::clamp<int64_t>(remainMs, 1, 200));
                WSAPOLLFD pfd{sock.s, POLLRDNORM, 0};
                const int pr = WSAPoll(&pfd, 1, pollMs);
                if (pr == 0) continue;
                if (pr == SOCKET_ERROR || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
                if (!(pfd.revents & POLLRDNORM)) continue;
                sockaddr_in fromAddr{};
                int fromLen = sizeof(fromAddr);
                const int n =
                    recvfrom(sock.s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
                if (n <= 0 || fromLen < int(sizeof(fromAddr)) || fromAddr.sin_family != AF_INET ||
                    ntohl(fromAddr.sin_addr.s_addr) != m_gateway) {
                    continue;
                }
                buf[n] = 0;
                const std::string loc = ExtractSsdpLocation(std::string(buf, size_t(n)));
                if (loc.empty() || !IsUpnpGatewayHttpUrl(loc, m_gateway) || locations.size() >= 16) continue;
                bool dup = false;
                for (const auto& existing : locations) dup |= (existing == loc);
                if (!dup) {
                    if (locations.empty()) {
                        // Once the gateway responds, only wait a brief grace window for IGD1/IGD2 siblings.
                        deadline = std::min(deadline, rc::NowNs() + 200'000'000LL);
                    }
                    locations.push_back(loc);
                }
            }
        }
        if (m_cancelIo) return false;
        for (const std::string& loc : locations) {
            if (m_cancelIo) return false;
            const HttpResponse desc = HttpRequest("GET", loc, "", "", 3000, "Accept: text/xml\r\n");
            if (desc.status != 200 || desc.body.size() > kMaxUpnpDescBytes) continue;
            // First WAN connection service with a control URL.
            for (const char* svc : {"urn:schemas-upnp-org:service:WANIPConnection:2",
                                    "urn:schemas-upnp-org:service:WANIPConnection:1",
                                    "urn:schemas-upnp-org:service:WANPPPConnection:1"}) {
                const std::string rawControl = FindUpnpControlUrl(desc.body, svc);
                if (rawControl.empty()) continue;
                const std::string control = ResolveUpnpControlUrl(loc, rawControl);
                if (control.empty() || !IsUpnpGatewayHttpUrl(control, m_gateway)) continue;
                m_upnpControlUrl = control;
                m_upnpService = svc;
                break;
            }
            if (!m_upnpControlUrl.empty()) break;
        }
        if (m_upnpControlUrl.empty()) return false;
    }
    auto soap = [&](const std::string& action, const std::string& args) {
        const std::string body = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                                 "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" +
                                 action + " xmlns:u=\"" + m_upnpService + "\">" + args + "</u:" + action +
                                 "></s:Body></s:Envelope>";
        const std::string headers = "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + m_upnpService +
                                    "#" + action + "\"\r\n";
        return HttpRequest("POST", m_upnpControlUrl, body, "", lifetime == 0 ? 1500 : 4000, headers);
    };
    const std::string port = std::to_string(m_internalPort);
    if (lifetime == 0) {
        soap("DeletePortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + port +
                                      "</NewExternalPort><NewProtocol>UDP</NewProtocol>");
        return true;
    }
    in_addr la{};
    la.s_addr = htonl(m_localIp);
    char localStr[32]{};
    if (!inet_ntop(AF_INET, &la, localStr, sizeof(localStr))) return false;
    auto add = [&](uint32_t lease) {
        return soap("AddPortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + port +
                                          "</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>" + port +
                                          "</NewInternalPort><NewInternalClient>" + localStr +
                                          "</NewInternalClient><NewEnabled>1</NewEnabled>"
                                          "<NewPortMappingDescription>RinCast</NewPortMappingDescription>"
                                          "<NewLeaseDuration>" +
                                          std::to_string(lease) + "</NewLeaseDuration>");
    };
    // An empty external address means the router has no public IPv4 of its own (DS-Lite
    // or another carrier NAT): a mapping could never be reached, so do not even add one.
    const HttpResponse ip = soap("GetExternalIPAddress", "");
    rc::NetAddress ext;
    const std::string extIpStr = ip.body.size() <= kMaxUpnpSoapBytes ? XmlElementText(ip.body, "NewExternalIPAddress")
                                                                     : std::string{};
    if (ip.status != 200 || !rc::NetAddress::ParseLiteral(extIpStr, m_internalPort, ext) || ext.v6 || ext.ip == 0) {
        if (ip.status == 0) {
            // The router (or the network) stopped answering: the cached control URL is
            // worthless now. A DS-Lite diagnosis here would send the user to the wrong
            // place, and never re-discover.
            if (!m_cancelIo) forget("the router stopped answering UPnP; discovery will start over");
        } else if (ip.status == 404) {
            forget("the router no longer serves the cached UPnP control URL; discovery will start over");
        } else {
            m_reason = "the router has no public IPv4 address (DS-Lite / carrier NAT); IPv6 is used instead";
        }
        return false;
    }
    if (m_cancelIo) return false;
    HttpResponse r = add(m_upnpPermanent ? 0 : lifetime);
    if (!m_cancelIo && r.status != 200 && r.body.size() <= kMaxUpnpSoapBytes && XmlElementText(r.body, "errorCode") == "725") {
        // only permanent leases
        m_upnpPermanent = true;
        r = add(0);
    }
    if (r.status != 200) {
        if (r.status == 0) {
            if (!m_cancelIo) forget("the router stopped answering UPnP; discovery will start over");
        } else if (r.status == 404) {
            forget("the router no longer serves the cached UPnP control URL; discovery will start over");
        } else {
            const bool refused = r.body.size() <= kMaxUpnpSoapBytes && XmlElementText(r.body, "errorCode") == "606";
            m_reason = refused
                           ? "the router refuses automatic port forwarding for this PC (FRITZ!Box: Internet > Permit "
                             "Access > this PC > allow independent port sharing)"
                           : "the router rejected the UPnP port mapping";
        }
        return false;
    }
    std::lock_guard lock(m_mutex);
    m_external = ext;
    m_method = "UPnP";
    m_grantedLifetime = kLifetime;  // UPnP has no granted-lifetime field
    return true;
}

void PortMapper::Unmap() {
    // The router-side delete must still go out, so re-arm the I/O for this call.
    m_cancelIo = false;
    std::string method;
    {
        std::lock_guard lock(m_mutex);
        method = m_method;
        m_method.clear();
        m_external = {};
        m_status.clear();
        m_grantedLifetime = 0;
    }
    m_lastLogged.clear();
    if (method == "PCP") MapPcp(0);
    else if (method == "NAT-PMP") MapNatPmp(0);
    else if (method == "UPnP") MapUpnp(0);
}

void PortMapper::Run() {
    int64_t retryNs = 5'000'000'000LL;
    while (m_running) {
        bool ok = Discover();
        std::string method;
        if (ok) {
            std::string current;
            {
                std::lock_guard lock(m_mutex);
                current = m_method;
            }
            // Renew with the protocol that worked; otherwise try the remaining ones in order.
            ok = (current == "PCP" && MapPcp(kLifetime)) || (current == "NAT-PMP" && MapNatPmp(kLifetime)) ||
                 (current == "UPnP" && MapUpnp(kLifetime));
            m_reason.clear();
            if (!ok && !m_cancelIo) {
                ok = (current != "PCP" && MapPcp(kLifetime)) ||
                     (current != "NAT-PMP" && MapNatPmp(kLifetime)) ||
                     (current != "UPnP" && MapUpnp(kLifetime));
            }
        }
        int64_t waitNs;
        {
            std::lock_guard lock(m_mutex);
            if (!ok) {
                if (m_cancelIo) break;  // keep m_method so Unmap can still delete the mapping
                m_method.clear();
                m_external = {};
                m_status = "unavailable: " + (m_reason.empty() ? std::string("the router offers no PCP, NAT-PMP or UPnP port mapping") : m_reason);
                waitNs = retryNs;
                retryNs = std::min<int64_t>(retryNs * 2, 600'000'000'000LL);  // back off to 10 min
            } else if (!IsPublicV4(m_external.ip)) {
                // The router itself sits behind a carrier NAT: the mapping can't be reached from outside.
                m_status = m_method + " mapping on a carrier-NAT router (" + m_external.ToString() + "), not usable";
                m_external = {};
                waitNs = 1800'000'000'000LL;
            } else {
                m_status = m_method + " " + m_external.ToString();
                // Renew halfway through what the router granted. The 5 s floor only guards
                // against a bogus 1-2 s grant busy-looping the worker; for any grant >= 10 s
                // (all real routers) it is still renewed before expiry.
                waitNs = int64_t(std::max(m_grantedLifetime / 2, 5u)) * 1'000'000'000LL;
                retryNs = 5'000'000'000LL;
            }
            method = m_status;
        }
        if (method != m_lastLogged) {
            RC_LOGI("Router port mapping: %s", method.c_str());
            m_lastLogged = method;
        }
        std::unique_lock lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::nanoseconds(waitNs), [&] { return !m_running; });
    }
    Unmap();
}

}  // namespace rcs

