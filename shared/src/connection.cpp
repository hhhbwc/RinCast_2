#include "rc/connection.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "rc/platform.h"

namespace rc {

namespace {
constexpr size_t kMaxInFlightChunks = 512;
constexpr size_t kMaxOutOfOrder = 2048;
// A49: the smallest datagram that still fits a header, a MAC and ONE byte of control
// chunk, so MaxPayload() > sizeof(ControlChunkHeader) is a compile-time invariant.
constexpr size_t kMinDatagram = sizeof(PacketHeader) + kMacSize + sizeof(ControlChunkHeader) + 1;
static_assert(kMinDatagram <= kMaxDatagram);
// A49: a control message assembled from a peer that never completes (chunkCount == 0,
// index out of range, or a lost tail) must not grow the buffer without bound.
constexpr size_t kMaxControlMessageBytes = 4u * 1024u * 1024u;
constexpr int64_t kPingIntervalNs = 250'000'000;
constexpr uint8_t kDirClientToServer = 0x43;  // 'C'
constexpr uint8_t kDirServerToClient = 0x53;  // 'S'

inline bool SeqLess(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }

// Round 15 (P2-5 follow-up): the two PlainWipe RAII guards cover the STACK buffers, but the
// same control plaintext also lives on the heap - in m_assembly, in the m_outOfOrder chunk
// copies, and in the std::string handed to the control handler. clear() and the destructors
// only release the allocation; they never touch its bytes, so IME text or a password stays
// readable in the process heap long after the datagram was handled.
//
// Grow to the full capacity first: clear() alone would leave the tail of an earlier, LONGER
// message behind (m_assembly is reused across messages and can hold up to
// kMaxControlMessageBytes). resize(capacity()) never reallocates, it overwrites [size,
// capacity) with zeros through a fully defined std::string API, and only then is the whole
// buffer within [0, size()) - so crypto::Wipe can legally reach every byte.
// crypto::Wipe is monocypher's crypto_wipe (a volatile byte store), so it cannot be elided.
void WipeContainer(std::string& s) {
    s.resize(s.capacity());
    if (!s.empty()) crypto::Wipe(&s[0], s.size());
    s.clear();
}

void WipeContainer(std::vector<uint8_t>& v) {
    v.resize(v.capacity());
    if (!v.empty()) crypto::Wipe(v.data(), v.size());
    v.clear();
}
}  // namespace

Connection::Connection(UdpSocket* socket, const NetAddress& remote, uint32_t sessionId,
                       const crypto::SessionKeys& keys, bool isServer, size_t maxDatagram)
    : m_socket(socket),
      m_remote(remote),
      m_sessionId(sessionId),
      m_isServer(isServer),
      // A49: without a floor, MaxPayload() (== maxDatagram - header - MAC) wrapped around
      // for small or zero values, and SendControl's `MaxPayload() - sizeof(ControlChunkHeader)`
      // underflowed into a huge chunk count. The floor leaves room for one header byte,
      // so MaxPayload() > sizeof(ControlChunkHeader) always holds.
      m_maxDatagram(std::clamp(maxDatagram, kMinDatagram, kMaxDatagram)) {
    if (m_maxDatagram != maxDatagram) {
        RC_LOGW("maxDatagram %zu clamped to %zu (allowed %zu..%zu)", maxDatagram, m_maxDatagram, kMinDatagram,
                kMaxDatagram);
    }
    m_sendKey = isServer ? keys.serverToClient : keys.clientToServer;
    m_recvKey = isServer ? keys.clientToServer : keys.serverToClient;
    m_sendDirection = isServer ? kDirServerToClient : kDirClientToServer;
    m_recvDirection = isServer ? kDirClientToServer : kDirServerToClient;
    m_lastReceiveNs = NowNs();
}

Connection::~Connection() {
    crypto::Wipe(m_sendKey.data(), m_sendKey.size());
    crypto::Wipe(m_recvKey.data(), m_recvKey.size());
}

Connection::ControlHandler Connection::ControlHandlerCopy() const {
    std::lock_guard lock(m_handlerMutex);
    return m_onControl;
}

Connection::PacketHandler Connection::PacketHandlerCopy() const {
    std::lock_guard lock(m_handlerMutex);
    return m_onPacket;
}

void Connection::SetControlHandler(ControlHandler h) {
    std::lock_guard lock(m_handlerMutex);
    m_onControl = std::move(h);
}

void Connection::SetPacketHandler(PacketHandler h) {
    std::lock_guard lock(m_handlerMutex);
    m_onPacket = std::move(h);
}

NetAddress Connection::Remote() const {
    std::lock_guard lock(m_remoteMutex);
    return m_remote;
}

void Connection::SetRemote(const NetAddress& addr) {
    std::lock_guard lock(m_remoteMutex);
    m_remote = addr;
}

ConnectionStats Connection::Stats() const {
    std::lock_guard lock(m_statsMutex);
    return m_stats;
}

bool Connection::Send(PacketType type, const void* payload, size_t size) {
    return SendRaw(type, payload, size, nullptr, 0);
}

bool Connection::Send2(PacketType type, const void* a, size_t aSize, const void* b, size_t bSize) {
    return SendRaw(type, a, aSize, b, bSize);
}

bool Connection::SendPingTo(const NetAddress& to) {
    if (!to.valid()) return false;
    PingPayload ping{uint64_t(NowNs()), m_pingId.fetch_add(1, std::memory_order_relaxed)};
    return SendRaw(PacketType::Ping, &ping, sizeof(ping), nullptr, 0, &to);
}

bool Connection::SendRaw(PacketType type, const void* a, size_t aSize, const void* b, size_t bSize,
                         const NetAddress* destOverride) {
    if (!m_socket || (aSize && !a) || (bSize && !b)) return false;
    // A49: each part is checked against the budget BEFORE summing. aSize + bSize used to
    // wrap, slip past the bound, and the memcpys below then overran plain[kMaxDatagram].
    if (aSize > m_maxDatagram || bSize > m_maxDatagram - aSize ||
        sizeof(PacketHeader) + aSize + bSize + kMacSize > m_maxDatagram) {
        RC_LOGE("Packet too large (%zu+%zu bytes, type %d)", aSize, bSize, int(type));
        return false;
    }
    uint8_t plain[kMaxDatagram];
    uint8_t datagram[kMaxDatagram];
    // P2-5: control messages can carry IME text and other user input; do not leave the
    // decrypted/copied plaintext on the stack after the call.
    struct PlainWipe {
        uint8_t* p;
        size_t n;
        ~PlainWipe() { crypto::Wipe(p, n); }
    } plainWipe{plain, aSize + bSize};
    if (aSize) std::memcpy(plain, a, aSize);
    if (bSize) std::memcpy(plain + aSize, b, bSize);

    PacketHeader header{};
    header.version = uint8_t(kProtocolVersion);
    header.type = uint8_t(type);
    header.flags = kFlagEncrypted;
    header.sessionId = m_sessionId;
    header.sequence = m_sendSeq.fetch_add(1);
    std::memcpy(datagram, &header, sizeof(header));
    crypto::Seal(m_sendKey, header.sequence, m_sendDirection, datagram, sizeof(header), plain, aSize + bSize,
                 datagram + sizeof(header));
    const size_t total = sizeof(header) + aSize + bSize + kMacSize;
    const NetAddress dest = destOverride ? *destOverride : Remote();
    const bool ok = m_socket->SendTo(dest, datagram, total);
    // A49: a datagram the socket refused never reached the wire, so it must not show up
    // in bytesSent/packetsSent (VideoPacketizer counts these as loss the sender can't see).
    if (ok) {
        std::lock_guard lock(m_statsMutex);
        m_stats.bytesSent += total;
        m_stats.packetsSent++;
    }
    return ok;
}

size_t Connection::SendQueueChunks() const {
    std::lock_guard lock(m_controlMutex);
    return m_sendQueue.size();
}

void Connection::SendControl(const std::string& json) {
    // P2-1: the receiver drops anything over kMaxControlMessageBytes (4 MiB); refusing it
    // here avoids sending chunks that can only be silently discarded at the far end.
    if (json.size() > kMaxControlMessageBytes) {
        RC_LOGE("Control message too large: %zu bytes (> %zu)", json.size(), kMaxControlMessageBytes);
        return;
    }
    const size_t chunkData = MaxPayload() - sizeof(ControlChunkHeader);
    const size_t count = std::max<size_t>(1, (json.size() + chunkData - 1) / chunkData);
    if (count > 0xFFFF) {
        RC_LOGE("Control message too large: %zu bytes", json.size());
        return;
    }
    // A49: the lock only bookkeeps. Sending inside it would hold the control mutex across
    // Remote(), the stats mutex, the AEAD and the sendto() syscall, so the receive thread
    // stalls behind a syscall it has nothing to do with (same pattern as Tick).
    std::vector<std::vector<uint8_t>> toSend;
    {
        std::lock_guard lock(m_controlMutex);
        // Last-resort cap: a stalled link plus repeated screenshot bursts would
        // otherwise grow the queue without bound (each screenshot is ~6000 chunks).
        if (m_sendQueue.size() > 32768) {
            RC_LOGW("Control: %u chunks still queued, dropping a %zu-byte message",
                    unsigned(m_sendQueue.size()), json.size());
            return;
        }
        const uint32_t messageId = m_nextMessageId++;
        for (size_t i = 0; i < count; i++) {
            PendingChunk chunk;
            chunk.chunkSeq = m_nextChunkSeq++;
            ControlChunkHeader h{};
            h.chunkSeq = chunk.chunkSeq;
            h.messageId = messageId;
            h.chunkIndex = uint16_t(i);
            h.chunkCount = uint16_t(count);
            const size_t offset = i * chunkData;
            const size_t len = std::min(chunkData, json.size() - std::min(json.size(), offset));
            chunk.payload.resize(sizeof(h) + len);
            std::memcpy(chunk.payload.data(), &h, sizeof(h));
            if (len) std::memcpy(chunk.payload.data() + sizeof(h), json.data() + offset, len);
            m_sendQueue.push_back(std::move(chunk));
        }
        const int64_t now = NowNs();
        while (!m_sendQueue.empty() && m_unacked.size() < kMaxInFlightChunks) {
            auto chunk = std::move(m_sendQueue.front());
            m_sendQueue.pop_front();
            chunk.lastSendNs = now;
            m_unacked.push_back(std::move(chunk));
            toSend.push_back(m_unacked.back().payload);  // same order as m_unacked
        }
    }
    for (const auto& p : toSend) SendRaw(PacketType::Control, p.data(), p.size(), nullptr, 0);
}

void Connection::SendDisconnect() {
    // Unreliable; send a few times for good measure, then let Tick repeat for a short
    // window. The immediate burst alone loses to a full receive queue behind 100 KB of
    // control chunks; retrying from Tick spreads the attempts over the next 600 ms.
    for (int i = 0; i < 3; i++) Send(PacketType::Disconnect, nullptr, 0);
    const int64_t now = NowNs();
    m_disconnectLastNs.store(now, std::memory_order_relaxed);
    m_disconnectUntilNs.store(now + MsToNs(600), std::memory_order_relaxed);
}

bool Connection::CheckReplay(uint64_t seq) {
    const size_t window = m_window.size();
    if (seq > m_highestSeq) {
        const uint64_t shift = seq - m_highestSeq;
        if (shift >= window) {
            m_window.reset();
        } else {
            m_window <<= size_t(shift);
        }
        m_window.set(0);
        m_highestSeq = seq;
        return true;
    }
    const uint64_t back = m_highestSeq - seq;
    if (back >= window) return false;
    if (m_window.test(size_t(back))) return false;
    m_window.set(size_t(back));
    return true;
}

bool Connection::HandleDatagram(const uint8_t* data, size_t size, const NetAddress& from) {
    if (!data || size < sizeof(PacketHeader) + kMacSize) return false;
    PacketHeader header;
    std::memcpy(&header, data, sizeof(header));
    // A49: the version byte was never checked, so a future/foreign peer's datagram was
    // decrypted and dispatched with this build's layout (A44 added the same gate to
    // IsHandshakeDatagram). Rejected before the MAC, so packetsRejected stays honest.
    if (header.version != uint8_t(kProtocolVersion)) return false;
    if (header.sessionId != m_sessionId || !(header.flags & kFlagEncrypted)) return false;

    uint8_t plain[kMaxDatagram];
    // P2-5: decrypted payload may contain control JSON / IME text; wipe on every exit.
    struct PlainWipe {
        uint8_t* p;
        size_t n;
        ~PlainWipe() { crypto::Wipe(p, n); }
    } plainWipe{plain, 0};
    const size_t cipherSize = size - sizeof(header);
    if (cipherSize - kMacSize > sizeof(plain)) return false;
    plainWipe.n = cipherSize - kMacSize;
    if (!crypto::Open(m_recvKey, header.sequence, m_recvDirection, data, sizeof(header), data + sizeof(header),
                      cipherSize, plain)) {
        std::lock_guard lock(m_statsMutex);
        m_stats.packetsRejected++;
        return false;
    }
    if (!CheckReplay(header.sequence)) return true;  // authentic duplicate; ignore silently

    const size_t plainSize = cipherSize - kMacSize;
    m_lastReceiveNs = NowNs();
    {
        std::lock_guard lock(m_statsMutex);
        m_stats.bytesReceived += size;
        m_stats.packetsReceived++;
    }
    // The peer roamed (NAT rebinding or relay switch): follow it.
    if (from != Remote()) {
        RC_LOGI("Peer address changed %s -> %s", Remote().ToString().c_str(), from.ToString().c_str());
        SetRemote(from);
    }

    const auto type = PacketType(header.type);
    switch (type) {
        case PacketType::Control:
            HandleControlChunk(plain, plainSize);
            break;
        case PacketType::Ack:
            if (plainSize >= sizeof(AckPayload)) {
                AckPayload ack;
                std::memcpy(&ack, plain, sizeof(ack));
                HandleAck(ack);
            }
            break;
        case PacketType::Ping:
            if (plainSize >= sizeof(PingPayload)) {
                PingPayload ping;
                std::memcpy(&ping, plain, sizeof(ping));
                PongPayload pong{ping.senderTimeNs, uint64_t(NowNs()), ping.pingId};
                Send(PacketType::Pong, &pong, sizeof(pong));
            }
            break;
        case PacketType::Pong:
            if (plainSize >= sizeof(PongPayload)) {
                PongPayload pong;
                std::memcpy(&pong, plain, sizeof(pong));
                HandlePong(pong);
            }
            break;
        case PacketType::Disconnect:
            m_peerDisconnected = true;
            break;
        default: {
            // P1-2: copy under the handler lock (released before the call, so a handler
            // may replace itself) - no data race with SetPacketHandler on another thread.
            PacketHandler handler = PacketHandlerCopy();
            if (handler) handler(type, plain, plainSize);
            break;
        }
    }
    return true;
}

void Connection::HandleControlChunk(const uint8_t* payload, size_t size) {
    if (size < sizeof(ControlChunkHeader)) return;
    ControlChunkHeader h;
    std::memcpy(&h, payload, sizeof(h));
    // P1-4 note: a chunk whose header is invalid (chunkCount == 0 or index past the end)
    // still advances the sequence when it is the next expected one - the peer consumed
    // that sequence number - but it is never buffered in the reorder table, so a stream of
    // malformed chunks cannot occupy the window. The sequence check itself lives in
    // deliver()/the in-order advance below.
    const bool headerValid = IsValidControlChunkHeader(h);

    std::vector<std::string> delivered;
    {
        std::lock_guard lock(m_controlMutex);
        auto deliver = [&](const uint8_t* p, size_t n) {
            ControlChunkHeader ch;
            std::memcpy(&ch, p, sizeof(ch));
            // A49: with chunkCount == 0 or an index past the end, chunkIndex + 1 == chunkCount
            // can never hold, so every chunk was appended and m_assembly grew forever.
            if (ch.chunkCount == 0 || ch.chunkIndex >= ch.chunkCount) return;
            // P1-1: chunks arrive here strictly in chunkSeq order (in-order path plus the
            // reorder buffer), so a message is assembled only from its own consecutive
            // chunks: chunk 0 opens it (discarding any half-built one), every later chunk
            // must carry the same messageId/chunkCount and the next expected index. A gap,
            // a duplicate or a changed count drops the partial message instead of
            // delivering truncated or spliced JSON.
            if (ch.chunkIndex == 0) {
                WipeContainer(m_assembly);  // discards a half-built message: wipe, don't just clear
                m_assemblyMessage = ch.messageId;
                m_assemblyChunkCount = ch.chunkCount;
                m_expectedChunkIndex = 1;
                m_assembling = true;
            } else if (!m_assembling || ch.messageId != m_assemblyMessage || ch.chunkCount != m_assemblyChunkCount ||
                       ch.chunkIndex != m_expectedChunkIndex) {
                WipeContainer(m_assembly);
                m_assembling = false;
                RC_LOGW("Control reassembly: chunk %u of message %u out of sequence, dropped", unsigned(ch.chunkIndex),
                        unsigned(ch.messageId));
                return;
            }
            if (m_assembly.size() + (n - sizeof(ch)) > kMaxControlMessageBytes) {
                RC_LOGW("Control message over %zu bytes: dropped and reassembly reset", kMaxControlMessageBytes);
                WipeContainer(m_assembly);
                m_assembling = false;
                return;
            }
            m_assembly.append(reinterpret_cast<const char*>(p + sizeof(ch)), n - sizeof(ch));
            m_expectedChunkIndex = uint16_t(ch.chunkIndex + 1);
            if (ch.chunkIndex + 1 == ch.chunkCount) {
                delivered.push_back(std::move(m_assembly));
                // The plaintext buffer moved into `delivered`, so wiping m_assembly here would
                // be a no-op; it is wiped after the handler returns (see the delivery block).
                m_assembly.clear();
                m_assembling = false;
            }
        };

        const uint32_t expectedBefore = m_expectedChunk;
        if (h.chunkSeq == m_expectedChunk) {
            deliver(payload, size);
            m_expectedChunk++;
            for (auto it = m_outOfOrder.find(m_expectedChunk); it != m_outOfOrder.end();
                 it = m_outOfOrder.find(m_expectedChunk)) {
                deliver(it->second.data(), it->second.size());
                WipeContainer(it->second);  // drained reorder slot: plaintext chunk copy
                m_outOfOrder.erase(it);
                m_expectedChunk++;
            }
        } else {
            // P1-4: only buffer a limited window ahead of m_expectedChunk. A sender far
            // ahead (loss, reordering, or a crafted stream) must not be able to fill the
            // reorder table with entries that can never be drained until the gap closes.
            if (headerValid && SeqLess(m_expectedChunk, h.chunkSeq) && m_outOfOrder.size() < kMaxOutOfOrder) {
                const uint32_t ahead = h.chunkSeq - m_expectedChunk;
                if (ahead <= kMaxOutOfOrder) {
                    m_outOfOrder.emplace(h.chunkSeq, std::vector<uint8_t>(payload, payload + size));
                }
            }
        }
        // R11 D11-02: only scan m_outOfOrder when m_expectedChunk actually advanced.
        if (m_expectedChunk != expectedBefore) {
            for (auto it = m_outOfOrder.begin(); it != m_outOfOrder.end();) {
                if (SeqLess(it->first, m_expectedChunk)) {
                    WipeContainer(it->second);  // stale/duplicate slot, never delivered
                    it = m_outOfOrder.erase(it);
                } else {
                    ++it;
                }
            }
        }
        m_ackPending = true;
    }
    SendAck();
    if (!delivered.empty()) {
        // P1-2: one copy under the handler lock, then call outside the control lock so the
        // handler may call back into SendControl/SetControlHandler without deadlocking.
        ControlHandler handler = ControlHandlerCopy();
        if (handler) {
            for (auto& message : delivered) handler(message);
        }
        // Round 15 (P2-5 follow-up): wipe the delivered plaintext once every handler has
        // returned. The contract is `const std::string&` and both production handlers parse it
        // synchronously (pc/streamer/src/session/client_session.cpp:314 -> OnControl(text),
        // headset/app/src/main/cpp/net/stream_client.cpp:1172), so nothing may still be reading
        // it here. Whatever a handler copied for itself is that handler's responsibility; this
        // closes the transport's own copy, which would otherwise sit in the process heap until
        // the vector is freed. Done for every delivered message, including when no handler is
        // installed (the plaintext was still assembled).
        for (auto& message : delivered) WipeContainer(message);
        delivered.clear();
    }
}

void Connection::SendAck() {
    AckPayload ack{};
    {
        std::lock_guard lock(m_controlMutex);
        ack.cumulative = m_expectedChunk;
        for (const auto& [seq, _] : m_outOfOrder) {
            const uint32_t delta = seq - m_expectedChunk - 1;
            if (delta < 32) ack.selectiveMask |= 1u << delta;
        }
        m_ackPending = false;
    }
    Send(PacketType::Ack, &ack, sizeof(ack));
}

void Connection::HandleAck(const AckPayload& ack) {
    // A49: unlock before sending - see SendControl.
    std::vector<std::vector<uint8_t>> toSend;
    {
        std::lock_guard lock(m_controlMutex);
        m_unacked.erase(std::remove_if(m_unacked.begin(), m_unacked.end(),
                                       [&](const PendingChunk& c) {
                                           if (SeqLess(c.chunkSeq, ack.cumulative)) return true;
                                           const uint32_t delta = c.chunkSeq - ack.cumulative - 1;
                                           return delta < 32 && (ack.selectiveMask & (1u << delta));
                                       }),
                        m_unacked.end());
        const int64_t now = NowNs();
        while (!m_sendQueue.empty() && m_unacked.size() < kMaxInFlightChunks) {
            auto chunk = std::move(m_sendQueue.front());
            m_sendQueue.pop_front();
            chunk.lastSendNs = now;
            m_unacked.push_back(std::move(chunk));
            toSend.push_back(m_unacked.back().payload);  // same order as m_unacked
        }
    }
    for (const auto& p : toSend) SendRaw(PacketType::Control, p.data(), p.size(), nullptr, 0);
}

void Connection::HandlePong(const PongPayload& pong) {
    const int64_t now = NowNs();
    if (now < 0 || pong.originalSenderTimeNs > uint64_t(now)) return;
    const uint64_t rttNs = uint64_t(now) - pong.originalSenderTimeNs;
    if (rttNs > uint64_t(MsToNs(5000))) return;
    const double rttMs = NsToMs(int64_t(rttNs));
    // A49: compute on locals, publish once - Tick reads these from the tick thread.
    double srttMs = m_srttMs.load(std::memory_order_relaxed);
    double rttVarMs = m_rttVarMs.load(std::memory_order_relaxed);
    if (srttMs == 0) {
        srttMs = rttMs;
        rttVarMs = rttMs / 2;
    } else {
        rttVarMs = 0.75 * rttVarMs + 0.25 * std::fabs(srttMs - rttMs);
        srttMs = 0.875 * srttMs + 0.125 * rttMs;
    }
    m_srttMs.store(srttMs, std::memory_order_relaxed);
    m_rttVarMs.store(rttVarMs, std::memory_order_relaxed);
    {
        std::lock_guard lock(m_statsMutex);
        m_stats.rttMs = srttMs;
        m_stats.rttVarMs = rttVarMs;
    }
    // Clock offset: trust samples with near-minimal RTT (least queuing asymmetry).
    // The minimum decays every 10 s so we follow route changes.
    if (now - m_minRttAtNs > 10'000'000'000LL) m_minRttMs = 1e9;
    if (rttMs <= m_minRttMs + 0.5) {
        if (rttMs < m_minRttMs) {
            m_minRttMs = rttMs;
            m_minRttAtNs = now;
        }
        if (pong.responderTimeNs <= uint64_t(INT64_MAX)) {
            const int64_t localMid = int64_t(pong.originalSenderTimeNs + rttNs / 2);
            const int64_t offset = int64_t(pong.responderTimeNs) - localMid;
            if (!m_hasClockOffset) {
                m_clockOffsetNs = offset;
                m_hasClockOffset = true;
            } else {
                const int64_t cur = m_clockOffsetNs.load();
                const int64_t deltaQ = (offset / 4) - (cur / 4);
                const int64_t deltaR = (offset % 4) - (cur % 4);
                m_clockOffsetNs = cur + deltaQ + (deltaR / 4);
            }
        }
    }
}

void Connection::Tick(int64_t nowNs) {
    if (nowNs - m_lastPingNs >= kPingIntervalNs) {
        m_lastPingNs = nowNs;
        PingPayload ping{uint64_t(nowNs), m_pingId.fetch_add(1, std::memory_order_relaxed)};
        Send(PacketType::Ping, &ping, sizeof(ping));
    }
    // A49: one atomic snapshot each, no locked send (a lock here would nest with SendRaw).
    const double srttMs = m_srttMs.load(std::memory_order_relaxed);
    const double rttVarMs = m_rttVarMs.load(std::memory_order_relaxed);
    double rto = srttMs > 0 ? srttMs + 4 * rttVarMs : 100.0;
    rto = std::clamp(rto, 15.0, 1000.0);
    const int64_t rtoNs = MsToNs(rto);

    std::vector<std::vector<uint8_t>> resend;
    {
        std::lock_guard lock(m_controlMutex);
        for (auto& chunk : m_unacked) {
            const int64_t backoff = rtoNs << std::min(chunk.retries, 4);
            if (nowNs - chunk.lastSendNs >= backoff) {
                chunk.lastSendNs = nowNs;
                chunk.retries++;
                resend.push_back(chunk.payload);
            }
        }
    }
    if (!resend.empty()) {
        std::lock_guard lock(m_statsMutex);
        m_stats.controlRetransmits += resend.size();
    }
    for (const auto& p : resend) SendRaw(PacketType::Control, p.data(), p.size(), nullptr, 0);

    // Disconnect retry window (see SendDisconnect): one packet every 40 ms until it ends.
    const int64_t disconnectUntil = m_disconnectUntilNs.load(std::memory_order_relaxed);
    if (disconnectUntil > nowNs &&
        nowNs - m_disconnectLastNs.load(std::memory_order_relaxed) >= MsToNs(40)) {
        m_disconnectLastNs.store(nowNs, std::memory_order_relaxed);
        Send(PacketType::Disconnect, nullptr, 0);
    }
}

}  // namespace rc
