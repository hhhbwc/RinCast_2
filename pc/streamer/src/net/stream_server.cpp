#include "stream_server.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../app.h"
#include "../json_field.h"
#include "../session/client_session.h"
#include "../settings.h"
#include "hello_trust.h"
#include "rc/discovery.h"
#include "rc/handshake.h"
#include "rc/platform.h"
#include "rc/protocol.h"

namespace rcs {

namespace {

std::string RandomNonce() {
    uint8_t n[16];
    rc::RandomBytes(n, sizeof(n));
    return rc::HexEncode(n, sizeof(n));
}

// The per-device maps are keyed by a string off the network, so their order says nothing about
// age: begin() is the alphabetically first entry, not the oldest one.
template <class Map>
void EvictEarliest(Map& m) {
    auto oldest = m.begin();
    for (auto it = std::next(oldest); it != m.end(); ++it)
        if (it->second < oldest->second) oldest = it;
    m.erase(oldest);
}

// A waiting headset retries a few times a second; this is how long one prompt is considered the
// thing the user is currently looking at (and therefore what the approval is bound to).
constexpr int64_t kPromptNs = 15'000'000'000LL;

// Cap on the per-device maps (keyed by strings off the network) kept by PruneDeviceState.
constexpr size_t kMaxDevices = 64;
constexpr size_t kMaxProtectedPrompts = 4;
constexpr size_t kMaxDeviceStateHardCap = 128;

bool AllowPeerReply(std::unordered_map<std::string, int64_t>& lastReplyByPeer,
                    const std::string& peerKey, int64_t now) {
    const auto existing = lastReplyByPeer.find(peerKey);
    if (existing != lastReplyByPeer.end()) {
        if (now - existing->second < 20'000'000LL) return false;
        existing->second = now;
        return true;
    }
    if (lastReplyByPeer.size() >= 64) {
        for (auto it = lastReplyByPeer.begin(); it != lastReplyByPeer.end();) {
            if (now - it->second > 5'000'000'000LL) it = lastReplyByPeer.erase(it);
            else ++it;
        }
        while (lastReplyByPeer.size() >= 64) EvictEarliest(lastReplyByPeer);
    }
    lastReplyByPeer[peerKey] = now;
    return true;
}

// Optional A/B override for UDP IP TOS / DSCP (default 0x88 = DSCP AF41 / WMM AC_VI;
// e.g. 0xB8 = DSCP EF / AC_VO, 0x80 = CS4 / AC_VI, 0x00 = AC_BE).
// Not EF (0xB8): 100-200 Mbps video bursts land in the voice queue, which Wi-Fi 5/6
// routers give the shortest TXOP and shallowest hardware queue - tail drops and jitter.
int StreamDscpTos() {
    constexpr int kDefaultTos = 0x88;
    std::string raw;
#ifdef _WIN32
    char* buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, "RINCAST_DSCP_TOS") == 0 && buf) {
        raw = buf;
        std::free(buf);
    }
#else
    if (const char* v = std::getenv("RINCAST_DSCP_TOS")) raw = v;
#endif
    const size_t a = raw.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return kDefaultTos;
    const size_t b = raw.find_last_not_of(" \t\r\n");
    const std::string trimmed = raw.substr(a, b - a + 1);
    char* end = nullptr;
    const unsigned long val = std::strtoul(trimmed.c_str(), &end, 0);
    if (!end || *end != '\0' || val > 0xFFul) return kDefaultTos;
    return int(val);
}

}  // namespace

StreamServer::~StreamServer() { Stop(); }

