#include "stream_client.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iterator>
#if defined(__ANDROID__) || defined(__linux__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "rc/discovery.h"
#include "rc/handshake.h"
#include "rc/platform.h"
#include "rc/protocol.h"

// TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.3: connect-failure texts live in the string table
// (strings.cpp) now. They resolve in StatusText() on the caller's thread — see there.
#include "app/strings.h"

namespace rv {

namespace {

// The USB discovery loop drains at most this many announces per wake: an unbounded loop would
// hold m_usbMutex, starve the LAN probe/recv path and block SetUsbNetwork/Stop.
constexpr int kUsbDiscoveryBurst = 64;

const char* SessionPath(const rc::NetAddress& address, bool usb, bool vpn, bool remote) {
    if (usb) return "usb";
    if (!address.valid()) return remote ? "remote" : vpn ? "vpn" : "unknown";
    if (vpn || (!address.v6 && rc::IsCgnat(address.ip))) return "vpn";
    if (!address.v6 && rc::IsPrivateLan(address.ip)) return "lan";
    return remote ? "remote" : "internet";
}

const char* HandshakePathLabel(bool usb, bool vpn, bool remote) {
    if (usb) return "USB";
    if (remote) return "Cloud";
    if (vpn) return "VPN";
    return "LAN";
}

void LogSessionEnd(bool warning, const char* reason, rc::Connection* connection, int64_t nowNs, bool usb, bool vpn,
                   bool remote) {
    if (!connection) {
        const char* path = SessionPath({}, usb, vpn, remote);
        if (warning)
            RC_LOGW("Stream session ended: reason=%s lastReceiveAgeMs=n/a remote=n/a sessionId=n/a bytes=n/a "
                    "packets=n/a rejected=n/a rttMs=n/a path=%s",
                    reason, path);
        else
            RC_LOGI("Stream session ended: reason=%s lastReceiveAgeMs=n/a remote=n/a sessionId=n/a bytes=n/a "
                    "packets=n/a rejected=n/a rttMs=n/a path=%s",
                    reason, path);
        return;
    }
    const rc::NetAddress address = connection->Remote();
    const rc::ConnectionStats stats = connection->Stats();
    const int64_t lastReceiveNs = connection->LastReceiveNs();
    const double lastReceiveAgeMs = double(std::max<int64_t>(0, nowNs - lastReceiveNs)) / 1e6;
    const char* path = SessionPath(address, usb, vpn, remote);
    // bytes and packets are rx/tx; all values come from Connection's existing getters.
    if (warning)
        RC_LOGW("Stream session ended: reason=%s lastReceiveAgeMs=%.1f remote=%s sessionId=%u "
                "bytes=%llu/%llu packets=%llu/%llu rejected=%llu rttMs=%.3f path=%s",
                reason, lastReceiveAgeMs, address.ToString().c_str(), connection->SessionId(),
                static_cast<unsigned long long>(stats.bytesReceived), static_cast<unsigned long long>(stats.bytesSent),
                static_cast<unsigned long long>(stats.packetsReceived),
                static_cast<unsigned long long>(stats.packetsSent),
                static_cast<unsigned long long>(stats.packetsRejected), stats.rttMs, path);
    else
        RC_LOGI("Stream session ended: reason=%s lastReceiveAgeMs=%.1f remote=%s sessionId=%u "
                "bytes=%llu/%llu packets=%llu/%llu rejected=%llu rttMs=%.3f path=%s",
                reason, lastReceiveAgeMs, address.ToString().c_str(), connection->SessionId(),
                static_cast<unsigned long long>(stats.bytesReceived), static_cast<unsigned long long>(stats.bytesSent),
                static_cast<unsigned long long>(stats.packetsReceived),
                static_cast<unsigned long long>(stats.packetsSent),
                static_cast<unsigned long long>(stats.packetsRejected), stats.rttMs, path);
}

thread_local StreamClient* g_activeClientThread = nullptr;

struct ActiveClientThreadGuard {
    StreamClient* prev;
    explicit ActiveClientThreadGuard(StreamClient* self) : prev(g_activeClientThread) {
        g_activeClientThread = self;
    }
    ~ActiveClientThreadGuard() { g_activeClientThread = prev; }
};

}  // namespace

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

void Discovery::Start(const std::string& deviceId, const std::string& deviceName) {
    if (m_running) return;
    m_deviceId = deviceId;
    m_deviceName = deviceName;
    rc::NetInit();
    // Bind the discovery port to also hear periodic announcements; fall back
    // to an ephemeral port (replies to our probes are unicast anyway).
    if (!m_socket.Open(rc::kDiscoveryPort, true, true)) m_socket.Open(0, true);
    m_running = true;
    m_thread = std::thread([this] { Run(); });
}

void Discovery::SetUsbNetwork(uint64_t handle, uint32_t ifIndex) {
    std::lock_guard lock(m_usbMutex);
    if (handle == m_usbHandle && ifIndex == m_usbIndex) return;
    m_usbSocket.Close();
    m_usbHandle = handle;
    m_usbIndex = ifIndex;
    if (!handle || !ifIndex) return;
#ifdef __ANDROID__
    const bool bound = m_usbSocket.Open(0) && m_usbSocket.BindToNetwork(handle);
#else
    const bool bound = false;  // an Android network; elsewhere (test builds) there's none
#endif
    if (!bound) {
        RC_LOGW("USB network: no socket on it");
        m_usbSocket.Close();
        m_usbHandle = 0;
        m_usbIndex = 0;
        return;
    }
    RC_LOGI("USB network: looking for PCs on interface %u", ifIndex);
    m_probeNow = true;
}

void Discovery::Stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    {
        std::lock_guard lock(m_usbMutex);
        m_usbSocket.Close();
        m_usbHandle = 0;
        m_usbIndex = 0;
    }
    m_socket.Close();
}

std::vector<DiscoveredPc> Discovery::List() {
    std::lock_guard lock(m_mutex);
    std::vector<DiscoveredPc> out;
    const int64_t now = rc::NowNs();
    for (auto it = m_pcs.begin(); it != m_pcs.end();) {
        if (now - it->second.lastSeenNs > 12'000'000'000LL) {
            it = m_pcs.erase(it);
        } else {
            out.push_back(it->second);
            ++it;
        }
    }
    return out;
}

// The addresses to ask one by one, from every real network this headset is on.
static std::vector<uint32_t> SweepTargets() {
    constexpr size_t kMaxHosts = 1024;
    std::vector<uint32_t> out;
    auto usable = [](uint32_t ip) { return rc::IsPrivateLan(ip) || (ip >> 16) == ((169u << 8) | 254u); };
    for (const auto& itf : rc::ListInterfaces()) {
        if (itf.isVirtual || !usable(itf.ip)) continue;
        for (const uint32_t h : rc::SubnetHosts(itf.ip, itf.netmask, kMaxHosts)) out.push_back(h);
    }
    if (!out.empty()) return out;
#ifndef _WIN32
    // Newer Android versions can hide the interface list. Asking the system which address it
    // would send from works without sending anything; home networks are nearly always /24.
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return out;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    to.sin_addr.s_addr = htonl((1u << 24) | (1u << 16) | (1u << 8) | 1u);
    sockaddr_in self{};
    socklen_t size = sizeof(self);
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 && getsockname(s, reinterpret_cast<sockaddr*>(&self), &size) == 0) {
        const uint32_t ip = ntohl(self.sin_addr.s_addr);
        if (usable(ip)) out = rc::SubnetHosts(ip, 0xFFFFFF00u, kMaxHosts);
    }
    close(s);
#endif
    return out;
}

