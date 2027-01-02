#include "rc/socket.h"

#include <cctype>
#include <cerrno>
#include <cstring>

#include "rc/platform.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef IPV6_ADD_MEMBERSHIP
#ifdef IPV6_JOIN_GROUP
#define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#endif
#endif
#endif
#ifdef __ANDROID__
#include <android/multinetwork.h>
#endif

namespace rc {

#ifdef _WIN32
using SocketHandle = uintptr_t;
static constexpr SocketHandle kInvalid = ~uintptr_t(0);
#define RC_SOCK(s) static_cast<SOCKET>(s)
#else
using SocketHandle = int;
static constexpr SocketHandle kInvalid = -1;
#define RC_SOCK(s) (s)
#endif

void NetInit() {
#ifdef _WIN32
    static bool initialized = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)initialized;
#endif
}

// ---------------------------------------------------------------------------
// NetAddress
// ---------------------------------------------------------------------------

static const uint8_t kV4MappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};

bool NetAddress::valid() const {
    if (port == 0) return false;
    if (!v6) return ip != 0;
    for (uint8_t b : ip6)
        if (b) return true;
    return false;
}

bool NetAddress::operator==(const NetAddress& o) const {
    if (v6 != o.v6 || port != o.port) return false;
    return v6 ? std::memcmp(ip6, o.ip6, 16) == 0 && scope == o.scope : ip == o.ip;
}

bool NetAddress::IsGlobalV6() const { return v6 && (ip6[0] & 0xE0) == 0x20; }

bool NetAddress::IsLinkLocalV6() const { return v6 && ip6[0] == 0xFE && (ip6[1] & 0xC0) == 0x80; }

NetAddress NetAddress::AllNodesV6(uint16_t p, uint32_t scope) {
    NetAddress a;
    a.v6 = true;
    a.ip6[0] = 0xFF;
    a.ip6[1] = 0x02;
    a.ip6[15] = 0x01;
    a.port = p;
    a.scope = scope;
    return a;
}

std::string NetAddress::IpString() const {
    if (v6) {
        char buf[INET6_ADDRSTRLEN] = {};
        in6_addr a{};
        std::memcpy(&a, ip6, 16);
        inet_ntop(AF_INET6, &a, buf, sizeof(buf));
        return buf;
    }
    return StrFormat("%u.%u.%u.%u", (ip >> 24) & 255, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

std::string NetAddress::ToString() const {
    if (!v6) return IpString() + ":" + std::to_string(port);
    return "[" + IpString() + (scope ? "%" + std::to_string(scope) : "") + "]:" + std::to_string(port);
}

static bool FromSockaddr(const sockaddr* sa, NetAddress& out) {
    if (sa->sa_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(sa);
        out = {};
        out.ip = ntohl(a->sin_addr.s_addr);
        out.port = ntohs(a->sin_port);
        return true;
    }
    if (sa->sa_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(sa);
        out = {};
        out.port = ntohs(a->sin6_port);
        const auto* b = reinterpret_cast<const uint8_t*>(&a->sin6_addr);
        if (std::memcmp(b, kV4MappedPrefix, 12) == 0) {  // IPv4 seen through a dual-stack socket
            out.ip = (uint32_t(b[12]) << 24) | (uint32_t(b[13]) << 16) | (uint32_t(b[14]) << 8) | b[15];
        } else {
            out.v6 = true;
            std::memcpy(out.ip6, b, 16);
            if (out.IsLinkLocalV6()) out.scope = a->sin6_scope_id;
        }
        return true;
    }
    return false;
}

// IPv6 zone identifier after '%' in a literal: a numeric interface index or, on POSIX, an
// interface name. ToString() emits the numeric form for link-local addresses.
static bool ParseScopeId(const std::string& text, uint32_t& out) {
    if (text.empty()) return false;
    bool numeric = true;
    uint64_t value = 0;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            numeric = false;
            break;
        }
        value = value * 10 + uint64_t(c - '0');
        if (value > 0xFFFFFFFFull) return false;
    }
    if (numeric) {
        if (value == 0) return false;
        out = uint32_t(value);
        return true;
    }
#ifndef _WIN32
    const unsigned index = if_nametoindex(text.c_str());
    if (index == 0) return false;
    out = uint32_t(index);
    return true;
#else
    return false;
#endif
}