bool StreamServer::Start() {
    if (m_running || m_receiveThread.joinable() || m_discoveryThread.joinable() || m_discoveryV6Thread.joinable() ||
        m_teardown.Running())
        return false;
    rc::NetInit();
    // R32 P0-4: App::Start calls this once and nothing restarts the server, but a restart after a Stop
    // that had to leave the handle open (a session still holding it) would re-bind underneath that
    // session - UdpSocket::Open closes first. Say so instead of silently writing into another socket.
    if (m_socket.IsOpen())
        RC_LOGW("Stream server: starting while the stream socket is still held open (%zu reference(s))",
                size_t(m_streamSocket.use_count()) - 1);
    if (!m_socket.Open(rc::kStreamPort)) {
        RC_LOGW("Stream port %u busy, using an ephemeral port", rc::kStreamPort);
        if (!m_socket.Open(0)) return false;
    }
    m_socket.SetBuffers(8 << 20, 8 << 20);  // absorb high-res IDR bursts without kernel send drops
    const int dscpTos = StreamDscpTos();
    m_socket.SetTos(dscpTos);  // default 0x88 (DSCP AF41 / WMM AC_VI); override via RINCAST_DSCP_TOS for WMM A/B
    if (dscpTos != 0x88) RC_LOGI("Stream server: experimental DSCP/TOS override = 0x%02X", dscpTos);
    if (!m_discovery.Open(rc::kDiscoveryPort, true, true)) RC_LOGW("Discovery port %u busy", rc::kDiscoveryPort);
    if (!m_discoveryV6.OpenV6(rc::kDiscoveryPort, true)) RC_LOGW("IPv6 discovery port %u busy", rc::kDiscoveryPort);
    m_teardown.Start();
    m_running = true;
    m_receiveThread = std::thread([this] { ReceiveLoop(); });
    if (m_discovery.IsOpen()) m_discoveryThread = std::thread([this] { DiscoveryLoop(); });
    if (m_discoveryV6.IsOpen()) m_discoveryV6Thread = std::thread([this] { DiscoveryV6Loop(); });
    RC_LOGI("Stream server listening on UDP %u", m_socket.LocalPort());
    return true;
}

bool StreamServer::StillAsking(const std::string& deviceId, int64_t withinNs) {
    std::lock_guard lock(m_mutex);
    const auto it = m_askedAt.find(deviceId);
    return it != m_askedAt.end() && rc::NowNs() - it->second < withinNs;
}

void StreamServer::Stop() {
    m_running = false;
    // Join before touching the session, and only then close the sockets. HandleHello runs on the
    // receive thread and can install a new session at any moment, so tearing the session down
    // first leaves a window in which a fresh session is created and then has its socket closed
    // under it. Every loop waits on RecvFrom with a timeout (2 ms, 250 ms), so they notice
    // m_running on their own within a quarter second.
    if (m_receiveThread.joinable()) m_receiveThread.join();
    if (m_discoveryThread.joinable()) m_discoveryThread.join();
    if (m_discoveryV6Thread.joinable()) m_discoveryV6Thread.join();
    // With no receive/discovery thread left, nothing can enqueue more teardown work. Queue the
    // last session's shutdown, then drain and join the teardown thread while the socket is still
    // open: Close sends Disconnect and destroys the streams that transmit on it.
    DisconnectActive("server_shutdown");
    m_teardown.Stop();
    // R32 P0-4: that last sentence was the broken assumption. Draining the queue does not mean the
    // session's threads are done: Close hands its streams to the retire pool precisely because their
    // destructors may block for seconds, and App::OnSessionEnded / the UI handlers keep a shared_ptr of
    // their own and can still send control messages. So: wait for the pool with a bound, then let the
    // last holder close the socket instead of pulling the handle out from under a live sender (Windows
    // recycles socket numbers, so a late send on a closed handle can land in an unrelated socket).
    // Worst case bound: kRetireWaitMs (5000 ms, net/teardown_queue.h) for the pool, and one socket
    // handle that stays open until the last session reference goes - a detached pool thread, or the
    // deliberately leaked session of ClientSession::Close when its worker never returned.
    if (!RetirePool::Global().WaitIdle(kRetireWaitMs))
        RC_LOGW("Stream server: retired streams still running after %d ms", kRetireWaitMs);
    if (m_socket.IsOpen()) {
        if (m_streamSocket.use_count() == 1) {
            m_socket.Close();
        } else {
            RC_LOGW("Stream server: %zu session reference(s) still hold the stream socket, its last owner closes it",
                    size_t(m_streamSocket.use_count()) - 1);
        }
    }
    // Discovery belongs to this object alone: both loops are joined above and no session ever
    // transmits on them.
    m_discovery.Close();
    m_discoveryV6.Close();
    // Only a task of this queue could have stopped it from inside itself, and no code path does that;
    // if it ever happens, the drain above may still be running on a thread nobody joined.
    if (m_teardown.SelfStopped()) RC_LOGW("Stream server: the teardown queue stopped on its own worker");
}

std::shared_ptr<ClientSession> StreamServer::ActiveSession() {
    std::lock_guard lock(m_mutex);
    return m_session;
}

void StreamServer::ScheduleTeardown(std::function<void()> task) {
    if (!task) return;
    m_teardown.Post([task = std::move(task)] {
        try {
            task();
        } catch (const std::exception& e) {
            RC_LOGW("Session teardown failed: %s", e.what());
        } catch (...) {
            RC_LOGW("Session teardown failed");
        }
    });
}

