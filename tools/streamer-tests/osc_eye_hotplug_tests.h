// Offline tests for multi-source OscEyeReceiver (Subscribe + Listen hotplug, priority arbiter,
// per-source parser isolation, Listen double hard isolation, WSAAEADDRINUSE backoff, P1-8 pause).
// Header-only, inline, no main(); returns failed check count via RunAll(). Self-contained
// Winsock/OSC builders and socket peers — does NOT touch PaperTracker or any external process.
#pragma once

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
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "rc/platform.h"
#include "rc/protocol.h"
#include "vr/osc_eye_receiver.h"

namespace rcs_osc_hotplug_test {

inline int& FailCount() {
    static int count = 0;
    return count;
}

inline int& CheckCount() {
    static int count = 0;
    return count;
}

#define RC_OSC_HP_CHECK(cond)                                                      \
    do {                                                                           \
        ++CheckCount();                                                            \
        if (!(cond)) {                                                             \
            ++FailCount();                                                         \
            std::printf("FAIL osc_eye_hotplug_tests.h:%d: %s\n", __LINE__, #cond); \
        }                                                                          \
    } while (0)

inline constexpr int64_t kMsNs = 1'000'000LL;
inline constexpr int64_t kSecNs = 1'000'000'000LL;

inline bool EnsureWinsock() {
    static const bool ok = []() {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    return ok;
}

inline int64_t SteadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Exact PaperTracker OSC subscribe/unsubscribe wire payloads (must never be emitted by Listen).
inline const uint8_t kExpectedSubscribeMsg[36] = {
    '/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
    '/', 'v', '1', '/', 's', 'u', 'b', 's', 'c', 'r', 'i', 'b', 'e', '\0', ',', '\0', '\0', '\0'};
inline const uint8_t kExpectedUnsubscribeMsg[40] = {
    '/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
    '/', 'v', '1', '/', 'u', 'n', 's', 'u', 'b', 's', 'c', 'r', 'i', 'b', 'e', '\0', '\0', '\0',
    ',', '\0', '\0', '\0'};

struct ScopedSocket {
    SOCKET s = INVALID_SOCKET;
    explicit ScopedSocket(SOCKET sock = INVALID_SOCKET) : s(sock) {}
    ~ScopedSocket() {
        if (s != INVALID_SOCKET) closesocket(s);
    }
    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;
    void Reset(SOCKET sock = INVALID_SOCKET) {
        if (s != INVALID_SOCKET) closesocket(s);
        s = sock;
    }
};

inline SOCKET BindUdpLoopback(uint16_t port, bool exclusiveAddrUse = false, uint16_t* outPort = nullptr) {
    EnsureWinsock();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    if (exclusiveAddrUse) {
        BOOL yes = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes));
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        closesocket(s);
        if (outPort) *outPort = 0;
        (void)err;
        return INVALID_SOCKET;
    }
    u_long nonBlock = 1;
    ioctlsocket(s, FIONBIO, &nonBlock);
    sockaddr_in bound{};
    int boundLen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0 && boundLen >= int(sizeof(bound))) {
        if (outPort) *outPort = ntohs(bound.sin_port);
    } else if (outPort) {
        *outPort = port;
    }
    return s;
}

inline uint16_t PickFreeUdpPort() {
    uint16_t port = 0;
    ScopedSocket s(BindUdpLoopback(0, false, &port));
    return port;
}

inline bool SendRaw(SOCKET fromSock, uint16_t toPort, const uint8_t* data, size_t n) {
    if (fromSock == INVALID_SOCKET || toPort == 0) return false;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(toPort);
    const int rc = sendto(fromSock, reinterpret_cast<const char*>(data), static_cast<int>(n), 0,
                          reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    return rc == int(n);
}

struct ReceivedDatagram {
    std::vector<uint8_t> bytes;
    uint16_t fromPort = 0;
};

inline size_t DrainUdp(SOCKET s, std::vector<ReceivedDatagram>* out = nullptr) {
    size_t count = 0;
    for (int i = 0; i < 512; ++i) {
        uint8_t buf[2048];
        sockaddr_in from{};
        int fromLen = sizeof(from);
        const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n == SOCKET_ERROR || n <= 0) break;
        ++count;
        if (out && fromLen >= int(sizeof(sockaddr_in)) && from.sin_family == AF_INET) {
            out->push_back({std::vector<uint8_t>(buf, buf + n), ntohs(from.sin_port)});
        }
    }
    return count;
}

inline bool IsExactSubscribe(const std::vector<uint8_t>& b) {
    return b.size() == sizeof(kExpectedSubscribeMsg) &&
           std::memcmp(b.data(), kExpectedSubscribeMsg, sizeof(kExpectedSubscribeMsg)) == 0;
}

inline bool IsExactUnsubscribe(const std::vector<uint8_t>& b) {
    return b.size() == sizeof(kExpectedUnsubscribeMsg) &&
           std::memcmp(b.data(), kExpectedUnsubscribeMsg, sizeof(kExpectedUnsubscribeMsg)) == 0;
}

inline void PushBe32(std::vector<uint8_t>& p, uint32_t v) {
    p.push_back(uint8_t((v >> 24) & 0xFF));
    p.push_back(uint8_t((v >> 16) & 0xFF));
    p.push_back(uint8_t((v >> 8) & 0xFF));
    p.push_back(uint8_t(v & 0xFF));
}

inline std::vector<uint8_t> BuildPtV1(uint32_t seq, uint32_t flags, float yawDeg, float pitchDeg = 0.0f) {
    std::vector<uint8_t> p = {'/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
                              '/', 'v', '1', 0, 0, 0, ',', 'i', 'i', 'i', 'f', 'f', 'f', 'f', 'f', 'f', 0, 0};
    auto pushF = [&](float f) {
        uint32_t b = 0;
        std::memcpy(&b, &f, 4);
        PushBe32(p, b);
    };
    PushBe32(p, seq);
    PushBe32(p, flags);
    PushBe32(p, uint32_t(500));
    pushF(yawDeg); pushF(pitchDeg); pushF(yawDeg); pushF(pitchDeg); pushF(yawDeg); pushF(pitchDeg);
    return p;
}