bool NetAddress::ParseLiteral(const std::string& host, uint16_t p, NetAddress& out) {
    NetInit();
    std::string h = host;
    if (h.size() > 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    if (h.empty()) return false;  // getaddrinfo("") would resolve to this machine
    // inet_pton() rejects "[fe80::1%12]" (the form ToString() emits for a link-local address),
    // so split the zone identifier off before parsing the address itself.
    std::string scopePart;
    const auto pct = h.find('%');
    if (pct != std::string::npos) {
        scopePart = h.substr(pct + 1);
        h.resize(pct);
        if (h.empty() || scopePart.empty()) return false;
    }
    // Build into a local so a rejected input never leaves `out` half-modified.
    NetAddress parsed;
    parsed.port = p;
    in_addr a4{};
    if (scopePart.empty() && inet_pton(AF_INET, h.c_str(), &a4) == 1) {
        parsed.ip = ntohl(a4.s_addr);
        out = parsed;
        return true;
    }
    in6_addr a6{};
    if (inet_pton(AF_INET6, h.c_str(), &a6) == 1) {
        // A50: an IPv4-mapped literal ("::ffff:192.168.1.10") has to land in the same shape
        // FromSockaddr produces for the very same peer, or every datagram it sends looks like
        // a new address and the connection reports constant roaming.
        const auto* b = reinterpret_cast<const uint8_t*>(&a6);
        if (std::memcmp(b, kV4MappedPrefix, 12) == 0) {
            if (!scopePart.empty()) return false;
            parsed.ip = (uint32_t(b[12]) << 24) | (uint32_t(b[13]) << 16) | (uint32_t(b[14]) << 8) | b[15];
        } else {
            parsed.v6 = true;
            std::memcpy(parsed.ip6, b, 16);
            if (!scopePart.empty()) {
                // Matches FromSockaddr: only link-local addresses carry a scope.
                if (!parsed.IsLinkLocalV6()) return false;
                uint32_t scope = 0;
                if (!ParseScopeId(scopePart, scope)) return false;
                parsed.scope = scope;
            }
        }
        out = parsed;
        return true;
    }
    return false;
}

bool NetAddress::Parse(const std::string& host, uint16_t p, NetAddress& out) {
    if (ParseLiteral(host, p, out)) return true;
    std::string h = host;
    if (h.size() > 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    if (h.empty()) return false;
    const auto all = ResolveAll(h, p);
    for (const auto& a : all)
        if (!a.v6) {
            out = a;
            return true;
        }
    if (!all.empty()) {
        out = all.front();
        return true;
    }
    return false;
}

static bool SplitEndpoint(const std::string& hostPort, std::string& outHost, uint16_t& outPort) {
    const auto colon = hostPort.rfind(':');
    if (colon == std::string::npos || colon + 1 >= hostPort.size()) return false;
    outHost = hostPort.substr(0, colon);
    // A bare IPv6 literal without brackets has more than one colon and no port.
    if (outHost.find(':') != std::string::npos && !(outHost.front() == '[' && outHost.back() == ']')) return false;
    int port = 0;
    for (size_t i = colon + 1; i < hostPort.size(); i++) {
        if (!std::isdigit(static_cast<unsigned char>(hostPort[i]))) return false;
        port = port * 10 + (hostPort[i] - '0');
        if (port > 65535) return false;
    }
    if (port <= 0) return false;
    outPort = uint16_t(port);
    return true;
}

bool NetAddress::ParseEndpoint(const std::string& hostPort, NetAddress& out) {
    std::string host;
    uint16_t port = 0;
    return SplitEndpoint(hostPort, host, port) && Parse(host, port, out);
}

bool NetAddress::ParseLiteralEndpoint(const std::string& hostPort, NetAddress& out) {
    std::string host;
    uint16_t port = 0;
    return SplitEndpoint(hostPort, host, port) && ParseLiteral(host, port, out);
}

std::vector<NetAddress> NetAddress::ResolveAll(const std::string& host, uint16_t p) {
    NetInit();
    std::vector<NetAddress> out;
    if (host.empty()) return out;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0) return out;
    for (auto* r = result; r; r = r->ai_next) {
        NetAddress a;
        if (!FromSockaddr(r->ai_addr, a)) continue;
        a.port = p;
        bool dup = false;
        for (const auto& b : out) dup |= b == a;
        if (!dup && a.valid()) out.push_back(a);
    }
    freeaddrinfo(result);
    return out;
}

NetAddress NetAddress::Broadcast(uint16_t p) { return NetAddress{0xFFFFFFFFu, p}; }

// ---------------------------------------------------------------------------
// Interfaces
// ---------------------------------------------------------------------------

bool IsPrivateLan(uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == ((172u << 4) | 1) || (ip >> 16) == ((192u << 8) | 168);
}

bool IsCgnat(uint32_t ip) { return (ip >> 22) == ((100u << 2) | 1); }  // 100.64.0.0/10 (Tailscale etc.)

bool IsLocalSource(const NetAddress& from) {
    if (from.v6) {
        // Link-local (fe80::/10), which is all a headset on a USB cable has, unique local
        // (fc00::/7) and loopback. A global IPv6 address counts as the internet.
        static const uint8_t kLoopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return from.IsLinkLocalV6() || (from.ip6[0] & 0xFE) == 0xFC || std::memcmp(from.ip6, kLoopback, 16) == 0;
    }
    const uint32_t ip = from.ip;
    return IsPrivateLan(ip) || IsCgnat(ip) || (ip >> 24) == 127 || (ip >> 16) == ((169u << 8) | 254);
}

static bool LooksVirtual(const std::string& text) {
    std::string t = text;
    for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    // Long names match anywhere; short ones (tun0, wg0, "VPN") only at the start of a word.
    for (const char* k : {"tailscale", "wireguard", "nordlynx", "wintun", "cloudflare", "zerotier", "hamachi", "openvpn",
                          "tap-windows", "hyper-v", "vethernet", "vmware", "virtualbox", "docker"})
        if (t.find(k) != std::string::npos) return true;
    for (const char* k : {"tun", "tap", "wg", "vpn", "wsl", "warp", "utun", "ppp"}) {
        for (size_t p = t.find(k); p != std::string::npos; p = t.find(k, p + 1))
            if (p == 0 || !std::isalnum(static_cast<unsigned char>(t[p - 1]))) return true;
    }
    return false;
}

static bool LooksLikeVm(const std::string& text) {
    std::string t = text;
    for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    for (const char* k : {"hyper-v", "vethernet", "vmware", "virtualbox", "docker", "wsl"})
        if (t.find(k) != std::string::npos) return true;
    return false;
}

static bool IsLinkLocal(uint32_t ip) { return (ip >> 16) == 0xA9FE; }  // 169.254/16: an adapter with no real address

#ifdef _WIN32
// A50: WideCharToMultiByte into a fixed char[256] left the buffer unterminated whenever the
// conversion failed or the UTF-8 form needed more than 255 bytes (long Chinese adapter names
// go over that), and std::string then read past the array. Size it first, then convert.
static std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};  // failure, or an empty name (n == 1 is just the terminator)
    std::vector<char> buf(size_t(n), '\0');  // writable data() on every standard we build with
    if (WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf.data(), n, nullptr, nullptr) == 0) return {};
    return std::string(buf.data(), size_t(n - 1));
}