void StreamServer::DisconnectActive(const std::string& reason) {
    std::shared_ptr<ClientSession> s;
    {
        std::lock_guard lock(m_mutex);
        s = std::move(m_session);
        if (!s) return;
        // Close + OnSessionEnded wait for the session's worker thread; never do that on the receive
        // or discovery thread, or a wedged old session blocks Hello handling and reconnect for good.
        // Post under m_mutex so a concurrent Stop() cannot drain m_teardown before this task is queued.
        ScheduleTeardown([s, reason] {
            s->Close(reason);
            App::Get().OnSessionEnded(s.get(), reason);
        });
    }
}

void StreamServer::Approve(const std::string& deviceId, bool remember) {
    std::lock_guard lock(m_mutex);
    m_approved[deviceId] = rc::NowNs() + 120'000'000'000LL;
    // The binding (m_approvalKey) is deliberately kept: it is what makes this grant apply to the
    // identity the user was shown, and to no other one claiming the same ID. A denial clears it
    // instead, so the next Hello - whoever sends it - binds afresh and is shown to the user.
    m_denied.erase(deviceId);
    m_promptedAt.erase(deviceId);
    (void)remember;  // persisted by the App when the session starts
}

void StreamServer::Deny(const std::string& deviceId) {
    std::lock_guard lock(m_mutex);
    m_denied[deviceId] = rc::NowNs() + 60'000'000'000LL;
    m_approved.erase(deviceId);
    // Forgetting the binding as well ends the "somebody else already owns this ID" state: after a
    // denial the next headset to ask gets a fresh prompt. Without this a mistaken Deny (or a
    // stranger holding the binding) would keep the real headset out for the whole window.
    m_approvalKey.erase(deviceId);
}

void StreamServer::ExpectCloudSession(const std::string& sessionId, const ExpectedCloudSession& s) {
    std::lock_guard lock(m_mutex);
    m_cloudSessions[sessionId] = s;
}

void StreamServer::SendReject(const rc::NetAddress& to, const std::string& reason, const std::string& message) {
    rc::HandshakePacket p;
    p.type = rc::PacketType::Reject;
    p.json = json{{"reason", reason}, {"message", message}}.dump();
    auto bytes = rc::BuildHandshake(p);
    m_socket.SendTo(to, bytes.data(), bytes.size());
}