inline std::vector<uint8_t> BuildOscMsg(const char* addr, const char* tags,
                                       std::initializer_list<float> args) {
    std::vector<uint8_t> p;
    auto pushOscStr = [&](const char* s) {
        const size_t start = p.size();
        const size_t len = std::strlen(s);
        for (size_t i = 0; i < len; ++i) p.push_back(uint8_t(s[i]));
        p.push_back(0);
        while ((p.size() - start) % 4 != 0) p.push_back(0);
    };
    pushOscStr(addr);
    pushOscStr(tags);
    for (float f : args) {
        uint32_t b = 0;
        std::memcpy(&b, &f, 4);
        PushBe32(p, b);
    }
    return p;
}

inline bool SendGaze(SOCKET fromSock, uint16_t toPort, uint32_t& seq, float yawDeg) {
    ++seq;
    if (seq == 0) seq = 1;
    const auto pkt = BuildPtV1(seq, 0x3u, yawDeg);
    return SendRaw(fromSock, toPort, pkt.data(), pkt.size());
}

inline bool SendBlink(SOCKET fromSock, uint16_t toPort, float closedAmount) {
    const auto pkt = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {closedAmount});
    return SendRaw(fromSock, toPort, pkt.data(), pkt.size());
}

inline bool IsCenterUntracked(const rc::GazePayload& g) {
    return g.flags == 0 && g.reserved[0] == 0 && g.reserved[1] == 0 && g.reserved[2] == 0 &&
           g.gaze[0][0] == 0.0f && g.gaze[0][1] == 0.0f && g.gaze[0][2] == -1.0f &&
           g.gaze[1][0] == 0.0f && g.gaze[1][1] == 0.0f && g.gaze[1][2] == -1.0f;
}

inline bool IsTrackedNonZeroFlags(const rc::GazePayload& g) {
    return g.flags != 0 && (g.flags & (rc::kGazeLeftValid | rc::kGazeRightValid)) != 0;
}

struct CallbackLog {
    mutable std::mutex mu;
    std::vector<rc::GazePayload> items;
    std::vector<int64_t> atNs;

    void Push(const rc::GazePayload& g) {
        std::lock_guard<std::mutex> lk(mu);
        items.push_back(g);
        atNs.push_back(SteadyNowNs());
    }

    size_t Size() const {
        std::lock_guard<std::mutex> lk(mu);
        return items.size();
    }

    void Snapshot(std::vector<rc::GazePayload>& outItems, std::vector<int64_t>& outTimes) const {
        std::lock_guard<std::mutex> lk(mu);
        outItems = items;
        outTimes = atNs;
    }
};