// Calls fn(adapter, isVirtual) for each up, non-loopback adapter of `family`.
template <typename Fn>
static void ForEachAdapter(ULONG family, Fn fn) {
    NetInit();
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    // A50: only retry on overflow. The second call used to run unconditionally, so every
    // enumeration paid for two full kernel walks.
    ULONG ret = GetAdaptersAddresses(family, flags, nullptr, adapters, &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        ret = GetAdaptersAddresses(family, flags, nullptr, adapters, &size);
    }
    if (ret != NO_ERROR) return;
    for (auto* a = adapters; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        const std::string name = WideToUtf8(a->FriendlyName);
        const std::string desc = WideToUtf8(a->Description);
        const bool isVirtual = LooksVirtual(name) || LooksVirtual(desc) ||
                               (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211);
        fn(a, name, isVirtual);
    }
}
#endif

bool RoutesThroughTunnel(uint32_t ip) {
    if (IsCgnat(ip)) return true;
    NetInit();
    // Connecting a UDP socket sends nothing: it only asks the system which address it would use.
    const auto s = socket(AF_INET, SOCK_DGRAM, 0);
    uint32_t local = 0;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    to.sin_addr.s_addr = htonl(ip);
    sockaddr_in self{};
#ifdef _WIN32
    int size = sizeof(self);
    if (s != INVALID_SOCKET) {
#else
    socklen_t size = sizeof(self);
    if (s >= 0) {
#endif
        if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 && getsockname(s, reinterpret_cast<sockaddr*>(&self), &size) == 0)
            local = ntohl(self.sin_addr.s_addr);
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
    }
    if (!local) return false;
    // Android can hide the adapter list, but an address like this gives it away by itself.
    if (IsCgnat(local)) return true;
    for (const auto& itf : ListInterfaces())
        if (itf.ip == local) return itf.isVirtual;
    return false;
}