void StreamServer::PruneDeviceState(int64_t now) {
    // An approval and a denial carry their own deadline; the rest is only interesting while
    // the device keeps asking, so an hour is generous. Everything here is keyed by a string
    // that arrived over the network, which is the point: it has to stay bounded.
    const int64_t keepNs = 3'600'000'000'000LL;
    for (auto it = m_approved.begin(); it != m_approved.end();) {
        it = it->second < now ? m_approved.erase(it) : std::next(it);
    }
    for (auto it = m_denied.begin(); it != m_denied.end();) {
        it = it->second < now ? m_denied.erase(it) : std::next(it);
    }
    for (auto it = m_askedAt.begin(); it != m_askedAt.end();) {
        if (now - it->second > keepNs) {
            // An "Allow" just clicked stays valid for its whole window: its approval key is
            // the identity binding HelloIsTrusted checks, so keep it while m_approved holds it.
            if (m_approved.find(it->first) == m_approved.end()) m_approvalKey.erase(it->first);
            m_promptedAt.erase(it->first);
            it = m_askedAt.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_promptedAt.begin(); it != m_promptedAt.end();) {
        it = now - it->second > keepNs ? m_promptedAt.erase(it) : std::next(it);
    }
    for (auto it = m_approvalKey.begin(); it != m_approvalKey.end();) {
        it = (m_askedAt.count(it->first) || m_approved.count(it->first)) ? std::next(it) : m_approvalKey.erase(it);
    }
    for (auto it = m_cloudSessions.begin(); it != m_cloudSessions.end();) {
        it = it->second.expiresNs < now ? m_cloudSessions.erase(it) : std::next(it);
    }
    while (m_approved.size() > kMaxDevices) EvictEarliest(m_approved);
    while (m_denied.size() > kMaxDevices) EvictEarliest(m_denied);
    // Backstop for a clock that jumped backwards (deadlines then look far in the future) and
    // for a flood inside the window above. Dropping an entry only costs that device one more
    // round of "ask again", so the policy is simply: keep the newest handful.
    // Protect at most kMaxProtectedPrompts earliest live prompts so a LAN ID-flood cannot
    // freeze m_askedAt growth for kPromptNs (15 s) or turn every packet into an unbounded scan.
    const bool allowPromptProtection = m_askedAt.size() <= kMaxDeviceStateHardCap;
    std::vector<std::pair<int64_t, std::string>> livePrompts;
    if (allowPromptProtection && m_askedAt.size() > kMaxDevices) {
        for (const auto& [id, ts] : m_promptedAt) {
            if (now - ts >= kPromptNs) continue;
            if (m_approved.count(id) || !m_askedAt.count(id)) continue;
            livePrompts.emplace_back(ts, id);
        }
        if (livePrompts.size() > kMaxProtectedPrompts) {
            std::partial_sort(livePrompts.begin(), livePrompts.begin() + kMaxProtectedPrompts, livePrompts.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
            livePrompts.resize(kMaxProtectedPrompts);
        }
    }
    auto isProtectedPrompt = [&](const std::string& id) {
        for (const auto& p : livePrompts)
            if (p.second == id) return true;
        return false;
    };
    while (m_askedAt.size() > kMaxDevices) {
        auto oldest = m_askedAt.end();
        for (auto it = m_askedAt.begin(); it != m_askedAt.end(); ++it) {
            if (m_approved.count(it->first)) continue;  // never drop an approved device's binding
            // NET-1: protect devices with a live on-screen approval prompt from LAN ID-flood eviction.
            if (allowPromptProtection && isProtectedPrompt(it->first)) continue;
            if (oldest == m_askedAt.end() || it->second < oldest->second) oldest = it;
        }
        if (oldest == m_askedAt.end()) break;
        m_approvalKey.erase(oldest->first);
        m_promptedAt.erase(oldest->first);
        m_askedAt.erase(oldest);
    }
    while (m_cloudSessions.size() > 32) {
        auto oldest = m_cloudSessions.begin();
        for (auto it = std::next(oldest); it != m_cloudSessions.end(); ++it)
            if (it->second.expiresNs < oldest->second.expiresNs) oldest = it;
        m_cloudSessions.erase(oldest);
    }
}

void StreamServer::HandleHello(const uint8_t* data, size_t size, const rc::NetAddress& from) {
    rc::HandshakePacket hello;
    if (!rc::ParseHandshake(data, size, hello) || hello.type != rc::PacketType::Hello) return;
    json j;
    try {
        j = json::parse(hello.json);
    } catch (...) {
        return;
    }
    HelloInfo info;
    // These are strings off the network that end up in the log, in the web UI and in the Reject
    // below; bound them here instead of trusting a 2 KB datagram to stay harmless. StrField also
    // keeps a wrong-typed field from throwing out of the receive thread (see hello_trust.h).
    info.deviceId = ClampField(StrField(j, "deviceId"), 64);
    info.deviceName = ClampField(StrField(j, "deviceName"), 64);
    info.model = ClampField(StrField(j, "model"), 64);
    info.appVersion = ClampField(StrField(j, "appVersion"), 32);
    info.cloudSession = ClampField(StrField(j, "cloudSession"), 128);
    info.address = from;
    info.raw = j;
    if (info.deviceName.empty()) info.deviceName = "Headset";
    if (info.deviceId.empty()) return;
    const std::string clientNonce = StrField(j, "nonce");
    // SessionContext() joins the nonces with '|'; a client nonce containing it would make
    // the KDF context ambiguous. Validate the raw field before any truncation, and reject
    // over-long values instead of silently cutting them down to a different nonce.
    if (!rc::SessionNonceSafe(clientNonce) || clientNonce.size() > 64) {
        RC_LOGW("Rejecting Hello with malformed nonce");
        return;
    }
    const std::string pkHex = rc::HexEncode(hello.publicKey.data(), hello.publicKey.size());
    const Settings settings = SettingsStore::Get().Snapshot();
    const int64_t now = rc::NowNs();

    // Verify Ed25519 identity signature before acquiring m_mutex so crypto never stalls
    // ActiveSession() or UI approval calls.
    {
        rc::crypto::Key deviceKey;
        rc::crypto::Signature sig;
        if (rc::HexDecode(StrField(j, "deviceKey"), deviceKey.data(), deviceKey.size()) &&
            rc::HexDecode(StrField(j, "deviceSig"), sig.data(), sig.size()) &&
            rc::crypto::VerifyConnection(deviceKey, hello.publicKey, clientNonce, sig))
            // Canonical form, not the caller's spelling: the value is compared against the key
            // pinned in the settings file, and hex casing must not decide who gets in.
            info.deviceKey = rc::HexEncode(deviceKey.data(), deviceKey.size());
    }

    std::unique_lock lock(m_mutex);

    // The device state below is keyed by a string that comes straight off the network, so
    // anyone on the LAN can add an entry per packet: drop expired ones (and the oldest
    // beyond a cap) before adding more. Once per 10 s is plenty - it only has to outpace
    // growth, not latency.
    if (now - m_lastPruneNs > 10'000'000'000LL) {
        m_lastPruneNs = now;
        PruneDeviceState(now);
    }

    // Retransmitted Hello for an already-established session: resend Welcome.
    if (m_session && m_session->ClientPublicKeyHex() == pkHex) {
        auto welcome = m_session->WelcomePacket();
        lock.unlock();
        m_socket.SendTo(from, welcome.data(), welcome.size());
        return;
    }

    // Authorization.
    std::string connectSecret;
    bool authorized = false;
    if (!info.cloudSession.empty()) {
        auto it = m_cloudSessions.find(info.cloudSession);
        if (it == m_cloudSessions.end() || it->second.expiresNs < now) {
            lock.unlock();
            RC_LOGW("Hello from %s for an unknown or expired remote session", from.ToString().c_str());
            SendReject(from, "invalid_session", "This remote session expired. Try connecting again.");
            return;
        }
        if (StrField(j, "proof") != rc::HelloProof(it->second.connectSecret, hello.publicKey)) {
            lock.unlock();
            RC_LOGW("Hello from %s with a wrong remote-session proof", from.ToString().c_str());
            SendReject(from, "invalid_proof", "Authentication failed.");
            return;
        }
        connectSecret = it->second.connectSecret;
    } else {
        if (!rc::IsLocalSource(from)) {
            lock.unlock();
            SendReject(from, "remote_requires_account",
                       "Connections from outside your local network require signing in to a RinCast account.");
            return;
        }
    }
    // An account password or the account server alone must not unlock a PC: every path,
    // also over the internet, needs a headset this PC has allowed.
    if (auto d = m_denied.find(info.deviceId); d != m_denied.end() && d->second > now) {
        lock.unlock();
        SendReject(from, "denied", "The connection was declined on the PC.");
        return;
    }
    {
        bool approvalLive = false;
        std::string_view approvalKey;
        if (auto a = m_approved.find(info.deviceId); a != m_approved.end() && a->second > now) {
            approvalLive = true;
            if (auto k = m_approvalKey.find(info.deviceId); k != m_approvalKey.end()) approvalKey = k->second;
        }
        const HelloTrustQuery query{settings.requireApproval, approvalLive, info.deviceId, info.deviceKey,
                                    approvalKey};
        if (!HelloIsTrusted(query, settings.trustedDevices)) {
            // A prompt the user is looking at, or an approval just granted, is bound to the identity
            // that asked for it. A second identity that merely repeats the same device ID must not
            // take that binding over in the meantime: the click blessed the headset that was on
            // screen, and only the key tells the two apart - the name and model are whatever the
            // sender claims. Past the window the binding is replaced, so a headset that was
            // reinstalled and now has a new identity can ask again instead of being locked out.
            const auto boundIt = m_approvalKey.find(info.deviceId);
            const std::string bound = boundIt == m_approvalKey.end() ? std::string{} : boundIt->second;
            const auto askedIt = m_askedAt.find(info.deviceId);
            const bool promptLive = askedIt != m_askedAt.end() && now - askedIt->second < kPromptNs;
            if (!MayBindApproval(bound, info.deviceKey, approvalLive || promptLive)) {
                // Deliberately before m_askedAt is refreshed: a rejected claimant must not be able
                // to hold this window open (or extend it) by asking again, and the headset that
                // does own the binding keeps the prompt on screen as long as it keeps asking.
                lock.unlock();
                RC_LOGW("Hello from %s claims device %s but proves a different identity; leaving the "
                        "pending approval with the identity it was shown for",
                        from.ToString().c_str(), info.deviceId.c_str());
                SendReject(from, "approval_conflict",
                           "Another device is already asking to connect under this name. Check the "
                           "RinCast Streamer on your PC.");
                return;
            }
            // The periodic prune runs at most once per 10 s; a flood of fresh device IDs inside
            // that window would otherwise grow m_askedAt without bound, so trim before adding.
            if (m_askedAt.size() >= kMaxDevices && m_askedAt.find(info.deviceId) == m_askedAt.end())
                PruneDeviceState(now);
            m_approvalKey[info.deviceId] = NextApprovalKey(bound, info.deviceKey);
            m_askedAt[info.deviceId] = now;
            auto& last = m_promptedAt[info.deviceId];
            const bool prompt = now - last > kPromptNs;
            ApprovalCallback cb;
            if (prompt) {
                last = now;
                cb = m_onApproval;  // copied under the lock, invoked without it
            }
            lock.unlock();
            // Not called under m_mutex: the handler pushes to the UI and may take other locks.
            if (cb) cb(info);
            SendReject(from, "pending_approval", "Allow this headset in the RinCast Streamer on your PC.");
            return;
        }
        authorized = true;
    }

    // One headset at a time; the same device (matching verified deviceKey when bound) may reconnect and take over (NET-1).
    const bool sameActiveDevice = m_session && m_session->DeviceId() == info.deviceId &&
                                  (m_session->DeviceKey().empty() || m_session->DeviceKey() == info.deviceKey);
    if (m_session && !sameActiveDevice && now - m_session->LastReceiveNs() < 5'000'000'000LL) {
        const std::string busyWith = m_session->DisplayName();
        lock.unlock();
        SendReject(from, "busy", "This PC is streaming to " + busyWith + ".");
        return;
    }

    // Bound the map before adding to it. Its key is the client's public key, which a Hello is
    // free to change from one packet to the next, and every new entry costs an X25519 key pair -
    // so without a cap a single peer can grow this for the full minute the sweep below allows. A
    // PC never has more than a couple of handshakes in flight at once.
    constexpr size_t kMaxPendingHandshakes = 8;
    if (m_handshakes.find(pkHex) == m_handshakes.end()) while (m_handshakes.size() >= kMaxPendingHandshakes) {
        auto oldest = m_handshakes.end();
        for (auto it = m_handshakes.begin(); it != m_handshakes.end(); ++it) {
            if (it->first == pkHex) continue;  // the entry this Hello is about to use
            if (oldest == m_handshakes.end() || it->second.createdNs < oldest->second.createdNs) oldest = it;
        }
        if (oldest == m_handshakes.end()) break;
        m_handshakes.erase(oldest);
    }
    auto& hs = m_handshakes[pkHex];
    if (hs.sessionId == 0) {
        hs.serverKeys = rc::crypto::KeyPair::Generate();
        do {
            rc::RandomBytes(&hs.sessionId, sizeof(hs.sessionId));
        } while (hs.sessionId == 0);
        hs.serverNonce = RandomNonce();
        hs.createdNs = now;
    }
    // Garbage-collect stale handshakes.
    for (auto it = m_handshakes.begin(); it != m_handshakes.end();) {
        if (now - it->second.createdNs > 60'000'000'000LL && it->first != pkHex)
            it = m_handshakes.erase(it);
        else
            ++it;
    }

    std::string context = rc::SessionContext(clientNonce, hs.serverNonce, connectSecret);
    const auto keys = rc::crypto::DeriveSessionKeys(hs.serverKeys.secretKey, hello.publicKey, hello.publicKey,
                                                    hs.serverKeys.publicKey, context);
    rc::crypto::Wipe(context.data(), context.size());
    if (!keys.valid) {
        m_handshakes.erase(pkHex);
        RC_LOGW("Rejecting Hello with low-order X25519 public key");
        return;
    }

    json welcomeJson{
        {"serverId", settings.serverId},
        {"name", settings.pcName},
        {"version", App::Get().Version()},
        {"nonce", hs.serverNonce},
        {"remote", !connectSecret.empty()},  // ROUND20 T1 (B1): dead accountName key removed
    };
    if (!connectSecret.empty()) welcomeJson["proof"] = rc::WelcomeProof(connectSecret, hs.serverKeys.publicKey, hello.publicKey);
    rc::HandshakePacket welcome;
    welcome.type = rc::PacketType::Welcome;
    welcome.sessionId = hs.sessionId;
    welcome.publicKey = hs.serverKeys.publicKey;
    welcome.json = welcomeJson.dump();
    auto welcomeBytes = rc::BuildHandshake(welcome);

    const bool remote = !connectSecret.empty();
    // A VPN needs no account, but its tunnel leaves less room per packet (Tailscale: 1280 bytes).
    const bool vpn = !remote && !from.v6 && rc::RoutesThroughTunnel(from.ip);
    const size_t mtu = remote || vpn ? rc::kMaxDatagramWan : rc::kMaxDatagramLan;
    // R32 P0-4: the connection keeps the raw pointer rc::Connection was built for, and the session keeps
    // a reference-counted one, so the socket object cannot die while this session's threads still send.
    auto connection = std::make_unique<rc::Connection>(&m_socket, from, hs.sessionId, keys, true, mtu);
    auto session =
        std::make_shared<ClientSession>(std::move(connection), info, pkHex, welcomeBytes, remote, vpn, m_streamSocket);
    m_handshakes.erase(pkHex);
    if (!info.cloudSession.empty()) m_cloudSessions.erase(info.cloudSession);
    m_approved.erase(info.deviceId);
    auto previous = std::move(m_session);
    if (!m_running) {
        lock.unlock();
        if (previous) {
            ScheduleTeardown([previous]() {
                previous->Close("server_shutdown");
                App::Get().OnSessionEnded(previous.get(), "server_shutdown");
            });
        }
        return;
    }
    m_session = session;
    (void)authorized;
    // Post under m_mutex (matching DisconnectActive) so a concurrent DisconnectActive cannot enqueue
    // session->Close() ahead of this handover task and leave `previous` running past global cleanup.
    // One queued task for the whole handover (R32 P1-6), posted only once m_session is this session so
    // the task can tell a completed handover from a superseded one. App::OnSessionEnded is the
    // disconnect report - it drops the streaming flag, clears the face-share cache and pushes
    // "connected: false" - and on a handover the OnSessionStarted below replaces it a moment later, so
    // the two tasks of the old code used to flash a disconnect through the UI for a headset that never
    // went away. Close of the old session stays first either way.
    ScheduleTeardown([this, previous, session]() {
        if (previous) {
            // R32 P1-6: marked before Close, which is where the headset-wide side effects live (bridge
            // flag, default audio devices, released input): a real disconnect runs them, a replaced
            // session must not, because the replacement's Start is queued right behind it and would be
            // undone. Thread order is the queue's, not the receive thread's, so the mark cannot race
            // with the Close below.
            previous->MarkReplaced();
            previous->Close("replaced");
        }
        // Anything but "still running and still the active session" - the server stopped, or a newer
        // Hello superseded this one while the old session was being closed - means the previous session
        // really did end, and this one must not start.
        const bool live = m_running.load() && ActiveSession() == session;
        // A superseded session still has a newer one coming up in the same queue, so only
        // report a disconnect when no active session remains to push its own "connected".
        if (previous && !live && !ActiveSession()) App::Get().OnSessionEnded(previous.get(), "replaced");
        if (!live) return;
        session->Start();
        if (ActiveSession() == session) App::Get().OnSessionStarted(session.get());
    });
    lock.unlock();

    m_socket.SendTo(from, welcomeBytes.data(), welcomeBytes.size());
    RC_LOGI("Headset %s (%s) connected from %s%s", info.deviceName.c_str(), info.model.c_str(),
            from.ToString().c_str(), remote ? " [remote]" : "");
}

void StreamServer::ReceiveLoop() {
    std::vector<uint8_t> buffer(2048);
    rc::NetAddress from;
    int64_t lastTick = 0;
    while (m_running) {
        const int n = m_socket.RecvFrom(buffer.data(), buffer.size(), from, 2);
        if (n < 0) {
            if (!m_running) break;
            rc::SleepMs(5);
            continue;
        }
        if (n > 0) {
            const uint8_t* d = buffer.data();
            if (n >= 4 && std::memcmp(d, "RCRV", 4) == 0) {
                // Copied out under the lock, called without it: this can be set while the loop is
                // already running, and the handler takes other locks of its own.
                RendezvousHandler cb;
                {
                    std::lock_guard lock(m_mutex);
                    cb = m_onRendezvous;
                }
                if (cb) cb(d, size_t(n), from);
            } else if (rc::IsHandshakeDatagram(d, size_t(n))) {
                rc::PacketHeader h;
                std::memcpy(&h, d, sizeof(h));
                if (h.type == uint8_t(rc::PacketType::Hello)) HandleHello(d, size_t(n), from);
            } else if (size_t(n) >= sizeof(rc::PacketHeader)) {
                std::shared_ptr<ClientSession> s = ActiveSession();
                if (s) s->HandleDatagram(d, size_t(n), from);
            }
        }
        const int64_t now = rc::NowNs();
        if (now - lastTick >= 2'000'000) {
            lastTick = now;
            std::shared_ptr<ClientSession> s = ActiveSession();
            if (s) {
                s->Tick(now);
                if (s->PeerDisconnected()) {
                    DisconnectActive("headset_disconnected");
                } else if (now - s->LastReceiveNs() > 8'000'000'000LL) {
                    DisconnectActive("timeout");
                }
            }
        }
    }
}

std::vector<uint8_t> StreamServer::MakeAnnounce(uint32_t nonce) {
    const Settings s = SettingsStore::Get().Snapshot();
    rc::DiscoveryAnnounce a;
    // Broadcast to the whole LAN every 3 s, and it has to fit one datagram: a PC name the user
    // typed (or a GPU string) is not allowed to push it past the MTU. ClampField keeps UTF-8
    // whole while it cuts.
    a.serverId = ClampField(s.serverId, 64);
    a.name = ClampField(s.pcName, 64);
    a.version = ClampField(App::Get().Version(), 32);
    a.os = ClampField(WindowsVersion(), 48);
    a.gpu = ClampField(App::Get().Gpu().name, 96);
    a.streamPort = m_socket.LocalPort();
    a.accountLinked = !s.cloudUserName.empty();
    // ROUND20 T1 (B1): the account name stays on this PC - the announce only says
    // whether an account is linked, not what it is.
    a.busy = ActiveSession() != nullptr;
    a.nonce = nonce;
    return rc::BuildAnnounce(a);
}

// Over a USB cable a Quest has only an IPv6 link-local address, and asks every device on the link
// (ff02::1). That group is joined on each adapter again as adapters come and go: plugging the
// cable in makes a new one.
void StreamServer::DiscoveryV6Loop() {
    std::vector<uint8_t> buffer(2048);
    rc::NetAddress from;
    std::set<uint32_t> joined;
    int64_t lastScan = 0;
    std::unordered_map<std::string, int64_t> lastReplyByPeer;
    while (m_running) {
        const int64_t now = rc::NowNs();
        if (now - lastScan > 2'000'000'000LL) {
            lastScan = now;
            std::set<uint32_t> present;
            for (const auto& itf : rc::ListInterfacesV6()) {
                present.insert(itf.index);
                if (!joined.count(itf.index) && m_discoveryV6.JoinGroupV6(rc::NetAddress::AllNodesV6(0, itf.index), itf.index)) {
                    joined.insert(itf.index);
                    if (itf.usbNcm) RC_LOGI("USB network: listening on %s (%s)", itf.name.c_str(), itf.description.c_str());
                }
            }
            // Gone: joined anew if it comes back.
            for (auto it = joined.begin(); it != joined.end();) it = present.count(*it) ? std::next(it) : joined.erase(it);
        }
        const int n = m_discoveryV6.RecvFrom(buffer.data(), buffer.size(), from, 100);
        if (n < 0) {
            if (!m_running) break;
            rc::SleepMs(100);
            continue;
        }
        rc::DiscoveryProbe probe;
        const int64_t replyNow = rc::NowNs();
        if (n > 0 && from.IsLinkLocalV6() && rc::ParseProbe(buffer.data(), size_t(n), probe)) {
            const std::string peerKey =
                from.scope ? from.IpString() + "%" + std::to_string(from.scope) : from.IpString();
            if (AllowPeerReply(lastReplyByPeer, peerKey, replyNow)) {
                auto reply = MakeAnnounce(probe.nonce);
                m_discoveryV6.SendTo(from, reply.data(), reply.size());
            }
        }
    }
}

void StreamServer::DiscoveryLoop() {
    std::vector<uint8_t> buffer(2048);
    rc::NetAddress from;
    int64_t lastAnnounce = 0;
    // NET-1: per-source-IP discovery rate limit (bounded to 64 peers) so one noisy host cannot starve others.
    std::unordered_map<std::string, int64_t> lastReplyByPeer;
    auto makeAnnounce = [this](uint32_t nonce) { return MakeAnnounce(nonce); };
    while (m_running) {
        const int n = m_discovery.RecvFrom(buffer.data(), buffer.size(), from, 100);
        if (n < 0) {
            if (!m_running) break;
            rc::SleepMs(100);
            continue;
        }
        const int64_t now = rc::NowNs();
        if (n > 0) {
            rc::DiscoveryProbe probe;
            // Answer only address space a session could come from - the same rule the Hello path
            // applies. An announce carries the PC name, GPU, OS and the busy state, and it is
            // several times the size of the probe that asks for it, so replying to a spoofed
            // source would turn this into a reflector. Capping replies per peer at 50/s bounds that
            // without letting a single peer starve other headsets on the LAN.
            if (rc::IsLocalSource(from) && rc::ParseProbe(buffer.data(), size_t(n), probe)) {
                if (AllowPeerReply(lastReplyByPeer, from.IpString(), now)) {
                    auto reply = makeAnnounce(probe.nonce);
                    m_discovery.SendTo(from, reply.data(), reply.size());
                }
            }
        }
        if (now - lastAnnounce > 3'000'000'000LL) {
            lastAnnounce = now;
            auto announce = makeAnnounce(0);
            // Directed broadcast on every interface plus the limited broadcast.
            for (const auto& itf : rc::ListInterfaces())
                m_discovery.SendTo(rc::NetAddress{itf.broadcast(), rc::kDiscoveryPort}, announce.data(), announce.size());
            m_discovery.SendTo(rc::NetAddress::Broadcast(rc::kDiscoveryPort), announce.data(), announce.size());
        }
    }
}

}  // namespace rcs