template <typename Pred>
inline bool WaitUntil(int64_t deadlineMs, Pred pred) {
    const int64_t end = SteadyNowNs() + deadlineMs * kMsNs;
    while (true) {
        if (pred()) return true;
        if (SteadyNowNs() >= end) return pred();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

inline rcs::OscEyeSourceConfig MakeSubSource(const std::string& id, uint16_t port, int priority) {
    rcs::OscEyeSourceConfig c;
    c.id = id;
    c.mode = rcs::OscTransportMode::Subscribe;
    c.port = port;
    c.priority = priority;
    c.enabled = true;
    c.bindAddress = "127.0.0.1";
    return c;
}

inline rcs::OscEyeSourceConfig MakeListenSource(const std::string& id, uint16_t port, int priority) {
    rcs::OscEyeSourceConfig c = MakeSubSource(id, port, priority);
    c.mode = rcs::OscTransportMode::Listen;
    return c;
}

// ---------------------------------------------------------------------------
// Pure deterministic tests (no sockets, no sleeps): arbiter, parser isolation,
// Listen / session-inactive transport policy, scheduler ladder.
// ---------------------------------------------------------------------------

inline void TestArbiterPure() {
    using rcs::OscGazeArbiter;
    rc::GazePayload a{};  // source A payload (x = +0.30)
    a.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
    a.gaze[0][0] = 0.30f; a.gaze[0][2] = -0.95f; a.gaze[1][0] = 0.30f; a.gaze[1][2] = -0.95f;
    rc::GazePayload b{};  // source B payload (x = -0.30)
    b.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
    b.gaze[0][0] = -0.30f; b.gaze[0][2] = -0.95f; b.gaze[1][0] = -0.30f; b.gaze[1][2] = -0.95f;
    rc::GazePayload c{};
    c.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
    c.gaze[0][0] = 0.10f; c.gaze[0][2] = -0.99f; c.gaze[1][0] = 0.10f; c.gaze[1][2] = -0.99f;

    const int64_t t0 = 100 * kSecNs;

    // Priority: smaller value wins; priority 1 (idx 1) > 5 (idx 2) > 10 (idx 0).
    OscGazeArbiter arb;
    arb.ConfigurePriorities({10, 1, 5});
    rc::GazePayload out{};
    RC_OSC_HP_CHECK(!arb.Poll(t0, out));  // nothing fed yet -> no callback
    RC_OSC_HP_CHECK(arb.SelectedIndex() == -1);

    arb.OnGaze(2, c, t0);  // idx 2 (prio 5) active first
    RC_OSC_HP_CHECK(arb.Poll(t0, out));
    RC_OSC_HP_CHECK(arb.SelectedIndex() == 2 && out.gaze[0][0] == c.gaze[0][0] && out.flags != 0);
    RC_OSC_HP_CHECK(!arb.Poll(t0 + 5 * kMsNs, out));  // no new gaze -> no duplicate emission

    arb.OnGaze(0, a, t0 + 10 * kMsNs);  // idx 0 (prio 10) lower priority: must NOT preempt
    RC_OSC_HP_CHECK(!arb.Poll(t0 + 10 * kMsNs, out));
    RC_OSC_HP_CHECK(arb.SelectedIndex() == 2);

    arb.OnGaze(1, b, t0 + 20 * kMsNs);  // idx 1 (prio 1) higher priority: preempts immediately
    RC_OSC_HP_CHECK(arb.Poll(t0 + 20 * kMsNs, out));
    RC_OSC_HP_CHECK(arb.SelectedIndex() == 1 && out.gaze[0][0] == b.gaze[0][0] && IsTrackedNonZeroFlags(out));
    RC_OSC_HP_CHECK(!arb.Poll(t0 + 21 * kMsNs, out));

    // Fresh gaze on winner is emitted; non-winner fresh gaze is not.
    arb.OnGaze(2, c, t0 + 30 * kMsNs);
    RC_OSC_HP_CHECK(!arb.Poll(t0 + 30 * kMsNs, out));
    arb.OnGaze(1, b, t0 + 31 * kMsNs);
    RC_OSC_HP_CHECK(arb.Poll(t0 + 31 * kMsNs, out));

    // Tie-break by config order: equal priority keeps earlier active index.
    OscGazeArbiter tie;
    tie.ConfigurePriorities({5, 5});
    tie.OnGaze(0, a, t0);
    RC_OSC_HP_CHECK(tie.Poll(t0, out) && tie.SelectedIndex() == 0);
    tie.OnGaze(1, b, t0 + 5 * kMsNs);
    RC_OSC_HP_CHECK(!tie.Poll(t0 + 5 * kMsNs, out) && tie.SelectedIndex() == 0);
    OscGazeArbiter tie2;
    tie2.ConfigurePriorities({5, 5});
    tie2.OnGaze(1, b, t0);
    RC_OSC_HP_CHECK(tie2.Poll(t0, out) && tie2.SelectedIndex() == 1);
    tie2.OnGaze(0, a, t0 + 5 * kMsNs);  // idx 0 strictly earlier index at equal priority
    RC_OSC_HP_CHECK(tie2.Poll(t0 + 5 * kMsNs, out) && tie2.SelectedIndex() == 0);

    // Exact kActiveTimeoutNs active window boundary: active at t + threshold, timeout at t + threshold + 1 ns.
    OscGazeArbiter single;
    single.ConfigurePriorities({0});
    single.OnGaze(0, a, t0);
    RC_OSC_HP_CHECK(single.Poll(t0, out) && IsTrackedNonZeroFlags(out));
    RC_OSC_HP_CHECK(!single.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs, out));
    RC_OSC_HP_CHECK(single.IsSourceActive(0) && single.SelectedIndex() == 0);
    RC_OSC_HP_CHECK(single.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs + 1, out));
    RC_OSC_HP_CHECK(IsCenterUntracked(out));
    RC_OSC_HP_CHECK(!single.IsSourceActive(0) && single.SelectedIndex() == -1);
    RC_OSC_HP_CHECK(!single.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs + 2, out));  // center only once

    // Untracked packets (flags == 0) never activate a source or refresh it.
    OscGazeArbiter untrackedOnly;
    untrackedOnly.ConfigurePriorities({0});
    untrackedOnly.OnGaze(0, OscGazeArbiter::CenterUntrackedGaze(), t0);
    RC_OSC_HP_CHECK(!untrackedOnly.Poll(t0, out) && untrackedOnly.SelectedIndex() == -1);

    // Smooth switch from timed-out higher-priority source to still-active lower-priority source:
    // emits lower-priority tracked gaze (never center in between), then center once on all-timeout.
    OscGazeArbiter handoff;
    handoff.ConfigurePriorities({1, 2});  // idx 0 high priority, idx 1 low priority
    handoff.OnGaze(0, a, t0);
    handoff.OnGaze(1, b, t0);
    RC_OSC_HP_CHECK(handoff.Poll(t0, out) && handoff.SelectedIndex() == 0 && out.gaze[0][0] == a.gaze[0][0]);
    const int64_t idx1Fresh = t0 + 1500 * kMsNs;
    handoff.OnGaze(1, b, idx1Fresh);  // idx 1 keeps streaming; idx 0 goes silent after t0
    RC_OSC_HP_CHECK(!handoff.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs, out));  // boundary: idx 0 still active
    const int64_t switchAt = t0 + OscGazeArbiter::kActiveTimeoutNs + 1;
    RC_OSC_HP_CHECK(handoff.Poll(switchAt, out));
    RC_OSC_HP_CHECK(IsTrackedNonZeroFlags(out) && out.gaze[0][0] == b.gaze[0][0]);
    RC_OSC_HP_CHECK(handoff.SelectedIndex() == 1 && !handoff.IsSourceActive(0) && handoff.IsSourceActive(1));
    RC_OSC_HP_CHECK(!handoff.Poll(switchAt + 1, out));
    RC_OSC_HP_CHECK(handoff.Poll(idx1Fresh + OscGazeArbiter::kActiveTimeoutNs + 1, out));
    RC_OSC_HP_CHECK(IsCenterUntracked(out) && handoff.SelectedIndex() == -1);

    // Full-confidence (ptFlags==7) gaze keeps the source alive through kActiveTimeoutNs and only
    // times out at kFullValidTimeoutNs; an ordinary sample dies at the base threshold.
    {
        OscGazeArbiter grace;
        grace.ConfigurePriorities({0});
        grace.OnGaze(0, a, t0, true);
        RC_OSC_HP_CHECK(grace.Poll(t0, out) && grace.IsSourceActive(0));
        // Past the base threshold, inside the full-valid grace: still active, no duplicate emit.
        RC_OSC_HP_CHECK(!grace.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs + 1, out));
        RC_OSC_HP_CHECK(grace.IsSourceActive(0));
        // Past the full-valid grace: center untracked once.
        RC_OSC_HP_CHECK(grace.Poll(t0 + OscGazeArbiter::kFullValidTimeoutNs + 1, out));
        RC_OSC_HP_CHECK(IsCenterUntracked(out) && !grace.IsSourceActive(0));

        OscGazeArbiter plain;
        plain.ConfigurePriorities({0});
        plain.OnGaze(0, a, t0, false);
        RC_OSC_HP_CHECK(plain.Poll(t0, out) && plain.IsSourceActive(0));
        RC_OSC_HP_CHECK(plain.Poll(t0 + OscGazeArbiter::kActiveTimeoutNs + 1, out));
        RC_OSC_HP_CHECK(IsCenterUntracked(out) && !plain.IsSourceActive(0));
    }

    // Reset: returns center iff a tracked winner was latched, exactly once.
    rc::GazePayload resetOut{};
    OscGazeArbiter resetIdle;
    resetIdle.ConfigurePriorities({0, 1});
    RC_OSC_HP_CHECK(!resetIdle.Reset(resetOut));
    resetIdle.OnGaze(0, a, t0);
    RC_OSC_HP_CHECK(resetIdle.Poll(t0, resetOut));
    RC_OSC_HP_CHECK(resetIdle.Reset(resetOut) && IsCenterUntracked(resetOut));
    RC_OSC_HP_CHECK(!resetIdle.Reset(resetOut));
    RC_OSC_HP_CHECK(!resetIdle.Poll(t0 + 1, resetOut));

    // Disabled sources never win; SetSourceEnabled(false) drops cached gaze.
    OscGazeArbiter en;
    en.ConfigurePriorities({0, 1}, {true, false});
    en.OnGaze(1, b, t0);
    RC_OSC_HP_CHECK(!en.Poll(t0, out) && en.SelectedIndex() == -1);
    en.OnGaze(0, a, t0);
    RC_OSC_HP_CHECK(en.Poll(t0, out) && en.SelectedIndex() == 0);
    en.SetSourceEnabled(0, false);
    en.OnGaze(1, b, t0 + 1);
    // Clearing the only active source while the peer is disabled transitions to center ONCE.
    RC_OSC_HP_CHECK(en.Poll(t0 + 1, out) && IsCenterUntracked(out) && en.SelectedIndex() == -1);
    RC_OSC_HP_CHECK(!en.Poll(t0 + 2, out));
}