std::vector<uint32_t> SubnetHosts(uint32_t ip, uint32_t netmask, size_t maxHosts) {
    std::vector<uint32_t> out;
    // A50: a /0 mask (what an out-of-range OnLinkPrefixLength now falls back to) means the
    // whole IPv4 space, which is never a LAN worth sweeping - return nothing instead of
    // handing the scan 256 arbitrary addresses.
    if (netmask == 0) return out;
    const uint32_t network = ip & netmask, last = network | ~netmask;
    // Both ends are excluded: they're the network's own address and its broadcast.
    if (last - network < 2) return out;
    for (uint32_t d = 1; out.size() < maxHosts; d++) {
        const bool below = ip - network > d, above = last - ip > d;
        if (!below && !above) break;
        if (below) out.push_back(ip - d);
        if (above && out.size() < maxHosts) out.push_back(ip + d);
    }
    return out;
}

std::vector<NetInterface> ListInterfaces() {
    std::vector<NetInterface> out;
#ifdef _WIN32
    ForEachAdapter(AF_INET, [&](IP_ADAPTER_ADDRESSES* a, const std::string& name, bool isVirtual) {
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            NetInterface ni;
            ni.name = name;
            ni.ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
            ni.isVirtual = isVirtual || IsCgnat(ni.ip);
            // The friendly name can be just "Ethernet 3", so the description counts too.
            const std::string desc = WideToUtf8(a->Description);
            ni.isVpn = ni.isVirtual && !LooksLikeVm(name) && !LooksLikeVm(desc) && !IsLinkLocal(ni.ip);
            const ULONG prefix = u->OnLinkPrefixLength;
            // A50: a prefix length above 32 (seen on some VPN/TUN adapters) makes the shift
            // count negative, which is undefined behaviour and can hand the subnet scan a
            // nonsense mask - the LAN sweep then misses the headset. Treat it as "no mask".
            ni.netmask = (prefix == 0 || prefix > 32) ? 0 : (0xFFFFFFFFu << (32 - prefix));
            out.push_back(ni);
        }
    });
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        NetInterface ni;
        ni.name = it->ifa_name;
        ni.ip = ntohl(reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
        ni.isVirtual = IsCgnat(ni.ip) || LooksVirtual(ni.name);
        ni.isVpn = ni.isVirtual && !LooksLikeVm(ni.name) && !IsLinkLocal(ni.ip);
        ni.netmask = it->ifa_netmask ? ntohl(reinterpret_cast<sockaddr_in*>(it->ifa_netmask)->sin_addr.s_addr)
                                     : 0xFFFFFF00u;
        out.push_back(ni);
    }
    freeifaddrs(list);