void Discovery::Run() {
    uint8_t buf[2048];
    rc::NetAddress from;
    int64_t lastProbe = 0;
    uint32_t nonce = 1;
    std::vector<uint32_t> sweep;
    size_t sweepAt = 0;
    int64_t lastSweep = 0, lastBatch = 0;
    while (m_running) {
        if (m_paused.load(std::memory_order_relaxed)) {
            rc::SleepMs(150);
            continue;
        }
        const int64_t now = rc::NowNs();
        if (m_probeNow.exchange(false) || now - lastProbe > 2'000'000'000LL) {
            lastProbe = now;
            auto probe = rc::BuildProbe({m_deviceId, m_deviceName, nonce++});
            for (const auto& itf : rc::ListInterfaces())
                m_socket.SendTo({itf.broadcast(), rc::kDiscoveryPort}, probe.data(), probe.size());
            m_socket.SendTo(rc::NetAddress::Broadcast(rc::kDiscoveryPort), probe.data(), probe.size());
            // Addresses we know get asked directly each time, so a PC found once stays listed
            // on a network that drops broadcasts.
            std::vector<rc::NetAddress> known;
            {
                std::lock_guard lock(m_mutex);
                known = m_extraTargets;
                for (const auto& [id, pc] : m_pcs) {
                    if (pc.viaUsb) continue;  // probed via AllNodesV6 on m_usbSocket below
                    rc::NetAddress probeAddr = pc.address;
                    probeAddr.port = rc::kDiscoveryPort;
                    known.push_back(probeAddr);
                }
            }
            for (const auto& a : known)
                if (a.valid()) m_socket.SendTo(a, probe.data(), probe.size());
            // Over the cable: every device on that link, which is the PC.
            std::lock_guard lock(m_usbMutex);
            if (m_usbSocket.IsOpen())
                m_usbSocket.SendTo(rc::NetAddress::AllNodesV6(rc::kDiscoveryPort, m_usbIndex), probe.data(), probe.size());
        }
        {
            std::lock_guard lock(m_usbMutex);
            int n;
            int burst = 0;
            while (m_usbSocket.IsOpen() && burst < kUsbDiscoveryBurst &&
                   (n = m_usbSocket.RecvFrom(buf, sizeof(buf), from, 0)) > 0) {
                ++burst;
                rc::DiscoveryAnnounce a;
                if (!rc::ParseAnnounce(buf, size_t(n), a) || !from.IsLinkLocalV6()) continue;
                DiscoveredPc pc;
                pc.serverId = a.serverId;
                pc.name = a.name;
                pc.gpu = a.gpu;
                pc.version = a.version;
                pc.accountName = a.accountName;
                pc.accountLinked = a.accountLinked;
                pc.busy = a.busy;
                pc.address = from;
                pc.address.port = a.streamPort;
                pc.lastSeenNs = rc::NowNs();
                pc.viaUsb = true;
                std::lock_guard pcs(m_mutex);
                // Same 64-entry bound and 12 s expiry prune as the network branch: a forged/looping
                // USB announce cannot grow the known-PC map without limit. Known entries refresh in place.
                for (auto it = m_pcs.begin(); it != m_pcs.end();) {
                    if (now - it->second.lastSeenNs > 12'000'000'000LL) it = m_pcs.erase(it);
                    else ++it;
                }
                const auto knownUsb = m_pcs.find(pc.serverId);
                if (knownUsb == m_pcs.end() && m_pcs.size() >= 64) {
                    // Full: make room by evicting the oldest non-USB entry (expired ones were pruned
                    // above). Fresh USB entries are never displaced by a competing USB probe.
                    auto evict = m_pcs.end();
                    int64_t oldestSeen = INT64_MAX;
                    for (auto it = m_pcs.begin(); it != m_pcs.end(); ++it) {
                        if (it->second.viaUsb) continue;
                        if (it->second.lastSeenNs < oldestSeen) {
                            oldestSeen = it->second.lastSeenNs;
                            evict = it;
                        }
                    }
                    if (evict == m_pcs.end()) continue;
                    m_pcs.erase(evict);
                }
                m_pcs[pc.serverId] = pc;  // the cable wins over any network
            }
        }
        if (m_searching) {
            // Every 30 s while nothing's found, less often once something is. 12 packets per
            // 100 ms: a /24 takes about 2 s, gently enough for any Wi-Fi.
            bool none;
            {
                std::lock_guard lock(m_mutex);
                none = m_pcs.empty();
            }
            if (sweepAt >= sweep.size() && (lastSweep == 0 || now - lastSweep > (none ? 30'000'000'000LL : 120'000'000'000LL))) {
                sweep = SweepTargets();
                sweepAt = 0;
                lastSweep = now;
            }
            if (sweepAt < sweep.size() && now - lastBatch >= 100'000'000LL) {
                lastBatch = now;
                auto probe = rc::BuildProbe({m_deviceId, m_deviceName, nonce});
                for (int i = 0; i < 12 && sweepAt < sweep.size(); i++, sweepAt++)
                    m_socket.SendTo({sweep[sweepAt], rc::kDiscoveryPort}, probe.data(), probe.size());
            }
        } else {
            sweepAt = sweep.size();
        }
        const int n = m_socket.RecvFrom(buf, sizeof(buf), from, 100);
        if (n <= 0) {
            if (n < 0 && m_running) rc::SleepMs(50);
            continue;
        }
        if (!rc::IsLocalSource(from)) continue;
        rc::DiscoveryAnnounce a;
        if (!rc::ParseAnnounce(buf, size_t(n), a)) continue;
        DiscoveredPc pc;
        pc.serverId = a.serverId;
        pc.name = a.name;
        pc.gpu = a.gpu;
        pc.version = a.version;
        pc.accountName = a.accountName;
        pc.accountLinked = a.accountLinked;
        pc.busy = a.busy;
        pc.address = from;
        pc.address.port = a.streamPort;
        pc.lastSeenNs = rc::NowNs();
        pc.viaVpn = !from.v6 && rc::RoutesThroughTunnel(from.ip);
        std::lock_guard lock(m_mutex);
        for (auto it = m_pcs.begin(); it != m_pcs.end();) {
            if (pc.lastSeenNs - it->second.lastSeenNs > 12'000'000'000LL) it = m_pcs.erase(it);
            else ++it;
        }
        // A PC can answer on both. The local network wins as long as it keeps answering.
        const auto known = m_pcs.find(pc.serverId);
        if (known == m_pcs.end() && m_pcs.size() >= 64) continue;
        if (known != m_pcs.end() && pc.viaVpn && !known->second.viaVpn && pc.lastSeenNs - known->second.lastSeenNs < 6'000'000'000LL) continue;
        // And a USB cable wins over both.
        if (known != m_pcs.end() && known->second.viaUsb && pc.lastSeenNs - known->second.lastSeenNs < 6'000'000'000LL) continue;
        m_pcs[pc.serverId] = pc;
    }
}

// ---------------------------------------------------------------------------
// StreamClient
// ---------------------------------------------------------------------------

void StreamClient::Connect(const ConnectTarget& target, const json& hello) {
    if (g_activeClientThread == this) {
        // Joining or overwriting m_thread from inside its own callback would AB-BA deadlock
        // on m_lifecycleMutex or call std::terminate() on the still-joinable m_thread.
        RC_LOGW("StreamClient::Connect ignored on active client thread");
        return;
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    DisconnectLocked();
    m_running = true;
    m_state = State::Connecting;
    {
        std::lock_guard lock(m_mutex);
        m_status = "Connecting to " + target.name + "...";
        m_serverName = target.name;
        m_statusFromConnectTimeout = false;  // a fresh attempt gets fresh texts (StatusText)
        m_diagnosis.clear();
    }
    m_remote = !target.cloudSession.empty();
    m_vpn = !m_remote && target.viaVpn;
    m_usb = !m_remote && target.usbNetwork != 0;
    m_thread = std::thread([this, target = ConnectTarget(target), hello = json(hello)]() mutable {
        struct TargetWipeGuard {
            ConnectTarget& t;
            ~TargetWipeGuard() {
                if (!t.connectSecret.empty()) {
                    rc::crypto::Wipe(t.connectSecret.data(), t.connectSecret.size());
                    t.connectSecret.clear();
                }
                if (!t.sessionToken.empty()) {
                    rc::crypto::Wipe(t.sessionToken.data(), t.sessionToken.size());
                    t.sessionToken.clear();
                }
            }
        } capturedTargetGuard{target};
        Run(target, std::move(hello));
    });
}

void StreamClient::Disconnect() {
    if (g_activeClientThread == this) {
        // Called from a callback on m_thread while another thread may already hold
        // m_lifecycleMutex waiting in m_thread.join(); acquiring m_lifecycleMutex here
        // would AB-BA deadlock. Signal m_thread to exit and let the caller finish teardown.
        m_running.store(false);
        m_state = State::Failed;
        return;
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    DisconnectLocked();
}

void StreamClient::DisconnectLocked() {
    if (m_thread.joinable() && m_thread.get_id() == std::this_thread::get_id()) {
        // Joining ourselves would deadlock, so the thread only stops itself. m_state still has to
        // move off Connected: App::UpdateMode reads it, and a stale Connected there would keep a
        // session alive with nothing behind it. The connection and the stream table are left to
        // the teardown that follows from the render thread - this thread may still be using them.
        m_running.store(false);
        m_state = State::Failed;
        return;
    }
    const bool wasRunning = m_running.exchange(false);
    if (wasRunning) {
        {
            std::lock_guard lock(m_mutex);
            if (m_connection) m_connection->SendDisconnect();
        }
        if (m_thread.joinable()) m_thread.join();
        m_socket.Close();
    } else if (m_thread.joinable()) {
        m_thread.join();
        m_socket.Close();
    }
    std::lock_guard lock(m_mutex);
    if (m_connection)
        LogSessionEnd(false, "local-close", m_connection.get(), rc::NowNs(), IsUsb(), IsVpn(), IsRemote());
    m_connection.reset();
    std::lock_guard sl(m_streamsMutex);
    m_streams.clear();
    m_pendingKeyframe.clear();
    m_feedbackNow = false;
    if (m_state != State::Failed) m_state = State::Idle;
}

std::string StreamClient::StatusText() {
    std::lock_guard lock(m_mutex);
    // TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.3: the connect-timeout text resolves through the
    // string table here, on the caller's (main) thread — Tr() on the network thread would
    // race SetLanguage on the UI thread. The PC's optional diagnosis short code (server.info
    // "diagnosis", stored by SetDiagnosis) names the reason the PC knows about; it wins when
    // we have a string for it. Without a code (or with an unknown one) the text follows the
    // path we tried: USB / VPN / LAN / remote. Old PCs send no code and get exactly the texts
    // this build used to hard-code.
    if (m_statusFromConnectTimeout && m_state == State::Failed) {
        if (!m_diagnosis.empty()) {
            const std::string diagKey = std::string("computers.diag.") + m_diagnosis;
            const char* localized = Tr(diagKey.c_str());
            if (diagKey != localized) return localized;  // Tr() echoes unknown keys back
        }
        // Same path order the hard-coded chain used to follow.
        const char* key = "computers.timeout.lan";
        if (m_usb)
            key = "computers.timeout.usb";
        else if (m_vpn)
            key = "computers.timeout.vpn";
        else if (m_remote) key = m_peers.empty() ? "computers.timeout.remoteOffline" : "computers.timeout.remoteNoDirect";
        return Tr(key);
    }
    if (m_status == "The PC ended the session.") return Tr("notice.pcEndedSession");
    if (m_status == "The PC refused the connection.") return Tr("notice.pcRefused");
    if (m_status == "Connection lost.") return Tr("notice.connectionLost");
    if (m_status == "Network unavailable") return Tr("notice.networkUnavailable");
    if (m_status == "Connected") return Tr("net.connected");
    static constexpr char kConnectingPrefix[] = "Connecting to ";
    static constexpr char kConnectingSuffix[] = "...";
    constexpr size_t kPrefixLen = sizeof(kConnectingPrefix) - 1;
    constexpr size_t kSuffixLen = sizeof(kConnectingSuffix) - 1;
    if (m_status.size() >= kPrefixLen + kSuffixLen &&
        m_status.compare(0, kPrefixLen, kConnectingPrefix, kPrefixLen) == 0 &&
        m_status.compare(m_status.size() - kSuffixLen, kSuffixLen, kConnectingSuffix, kSuffixLen) == 0) {
        const std::string name = m_status.substr(kPrefixLen, m_status.size() - kPrefixLen - kSuffixLen);
        std::string out = Tr("computers.connectingToEllipsis");
        if (const size_t pos = out.find("{name}"); pos != std::string::npos) {
            out.replace(pos, 6, name);
        }
        return out;
    }
    return m_status;
}

std::string StreamClient::ServerName() {
    std::lock_guard lock(m_mutex);
    return m_serverName;
}

void StreamClient::SendControl(const json& message) {
    std::string payload;
    try {
        payload = message.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (...) {
        return;
    }
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->SendControl(payload);
}

size_t StreamClient::SendQueueChunks() {
    std::lock_guard lock(m_mutex);
    return m_connection ? m_connection->SendQueueChunks() : 0;
}

void StreamClient::SendBody(const rc::BodyTrackingPayload& b) {
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->Send(rc::PacketType::BodyTracking, &b, sizeof(b));
}

void StreamClient::SendFace(const rc::FaceTrackingPayload& f) {
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->Send(rc::PacketType::FaceTracking, &f, sizeof(f));
}

void StreamClient::SendHandSkeleton(const rc::HandSkeletonPayload& h) {
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->Send(rc::PacketType::HandSkeleton, &h, sizeof(h));
}

void StreamClient::SendTracking(const rc::TrackingPayload& t, const rc::GazePayload* gaze, const rc::BatteryPayload* battery,
                                const rc::ControllerAimPayload* aim) {
    std::lock_guard lock(m_mutex);
    if (!m_connection) return;
    // Each part sits at a fixed offset, so the ones before it are sent even when empty
    // (zeros: no gaze, a battery block without its magic).
    constexpr size_t kBattery = sizeof(rc::GazePayload), kAim = kBattery + sizeof(rc::BatteryPayload);
    uint8_t extension[kAim + sizeof(rc::ControllerAimPayload)]{};
    if (gaze) std::memcpy(extension, gaze, sizeof(*gaze));
    if (battery) std::memcpy(extension + kBattery, battery, sizeof(*battery));
    if (aim) std::memcpy(extension + kAim, aim, sizeof(*aim));
    const size_t size = aim ? sizeof(extension) : battery ? kAim : gaze ? kBattery : 0;
    if (size) m_connection->Send2(rc::PacketType::Tracking, &t, sizeof(t), extension, size);
    else m_connection->Send(rc::PacketType::Tracking, &t, sizeof(t));
}

void StreamClient::SendPointer(const rc::PointerPayload& p) {
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->Send(rc::PacketType::Pointer, &p, sizeof(p));
}

void StreamClient::SendAudio(const uint8_t* data, size_t size) {
    if (!data || size == 0) return;
    std::lock_guard lock(m_mutex);
    if (m_connection) m_connection->Send(rc::PacketType::Audio, data, size);
}

rc::ConnectionStats StreamClient::Stats() {
    std::lock_guard lock(m_mutex);
    return m_connection ? m_connection->Stats() : rc::ConnectionStats{};
}

int64_t StreamClient::ClockOffsetNs() {
    std::lock_guard lock(m_mutex);
    return m_connection ? m_connection->ClockOffsetNs() : 0;
}

bool StreamClient::HasClockOffset() {
    std::lock_guard lock(m_mutex);
    return m_connection && m_connection->HasClockOffset();
}

void StreamClient::RequestKeyframe(uint8_t streamId) {
    std::lock_guard lock(m_streamsMutex);
    m_pendingKeyframe[streamId] = true;
    m_feedbackNow = true;
}

void StreamClient::DelayTracker::Add(int64_t delayNs, int64_t nowNs) {
    // A new one-second bucket. After a pause, start over: the path may have changed.
    if (bucket < 0 || nowNs - bucketStartNs > 2'000'000'000LL) {
        std::fill(std::begin(bucketMin), std::end(bucketMin), INT64_MAX);
        bucket = 0;
        bucketStartNs = nowNs;
    } else if (nowNs - bucketStartNs >= 1'000'000'000LL) {
        bucket = (bucket + 1) % kBuckets;
        bucketMin[bucket] = INT64_MAX;
        bucketStartNs = nowNs;
    }
    bucketMin[bucket] = std::min(bucketMin[bucket], delayNs);
    const int64_t base = *std::min_element(std::begin(bucketMin), std::end(bucketMin));
    lastBaseNs = base;  // A81 M3: record only, for the local log; sumNs/count below are untouched
    sumNs += double(delayNs - base);
    count++;
}

float StreamClient::DelayTracker::TakeQueueMs() {
    if (!count) return -1.f;
    const float ms = float(sumNs / count / 1e6);
    sumNs = 0;
    count = 0;
    return ms;
}

void StreamClient::SetLastGoodFrame(uint8_t streamId, uint32_t frame) {
    std::lock_guard lock(m_streamsMutex);
    m_streams[streamId].lastGoodFrame = frame;
}

void StreamClient::ResetStream(uint8_t streamId) {
    std::lock_guard lock(m_streamsMutex);
    ++m_streamGenerations[streamId];
    m_streams.erase(streamId);
    m_pendingKeyframe[streamId] = true;
    m_feedbackNow = true;
}

void StreamClient::DropStream(uint8_t streamId) {
    std::lock_guard lock(m_streamsMutex);
    ++m_streamGenerations[streamId];
    m_streams.erase(streamId);
    m_pendingKeyframe.erase(streamId);
}

void StreamClient::ReportDecode(uint8_t streamId, double decodeMs, double latencyMs) {
    std::lock_guard lock(m_streamsMutex);
    auto& s = m_streams[streamId];
    s.decodeMs = decodeMs;
    s.latencyMs = latencyMs;
}
void StreamClient::SetDecodeQuantiles(bool on) {
    std::lock_guard lock(m_decodeMutex);
    m_decodeQuantilesOn.store(on, std::memory_order_relaxed);
    if (!on) {
        m_decodeIdx = 0;
        m_decodeCount = 0;
    }
}

void StreamClient::FeedDecodeSample(double decodeMs) {
    if (!m_decodeQuantilesOn.load(std::memory_order_relaxed)) return;
    uint32_t us = 0;
    if (!SanitizeDecodeSampleUs(decodeMs, us)) return;
    std::lock_guard lock(m_decodeMutex);
    if (!m_decodeQuantilesOn.load(std::memory_order_relaxed)) return;
    const uint32_t idx = uint32_t(m_decodeIdx++ % kDecodeRing);
    m_decodeRing[idx] = us;
    m_decodeCount = std::min<uint32_t>(m_decodeCount + 1, uint32_t(kDecodeRing));
}

std::pair<double, double> StreamClient::TakeDecodeQuantiles() {
    std::vector<double> samples;
    {
        std::lock_guard lock(m_decodeMutex);
        if (!m_decodeQuantilesOn.load(std::memory_order_relaxed) || m_decodeCount == 0) return {-1.0, -1.0};
        const uint32_t count = std::min<uint32_t>(m_decodeCount, uint32_t(kDecodeRing));
        samples.reserve(count);
        const uint32_t start = m_decodeIdx - count;
        for (uint32_t k = 0; k < count; ++k) {
            samples.push_back(double(m_decodeRing[(start + k) % kDecodeRing]) / 1000.0);
        }
        m_decodeCount = 0;
    }
    if (samples.empty()) return {-1.0, -1.0};
    std::sort(samples.begin(), samples.end());
    const double p50 = samples[size_t((samples.size() - 1) * 50 / 100)];
    const double p95 = samples[size_t((samples.size() - 1) * 95 / 100)];
    return {p50, p95};
}

StreamClient::DecodeQuantiles StreamClient::PeekDecodeQuantiles() {
    std::vector<double> samples;
    {
        std::lock_guard lock(m_decodeMutex);
        if (!m_decodeQuantilesOn.load(std::memory_order_relaxed) || m_decodeCount == 0) return {};
        const uint32_t count = std::min<uint32_t>(m_decodeCount, uint32_t(kDecodeRing));
        samples.reserve(count);
        const uint32_t start = m_decodeIdx - count;
        for (uint32_t k = 0; k < count; ++k) {
            samples.push_back(double(m_decodeRing[(start + k) % kDecodeRing]) / 1000.0);
        }
    }
    if (samples.empty()) return {};
    std::sort(samples.begin(), samples.end());
    DecodeQuantiles q{};
    q.p50 = samples[size_t((samples.size() - 1) * 50 / 100)];
    q.p95 = samples[size_t((samples.size() - 1) * 95 / 100)];
    q.p99 = samples[size_t((samples.size() - 1) * 99 / 100)];
    return q;
}


void StreamClient::OnPacket(rc::PacketType type, const uint8_t* payload, size_t size) {
    if (!payload) return;
    switch (type) {
        case rc::PacketType::Video:
        case rc::PacketType::VideoParity: {
            const size_t minSize =
                type == rc::PacketType::Video ? sizeof(rc::VideoFragmentHeader) : sizeof(rc::VideoParityHeader);
            if (size < minSize) return;
            const uint8_t streamId = payload[0];
            if (streamId >= rc::kMaxStreams) return;
            std::shared_ptr<rc::VideoReassembler> r;
            {
                std::lock_guard lock(m_streamsMutex);
                auto& s = m_streams[streamId];
                const uint64_t gen = m_streamGenerations[streamId];
                if (!s.reassembler) {
                    s.generation = gen;
                    s.reassembler = std::make_shared<rc::VideoReassembler>([this, gen](rc::ReceivedFrame&& f) {
                        int64_t sentNs = 0;  // PC clock: when the PC finished encoding (and sent) the frame
                        if (f.streamId == rc::kVrStreamId && f.metadata.size() >= sizeof(rc::VrFrameMetadata)) {
                            rc::VrFrameMetadata m;
                            std::memcpy(&m, f.metadata.data(), sizeof(m));
                            sentNs = m.pcEncodeEndNs;
                        } else if (f.streamId != rc::kVrStreamId &&
                                   f.metadata.size() >= sizeof(rc::DesktopFrameMetadata)) {
                            rc::DesktopFrameMetadata m;
                            std::memcpy(&m, f.metadata.data(), sizeof(m));
                            sentNs = m.pcEncodeEndNs;
                        }
                        {
                            std::lock_guard lock(m_streamsMutex);
                            const auto it = m_streams.find(f.streamId);
                            if (it == m_streams.end() || it->second.generation != gen) return;
                            if (sentNs) {
                                // First fragment: how late the frame started arriving is the queue in front of
                                // it. Its own transfer time (large frames on a slow link) isn't a queue.
                                it->second.delay.Add(f.firstFragmentNs - sentNs, f.completeNs);
                            }
                        }
                        if (m_cb.onVideoFrame) m_cb.onVideoFrame(std::move(f));
                    });
                }
                r = s.reassembler;
            }
            if (type == rc::PacketType::Video)
                r->HandleFragment(payload, size);
            else
                r->HandleParity(payload, size);
            if (r->HasPendingLoss()) {
                m_feedbackNow.store(true, std::memory_order_relaxed);
            }
            break;
        }
        case rc::PacketType::Audio:
            if (m_cb.onAudio) m_cb.onAudio(payload, size);
            break;
        case rc::PacketType::Haptics:
            if (size >= sizeof(rc::HapticsPayload) && m_cb.onHaptics) {
                rc::HapticsPayload h;
                std::memcpy(&h, payload, sizeof(h));
                m_cb.onHaptics(h);
            }
            break;
        default:
            break;
    }
}

bool StreamClient::PollReassemblyTimeouts(int64_t nowNs) {
    bool anyLost = false;
    {
        std::lock_guard lock(m_streamsMutex);
        for (auto& [id, s] : m_streams) {
            if (!s.reassembler) continue;
            const int64_t expireNs = StreamReassemblyExpireNs(id, m_remote, m_vpn);
            if (s.reassembler->Expire(nowNs, expireNs)) {
                m_pendingKeyframe[id] = true;
                anyLost = true;
            }
        }
    }
    if (anyLost) {
        m_feedbackNow.store(true, std::memory_order_relaxed);
    }
    return anyLost;
}

void StreamClient::SendFeedback() {
    const int64_t now = rc::NowNs();  // shared by the feedback window and the 1 s diagnostic log
    std::vector<rc::VideoFeedbackPayload> feedback;
    bool emitRxDiag = false;
    double rxDiagSecs = 0.0;
    uint64_t rxDiagBytes = 0;
    uint32_t rxDiagFragRecv = 0, rxDiagFragRecovered = 0, rxDiagFragLost = 0, rxDiagFramesLost = 0;
    uint32_t rxDiagQueueSamples = 0, rxDiagDecodeSamples = 0, rxDiagNetworkSamples = 0, rxDiagLatencySamples = 0;
    double rxDiagQueueMs = 0.0, rxDiagDecodeMs = 0.0, rxDiagNetworkMs = 0.0, rxDiagLatencyMs = 0.0;
    double rxDiagBaseMs = 0.0;
    bool rxDiagBaseSeen = false;
    {
        std::lock_guard lock(m_streamsMutex);
        const int64_t windowNs = std::max<int64_t>(now - m_lastFeedbackNs, 1'000'000);
        m_lastFeedbackNs = now;
        for (auto& [id, s] : m_streams) {
            if (!s.reassembler) continue;
            const int64_t expireNs = StreamReassemblyExpireNs(id, m_remote, m_vpn);
            const bool lost = s.reassembler->Expire(now, expireNs);
            const auto st = s.reassembler->TakeStats();
            rc::VideoFeedbackPayload fb{};
            fb.streamId = id;
            fb.requestKeyframe = (lost || st.framesLost > 0 || m_pendingKeyframe[id]) ? 1 : 0;
            m_pendingKeyframe[id] = false;
            fb.lastCompleteFrame = s.reassembler->LastCompleteFrame();
            fb.lastGoodFrame = s.lastGoodFrame;
            fb.queueDelayMs = s.delay.TakeQueueMs();
            fb.framesLost = st.framesLost;
            fb.fragmentsReceived = st.fragmentsReceived;
            fb.fragmentsRecovered = st.fragmentsRecovered;
            fb.fragmentsLost = st.fragmentsLost;
            fb.decodeMs = float(s.decodeMs);
            fb.networkMs = st.framesComplete ? float(st.spreadMsSum / st.framesComplete) : 0.f;
            fb.totalLatencyMs = float(s.latencyMs);
            const uint64_t kbps = uint64_t(st.bytesReceived) * 8000ULL / uint64_t(windowNs / 1000);  // bits/ms = kbps
            fb.receivedKbps = uint32_t(std::min<uint64_t>(kbps, UINT32_MAX));

            // Diagnostics only: fold this feedback window into the VR receive-side totals.
            // All values come from st/fb that already exist; nothing here changes what is sent.
            if (id == rc::kVrStreamId) {
                m_rxDiagBytes += st.bytesReceived;
                m_rxDiagFragRecv += st.fragmentsReceived;
                m_rxDiagFragRecovered += st.fragmentsRecovered;
                m_rxDiagFragLost += st.fragmentsLost;
                m_rxDiagFramesLost += st.framesLost;
                if (fb.queueDelayMs >= 0.f) {
                    const uint32_t queueWeight = st.framesComplete > 0 ? st.framesComplete : 1u;
                    AccumulateWeightedDiagSample(m_rxDiagQueueMs, m_rxDiagQueueSamples,
                                                 double(fb.queueDelayMs), queueWeight);
                    m_rxDiagBaseMs = double(s.delay.lastBaseNs) / 1e6;
                    m_rxDiagBaseSeen = true;
                }
                if (st.framesComplete > 0) {
                    const uint32_t frameWeight = st.framesComplete;
                    AccumulateWeightedDiagSample(m_rxDiagDecodeMs, m_rxDiagDecodeSamples, fb.decodeMs, frameWeight);
                    AccumulateWeightedDiagSample(m_rxDiagNetworkMs, m_rxDiagNetworkSamples, fb.networkMs, frameWeight);
                    AccumulateWeightedDiagSample(m_rxDiagLatencyMs, m_rxDiagLatencySamples, fb.totalLatencyMs, frameWeight);
                    m_rxDiagSamples += frameWeight;
                }
            }
            feedback.push_back(fb);
        }
        for (auto& [id, pending] : m_pendingKeyframe) {
            const auto it = m_streams.find(id);
            if (pending && (it == m_streams.end() || !it->second.reassembler)) {
                rc::VideoFeedbackPayload fb{};
                fb.streamId = id;
                fb.requestKeyframe = 1;
                fb.queueDelayMs = -1;
                feedback.push_back(fb);
                pending = false;
            }
        }
        const bool rxDiagActive =
            m_rxDiagSamples || m_rxDiagBytes || m_rxDiagFragRecv || m_rxDiagFragRecovered || m_rxDiagFragLost ||
            m_rxDiagFramesLost || m_rxDiagQueueSamples;
        if (!rxDiagActive) {
            m_rxDiagStartNs = now;
        } else if (now - m_rxDiagStartNs >= 1'000'000'000LL) {
            emitRxDiag = true;
            rxDiagSecs = double(now - m_rxDiagStartNs) / 1e9;
            rxDiagBytes = m_rxDiagBytes;
            rxDiagFragRecv = m_rxDiagFragRecv;
            rxDiagFragRecovered = m_rxDiagFragRecovered;
            rxDiagFragLost = m_rxDiagFragLost;
            rxDiagFramesLost = m_rxDiagFramesLost;
            rxDiagQueueSamples = m_rxDiagQueueSamples;
            rxDiagDecodeSamples = m_rxDiagDecodeSamples;
            rxDiagNetworkSamples = m_rxDiagNetworkSamples;
            rxDiagLatencySamples = m_rxDiagLatencySamples;
            rxDiagQueueMs = m_rxDiagQueueMs;
            rxDiagDecodeMs = m_rxDiagDecodeMs;
            rxDiagNetworkMs = m_rxDiagNetworkMs;
            rxDiagLatencyMs = m_rxDiagLatencyMs;
            rxDiagBaseMs = m_rxDiagBaseMs;
            rxDiagBaseSeen = m_rxDiagBaseSeen;
            m_rxDiagStartNs = now;
            m_rxDiagBytes = m_rxDiagFragRecv = m_rxDiagFragRecovered = m_rxDiagFragLost = 0;
            m_rxDiagFramesLost = m_rxDiagSamples = m_rxDiagQueueSamples = 0;
            m_rxDiagDecodeSamples = m_rxDiagNetworkSamples = m_rxDiagLatencySamples = 0;
            m_rxDiagQueueMs = m_rxDiagDecodeMs = m_rxDiagNetworkMs = m_rxDiagLatencyMs = 0;
            m_rxDiagBaseMs = 0;
            m_rxDiagBaseSeen = false;
        }
    }

    // Once per second: log the VR receive side locally, so logcat alone is a complete chain.
    if (emitRxDiag) {
        const uint32_t fragTotal = rxDiagFragRecv + rxDiagFragRecovered + rxDiagFragLost;
        const double lossPct = fragTotal ? double(rxDiagFragLost) * 100.0 / fragTotal : 0.0;
        // A81 M3: trailing field = what the relative queue is measured against (raw
        // cross-clock base; a large negative is the clock offset, not a bug). Appended
        // last so the leading fields stay byte-for-byte for "rc vr rx 1s" greps.
        char baseBuf[24];
        if (rxDiagBaseSeen) snprintf(baseBuf, sizeof(baseBuf), "%.1f", rxDiagBaseMs);
        else snprintf(baseBuf, sizeof(baseBuf), "n/a");
        const uint32_t framesLostRate =
            rxDiagFramesLost ? std::max<uint32_t>(1u, uint32_t(double(rxDiagFramesLost) / rxDiagSecs + 0.5)) : 0u;
        const double queueAvgMs = rxDiagQueueSamples ? (rxDiagQueueMs / rxDiagQueueSamples) : 0.0;
        const double decodeAvgMs = rxDiagDecodeSamples ? (rxDiagDecodeMs / rxDiagDecodeSamples) : 0.0;
        const double networkAvgMs = rxDiagNetworkSamples ? (rxDiagNetworkMs / rxDiagNetworkSamples) : 0.0;
        const double latencyAvgMs = rxDiagLatencySamples ? (rxDiagLatencyMs / rxDiagLatencySamples) : 0.0;
        // 1 Hz volume: Debug under the PC log policy ("log.control"); it still reaches
        // the file at the default full level. Format string untouched (contract-pinned).
        RC_LOGD("rc vr rx 1s: %.1f Mbps in, loss %.1f%% (%u frags lost of %u, FEC recovered %u), "
                "%u frames lost/s, queue %.1f ms, decode %.1f ms, net spread %.1f ms, total latency %.1f ms, "
                "delayBase %s ms",
                double(rxDiagBytes) * 8.0 / rxDiagSecs / 1e6, lossPct,
                rxDiagFragLost, fragTotal, rxDiagFragRecovered,
                framesLostRate,
                queueAvgMs, decodeAvgMs, networkAvgMs, latencyAvgMs,
                baseBuf);
        // R3: the quantiles window is defined by TakeDecodeQuantiles' exchange alone; a second
        // 1 Hz reset here would beat against it and drop samples.
    }

    std::lock_guard lock(m_mutex);
    if (!m_connection) return;
    for (const auto& fb : feedback) m_connection->Send(rc::PacketType::VideoFeedback, &fb, sizeof(fb));
}

// "registered" messages from the rendezvous list every address the PC can be
// reached on: where the server saw it, plus its LAN / IPv6 / router-mapped addresses.
void StreamClient::HandleRendezvous(const uint8_t* data, size_t size, const rc::NetAddress& from,
                                  const ConnectTarget& target) {
    if (!data || size <= 4) return;
    if (!IsAllowedRendezvousSource(from, target.rendezvous)) return;
    json j;
    try {
        j = json::parse(reinterpret_cast<const char*>(data) + 4, reinterpret_cast<const char*>(data) + size);
    } catch (...) {
        return;
    }
    std::vector<std::string> list;
    if (!ParseRendezvousPeers(j, target.cloudSession, list)) return;
    std::lock_guard lock(m_mutex);
    m_rvRegistered = true;
    for (const auto& s : list) {
        rc::NetAddress a;
        if (!rc::NetAddress::ParseLiteralEndpoint(s, a) || (a.v6 && !m_socket.DualStack())) continue;
        bool known = false;
        for (const auto& p : m_peers) known |= p == a;
        if (!known && m_peers.size() < 32) {
            m_peers.push_back(a);
            RC_LOGI("Rendezvous: PC address %s", a.ToString().c_str());
        }
    }
}

namespace {

// Path preference: same LAN beats a direct internet path (public IPv4 or global IPv6),
// which beats a VPN overlay such as Tailscale (which may itself relay).
int PathRank(const rc::NetAddress& a) {
    if (!a.v6 && rc::IsPrivateLan(a.ip)) return 3;
    if (!a.v6 && rc::IsCgnat(a.ip)) return 1;
    return 2;
}

// Where the PC can reach us: LAN adapters and global IPv6 addresses.
json OwnCandidates(uint16_t port, bool dualStack) {
    json out = json::array();
    for (const auto& itf : rc::ListInterfaces())
        if (!itf.isVirtual) out.push_back(rc::NetAddress{itf.ip, port}.ToString());
    if (dualStack)
        for (const auto& a : rc::ListGlobalIpv6(port)) out.push_back(a.ToString());
    return out;
}

// Neighbouring ports of a public IPv4 endpoint: routers that allocate ports
// sequentially give the PC-facing mapping a port close to the one the server saw.
void SendWithPortGuesses(rc::UdpSocket& s, const rc::NetAddress& a, const std::vector<uint8_t>& bytes, bool guess) {
    s.SendTo(a, bytes.data(), bytes.size());
    if (!guess || a.v6 || rc::IsPrivateLan(a.ip)) return;
    for (int d : {1, 2, 3, 4, -1}) {
        uint16_t candPort = 0;
        if (!GuessNeighborPort(a.port, d, candPort)) continue;
        rc::NetAddress q = a;
        q.port = candPort;
        s.SendTo(q, bytes.data(), bytes.size());
    }
}

void WipeString(std::string& s) {
    if (!s.empty()) {
        rc::crypto::Wipe(s.data(), s.size());
        s.clear();
    }
}

template <class Fn>
struct ScopeGuard {
    Fn fn;
    ~ScopeGuard() { fn(); }
};
template <class Fn>
ScopeGuard(Fn) -> ScopeGuard<Fn>;

}  // namespace

void StreamClient::Run(ConnectTarget target, json hello) {
    ActiveClientThreadGuard threadGuard(this);
    auto wipeTargetSecrets = [&target] {
        WipeString(target.connectSecret);
        WipeString(target.sessionToken);
    };
    ScopeGuard targetSecretsGuard{wipeTargetSecrets};
#ifdef __ANDROID__
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort
#endif
    rc::NetInit();
    if (!m_socket.Open(0)) {
        std::lock_guard lock(m_mutex);
        m_status = "Network unavailable";
        m_state = State::Failed;
        return;
    }
    m_socket.SetBuffers(4 << 20, 16 << 20);
    m_socket.SetTos(0x88);
    // Over the cable, through its network: the default one (Wi-Fi) can't reach a link-local address.
#ifdef __ANDROID__
    if (m_usb && !m_socket.BindToNetwork(target.usbNetwork)) RC_LOGW("USB network: couldn't bind the stream to it");
#endif
    {
        std::lock_guard lock(m_mutex);
        m_peers.clear();
        m_rvRegistered = false;
    }

    auto keys = rc::crypto::KeyPair::Generate();
    ScopeGuard secretKeyGuard{[&keys] { rc::crypto::Wipe(keys.secretKey.data(), keys.secretKey.size()); }};
    uint8_t nonceBytes[16];
    rc::RandomBytes(nonceBytes, sizeof(nonceBytes));
    const std::string nonce = rc::HexEncode(nonceBytes, sizeof(nonceBytes));
    rc::crypto::Wipe(nonceBytes, sizeof(nonceBytes));
    hello["nonce"] = nonce;
    if (m_hasIdentity) {
        const auto id = rc::crypto::IdentityPublicKey(m_identity);
        const auto sig = rc::crypto::SignConnection(m_identity, keys.publicKey, nonce);
        hello["deviceKey"] = rc::HexEncode(id.data(), id.size());
        hello["deviceSig"] = rc::HexEncode(sig.data(), sig.size());
    }
    if (m_remote) {
        hello["cloudSession"] = target.cloudSession;
        hello["proof"] = rc::HelloProof(target.connectSecret, keys.publicKey);
    }
    rc::HandshakePacket hp;
    hp.type = rc::PacketType::Hello;
    hp.publicKey = keys.publicKey;
    hp.json = hello.dump(-1, ' ', false, json::error_handler_t::replace);
    const auto helloBytes = rc::BuildHandshake(hp);
    std::string expectedWelcomeProof;
    // Remote sessions: tell the rendezvous where we can be reached; it passes that to the
    // PC (which punches toward us) and gives us the PC's addresses. Nothing is relayed.
    std::string registerMsg;
    json ownCandidates;
    if (m_remote) {
        ownCandidates = OwnCandidates(m_socket.LocalPort(), m_socket.DualStack());
        registerMsg = "RCRV" + json{{"op", "register"},
                                    {"session", target.cloudSession},
                                    {"role", 1},
                                    {"token", target.sessionToken},
                                    {"candidates", ownCandidates}}
                                   .dump(-1, ' ', false, json::error_handler_t::replace);
    }
    auto wipeHandshakeSecrets = [&] {
        rc::crypto::Wipe(keys.secretKey.data(), keys.secretKey.size());
        WipeString(registerMsg);
        wipeTargetSecrets();
    };
    ScopeGuard handshakeSecretsGuard{wipeHandshakeSecrets};
    const char* pathLabel = HandshakePathLabel(m_usb, m_vpn, m_remote);
    RC_LOGI("Handshake start: path=%s target='%s' direct=%s rendezvous=%zu localPort=%u dualStack=%d", pathLabel,
            target.name.c_str(), target.direct.valid() ? target.direct.ToString().c_str() : "none",
            target.rendezvous.size(), unsigned(m_socket.LocalPort()), int(m_socket.DualStack()));
    if (m_remote) {
        RC_LOGI("Remote connect: own addresses %s",
                ownCandidates.dump(-1, ' ', false, json::error_handler_t::replace).c_str());
        for (const auto& rv : target.rendezvous) RC_LOGI("Remote connect: rendezvous %s", rv.ToString().c_str());
        for (const auto& a : target.pcLocalAddrs) RC_LOGI("Remote connect: PC address from the server %s", a.ToString().c_str());
    }

    uint8_t buf[2048];
    rc::NetAddress from;
    const int64_t start = rc::NowNs();
    int64_t lastHello = 0, lastRegister = 0;
    int64_t deadline = start + (m_remote ? 25'000'000'000LL : 15'000'000'000LL);
    decltype(keys.publicKey) serverPublicKey{};
    bool loggedPendingApproval = false;

    // ---- handshake ----
    while (m_running && !m_connection) {
        const int64_t now = rc::NowNs();
        if (now > deadline) {
            std::lock_guard lock(m_mutex);
            RC_LOGW("Connect timed out (path=%s, elapsedMs=%.0f, registered with the rendezvous: %d, PC addresses: %zu)",
                    pathLabel, double(now - start) / 1e6, int(m_rvRegistered), m_peers.size());
            // TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.3: the timeout text used to be hard-coded
            // English here. It is a string-table key now ("computers.timeout.*", or the PC's
            // "computers.diag.*" when server.info carried a diagnosis short code), resolved
            // in StatusText() — Tr() here would race SetLanguage on the UI thread.
            m_statusFromConnectTimeout = true;
            m_state = State::Failed;
            return;
        }
        if (m_remote) {
            bool registered;
            {
                std::lock_guard lock(m_mutex);
                registered = m_rvRegistered;
            }
            if (now - lastRegister > (registered ? 3'000'000'000LL : 300'000'000LL)) {
                lastRegister = now;
                for (const auto& rv : target.rendezvous)
                    if (!rv.v6 || m_socket.DualStack()) m_socket.SendTo(rv, registerMsg.data(), registerMsg.size());
            }
        }
        if (now - lastHello > 200'000'000LL) {
            lastHello = now;
            const bool early = now - start < 10'000'000'000LL;
            if (target.direct.valid()) m_socket.SendTo(target.direct, helloBytes.data(), helloBytes.size());
            for (const auto& a : target.pcLocalAddrs)
                if (!a.v6 || m_socket.DualStack()) SendWithPortGuesses(m_socket, a, helloBytes, false);
            std::vector<rc::NetAddress> peers;
            {
                std::lock_guard lock(m_mutex);
                peers = m_peers;
            }
            for (const auto& a : peers) SendWithPortGuesses(m_socket, a, helloBytes, early);
        }
        const int n = m_socket.RecvFrom(buf, sizeof(buf), from, 20);
        if (n <= 0) {
            if (n < 0 && m_running) rc::SleepMs(5);
            continue;
        }
        if (n >= 4 && std::memcmp(buf, "RCRV", 4) == 0) {
            size_t prevPeers = 0;
            {
                std::lock_guard lock(m_mutex);
                prevPeers = m_peers.size();
            }
            HandleRendezvous(buf, size_t(n), from, target);
            size_t nextPeers = 0;
            {
                std::lock_guard lock(m_mutex);
                nextPeers = m_peers.size();
            }
            if (nextPeers > prevPeers) lastHello = 0;  // punch newly learned PC addresses immediately
            continue;
        }
        rc::HandshakePacket reply;
        if (!rc::ParseHandshake(buf, size_t(n), reply)) continue;
        if (reply.type == rc::PacketType::Reject) {
            std::vector<rc::NetAddress> peersSnapshot;
            {
                std::lock_guard lock(m_mutex);
                peersSnapshot = m_peers;
            }
            if (!IsKnownCandidateEndpoint(from, target.direct, target.pcLocalAddrs, peersSnapshot)) {
                RC_LOGW("Ignoring Reject from unknown source %s", from.ToString().c_str());
                continue;
            }
            json r;
            try {
                r = json::parse(reply.json);
            } catch (...) {
            }
            const std::string reason = JsonStrField(r, "reason");
            const std::string rejectMessage = JsonStrField(r, "message", "The PC refused the connection.");
            // Remote rendezvous puts the target PC's LAN IPv4 into m_peers alongside its public
            // candidates, so a same-subnet IP collision cannot be trusted even after rendezvous.
            const bool trustedRemotePeer = (from.v6 || !rc::IsPrivateLan(from.ip)) &&
                                           IsKnownCandidateEndpoint(from, {}, {}, peersSnapshot);
            std::lock_guard lock(m_mutex);
            // "approval_conflict": another identity is asking under this headset's name, so the PC
            // keeps its approval bound to that one. Wait exactly like a pending approval instead of
            // giving up - once the user settles it on the PC, the retry connects on its own.
            if ((reason == "pending_approval" || reason == "approval_conflict") &&
                (!m_remote || (target.direct.valid() && from == target.direct) || trustedRemotePeer)) {
                if (!loggedPendingApproval) {
                    loggedPendingApproval = true;
                    RC_LOGI("Handshake waiting for PC approval from %s (path=%s, reason=%s)",
                            from.ToString().c_str(), pathLabel, reason.c_str());
                }
                m_status = rejectMessage;
                m_state = State::WaitingApproval;
                deadline = std::max<int64_t>(deadline, ExtendConnectDeadlineNs(start, now, 120'000'000'000LL));
            } else if (!m_remote || (target.direct.valid() && from == target.direct) ||
                       trustedRemotePeer) {
                RC_LOGW("Handshake rejected by %s (path=%s, reason=%s)", from.ToString().c_str(), pathLabel,
                        reason.empty() ? "unspecified" : reason.c_str());
                m_status = rejectMessage;
                m_state = State::Failed;
                return;
            } else {
                RC_LOGW("Ignoring candidate Reject (%s) from %s while remote connect continues", reason.c_str(),
                        from.ToString().c_str());
            }
            continue;
        }
        if (reply.type != rc::PacketType::Welcome) continue;
        if (!m_remote && !IsKnownCandidateEndpoint(from, target.direct, target.pcLocalAddrs, {})) {
            RC_LOGW("Ignoring Welcome from unknown source %s", from.ToString().c_str());
            continue;
        }
        json w;
        try {
            w = json::parse(reply.json);
        } catch (...) {
            continue;
        }
        if (m_remote && JsonStrField(w, "proof") != rc::WelcomeProof(target.connectSecret, reply.publicKey, keys.publicKey)) {
            RC_LOGW("Welcome proof mismatch from %s", from.ToString().c_str());
            continue;
        }
        const std::string serverNonce = JsonStrField(w, "nonce");
        // SessionContext() joins the nonces with '|'; a nonce carrying the separator (or
        // control bytes) would make the KDF context ambiguous. Check before deriving.
        if (!rc::SessionNonceSafe(nonce) || !rc::SessionNonceSafe(serverNonce)) {
            RC_LOGW("Rejecting Welcome with malformed nonce from %s", from.ToString().c_str());
            continue;
        }
        std::string context = rc::SessionContext(nonce, serverNonce, m_remote ? target.connectSecret : "");
        auto sk = rc::crypto::DeriveSessionKeys(
            keys.secretKey, reply.publicKey, keys.publicKey, reply.publicKey, context);
        rc::crypto::Wipe(context.data(), context.size());
        ScopeGuard skGuard{[&sk] {
            rc::crypto::Wipe(sk.clientToServer.data(), sk.clientToServer.size());
            rc::crypto::Wipe(sk.serverToClient.data(), sk.serverToClient.size());
        }};
        if (!sk.valid) {
            RC_LOGW("Rejecting Welcome with low-order X25519 public key from %s", from.ToString().c_str());
            continue;
        }
        serverPublicKey = reply.publicKey;
        if (m_remote) expectedWelcomeProof = rc::WelcomeProof(target.connectSecret, reply.publicKey, keys.publicKey);
        auto conn = std::make_unique<rc::Connection>(&m_socket, from, reply.sessionId, sk, false,
                                                     m_remote || m_vpn ? rc::kMaxDatagramWan : rc::kMaxDatagramLan);
        rc::crypto::Wipe(keys.secretKey.data(), keys.secretKey.size());
        conn->SetControlHandler([this](const std::string& text) {
            try {
                const json m = json::parse(text);
                if (m_cb.onControl) m_cb.onControl(m);
            } catch (...) {
            }
        });
        conn->SetPacketHandler([this](rc::PacketType t, const uint8_t* p, size_t s) { OnPacket(t, p, s); });
        std::string connectedName;
        const uint32_t sessionId = reply.sessionId;
        const size_t mtu = m_remote || m_vpn ? rc::kMaxDatagramWan : rc::kMaxDatagramLan;
        {
            std::lock_guard lock(m_mutex);
            m_connection = std::move(conn);
            m_serverName = JsonStrField(w, "name", target.name);
            connectedName = m_serverName;
            m_status = "Connected";
        }
        m_state = State::Connected;
        RC_LOGI("Connected to %s via %s (path=%s/%s, sessionId=%u, mtu=%zu, handshakeMs=%.0f)",
                connectedName.c_str(), from.ToString().c_str(), pathLabel, SessionPath(from, m_usb, m_vpn, m_remote),
                sessionId, mtu, double(rc::NowNs() - start) / 1e6);
    }
    wipeHandshakeSecrets();


    // ---- session ----
    // A remote session starts on whichever path answered first. Keep offering the
    // better-ranked ones (same LAN, or a direct internet path when we started on a VPN
    // overlay); the PC answers a repeated Hello with its Welcome, and when one arrives
    // from a better path we switch to it. The PC follows automatically (it tracks the
    // source of authenticated packets).
    const int64_t sessionStart = rc::NowNs();
    {
        std::lock_guard lock(m_streamsMutex);
        m_lastFeedbackNs = sessionStart;
        m_rxDiagStartNs = sessionStart;
        m_rxDiagBytes = m_rxDiagFragRecv = m_rxDiagFragRecovered = m_rxDiagFragLost = 0;
        m_rxDiagFramesLost = m_rxDiagSamples = m_rxDiagQueueSamples = 0;
        m_rxDiagDecodeSamples = m_rxDiagNetworkSamples = m_rxDiagLatencySamples = 0;
        m_rxDiagQueueMs = m_rxDiagDecodeMs = m_rxDiagNetworkMs = m_rxDiagLatencyMs = 0;
        m_rxDiagBaseMs = 0;
        m_rxDiagBaseSeen = false;
    }
    int64_t lastProbe = 0;
    int64_t lastFeedback = sessionStart;
    int64_t nextExpirePollNs = sessionStart + kReassemblyExpirePollIntervalNs;
    bool feedbackReady = true;
    rc::Connection* c = nullptr;
    {
        std::lock_guard lock(m_mutex);
        c = m_connection.get();
    }
    while (m_running && c) {
        constexpr int kMaxBurst = 64;
        bool stopped = false;
        for (int burst = 0; burst < kMaxBurst && m_running; ++burst) {
            const int n = m_socket.RecvFrom(buf, sizeof(buf), from, burst == 0 ? 2 : 0);
            if (n <= 0) {
                if (n < 0) {
                    if (!m_running) stopped = true;
                    else rc::SleepMs(1);
                }
                break;
            }
            if (n >= 4 && std::memcmp(buf, "RCRV", 4) == 0) {
                HandleRendezvous(buf, size_t(n), from, target);
                continue;
            }
            if (rc::IsHandshakeDatagram(buf, size_t(n))) {
                rc::HandshakePacket late;
                std::lock_guard lock(m_mutex);
                if (m_connection && rc::ParseHandshake(buf, size_t(n), late) && late.type == rc::PacketType::Welcome &&
                    late.sessionId == m_connection->SessionId() && late.publicKey == serverPublicKey &&
                    PathRank(from) > PathRank(m_connection->Remote())) {
                    bool proofOk = !m_remote;
                    if (m_remote) {
                        try {
                            const json wLate = json::parse(late.json);
                            proofOk = !expectedWelcomeProof.empty() &&
                                      JsonStrField(wLate, "proof") == expectedWelcomeProof;
                        } catch (...) {
                            proofOk = false;
                        }
                    }
                    if (proofOk) {
                        // Do not mutate Remote() on plaintext UDP Welcome alone: probe with an
                        // encrypted Ping and let HandleDatagram() switch Remote() on AEAD Pong.
                        RC_LOGI("Probing better path %s via encrypted Ping (current %s)", from.ToString().c_str(),
                                m_connection->Remote().ToString().c_str());
                        m_connection->SendPingTo(from);
                    }
                }
                continue;
            }
            c->HandleDatagram(buf, size_t(n), from);
            if (feedbackReady && m_feedbackNow.load(std::memory_order_relaxed)) break;
        }
        if (stopped || !m_running) break;
        const int64_t now = rc::NowNs();
        c->Tick(now);
        if (ShouldPollReassemblyExpire(now, nextExpirePollNs)) {
            PollReassemblyTimeouts(now);
        }
        // Every 100 ms, and right away when a frame went missing: every millisecond until
        // the PC hears about it is a millisecond of frozen picture. (The PC ignores
        // repeats while its answer is on the way.)
        const bool canUrgent = now - lastFeedback > 5'000'000LL;
        const bool urgent = m_feedbackNow.load(std::memory_order_relaxed) && canUrgent;
        if (urgent || now - lastFeedback > 100'000'000LL) {
            m_feedbackNow.store(false, std::memory_order_relaxed);
            lastFeedback = now;
            nextExpirePollNs = now + kReassemblyExpirePollIntervalNs;
            feedbackReady = false;
            SendFeedback();
        } else {
            feedbackReady = canUrgent;
        }
        // Probe better paths: often for the first 10 s, then every 5 s.
        if (m_remote && now - lastProbe > (now - sessionStart < 10'000'000'000LL ? 500'000'000LL : 5'000'000'000LL)) {
            lastProbe = now;
            std::vector<rc::NetAddress> peers;
            {
                std::lock_guard lock(m_mutex);
                peers = m_peers;
            }
            const int current = PathRank(c->Remote());
            if (current < 3) {
                for (const auto& a : target.pcLocalAddrs)
                    if (PathRank(a) > current && (!a.v6 || m_socket.DualStack()))
                        m_socket.SendTo(a, helloBytes.data(), helloBytes.size());
                for (const auto& a : peers)
                    if (PathRank(a) > current) m_socket.SendTo(a, helloBytes.data(), helloBytes.size());
            }
        }
        if (c->PeerDisconnected() || now - c->LastReceiveNs() > 6'000'000'000LL) {
            const bool peerDisconnected = c->PeerDisconnected();
            LogSessionEnd(true, peerDisconnected ? "peer-disconnect" : "receive-timeout", c, now, IsUsb(), IsVpn(),
                          IsRemote());
            std::lock_guard lock(m_mutex);
            m_status = peerDisconnected ? "The PC ended the session." : "Connection lost.";
            m_state = State::Failed;
            m_connection.reset();
            break;
        }
    }
}

}  // namespace rv