// ---------------------------------------------------------------------------
// Pure parser-state isolation: two OscEyeParserState instances never share
// blink-hold / PaperTracker sequence state.
// ---------------------------------------------------------------------------
inline void TestParserStateIsolationPure() {
    using rcs::OscEyeParserState;
    using rcs::OscEyeReceiver;
    OscEyeParserState stateA;
    rc::GazePayload g{};
    std::string addr;
    float nx = 0.0f, ny = 0.0f;
    bool updated = false;

    // Source A: PaperTracker v1 seq 500, both eyes yaw +30.
    auto a1 = BuildPtV1(500, 0x3u, 30.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(a1.data(), a1.size(), false, false, stateA, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && g.gaze[0][0] > 0.4f && g.flags != 0);

    // Source A blink on -> subsequent A gaze holds A's last valid gaze.
    auto blinkOn = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.95f});
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(blinkOn.data(), blinkOn.size(), false, false, stateA, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(!updated);

    // Source B: independent parser state; seq 1 (lower than A's 500) yaw -30 must parse normally.
    OscEyeParserState stateB;
    auto b1 = BuildPtV1(1, 0x3u, -30.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(b1.data(), b1.size(), false, false, stateB, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && g.gaze[0][0] < -0.4f && g.flags != 0);

    // A's blink flag must not leak into B: new B gaze updates immediately.
    auto b2 = BuildPtV1(2, 0x3u, -20.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(b2.data(), b2.size(), false, false, stateB, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && g.gaze[0][0] < -0.3f);

    // A's own state is still blink-held: a new A gaze holds last valid (+30), not the new -30.
    auto a2 = BuildPtV1(501, 0x3u, -30.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(a2.data(), a2.size(), false, false, stateA, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && g.gaze[0][0] > 0.4f);

    // Duplicate sequence detection is per source: A duplicate seq 501 is repeated, B seq 3 is new.
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(a2.data(), a2.size(), false, false, stateA, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(stateA.isRepeatedGaze);
    auto b3 = BuildPtV1(3, 0x3u, -20.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(b3.data(), b3.size(), false, false, stateB, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && !stateB.isRepeatedGaze);

    // Blink off on A restores normal A gaze.
    auto blinkOff = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.0f});
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(blinkOff.data(), blinkOff.size(), false, false, stateA, g, addr, nx, ny, updated));
    auto a3 = BuildPtV1(502, 0x3u, -35.0f, 0.0f);
    RC_OSC_HP_CHECK(OscEyeReceiver::ParsePacket(a3.data(), a3.size(), false, false, stateA, g, addr, nx, ny, updated));
    RC_OSC_HP_CHECK(updated && g.gaze[0][0] < -0.45f);
}

// ---------------------------------------------------------------------------
// Pure deterministic transport policy + scheduler contract (no sockets, no sleeps):
// - Subscribe backoff ladder 1.5s -> 2s -> 2s -> 2s (cap 2s), reset on valid packet;
// - 3000 ms gaze timeout exact boundary (3500 ms grace for ptFlags==7 full-confidence); OnConnReset 1.5 s floor; idle port rotation;
// - Listen hard isolation (never touches scheduler / never emits transport actions);
// - P1-8: !sessionActive across simulated 3600 s => zero subscribe/rotate/timeout actions.
// ---------------------------------------------------------------------------
inline void TestTransportPolicyPure() {
    using rcs::OscSubscribeScheduler;
    using rcs::OscTransportMode;
    using rcs::TickOscSourceTransport;
    constexpr int64_t ms = kMsNs;
    constexpr int64_t sec = kSecNs;
    const int64_t t0 = 100 * sec;

    // 1. Inactive backoff ladder 1.5s -> 2s -> 2s -> 2s (capped at 2s).
    {
        OscSubscribeScheduler s;
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t0));
        s.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t0 + 1500 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t0 + 1500 * ms));
        const int64_t t1 = t0 + 1500 * ms;
        s.OnSubscribeSent(t1);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t1 + 2000 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t1 + 2000 * ms));
        const int64_t t2 = t1 + 2000 * ms;
        s.OnSubscribeSent(t2);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t2 + 2000 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t2 + 2000 * ms));
        const int64_t t3 = t2 + 2000 * ms;
        s.OnSubscribeSent(t3);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t3 + 2 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t3 + 2 * sec));
        const int64_t t4 = t3 + 2 * sec;
        s.OnSubscribeSent(t4);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t4 + 2 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t4 + 2 * sec));  // capped at 2 s
    }

    // 2. Active renewal (1 s) + valid packet resets ladder; 3000 ms timeout boundary then 1.5 s retry.
    {
        OscSubscribeScheduler s;
        s.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(s.OnPacketReceived(t0 + 100 * ms));
        RC_OSC_HP_CHECK(s.active && s.backoffStep == 0);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t0 + 1 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t0 + 1 * sec));
        s.OnSubscribeSent(t0 + 1 * sec);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t0 + 1 * sec + 1000 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t0 + 1 * sec + 1000 * ms));
        RC_OSC_HP_CHECK(s.backoffStep == 0);  // active renewals do not advance the inactive ladder

        s.OnSubscribeSent(t0 + 2 * sec);
        const int64_t lastValid = t0 + 2 * sec + 10 * ms;
        RC_OSC_HP_CHECK(!s.OnPacketReceived(lastValid));  // already active: refresh only
        RC_OSC_HP_CHECK(!s.OnTimeoutCheck(lastValid + OscSubscribeScheduler::kActiveTimeoutNs));  // exactly 3000 ms: still active
        RC_OSC_HP_CHECK(s.active);
        const int64_t expiredAt = lastValid + OscSubscribeScheduler::kActiveTimeoutNs + 1;
        RC_OSC_HP_CHECK(s.OnTimeoutCheck(expiredAt));
        RC_OSC_HP_CHECK(!s.active);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(expiredAt + 1500 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(expiredAt + 1500 * ms));
        const int64_t r1 = expiredAt + 1500 * ms;
        s.OnSubscribeSent(r1);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(r1 + 2000 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(r1 + 2000 * ms));
        s.OnSubscribeSent(r1 + 2000 * ms);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(r1 + 2000 * ms + 2000 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(r1 + 2000 * ms + 2000 * ms));
    }

    // 3. OnConnReset floor: no sub-1.5 s retry spin.
    {
        OscSubscribeScheduler s;
        s.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(s.OnPacketReceived(t0 + 10 * ms));
        RC_OSC_HP_CHECK(s.OnConnReset(t0 + 300 * ms));
        RC_OSC_HP_CHECK(!s.active);
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t0 + 300 * ms));
        RC_OSC_HP_CHECK(!s.ShouldSubscribe(t0 + 1500 * ms - 1));
        RC_OSC_HP_CHECK(s.ShouldSubscribe(t0 + 1500 * ms));
    }

    // 4. Idle ephemeral port rotation (Subscribe only): 60 s, empty packets keep peer alive,
    //    two idle rebinds push the next window to 5 min; valid packet resets waiting state.
    {
        OscSubscribeScheduler s;
        s.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(t0 + 60 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldRebindSocket(t0 + 60 * sec));
        const int64_t emptyAt = t0 + 60 * sec - 5 * ms;
        s.OnEmptyPacketReceived(emptyAt);
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(t0 + 60 * sec));
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(emptyAt + 60 * sec - 1));  // empty reply keeps peer alive 60 s
        RC_OSC_HP_CHECK(s.ShouldRebindSocket(emptyAt + 60 * sec));
        const int64_t rb1 = emptyAt + 60 * sec;
        s.OnSocketRebound(rb1);
        RC_OSC_HP_CHECK(s.ShouldSubscribe(rb1));
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(rb1));
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(rb1 + 60 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldRebindSocket(rb1 + 60 * sec));
        const int64_t rb2 = rb1 + 60 * sec;
        s.OnSocketRebound(rb2);
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(rb2 + 60 * sec));
        RC_OSC_HP_CHECK(!s.ShouldRebindSocket(rb2 + 300 * sec - 1));
        RC_OSC_HP_CHECK(s.ShouldRebindSocket(rb2 + 300 * sec));
        RC_OSC_HP_CHECK(s.OnPacketReceived(rb2 + 300 * sec));
        RC_OSC_HP_CHECK(s.waitingRebinds == 0 && s.lastEmptyPacketNs == 0 && s.backoffStep == 0);
    }

    // 5. Listen hard isolation: simulated >10 min advance never touches the scheduler or emits actions.
    {
        OscSubscribeScheduler s;
        const OscSubscribeScheduler before = s;
        bool anyAction = false;
        for (int64_t t = 0; t <= 601 * sec; t += 100 * ms) {
            const auto a = TickOscSourceTransport(OscTransportMode::Listen, true, s, t0 + t);
            if (a.sendSubscribe || a.rotateSocket || a.resetParserOnTimeout || a.pauseForSession) anyAction = true;
        }
        RC_OSC_HP_CHECK(!anyAction);
        RC_OSC_HP_CHECK(s.active == before.active && s.lastSubscribeNs == before.lastSubscribeNs &&
                        s.nextSubscribeNs == before.nextSubscribeNs && s.lastPacketNs == before.lastPacketNs &&
                        s.lastEmptyPacketNs == before.lastEmptyPacketNs && s.waitingSinceNs == before.waitingSinceNs &&
                        s.waitingRebinds == before.waitingRebinds && s.backoffStep == before.backoffStep);
    }

    // 6. P1-8 !sessionActive across simulated 3600 s: zero subscribe/rotate/timeout actions,
    //    backoff/idle state stays reset, and resume fires subscribe immediately.
    {
        OscSubscribeScheduler s;
        s.OnSubscribeSent(t0);
        s.waitingRebinds = 2;
        s.lastEmptyPacketNs = t0 + 5 * ms;
        const int64_t pauseStart = t0 + 100 * ms;
        int subscribeTicks = 0;
        int rotateTicks = 0;
        int timeoutTicks = 0;
        bool allPaused = true;
        for (int64_t t = 0; t <= 3600 * sec; t += 50 * ms) {
            const auto a = TickOscSourceTransport(OscTransportMode::Subscribe, false, s, pauseStart + t);
            if (a.sendSubscribe) ++subscribeTicks;
            if (a.rotateSocket) ++rotateTicks;
            if (a.resetParserOnTimeout) ++timeoutTicks;
            if (!a.pauseForSession) allPaused = false;
        }
        RC_OSC_HP_CHECK(allPaused);
        RC_OSC_HP_CHECK(subscribeTicks == 0);
        RC_OSC_HP_CHECK(rotateTicks == 0);
        RC_OSC_HP_CHECK(timeoutTicks == 0);
        RC_OSC_HP_CHECK(s.waitingSinceNs == 0 && s.waitingRebinds == 0 && s.nextSubscribeNs == 0 &&
                        s.lastSubscribeNs == 0 && s.backoffStep == 0 && !s.active);
        const auto resumed = TickOscSourceTransport(OscTransportMode::Subscribe, true, s, pauseStart + 3600 * sec + 1);
        RC_OSC_HP_CHECK(resumed.sendSubscribe && !resumed.rotateSocket && !resumed.resetParserOnTimeout &&
                        !resumed.pauseForSession);
    }

    // 7. ptFlags==7 full-confidence samples get the longer kFullValidTimeoutNs grace; ordinary
    //    samples still time out at the base kActiveTimeoutNs.
    {
        OscSubscribeScheduler full;
        full.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(full.OnPacketReceived(t0 + 10 * ms, true));  // full-confidence (ptFlags==7)
        RC_OSC_HP_CHECK(full.active);
        // Past the base threshold but inside the full-valid grace: still active.
        RC_OSC_HP_CHECK(!full.OnTimeoutCheck(t0 + 10 * ms + OscSubscribeScheduler::kActiveTimeoutNs + 1));
        RC_OSC_HP_CHECK(full.active);
        // Past the full-valid grace: times out.
        RC_OSC_HP_CHECK(full.OnTimeoutCheck(t0 + 10 * ms + OscSubscribeScheduler::kFullValidTimeoutNs + 1));
        RC_OSC_HP_CHECK(!full.active);

        OscSubscribeScheduler plain;
        plain.OnSubscribeSent(t0);
        RC_OSC_HP_CHECK(plain.OnPacketReceived(t0 + 10 * ms, false));  // ordinary sample
        RC_OSC_HP_CHECK(!plain.OnTimeoutCheck(t0 + 10 * ms + OscSubscribeScheduler::kActiveTimeoutNs));
        RC_OSC_HP_CHECK(plain.OnTimeoutCheck(t0 + 10 * ms + OscSubscribeScheduler::kActiveTimeoutNs + 1));
        RC_OSC_HP_CHECK(!plain.active);
    }
}