#endif
    return out;
}

std::vector<NetInterfaceV6> ListInterfacesV6() {
    std::vector<NetInterfaceV6> out;
    // A Quest's USB networking shows up as Windows' inbox CDC-NCM driver, or as an NCM gadget.
    auto isNcm = [](std::string t) {
        for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return t.find("usbncm") != std::string::npos || t.find("ncm") != std::string::npos;
    };
#ifdef _WIN32
    ForEachAdapter(AF_INET6, [&](IP_ADAPTER_ADDRESSES* a, const std::string& name, bool) {
        if (!a->Ipv6IfIndex) return;
        NetInterfaceV6 ni;
        ni.name = name;
        ni.description = WideToUtf8(a->Description);
        ni.adapterId = a->AdapterName ? a->AdapterName : "";
        ni.index = a->Ipv6IfIndex;
        ni.usbNcm = isNcm(ni.description);
        out.push_back(ni);
    });
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET6) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK) || (it->ifa_flags & IFF_POINTOPOINT)) continue;
        const uint32_t index = if_nametoindex(it->ifa_name);
        bool seen = false;
        for (const auto& o : out) seen = seen || o.index == index;
        if (!index || seen) continue;
        NetInterfaceV6 ni;
        ni.name = it->ifa_name;
        ni.index = index;
        ni.usbNcm = isNcm(ni.name) || ni.name.rfind("usb", 0) == 0;
        out.push_back(ni);
    }
    freeifaddrs(list);
#endif
    return out;
}

std::vector<NetAddress> ListGlobalIpv6(uint16_t port) {
    std::vector<NetAddress> out;
    auto add = [&](const sockaddr* sa) {
        NetAddress a;
        if (!FromSockaddr(sa, a) || !a.IsGlobalV6()) return;
        a.port = port;
        for (const auto& b : out)
            if (b == a) return;
        out.push_back(a);
    };
#ifdef _WIN32
    ForEachAdapter(AF_INET6, [&](IP_ADAPTER_ADDRESSES* a, const std::string&, bool isVirtual) {
        if (isVirtual) return;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
            if (u->Address.lpSockaddr->sa_family == AF_INET6 && u->DadState == IpDadStatePreferred)
                add(u->Address.lpSockaddr);
    });
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET6) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK) || LooksVirtual(it->ifa_name)) continue;
        add(it->ifa_addr);
    }
    freeifaddrs(list);
#endif
    return out;
}

// ---------------------------------------------------------------------------
// UdpSocket
// ---------------------------------------------------------------------------