// ---------------------------------------------------------------------------
// Real socket tests
// ---------------------------------------------------------------------------
inline void TestListenIdleTenMinutesReal() {
    const uint16_t listenPort = PickFreeUdpPort();
    RC_OSC_HP_CHECK(listenPort != 0);
    rcs::OscEyeReceiver rx;
    CallbackLog log;
    rx.SetCallback([&](const rc::GazePayload& g) { log.Push(g); });
    rx.SetSessionActive(true);
    rx.ConfigureSources({MakeListenSource("listen_idle", listenPort, 0)}, false, false);
    const bool bound = WaitUntil(3000, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].listening && st[0].localPort == listenPort;
    });
    RC_OSC_HP_CHECK(bound);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    {
        const auto st = rx.SourceStatuses();
        RC_OSC_HP_CHECK(st.size() == 1);
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].port == listenPort);
            RC_OSC_HP_CHECK(st[0].localPort == listenPort);  // fixed port never rotated
            RC_OSC_HP_CHECK(st[0].listening);
            RC_OSC_HP_CHECK(st[0].rebindCount == 0);
            RC_OSC_HP_CHECK(st[0].bindCount == 1);
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].unsubscribeCount == 0);
            RC_OSC_HP_CHECK(!st[0].active);
        }
    }
    ScopedSocket sender(BindUdpLoopback(0));
    auto gazeMsg = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {0.0f, 25.0f});
    RC_OSC_HP_CHECK(SendRaw(sender.s, listenPort, gazeMsg.data(), gazeMsg.size()));
    const bool gotTracked = WaitUntil(2000, [&] {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        return !items.empty() && IsTrackedNonZeroFlags(items.back()) && items.back().gaze[0][0] > 0.3f;
    });
    RC_OSC_HP_CHECK(gotTracked);
    rx.Stop();
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].unsubscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].rebindCount == 0);
        }
    }
}

inline void TestConcurrentSubscribeListenReal() {
    const uint16_t listenPort = PickFreeUdpPort();
    const uint16_t peerSubPort = PickFreeUdpPort();
    RC_OSC_HP_CHECK(listenPort != 0 && peerSubPort != 0 && listenPort != peerSubPort);

    ScopedSocket peerSub(BindUdpLoopback(peerSubPort));  // fake PaperTracker server
    ScopedSocket sender(BindUdpLoopback(0));
    RC_OSC_HP_CHECK(peerSub.s != INVALID_SOCKET && sender.s != INVALID_SOCKET);

    rcs::OscEyeReceiver rx;
    CallbackLog log;
    rx.SetCallback([&](const rc::GazePayload& g) { log.Push(g); });
    rx.SetSessionActive(true);
    rx.ConfigureSources({MakeListenSource("listen_hi", listenPort, 1), MakeSubSource("sub_lo", peerSubPort, 2)},
                        false, false);
    const bool ready = WaitUntil(3000, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 2 && st[0].listening && st[0].localPort == listenPort && st[1].listening &&
               st[1].localPort != 0 && st[1].port == peerSubPort;
    });
    RC_OSC_HP_CHECK(ready);
    bool gotSubscribe = WaitUntil(2000, [&] {
        std::vector<ReceivedDatagram> datagrams;
        DrainUdp(peerSub.s, &datagrams);
        for (const auto& d : datagrams)
            if (IsExactSubscribe(d.bytes)) return true;
        return false;
    });
    RC_OSC_HP_CHECK(gotSubscribe);
    uint16_t subLocalPort = 0;
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 2) subLocalPort = st[1].localPort;
    }
    RC_OSC_HP_CHECK(subLocalPort != 0);

    // 1) Listen (higher priority, smaller number) fresh gaze wins.
    auto listenGazePos = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {0.0f, 25.0f});
    RC_OSC_HP_CHECK(SendRaw(sender.s, listenPort, listenGazePos.data(), listenGazePos.size()));
    const bool listenWon = WaitUntil(1500, [&] {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        return !items.empty() && IsTrackedNonZeroFlags(items.back()) && items.back().gaze[0][0] > 0.3f;
    });
    RC_OSC_HP_CHECK(listenWon);

    // 2) Lower-priority Subscribe source sends valid PaperTracker gaze: Listen still wins while fresh.
    uint32_t subSeq = 0;
    RC_OSC_HP_CHECK(SendGaze(peerSub.s, subLocalPort, subSeq, -30.0f));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        RC_OSC_HP_CHECK(!items.empty() && items.back().gaze[0][0] > 0.3f);
    }

    // 3) Parser isolation across real sources: put the Listen source into blink-hold, let it age
    //    out past 3000 ms, and keep Subscribe fresh. Subscribe must parse its own negative-yaw
    //    gaze (not inherit Listen's blink flag / lastValidGaze); on Listen timeout the arbiter
    //    switches smoothly to Subscribe tracked gaze.
    auto blinkOn = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.95f});
    RC_OSC_HP_CHECK(SendRaw(sender.s, listenPort, blinkOn.data(), blinkOn.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const int64_t keepEnd = SteadyNowNs() + 3500 * kMsNs;
    while (SteadyNowNs() < keepEnd) {
        RC_OSC_HP_CHECK(SendGaze(peerSub.s, subLocalPort, subSeq, -30.0f));
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
    const bool switchedToSub = WaitUntil(1000, [&] {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        return !items.empty() && IsTrackedNonZeroFlags(items.back()) && items.back().gaze[0][0] < -0.3f;
    });
    RC_OSC_HP_CHECK(switchedToSub);
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 2) {
            RC_OSC_HP_CHECK(!st[0].active && st[1].active && st[1].selected);
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0 && st[0].unsubscribeCount == 0);
        }
    }

    // 4) All sources silent > 3000 ms -> exactly one center-untracked transition callback.
    const bool gotCenter = WaitUntil(4000, [&] {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        return !items.empty() && IsCenterUntracked(items.back());
    });
    RC_OSC_HP_CHECK(gotCenter);
    {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        size_t centerCount = 0;
        for (const auto& g : items)
            if (IsCenterUntracked(g)) ++centerCount;
        RC_OSC_HP_CHECK(centerCount == 1);
    }
    rx.Stop();
}