namespace {
    // SO_SNDTIMEO: how long a sendto may block on a full send buffer. Ordinary UDP
    // sends never hit it; it frees the send thread when a link truly stalls
void SetUdpSendTimeout(uintptr_t sock) {
#ifdef _WIN32
    DWORD ms = 200;
    setsockopt(static_cast<SOCKET>(sock), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
    timeval tv{};
    tv.tv_usec = 200 * 1000;  // Linux/Android ignore this on UDP; harmless to set
    setsockopt(int(sock), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}
}  // namespace

UdpSocket::~UdpSocket() { Close(); }

static void CloseRawHandle(SocketHandle s) {
#ifdef _WIN32
    closesocket(RC_SOCK(s));
#else
    close(s);
#endif
}

bool UdpSocket::Open(uint16_t port, bool broadcast, bool reuse) {
    NetInit();
    Close();
    // Dual-stack (one IPv6 socket that also carries IPv4 as ::ffff:a.b.c.d) unless
    // broadcasting, which is IPv4-only; plain IPv4 if the system has no IPv6 or refuses
    // to enable IPv4-mapped addresses on the IPv6 socket.
    bool dualStack = false;
    SocketHandle s = kInvalid;
    if (!broadcast) {
#ifdef _WIN32
        s = static_cast<SocketHandle>(socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
#else
        s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
#endif
        if (s != kInvalid) {
            int zero = 0;
            if (setsockopt(RC_SOCK(s), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&zero), sizeof(zero)) == 0) {
                dualStack = true;
            } else {
                CloseRawHandle(s);
                s = kInvalid;
            }
        }
    }
    if (s == kInvalid) {
#ifdef _WIN32
        s = static_cast<SocketHandle>(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
#else
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#endif
    }
    if (s == kInvalid) return false;
#ifdef _WIN32
    // Without this, an ICMP port unreachable makes the next recvfrom fail with WSAECONNRESET.
    BOOL newBehavior = FALSE;
    DWORD bytes = 0;
    WSAIoctl(RC_SOCK(s), _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &newBehavior, sizeof(newBehavior), nullptr, 0,
             &bytes, nullptr, nullptr);
    // Bound a blocking recvfrom() after WSAPoll: if the datagram was discarded (e.g. checksum
    // error) it would otherwise wait for the next one, ignoring RecvFrom's timeoutMs. A short
    // receive timeout keeps recvfrom from blocking forever without making the socket
    // non-blocking for sendto.
    DWORD recvTimeoutMs = 100;
    setsockopt(RC_SOCK(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#endif
    int one = 1;
    if (reuse) setsockopt(RC_SOCK(s), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    // The send timeout backstop: sendto would block forever on a full send buffer and
    // there is no other way to interrupt it. 200 ms never fires on ordinary sends -
    // it runs the normal send-failure path when the link has truly stalled.
    // A50: the call itself was missing here (001d995 added it to OpenV6 only), so the
    // data socket every stream actually uses had no timeout at all.
    SetUdpSendTimeout(uintptr_t(s));
    if (broadcast)
        setsockopt(RC_SOCK(s), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof(one));
    int bound;
    if (dualStack) {
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_any;
        addr.sin6_port = htons(port);
        bound = bind(RC_SOCK(s), reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);
        bound = bind(RC_SOCK(s), reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    }
    if (bound != 0) {
        RC_LOGW("UDP bind to port %u failed", port);
        CloseRawHandle(s);
        return false;
    }
    // Publish the handle only after everything is configured and bound. The release store
    // pairs with the acquire loads in SendTo/RecvFrom/etc., so a thread that sees the socket
    // open also sees the final flags and the bound local port.
    m_dualStack.store(dualStack, std::memory_order_relaxed);
    m_v6Only.store(false, std::memory_order_relaxed);
    m_socket.store(s, std::memory_order_release);
    return true;
}

bool UdpSocket::OpenV6(uint16_t port, bool reuse) {
    NetInit();
    Close();
#ifdef _WIN32
    SocketHandle s = static_cast<SocketHandle>(socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
#else
    SocketHandle s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
#endif
    if (s == kInvalid) return false;
#ifdef _WIN32
    BOOL newBehavior = FALSE;
    DWORD bytes = 0;
    WSAIoctl(RC_SOCK(s), _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &newBehavior, sizeof(newBehavior), nullptr, 0,
             &bytes, nullptr, nullptr);
    DWORD recvTimeoutMs = 100;
    setsockopt(RC_SOCK(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#endif
    int one = 1;
    if (reuse) setsockopt(RC_SOCK(s), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    setsockopt(RC_SOCK(s), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
    SetUdpSendTimeout(uintptr_t(s));
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(port);
    if (bind(RC_SOCK(s), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        RC_LOGW("UDP bind to [::]:%u failed", port);
        CloseRawHandle(s);
        return false;
    }
    m_dualStack.store(false, std::memory_order_relaxed);
    m_v6Only.store(true, std::memory_order_relaxed);
    m_socket.store(s, std::memory_order_release);
    return true;
}

bool UdpSocket::JoinGroupV6(const NetAddress& group, uint32_t ifIndex) {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid || !group.v6) return false;
    ipv6_mreq m{};
    std::memcpy(&m.ipv6mr_multiaddr, group.ip6, 16);
    m.ipv6mr_interface = ifIndex;
    return setsockopt(RC_SOCK(fd), IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&m), sizeof(m)) == 0;
}

#ifdef __ANDROID__
bool UdpSocket::BindToNetwork(uint64_t networkHandle) {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    return fd != kInvalid && android_setsocknetwork(net_handle_t(networkHandle), fd) == 0;
}
#endif

void UdpSocket::Close() {
    // Detach the handle first so new callers fail cleanly, then wait for any syscall that
    // already loaded the old handle to finish before closing it. Otherwise the OS could hand
    // that descriptor number to another thread's open()/socket() while the syscall is still
    // in flight, and it would read/write an unrelated file or socket.
    const SocketHandle fd = m_socket.exchange(kInvalid, std::memory_order_acq_rel);
    if (fd == kInvalid) return;
#ifndef _WIN32
    // Unblock a poll() in progress where the platform honors it; the shared lock then waits
    // at most one poll slice for RecvFrom to leave.
    shutdown(fd, SHUT_RDWR);
#endif
    std::unique_lock<std::shared_mutex> lock(m_ioMu);
    CloseRawHandle(fd);
}

bool UdpSocket::IsOpen() const { return m_socket.load(std::memory_order_acquire) != kInvalid; }

void UdpSocket::SetBuffers(int sendBytes, int recvBytes) {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid) return;
    setsockopt(RC_SOCK(fd), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sendBytes), sizeof(int));
    setsockopt(RC_SOCK(fd), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recvBytes), sizeof(int));
    int actualSend = 0, actualRecv = 0;
    socklen_t optLen = sizeof(int);
    const bool gotSend = getsockopt(RC_SOCK(fd), SOL_SOCKET, SO_SNDBUF,
                                    reinterpret_cast<char*>(&actualSend), &optLen) == 0;
    optLen = sizeof(int);
    const bool gotRecv = getsockopt(RC_SOCK(fd), SOL_SOCKET, SO_RCVBUF,
                                    reinterpret_cast<char*>(&actualRecv), &optLen) == 0;
    if ((gotSend && actualSend < sendBytes) || (gotRecv && actualRecv < recvBytes)) {
        static std::atomic<bool> s_loggedClamp{false};
        if (!s_loggedClamp.exchange(true, std::memory_order_relaxed)) {
            RC_LOGW("UDP socket buffer clamped by OS: send %d/%d bytes, recv %d/%d bytes",
                    gotSend ? actualSend : -1, sendBytes, gotRecv ? actualRecv : -1, recvBytes);
        }
    }
}

void UdpSocket::SetTos(int tos) {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid) return;
    const bool v6Only = m_v6Only.load(std::memory_order_acquire);
    const bool dualStack = m_dualStack.load(std::memory_order_acquire);
    // A50: a v6-only socket has no IPv4 level to set, and it still needs IPV6_TCLASS -
    // without it the DSCP mark silently never reached the wire for v6 streams.
    if (!v6Only) setsockopt(RC_SOCK(fd), IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));
    if (dualStack || v6Only)
        setsockopt(RC_SOCK(fd), IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&tos), sizeof(tos));
}

bool UdpSocket::SendTo(const NetAddress& to, const void* data, size_t size) {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid) return false;
    // Load both flags once: Close() no longer clears them, and holding the shared lock keeps
    // the handle open for the whole syscall anyway.
    const bool dualStack = m_dualStack.load(std::memory_order_acquire);
    const bool v6Only = m_v6Only.load(std::memory_order_acquire);
    long sent;
    if (dualStack || v6Only) {
        if (v6Only && !to.v6) return false;
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(to.port);
        auto* b = reinterpret_cast<uint8_t*>(&addr.sin6_addr);
        if (to.v6) {
            std::memcpy(b, to.ip6, 16);
            addr.sin6_scope_id = to.scope;
        } else {
            std::memcpy(b, kV4MappedPrefix, 12);
            b[12] = uint8_t(to.ip >> 24);
            b[13] = uint8_t(to.ip >> 16);
            b[14] = uint8_t(to.ip >> 8);
            b[15] = uint8_t(to.ip);
        }
        sent = long(sendto(RC_SOCK(fd), static_cast<const char*>(data), int(size), 0,
                           reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    } else {
        if (to.v6) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(to.ip);
        addr.sin_port = htons(to.port);
        sent = long(sendto(RC_SOCK(fd), static_cast<const char*>(data), int(size), 0,
                           reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    }
    return sent == long(size);
}

int UdpSocket::RecvFrom(void* buffer, size_t capacity, NetAddress& from, int timeoutMs) {
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid) return -1;
    const auto stillOpen = [&] { return m_socket.load(std::memory_order_acquire) == fd; };
    // Poll in short slices: a Close() on another thread is noticed within a slice even on
    // platforms where closing the descriptor does not wake a poll() that is already blocked.
    // The shared lock is held only while a syscall on `fd` is actually in flight (a <= 50 ms
    // poll slice, or the recvfrom after it); Close() takes it exclusively before closing.
    int remaining = timeoutMs;
    for (;;) {
        {
            std::shared_lock<std::shared_mutex> lock(m_ioMu);
            if (!stillOpen()) return -1;
            const int slice = (timeoutMs < 0 || remaining > 50) ? 50 : remaining;
#ifdef _WIN32
            WSAPOLLFD pfd{};
            pfd.fd = RC_SOCK(fd);
            pfd.events = POLLRDNORM;
            const int r = WSAPoll(&pfd, 1, slice);
#else
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int r = poll(&pfd, 1, slice);
#endif
            if (r < 0) {
#ifndef _WIN32
                // A50: Android's ART posts signals that interrupt poll(); that is not a socket
                // failure and returning -1 there would drop a perfectly healthy read opportunity.
                if (errno == EINTR) return stillOpen() ? 0 : -1;
#endif
                return -1;
            }
            if (r > 0) {
                // The descriptor was closed underneath us: fail loudly instead of spinning on it.
                if (pfd.revents & POLLNVAL) return -1;
                if (!stillOpen()) return -1;
                sockaddr_storage addr{};
                socklen_t len = sizeof(addr);
#ifdef _WIN32
                const auto n = recvfrom(RC_SOCK(fd), static_cast<char*>(buffer), int(capacity), 0,
                                        reinterpret_cast<sockaddr*>(&addr), &len);
#else
                const auto n = recvfrom(fd, static_cast<char*>(buffer), int(capacity), MSG_DONTWAIT,
                                        reinterpret_cast<sockaddr*>(&addr), &len);
#endif
                if (n >= 0) {
                    if (!FromSockaddr(reinterpret_cast<sockaddr*>(&addr), from)) return 0;
                    return int(n);
                }
                // Only transient receive errors mean "nothing this call" (the caller polls
                // again). Persistent failures (EBADF, ENOTSOCK, ENETDOWN, ...) must surface as
                // -1, or the caller's retry loop spins at 100% CPU on an error that never clears.
#ifdef _WIN32
                const int err = WSAGetLastError();
                const bool transient = err == WSAECONNRESET || err == WSAEMSGSIZE || err == WSAEWOULDBLOCK ||
                                       err == WSAEINTR || err == WSAETIMEDOUT;
#else
                const bool transient = errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                                       errno == ECONNREFUSED || errno == EMSGSIZE;
#endif
                if (transient) return stillOpen() ? 0 : -1;
                return -1;
            }
        }
        // r == 0: slice elapsed without a datagram. A concurrent Close() during the slice
        // also lands here, so check the handle before either timing out or waiting again.
        if (!stillOpen()) return -1;
        if (timeoutMs < 0) continue;
        remaining -= (remaining > 50) ? 50 : remaining;
        if (remaining <= 0) return 0;
    }
}

uint16_t UdpSocket::LocalPort() const {
    std::shared_lock<std::shared_mutex> lock(m_ioMu);
    const SocketHandle fd = m_socket.load(std::memory_order_acquire);
    if (fd == kInvalid) return 0;
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    getsockname(RC_SOCK(fd), reinterpret_cast<sockaddr*>(&addr), &len);
    NetAddress a;
    return FromSockaddr(reinterpret_cast<sockaddr*>(&addr), a) ? a.port : 0;
}

}  // namespace rc