inline void TestBindConflictRecoveryReal() {
    const uint16_t fixedPort = PickFreeUdpPort();
    RC_OSC_HP_CHECK(fixedPort != 0);
    uint16_t blockerPort = 0;
    ScopedSocket blocker(BindUdpLoopback(fixedPort, true /*SO_EXCLUSIVEADDRUSE*/, &blockerPort));
    RC_OSC_HP_CHECK(blocker.s != INVALID_SOCKET && blockerPort == fixedPort);

    rcs::OscEyeReceiver rx;
    CallbackLog log;
    rx.SetCallback([&](const rc::GazePayload& g) { log.Push(g); });
    rx.SetSessionActive(true);
    rx.ConfigureSources({MakeListenSource("listen_conflict", fixedPort, 0)}, false, false);

    const bool sawConflict = WaitUntil(3500, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].bindError == WSAEADDRINUSE;
    });
    RC_OSC_HP_CHECK(sawConflict);
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].bindError == WSAEADDRINUSE);
            RC_OSC_HP_CHECK(!st[0].listening);
            RC_OSC_HP_CHECK(st[0].port == fixedPort);  // fixed port preserved, never ephemeral
            RC_OSC_HP_CHECK(st[0].localPort == 0);
            RC_OSC_HP_CHECK(!st[0].active);
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].unsubscribeCount == 0);
        }
    }
    // Hold the blocker across at least one backoff retry (~1.5 s first rung, cap 2 s); process must stay healthy.
    std::this_thread::sleep_for(std::chrono::milliseconds(1900));
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].bindError == WSAEADDRINUSE);
            RC_OSC_HP_CHECK(!st[0].listening);
            RC_OSC_HP_CHECK(st[0].port == fixedPort);
            RC_OSC_HP_CHECK(st[0].localPort == 0);
            RC_OSC_HP_CHECK(st[0].bindAttempts >= 2);
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].unsubscribeCount == 0);
        }
    }
    blocker.Reset();  // release the fixed port
    const bool recovered = WaitUntil(12000, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].listening && st[0].bindError == 0 && st[0].localPort == fixedPort;
    });
    RC_OSC_HP_CHECK(recovered);
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].port == fixedPort);
            RC_OSC_HP_CHECK(st[0].localPort == fixedPort);
            RC_OSC_HP_CHECK(st[0].bindCount == 1);
            RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
            RC_OSC_HP_CHECK(st[0].unsubscribeCount == 0);
        }
    }
    ScopedSocket sender(BindUdpLoopback(0));
    auto gazeMsg = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {0.0f, 20.0f});
    RC_OSC_HP_CHECK(SendRaw(sender.s, fixedPort, gazeMsg.data(), gazeMsg.size()));
    const bool gotGaze = WaitUntil(2000, [&] {
        std::vector<rc::GazePayload> items;
        std::vector<int64_t> ts;
        log.Snapshot(items, ts);
        return !items.empty() && IsTrackedNonZeroFlags(items.back()) && items.back().gaze[0][0] > 0.2f;
    });
    RC_OSC_HP_CHECK(gotGaze);
    const bool active = WaitUntil(1000, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].active && st[0].selected;
    });
    RC_OSC_HP_CHECK(active);
    rx.Stop();
}

inline void TestSessionInactiveP1_8Real() {
    const uint16_t peerPort = PickFreeUdpPort();
    RC_OSC_HP_CHECK(peerPort != 0);
    ScopedSocket peer(BindUdpLoopback(peerPort));
    RC_OSC_HP_CHECK(peer.s != INVALID_SOCKET);

    rcs::OscEyeReceiver rx;
    rx.SetSessionActive(true);
    rx.Configure(true, peerPort, false, false);  // single-source Subscribe shortcut
    bool gotInitialSub = WaitUntil(2000, [&] {
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
        for (const auto& x : d)
            if (IsExactSubscribe(x.bytes)) return true;
        return false;
    });
    RC_OSC_HP_CHECK(gotInitialSub);
    // Status is published once per worker iteration (~50 ms poll); wait for the bound snapshot
    // before recording the baseline (the subscribe datagram can arrive earlier than publishStatus).
    const bool statusReady = WaitUntil(1500, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].listening && st[0].localPort != 0 && st[0].subscribeCount >= 1;
    });
    RC_OSC_HP_CHECK(statusReady);
    uint16_t localPortBefore = 0;
    uint64_t subCountBefore = 0;
    uint64_t rebindBefore = 0;
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            localPortBefore = st[0].localPort;
            subCountBefore = st[0].subscribeCount;
            rebindBefore = st[0].rebindCount;
            RC_OSC_HP_CHECK(localPortBefore != 0 && st[0].listening);
        }
    }
    {
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
    }
    rx.SetSessionActive(false);
    // Real inactive window: zero subscribe/unsubscribe datagrams, same local port, zero rebinds.
    const int64_t inactiveStart = SteadyNowNs();
    while (SteadyNowNs() - inactiveStart < 700 * kMsNs) {
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
        for (const auto& x : d) {
            RC_OSC_HP_CHECK(!IsExactSubscribe(x.bytes));
            RC_OSC_HP_CHECK(!IsExactUnsubscribe(x.bytes));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) {
            RC_OSC_HP_CHECK(st[0].localPort == localPortBefore);  // socket kept bound, no rotation
            RC_OSC_HP_CHECK(st[0].rebindCount == rebindBefore);   // zero rebinds while paused
            RC_OSC_HP_CHECK(st[0].subscribeCount == subCountBefore);
            RC_OSC_HP_CHECK(!st[0].active);
        }
        RC_OSC_HP_CHECK(!rx.Status().active);
    }
    // Resume: socket stayed bound on the same local port and subscribe resumes immediately.
    rx.SetSessionActive(true);
    const bool gotResumeSub = WaitUntil(3000, [&] {
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
        for (const auto& x : d)
            if (IsExactSubscribe(x.bytes)) return true;
        return false;
    });
    RC_OSC_HP_CHECK(gotResumeSub);
    const bool resumedStatus = WaitUntil(1500, [&] {
        const auto st = rx.SourceStatuses();
        return st.size() == 1 && st[0].localPort == localPortBefore && st[0].rebindCount == rebindBefore &&
               st[0].subscribeCount > subCountBefore && st[0].listening;
    });
    RC_OSC_HP_CHECK(resumedStatus);
    // Normal Stop while session active: clean unsubscribe is allowed for Subscribe sources only.
    rx.Stop();
    const bool gotUnsub = WaitUntil(1000, [&] {
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
        for (const auto& x : d)
            if (IsExactUnsubscribe(x.bytes)) return true;
        return false;
    });
    RC_OSC_HP_CHECK(gotUnsub);
    {
        const auto st = rx.SourceStatuses();
        if (st.size() == 1) RC_OSC_HP_CHECK(st[0].unsubscribeCount == 1);
    }

    // Paused before configure (app.cpp startup order): no bind/subscribe while inactive, and
    // Stop while paused emits neither subscribe nor unsubscribe.
    {
        rcs::OscEyeReceiver rx2;
        rx2.SetSessionActive(false);
        rx2.Configure(true, peerPort, false, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        {
            const auto st = rx2.SourceStatuses();
            if (st.size() == 1) {
                RC_OSC_HP_CHECK(st[0].subscribeCount == 0);
                RC_OSC_HP_CHECK(st[0].bindCount == 0);
                RC_OSC_HP_CHECK(!st[0].listening);
            }
        }
        rx2.Stop();
        std::vector<ReceivedDatagram> d;
        DrainUdp(peer.s, &d);
        for (const auto& x : d) {
            RC_OSC_HP_CHECK(!IsExactSubscribe(x.bytes));
            RC_OSC_HP_CHECK(!IsExactUnsubscribe(x.bytes));
        }
    }
}

inline int RunAll() {
    CheckCount() = 0;
    FailCount() = 0;
    if (!EnsureWinsock()) {
        std::printf("TestOscEyeMultiSourceHotplug: WSAStartup failed\n");
        return 1;
    }
    TestArbiterPure();
    TestParserStateIsolationPure();
    TestTransportPolicyPure();
    TestListenIdleTenMinutesReal();
    TestConcurrentSubscribeListenReal();
    TestBindConflictRecoveryReal();
    TestSessionInactiveP1_8Real();
    const int checks = CheckCount();
    const int fails = FailCount();
    std::printf("TestOscEyeMultiSourceHotplug: checks=%d failed=%d\n", checks, fails);
    return fails;
}

#undef RC_OSC_HP_CHECK

}  // namespace rcs_osc_hotplug_test
